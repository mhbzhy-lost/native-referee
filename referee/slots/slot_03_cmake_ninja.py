"""Slot 03: CMake + Ninja + CTest + ccache zero-config ASan builder/runner (fast lane).

The root CMakeLists.txt owns target discovery. This slot configures/builds the per-worktree tree
`.harness/build/<worktree_hash>/cmake` under an exclusive file lock, takes the active test list
strictly from `ctest --show-only=json-v1` (never from the filesystem, so a deleted test is never
executed even while its stale binary lingers), runs the binaries in parallel and distills
`[MDE_TEST_STATS]` / `[MDE_VECTOR_FILE]` into TargetResults.
"""
from __future__ import annotations

import fcntl
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from dataclasses import dataclass, field
from pathlib import Path
from typing import Iterator

from referee.kernel.contracts import ChangeContext, ProbeResult, SlotManifest, TargetResult

MANIFEST = SlotManifest(
    slot_id="slot_03_cmake_ninja",
    lane="fast",
    budget_ms=7000,
    description="CMake/Ninja/CTest/ccache ASan build + run of every auto-discovered test target",
)
CMAKE, NINJA, CCACHE, CTEST = "cmake", "ninja", "ccache", "ctest"
CLANGXX, CODESIGN = "clang++", "codesign"
BUILD_TOOL_FIX_CMD = "brew install cmake ninja ccache"
XCODE_FIX_CMD = "xcode-select --install"
GENERATOR = "Ninja"
BUILD_DIRNAME = "cmake"
LOCK_NAME = ".mde_slot03.lock"
CORE_OBJECT_TARGET = "mde_core"
ASAN_OPTIONS = "detect_leaks=0:abort_on_error=0:halt_on_error=1:use_sigaltstack=0"
DEPS_FILE = "spec/dependencies.json"
VECTORS_DIR = "spec/vectors"
DEFAULT_FLOORS: dict[str, tuple[int, int]] = {CMAKE: (3, 20), NINJA: (1, 10), CCACHE: (4, 0)}
STATS_RE = re.compile(r"\[MDE_TEST_STATS\]\s+vectors_run=(\d+)\s+checks_run=(\d+)(?:\s+failures=(\d+))?")
VECTOR_FILE_RE = re.compile(r"^\[MDE_VECTOR_FILE\]\s+(\S.*?)\s*$", re.MULTILINE)
DIAG_RE = re.compile(r"^\s*[^:\n]+:\d+:\d+:\s*(?:fatal )?error:", re.MULTILINE)
FAILED_EDGE_RE = re.compile(r"^FAILED:\s+(?:\[code=\d+\]\s+)?(\S+)", re.MULTILINE)
EDGE_DIR_RE = re.compile(r"^CMakeFiles/(.+?)\.dir/")
VERSION_RE = re.compile(r"(\d+)\.(\d+)(?:\.(\d+))?")


def _tool_path(name: str) -> str | None:
    return shutil.which(name)


def _default_root() -> Path:
    return Path(__file__).resolve().parents[2]


def _parse_version(text: str) -> tuple[int, int] | None:
    m = VERSION_RE.search(text)
    return (int(m.group(1)), int(m.group(2))) if m else None


def _floors(root: Path) -> dict[str, tuple[int, int]]:
    """Tool version floors from spec/dependencies.json (oss_tools); built-in floors when unreadable."""
    try:
        raw = json.loads((root / DEPS_FILE).read_text(encoding="utf-8")).get("oss_tools", {})
        floors = {str(k): _parse_version(str(v)) for k, v in raw.items()}
        return {k: v for k, v in floors.items() if v is not None} or DEFAULT_FLOORS
    except (OSError, ValueError, AttributeError):
        return DEFAULT_FLOORS


def _first_line(text: str, fallback: str) -> str:
    lines = [ln for ln in text.strip().splitlines() if ln.strip()]
    return lines[0].strip() if lines else fallback


def _probe_tool(name: str, floor: tuple[int, int] | None) -> ProbeResult:
    exe = _tool_path(name)
    if not exe:
        return ProbeResult(name, False, f"{name} not found on PATH", BUILD_TOOL_FIX_CMD)
    proc = subprocess.run([exe, "--version"], capture_output=True, text=True, check=False)
    detail = _first_line(proc.stdout or proc.stderr, f"{name} --version exited {proc.returncode}")
    version = _parse_version(detail)
    if proc.returncode != 0 or version is None:
        return ProbeResult(name, False, detail, BUILD_TOOL_FIX_CMD)
    if floor and version < floor:
        need = ".".join(str(part) for part in floor)
        return ProbeResult(name, False, f"{detail} (need >= {need})", BUILD_TOOL_FIX_CMD)
    return ProbeResult(name, True, detail)


def _probe_clang_asan_codesign() -> list[ProbeResult]:
    """clang++ C++20 + ASan link probe; on Darwin the produced binary is ad-hoc codesigned."""
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / "mde_probe_asan"
        proc = subprocess.run(
            [CLANGXX, "-std=c++20", "-fsanitize=address", "-x", "c++", "-", "-o", str(binary)],
            input="int main() { return 0; }\n", capture_output=True, text=True, check=False,
        )
        asan_ok = proc.returncode == 0 and binary.is_file()
        asan = ProbeResult(
            "clang_cxx20_asan", asan_ok,
            "C++20 + ASan link ok" if asan_ok else _first_line(proc.stderr, "clang++ failed"),
            "" if asan_ok else XCODE_FIX_CMD,
        )
        if sys.platform != "darwin":
            return [asan]
        if not asan_ok:
            return [asan, ProbeResult("darwin_codesign", False, "blocked by clang_cxx20_asan failure", XCODE_FIX_CMD)]
        cs = subprocess.run([CODESIGN, "--force", "--sign", "-", str(binary)], capture_output=True, text=True, check=False)
        cs_ok = cs.returncode == 0
        return [asan, ProbeResult(
            "darwin_codesign", cs_ok,
            "ad-hoc codesign ok" if cs_ok else _first_line(cs.stderr, "codesign failed"),
            "" if cs_ok else XCODE_FIX_CMD,
        )]


def _probe_objcpp_foundation() -> ProbeResult:
    code = '#import <Foundation/Foundation.h>\nint main() { @autoreleasepool { id s = @"mde"; return (int)[s length] - 3; } }\n'
    proc = subprocess.run(
        [CLANGXX, "-ObjC++", "-fobjc-arc", "-framework", "Foundation", "-x", "objective-c++", "-fsyntax-only", "-"],
        input=code, capture_output=True, text=True, check=False,
    )
    ok = proc.returncode == 0
    return ProbeResult("clang_objcpp_foundation", ok, "ObjC++ ARC + Foundation ok" if ok else _first_line(proc.stderr, "clang++ failed"), "" if ok else XCODE_FIX_CMD)


def _probe_atomic_shared_ptr() -> ProbeResult:
    """Advisory: reports whether native std::atomic<std::shared_ptr<T>> compiles; never fails the lane."""
    code = (
        "#include <atomic>\n#include <memory>\n"
        "int main() { std::atomic<std::shared_ptr<int>> p{std::make_shared<int>(1)}; return *p.load() - 1; }\n"
    )
    proc = subprocess.run(
        [CLANGXX, "-std=c++20", "-x", "c++", "-fsyntax-only", "-"], input=code, capture_output=True, text=True, check=False,
    )
    if proc.returncode == 0:
        return ProbeResult("atomic_shared_ptr", True, "native std::atomic<std::shared_ptr>")
    return ProbeResult(
        "atomic_shared_ptr", True,
        "advisory: std::atomic<std::shared_ptr> unavailable; use atomic_load/atomic_store fallback in Phase 2",
    )


def partition_by_profile(all_tests: list[str], host_profile: str, platform: str) -> tuple[list[str], list[str]]:
    """Pure partition of test names into (active, deferred); fails closed on darwin + linux-ci."""
    if host_profile == "linux-ci" and platform == "darwin":
        raise ValueError("host_profile='linux-ci' is forbidden on darwin (iOS tests cannot be deferred on macOS)")
    if host_profile != "linux-ci":
        return list(all_tests), []
    active: list[str] = []
    deferred: list[str] = []
    for name in all_tests:
        if name.startswith("ios_"):
            deferred.append(name)
        else:
            active.append(name)
    return active, deferred


def _deferred_ios_mm_targets(root: Path) -> list[str]:
    """Enumerate tests/adapters/ios_*_test.mm so linux-ci explicitly accounts for deferred iOS targets."""
    adir = root / "tests" / "adapters"
    if not adir.is_dir():
        return []
    return sorted(p.stem for p in adir.glob("ios_*_test.mm") if p.is_file())


def probe_environment(*, host_profile: str = "macos-full") -> list[ProbeResult]:
    floors = _floors(_default_root())
    probes = [_probe_tool(name, floors.get(name)) for name in (CMAKE, NINJA, CCACHE)]
    if host_profile == "linux-ci" and sys.platform == "darwin":
        probes.append(ProbeResult("host_profile", False, "linux-ci is forbidden on darwin", "omit --host-profile linux-ci"))
        return probes
    probes.extend(_probe_clang_asan_codesign())
    if sys.platform == "darwin" and host_profile != "linux-ci":
        probes.append(_probe_objcpp_foundation())
    elif host_profile == "linux-ci":
        probes.append(ProbeResult("clang_objcpp_foundation", True, "deferred under linux-ci"))
    probes.append(_probe_atomic_shared_ptr())
    return probes


@dataclass
class _Test:
    name: str
    command: list[str]


@dataclass
class _Build:
    returncode: int
    output: str
    repro_cmd: str = ""
    failed: dict[str, list[str]] = field(default_factory=dict)
    configure_failed: bool = False


def build_dir(ctx: ChangeContext) -> Path:
    return ctx.repo_root.resolve() / ".harness" / "build" / ctx.worktree_hash / BUILD_DIRNAME


def _env(root: Path, no_cache: bool) -> dict[str, str]:
    """Compiler environment shared by configure and build; stable across cold and warm runs.

    `no_cache` is deliberately NOT translated into CCACHE_RECACHE: that flag rewrote every cache entry
    on each uncached run, so the referee's temporary selftest repos never hit ccache and paid a full
    cold compile. Freshness on `no_cache=True` is guaranteed by `--clean-first` in `_build`, which
    wipes the worktree's objects and binaries (fresh relink + codesign, cached=False) while the
    compiler cache stays warm and reusable across repos sharing CCACHE_BASEDIR.
    """
    env = os.environ.copy()
    env["CCACHE_BASEDIR"] = str(root)
    env["CCACHE_NOHASHDIR"] = "1"
    return env


def _run(cmd: list[str], cwd: Path, env: dict[str, str]) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, cwd=str(cwd), env=env, capture_output=True, text=True, check=False)


@contextmanager
def _build_lock(bdir: Path) -> Iterator[None]:
    """Serialises configure/build of one worktree tree; test execution runs outside the lock."""
    bdir.mkdir(parents=True, exist_ok=True)
    with open(bdir / LOCK_NAME, "a+", encoding="utf-8") as lock_file:
        fcntl.flock(lock_file.fileno(), fcntl.LOCK_EX)
        try:
            yield
        finally:
            fcntl.flock(lock_file.fileno(), fcntl.LOCK_UN)


def _binary_mtimes(bdir: Path) -> dict[str, int]:
    if not bdir.is_dir():
        return {}
    return {p.name: p.stat().st_mtime_ns for p in bdir.iterdir() if p.is_file()}


def _configure_cmd(cmake: str, ninja: str, root: Path, bdir: Path, host_profile: str = "macos-full") -> list[str]:
    clangxx = _tool_path(CLANGXX) or CLANGXX
    cmd = [cmake, "-S", str(root), "-B", str(bdir), "-G", GENERATOR,
           f"-DCMAKE_MAKE_PROGRAM={ninja}", f"-DCMAKE_CXX_COMPILER={clangxx}",
           f"-DMDE_HOST_PROFILE={host_profile}"]
    if sys.platform == "darwin" and host_profile != "linux-ci":
        cmd.append(f"-DCMAKE_OBJCXX_COMPILER={clangxx}")
    return cmd


def _attribute_failures(output: str) -> dict[str, list[str]]:
    """Map ninja `FAILED:` blocks to targets: `CMakeFiles/<tgt>.dir/...o` objects or the link output."""
    failed: dict[str, list[str]] = {}
    current: str | None = None
    for line in output.splitlines():
        edge = FAILED_EDGE_RE.match(line)
        if edge:
            in_dir = EDGE_DIR_RE.match(edge.group(1))
            current = in_dir.group(1) if in_dir else edge.group(1)
            failed.setdefault(current, [])
        elif current is not None:
            if line.startswith("[") or line.startswith("ninja:"):
                current = None
            else:
                failed[current].append(line)
    return failed


def _build(root: Path, bdir: Path, no_cache: bool, tools: dict[str, str], host_profile: str = "macos-full") -> _Build:
    env = _env(root, no_cache)
    output = ""
    if not (bdir / "CMakeCache.txt").is_file():
        configure = _configure_cmd(tools[CMAKE], tools[NINJA], root, bdir, host_profile)
        proc = _run(configure, root, env)
        output += proc.stdout + proc.stderr
        if proc.returncode != 0:
            return _Build(proc.returncode, output, shlex.join(configure), {}, True)
    cmd = [tools[CMAKE], "--build", str(bdir), "--parallel"]
    if no_cache:
        cmd.append("--clean-first")
    cmd += ["--", "-k", "0"]
    proc = _run(cmd, root, env)
    output += proc.stdout + proc.stderr
    failed = _attribute_failures(output)
    return _Build(proc.returncode, output, shlex.join(cmd), failed, proc.returncode != 0 and not failed)


def _discover(ctest: str, bdir: Path, root: Path) -> list[_Test]:
    """The active test list comes only from ctest's JSON model (stale binaries on disk are invisible)."""
    proc = _run([ctest, "--test-dir", str(bdir), "--show-only=json-v1"], root, os.environ.copy())
    if proc.returncode != 0:
        raise RuntimeError(_first_line(proc.stderr or proc.stdout, f"ctest exited {proc.returncode}"))
    tests = json.loads(proc.stdout).get("tests", [])
    # ctest omits `command` for a test whose executable was never produced (failed build): keep the name.
    return [_Test(str(t["name"]), [str(part) for part in t.get("command", [])]) for t in tests]


def _classify_returncode(rc: int) -> str:
    if rc in (-9, 137):
        return "[SIGKILL]"
    if rc < 0:
        return f"[SIGNAL:{-rc}]"
    return "OK" if rc == 0 else f"EXIT:{rc}"


def _resolve_vector_file(root: Path, raw_path: str) -> tuple[str, int | None, str]:
    """(repo_relative_path, entry_count, error); the golden file must be a JSON array under spec/vectors."""
    raw = Path(raw_path)
    candidates = [raw] if raw.is_absolute() else [root / raw, Path.cwd() / raw]
    path = next((c for c in candidates if c.exists()), candidates[0])
    try:
        resolved = path.resolve()
        rel = resolved.relative_to(root).as_posix()
    except (OSError, ValueError):
        resolved, rel = path, raw_path
    vectors_root = (root / VECTORS_DIR).resolve()
    if not resolved.is_relative_to(vectors_root):
        return rel, None, f"vector file outside {VECTORS_DIR}: {raw_path}"
    if not resolved.is_file():
        return rel, None, f"vector file unreadable: {rel} (not found)"
    try:
        data = json.loads(resolved.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        return rel, None, f"vector file unreadable: {rel} ({type(exc).__name__})"
    if not isinstance(data, list):
        return rel, None, f"vector file invalid: {rel} (expected a JSON array)"
    return rel, len(data), ""


HINT_DECLARE = (
    'Declare what you call: add the C99 prototype to include/mde/mde_c_api.h or an extern "C" prototype in '
    "the test. Every core/src/*.cpp is already linked; never #include a source file to reach a symbol."
)
HINT_JNI_UTF8 = (
    "The host JNI shim rejects 4-byte UTF-8 in NewStringUTF; transcode with GetStringChars/NewString "
    "(UTF-16) like adapters/android/mde_android_jni.cpp."
)
HINT_NAPI = (
    "HarmonyOS glue must use the two-call napi_get_value_string_utf8 pattern and close every "
    "napi_handle_scope; compile against tests/shims/sysroot like adapters/harmony/mde_harmony_napi.cpp."
)
HINT_OBJC = (
    "iOS tests must be named ios_*_test.mm (ObjC++ ARC, Foundation linked automatically); keep "
    "#import <Foundation/Foundation.h> out of core/ and public headers."
)
HINT_JNI_ARRAY = (
    "Guard JNI out-arrays with env->GetArrayLength(arr) >= 1 before SetIntArrayRegion/"
    "SetObjectArrayElement (see adapters/android/mde_android_jni.cpp)."
)
HINT_NAPI_SCOPE = (
    "Open one napi_handle_scope per call and napi_close_handle_scope on every return path; the shim "
    "asserts open_handle_scopes()==0 after each vector."
)


def _api_header(root: Path) -> str:
    """Configured project.api_header from spec/architecture.json, defaulting to include/mde/mde_c_api.h."""
    try:
        arch = json.loads((root / "spec" / "architecture.json").read_text(encoding="utf-8"))
        proj = arch.get("project") if isinstance(arch, dict) else None
        if isinstance(proj, dict) and isinstance(proj.get("api_header"), str) and proj["api_header"].strip():
            return proj["api_header"].strip()
    except (OSError, ValueError):
        pass
    return "include/mde/mde_c_api.h"


def _compile_hint(combined: str, api_header: str = "include/mde/mde_c_api.h") -> str:
    low = combined.lower()
    if "undefined symbol" in low or "duplicate symbol" in low:
        return (
            'All core/src/*.cpp and the matching adapters/* are compiled and linked automatically; declare '
            'the extern "C" prototype instead of #include-ing a .cpp/.mm source file.'
        )
    if "modified utf-8" in low or "newstringutf" in low:
        return HINT_JNI_UTF8
    if "napi" in low or "handle_scope" in low:
        return HINT_NAPI
    if "objc" in low or "foundation" in low:
        return HINT_OBJC
    if "undeclared identifier" in low or "has not been declared" in low or "no member named" in low:
        return (
            f'Declare what you call: add the C99 prototype to {api_header} or an extern "C" prototype in '
            "the test. Every core/src/*.cpp is already linked; never #include a source file to reach a symbol."
        )
    return "Fix the first `error:` line only (the rest are cascading); re-run with the repro command."


HINT_ZERO_CHECKS = (
    "The binary exited 0 without executing a single MDE_CHECK: restore the deleted assertions, or fix the "
    "early return / skipped loop that prevents the checks from running (checks_run must be > 0)."
)


def _fix_hint(summary: str, combined: str, vector_file: str | None, api_header: str = "include/mde/mde_c_api.h") -> str:
    low = combined.lower()
    if summary.startswith("zero assertions executed"):
        return HINT_ZERO_CHECKS
    if summary.startswith("compile failed"):
        return _compile_hint(combined, api_header)
    if summary.startswith("configure failed"):
        return "Fix the first `CMake Error` line (CMakeLists.txt or a globbed file name); the referee never guesses."
    if summary.startswith("codesign failed"):
        return "codesign is missing: run `xcode-select --install` (the only allowed signing tool on macOS)."
    if summary.startswith("binary not built"):
        return "The target was not produced by the build; run the repro command and fix the first error it prints."
    if summary.startswith("test discovery failed"):
        return "ctest could not list the tests: the build tree is broken; delete the build dir and re-run."
    if summary.startswith("runtime failed"):
        if "[SIGKILL]" in summary:
            return "ASan halted the binary (memory error); run the repro command and read the first ASan report in raw_log."
        if "modified utf-8" in low or "newstringutf" in low:
            return HINT_JNI_UTF8.replace("transcode with", "use")
        if "getarraylength" in low or "arrayindexoutofbounds" in low or ("jni" in low and "array" in low):
            return HINT_JNI_ARRAY
        if "handle_scope" in low or "napi" in low:
            return HINT_NAPI_SCOPE
        if "mde_check failed" in low:
            return "A MDE_CHECK failed: open raw_log, find the 'MDE_CHECK failed' file:line and fix that expression first."
        return "The binary exited non-zero before printing stats; run the repro command and read stderr in raw_log."
    if summary.startswith("missing [MDE_TEST_STATS]"):
        return "End the test with MDE_PRINT_STATS(); return MDE_TEST_EXIT_CODE(); (tests/include/mde_check.h)."
    if summary.startswith("vectors_run mismatch"):
        if vector_file:
            return f"Call MDE_RECORD_VECTOR() once per entry of {vector_file}, or point MDE_SET_VECTOR_FILE at the golden file the test really consumes."
        return (
            "Call MDE_RECORD_VECTOR() once per golden vector (spec/vectors/chassis_smoke_vectors.json has 8) or "
            'declare MDE_SET_VECTOR_FILE("spec/vectors/<file>.json") for your own file.'
        )
    if summary.startswith("vector file outside"):
        return f"Golden vector files must live under {VECTORS_DIR}/ (protected truth zone); move the file there and update MDE_SET_VECTOR_FILE."
    if summary.startswith("vector file unreadable") or summary.startswith("vector file invalid"):
        return f"MDE_SET_VECTOR_FILE must name an existing JSON array under {VECTORS_DIR}/ (repo-relative path)."
    return ""


def _run_test(test: _Test, cached: bool, root: Path) -> TargetResult:
    started = time.monotonic()
    env = os.environ.copy()
    env["ASAN_OPTIONS"] = ASAN_OPTIONS
    proc = _run(test.command, root, env)
    result = TargetResult(
        name=test.name, ok=proc.returncode == 0, cached=cached, returncode=proc.returncode,
        duration_sec=round(time.monotonic() - started, 3), stdout=proc.stdout, stderr=proc.stderr,
        repro_cmd=shlex.join(test.command),
    )
    stats = STATS_RE.search(proc.stdout)
    result.vectors_run = int(stats.group(1)) if stats else None
    declared = VECTOR_FILE_RE.search(proc.stdout)
    raw_vector_file = declared.group(1) if declared else (test.command[1] if len(test.command) > 1 else None)
    if proc.returncode != 0:
        result.error_summary = f"runtime failed {_classify_returncode(proc.returncode)}"
    elif raw_vector_file is not None:
        rel, expected, err = _resolve_vector_file(root, raw_vector_file)
        result.vector_file = rel if declared else None
        if err:
            result.ok = False
            result.error_summary = err
        elif result.vectors_run is None:
            result.ok = False
            result.error_summary = "missing [MDE_TEST_STATS] output"
        elif result.vectors_run != expected:
            result.ok = False
            result.error_summary = f"vectors_run mismatch: got {result.vectors_run}, expected {expected} (vector file {rel})"
    if result.ok and stats and int(stats.group(2)) <= 0:
        result.ok = False
        result.error_summary = "zero assertions executed (checks_run=0)"
    result.fix_hint = _fix_hint(result.error_summary, f"{result.stderr}\n{result.stdout}", result.vector_file, _api_header(root))
    return result


def _failed(name: str, summary: str, rc: int, output: str, hint: str, repro: str) -> TargetResult:
    return TargetResult(name=name, ok=False, cached=False, returncode=rc, duration_sec=0.0, stdout="", stderr=output,
                        error_summary=summary, fix_hint=hint, repro_cmd=repro)


def _missing_tools_result(missing: list[str]) -> TargetResult:
    names = ", ".join(missing)
    return _failed(missing[0], f"tool missing: {names} not found on PATH", 127, "", BUILD_TOOL_FIX_CMD, BUILD_TOOL_FIX_CMD)


def _build_failed_result(test: _Test, build: _Build, bdir: Path, api_header: str = "include/mde/mde_c_api.h") -> TargetResult:
    repro = f"{CMAKE} --build {shlex.quote(str(bdir))} --target {test.name}"
    block = "\n".join(build.failed.get(test.name) or build.failed.get(CORE_OBJECT_TARGET, []))
    if build.configure_failed:
        summary = f"configure failed {_classify_returncode(build.returncode)}"
        return _failed(test.name, summary, build.returncode, build.output, _fix_hint(summary, block, None, api_header), repro)
    if "codesign" in block and not DIAG_RE.search(block):
        return _failed(test.name, "codesign failed", build.returncode, block, _fix_hint("codesign failed", block, None, api_header), repro)
    summary = f"compile failed {_classify_returncode(build.returncode)}"
    return _failed(test.name, summary, build.returncode, block, _fix_hint(summary, block, None, api_header), repro)


def run_targets(ctx: ChangeContext, *, no_cache: bool = False, name_filter: str | None = None) -> list[TargetResult]:
    root = ctx.repo_root.resolve()
    host_profile = getattr(ctx, "host_profile", "macos-full")
    if host_profile == "linux-ci" and sys.platform == "darwin":
        return [_failed("host_profile", "linux-ci is forbidden on darwin", 2, "", "omit --host-profile linux-ci", "")]
    tools = {name: _tool_path(name) for name in (CMAKE, NINJA, CCACHE)}
    missing = [name for name, path in tools.items() if not path]
    if missing:
        return [_missing_tools_result(missing)]
    ctest = _tool_path(CTEST) or str(Path(tools[CMAKE]).parent / CTEST)
    bdir = build_dir(ctx)
    with _build_lock(bdir):
        before = _binary_mtimes(bdir)
        build = _build(root, bdir, no_cache, tools, host_profile)
    try:
        tests = _discover(ctest, bdir, root)
    except (OSError, ValueError, KeyError, TypeError, RuntimeError) as exc:
        summary = (f"configure failed {_classify_returncode(build.returncode)}" if build.configure_failed
                   else f"test discovery failed: {exc}")
        detail = build.output if build.configure_failed else ""
        return [_failed(CTEST, summary, build.returncode, detail, _fix_hint(summary, "", None), build.repro_cmd)]
    if name_filter:
        tests = [t for t in tests if name_filter in t.name]

    results: list[TargetResult] = []
    pending: list[tuple[_Test, bool]] = []
    active_names, deferred_names = partition_by_profile([t.name for t in tests], host_profile, sys.platform)
    active_set = set(active_names)
    deferred_all = list(deferred_names)
    if host_profile == "linux-ci":
        for name in _deferred_ios_mm_targets(root):
            if name not in deferred_all and (not name_filter or name_filter in name):
                deferred_all.append(name)
    for test in tests:
        if test.name not in active_set:
            continue
        if build.configure_failed or test.name in build.failed or CORE_OBJECT_TARGET in build.failed:
            results.append(_build_failed_result(test, build, bdir, _api_header(root)))
            continue
        binary = Path(test.command[0]) if test.command else bdir / test.name
        after = binary.stat().st_mtime_ns if binary.is_file() else 0
        if after == 0:
            results.append(_failed(test.name, "binary not built", build.returncode, build.output, "",
                                   f"{CMAKE} --build {shlex.quote(str(bdir))} --target {test.name}"))
            continue
        pending.append((test, before.get(binary.name) == after and not no_cache))
    if pending:
        with ThreadPoolExecutor(max_workers=min(len(pending), os.cpu_count() or 1)) as pool:
            results.extend(pool.map(lambda pair: _run_test(pair[0], pair[1], root), pending))
    for name in deferred_all:
        results.append(TargetResult(name=name, ok=True, cached=False, returncode=0, duration_sec=0.0,
                                    stdout="", stderr="", error_summary="deferred under linux-ci", deferred=True))
    order = {test.name: i for i, test in enumerate(tests)}
    return sorted(results, key=lambda r: order.get(r.name, len(order)))
