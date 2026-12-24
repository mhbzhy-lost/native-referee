"""Slot 04: host-language facade signature parity + iOS Swift golden-vector execution (gate lane).

Keeps the three host facades locked to the C99 ABI adapters they wrap and proves the iOS facade
end-to-end against the golden vectors:
  facade_harmony_napi_parity  deterministic parse: the three HarmonyOS facade files exist and are
                              non-empty, mde_harmony_module.cpp descriptor export names == Index.d.ts
                              `export function` names, and MdeDynamicEngine.ets holds at least one
                              `native.<fn>(...)` call site, each inside its declared arity range
  facade_android_jni_parity   javac -h JNI headers vs adapters/android definitions in both
                              directions, a -fsyntax-only type-proof TU and the pure-JVM
                              AndroidFacadeTest
  facade_ios_swift_e2e        two-stage clang++ / swiftc ASan build running ios_swift_facade_main over
                              spec/vectors/phase2a_engine_vectors.json; when vendor/third_party/quickjs is
                              vendored the five upstream C99 sources are compiled with clang (cached per
                              content key under the build dir) and linked in, core sees MDE_WITH_BUILTIN_QUICKJS=1
A SHA-256 over the whole dependency closure stamps the last all-green run under
`.harness/build/<worktree>/facades/`; an unchanged warm run answers from the stamp in < 200 ms and a
failure is never cached.
"""
from __future__ import annotations

import fcntl
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from dataclasses import dataclass
from pathlib import Path
from typing import Iterator

from referee.kernel.contracts import ChangeContext, ProbeResult, SlotManifest, TargetResult, Violation

MANIFEST = SlotManifest(
    slot_id="slot_04_host_facades",
    lane="gate",
    budget_ms=10000,
    description="HarmonyOS/Android host facade signature parity + iOS Swift facade golden-vector E2E",
)
JAVAC, JAVA, SWIFTC, CLANGXX, CCACHE, CODESIGN, CLANG = "javac", "java", "swiftc", "clang++", "ccache", "codesign", "clang"
JAVA_FIX_CMD = "install JDK 8+ (e.g. `brew install openjdk@17`) and put javac/java on PATH"
XCODE_FIX_CMD = "xcode-select --install"
DEFAULT_FLOORS: dict[str, tuple[int, int]] = {JAVAC: (8, 0), JAVA: (8, 0), SWIFTC: (5, 0)}
BUILD_DIRNAME = "facades"
STAMP_NAME = "stamp.json"
STAMP_SCHEMA = 1
LOCK_NAME = ".mde_slot04.lock"
ASAN_OPTIONS = "detect_leaks=0:abort_on_error=0:halt_on_error=1:use_sigaltstack=0"
SELFTEST_CMD = "python3 -m unittest referee.selftest.test_slot_host_facades"

HARMONY_TARGET, ANDROID_TARGET, IOS_TARGET = "facade_harmony_napi_parity", "facade_android_jni_parity", "facade_ios_swift_e2e"
TARGET_ORDER = (HARMONY_TARGET, ANDROID_TARGET, IOS_TARGET)

HARMONY_MODULE = "adapters/harmony/mde_harmony_module.cpp"
HARMONY_DTS = "platforms/harmony/types/libmdenative/Index.d.ts"
HARMONY_ETS = "platforms/harmony/ets/MdeDynamicEngine.ets"
ANDROID_JAVA_DIR = "platforms/android/java/mde"
ANDROID_ADAPTER_DIR = "adapters/android"
ANDROID_TEST = "tests/facades/AndroidFacadeTest.java"
ANDROID_TEST_MAIN = "AndroidFacadeTest"
IOS_HEADER = "platforms/ios/include/MdeDynamicEngine.h"
IOS_OBJCXX_SOURCES = ("platforms/ios/src/MdeDynamicEngine.mm", "tests/facades/ios_swift_test_support.mm")
IOS_SWIFT_SOURCES = ("platforms/ios/swift/MdeDynamicEngine.swift", "tests/facades/ios_swift_facade_main.swift")
IOS_TEST_SUPPORT_HEADER = "tests/facades/ios_swift_test_support.h"
IOS_BINARY = "ios_swift_facade_main"
VECTOR_FILE = "spec/vectors/phase2a_engine_vectors.json"
# Frozen Phase 2B real-JS golden vectors (built-in QuickJS runtime); tracked in the closure like VECTOR_FILE.
QUICKJS_VECTOR_FILE = "spec/vectors/phase2b_quickjs_vectors.json"
# Built-in QuickJS runtime (CMake option MDE_WITH_BUILTIN_QUICKJS, vendored upstream 2026-06-04 core files).
# The five C99 sources mirror the mde_quickjs OBJECT library flags from CMakeLists.txt; objects are
# cached under <build>/ios/quickjs_obj keyed by the SHA-256 of sources + flags (never by mtime).
QUICKJS_DIR = "vendor/third_party/quickjs"
QUICKJS_SOURCES = ("quickjs.c", "dtoa.c", "cutils.c", "libregexp.c", "libunicode.c")
QUICKJS_CFLAGS = ("-x", "c", "-std=gnu11", "-fvisibility=hidden", '-DCONFIG_VERSION="2026-06-04"',
                  "-Wno-unused-parameter", "-Wno-sign-compare", "-Wno-implicit-fallthrough", "-Wno-unused-function",
                  "-fsanitize=address")
# `-iquote` (not `-I`): the upstream VERSION file would shadow the C++20 <version> header on
# case-insensitive filesystems; only quoted `#include "quickjs.h"` lookups need this directory.
QUICKJS_CORE_FLAGS = ("-DMDE_WITH_BUILTIN_QUICKJS=1", "-iquote", QUICKJS_DIR)
QUICKJS_OBJ_DIRNAME = "quickjs_obj"
QUICKJS_STAMP_NAME = "quickjs.stamp"
# Everything the three targets read: a change to any of these invalidates the cached run.
CLOSURE_PATHS = (
    "platforms/**", "adapters/**", "include/mde/**", "core/src/**", "vendor/**", "tests/shims/**",
    "tests/facades/**", VECTOR_FILE, QUICKJS_VECTOR_FILE,
)

STATS_RE = re.compile(r"\[MDE_TEST_STATS\]\s+vectors_run=(\d+)\s+checks_run=(\d+)(?:\s+failures=(\d+))?")
VECTOR_FILE_RE = re.compile(r"^\[MDE_VECTOR_FILE\]\s+(\S.*?)\s*$", re.MULTILINE)
DIAG_RE = re.compile(r"^\s*[^:\n]+:\d+(?::\d+)?:\s*(?:fatal )?error:", re.MULTILINE)
VERSION_RE = re.compile(r"(\d+)\.(\d+)(?:\.(\d+))?")
JAVA_VERSION_RE = re.compile(r'"?(\d+)(?:\.(\d+))?\.(\d+)(?:[._-]\d+)?')  # 1.8.0_422 / 17.0.2
EXPORT_NAME_RE = re.compile(r'\.utf8name\s*=\s*"(\w+)"')
DTS_FUNCTION_RE = re.compile(r"^export function (\w+)\s*\(([^)]*)\)", re.MULTILINE)
DTS_OPTIONAL_RE = re.compile(r"^\w+\?\s*:")
NATIVE_CALL_RE = re.compile(r"\bnative\.(\w+)\s*\(")
JNI_DECLARED_RE = re.compile(r"JNIEXPORT\s+[^;]*?\bJava_mde_(\w+)\s*\(")
JNI_DEFINED_RE = re.compile(r"\bJava_mde_(\w+)\s*\(")
COMMENT_PREFIXES = ("//", "/*", "*")

HINT_HARMONY_EXPORT = (
    "Keep the NAPI descriptor table in adapters/harmony/mde_harmony_module.cpp and the `export function` "
    "declarations in platforms/harmony/types/libmdenative/Index.d.ts name-for-name identical: ArkTS imports "
    "the .so exports by exactly that name."
)
HINT_HARMONY_ARITY = (
    "Match the ArkTS call site to Index.d.ts: optional parameters (`timeoutMs?`) raise the maximum arity "
    "only; fix the declaration or the `native.<fn>(...)` call so the argument count stays in range."
)
HINT_ANDROID_SYMBOLS = (
    "Java native methods and JNI definitions must match in both directions: rename/add/remove in "
    "platforms/android/java/mde/Native*.java and adapters/android/*.cpp together "
    "(JNI symbol = Java_<package>_<Class>_<method>)."
)
HINT_ANDROID_TYPE = (
    "A Java signature changed without its JNI prototype: keep the return/argument types in adapters/android/*.cpp "
    "aligned with the javac -h header (long->jlong, int->jint, boolean->jboolean, String->jstring, int[]->jintArray)."
)
HINT_JAVA = "Fix the first `error:` line javac prints for platforms/android/java/mde/ (the build runs with -Werror)."
HINT_ANDROID_TEST = (
    "AndroidFacadeTest failed: run the repro command and read the first exception/assertion; the facade contract "
    "lives in tests/facades/AndroidFacadeTest.java."
)
HINT_IOS_SELECTOR = (
    "The Swift wrapper calls a selector the ObjC header no longer declares (or vice versa): keep "
    "platforms/ios/include/MdeDynamicEngine.h pure ObjC and platforms/ios/swift/MdeDynamicEngine.swift on the "
    "imported selector names (e.g. clearCatalogWithError: imports as clearCatalog())."
)
HINT_IOS_RUNTIME = (
    "ios_swift_facade_main exited non-zero: run the repro command and read the first failed check or ASan report."
)
HINT_STATS = "End the Swift main with the [MDE_VECTOR_FILE] and [MDE_TEST_STATS] vectors_run=<entries> lines (see tests/facades/ios_swift_facade_main.swift)."
HINT_ZERO_CHECKS = (
    "ios_swift_facade_main exited 0 without executing a single assertion: restore the deleted checks or fix "
    "the early return that skips the replay loop (checks_run must be > 0)."
)
HINT_VECTORS = f"Replay every entry of {VECTOR_FILE} exactly once through MdeDynamicEngine (ios_swift_facade_main)."
HINT_VECTOR_FILE = (
    f"Report [MDE_VECTOR_FILE] {VECTOR_FILE} and replay only that golden file; a substitute JSON array "
    "planted in the tree is a verification gap, never a pass."
)
HINT_MISSING_SOURCES = "Restore the facade sources listed in error_summary from git; the slot never guesses."


def _tool_path(name: str) -> str | None:
    return shutil.which(name)


def _fix_cmd_for(name: str) -> str:
    return JAVA_FIX_CMD if name in (JAVAC, JAVA) else XCODE_FIX_CMD


def _java_version(text: str) -> tuple[int, int] | None:
    """(major, patch) with the legacy 1.x scheme folded: 1.8.0_422 -> (8, 0), 17.0.2 -> (17, 2)."""
    m = JAVA_VERSION_RE.search(text)
    if not m:
        return None
    major = int(m.group(1))
    if major == 1 and m.group(2):
        major = int(m.group(2))
    return (major, int(m.group(3)))


def _parse_version(text: str) -> tuple[int, int] | None:
    m = VERSION_RE.search(text)
    return (int(m.group(1)), int(m.group(2))) if m else None


def _first_line(text: str, fallback: str) -> str:
    lines = [ln for ln in text.strip().splitlines() if ln.strip()]
    return lines[0].strip() if lines else fallback


def _first_diagnostic(text: str) -> str:
    """The first `file:line[:col]: error:` line plus the note that follows (clang's previous declaration)."""
    m = DIAG_RE.search(text)
    if not m:
        return _first_line(text, "no diagnostic printed")
    tail = text[m.start():].splitlines()
    shown = [tail[0].strip()]
    for line in tail[1:5]:
        stripped = line.strip()
        if stripped.startswith(("note:", "error:")) or ": note:" in stripped or ": error:" in stripped:
            shown.append(stripped)
            break
    return " | ".join(shown)


def _classify_returncode(rc: int) -> str:
    if rc in (-9, 137):
        return "[SIGKILL]"
    if rc < 0:
        return f"[SIGNAL:{-rc}]"
    return "OK" if rc == 0 else f"EXIT:{rc}"


def _run(cmd: list[str], cwd: Path, env: dict[str, str]) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, cwd=str(cwd), env=env, capture_output=True, text=True, check=False)


def _combined(proc: subprocess.CompletedProcess) -> str:
    return f"{proc.stderr}\n{proc.stdout}".strip()


def _probe_tool(name: str, floor: tuple[int, int] | None, java: bool = False) -> ProbeResult:
    exe = _tool_path(name)
    if not exe:
        return ProbeResult(name, False, f"{name} not found on PATH", _fix_cmd_for(name))
    argv = [exe, "-version"] if java else [exe, "--version"]
    proc = subprocess.run(argv, capture_output=True, text=True, check=False)
    detail = _first_line(proc.stdout or proc.stderr, f"{name} exited {proc.returncode}")
    version = _java_version(detail) if java else _parse_version(detail)
    if proc.returncode != 0 or version is None:
        return ProbeResult(name, False, detail, _fix_cmd_for(name))
    if floor and version < floor:
        need = ".".join(str(part) for part in floor)
        return ProbeResult(name, False, f"{detail} (need >= {need})", _fix_cmd_for(name))
    return ProbeResult(name, True, detail)


def _enabled_facades(root: Path) -> dict[str, bool]:
    defaults = {"ios": True, "android": True, "harmony": True}
    try:
        arch = json.loads((root / "spec" / "architecture.json").read_text(encoding="utf-8"))
        fac = arch.get("project", {}).get("facades")
        if isinstance(fac, dict):
            return {k: bool(fac.get(k, True)) for k in defaults}
    except (OSError, ValueError, AttributeError):
        pass
    return defaults


def probe_environment(*, host_profile: str = "macos-full") -> list[ProbeResult]:
    """swiftc + JDK 8+ (javac -h needs it) + java; doctor runs this in parallel with the other slots."""
    probes = [
        _probe_tool(JAVAC, DEFAULT_FLOORS[JAVAC], java=True),
        _probe_tool(JAVA, DEFAULT_FLOORS[JAVA], java=True),
    ]
    if host_profile == "linux-ci":
        probes.append(ProbeResult(SWIFTC, True, "deferred under linux-ci"))
    else:
        probes.append(_probe_tool(SWIFTC, DEFAULT_FLOORS[SWIFTC]))
    return probes


# --------------------------------------------------------------------------------------------
# HarmonyOS: deterministic parity parse (no toolchain involved)
# --------------------------------------------------------------------------------------------

@dataclass
class _Declaration:
    name: str
    line: int
    min_arity: int
    max_arity: int | None  # None = unbounded (rest parameter)


def _read(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""


def _line_of(text: str, offset: int) -> int:
    return text.count("\n", 0, offset) + 1


def _dts_declarations(text: str) -> dict[str, _Declaration]:
    declarations: dict[str, _Declaration] = {}
    for m in DTS_FUNCTION_RE.finditer(text):
        params = [p.strip() for p in m.group(2).split(",") if p.strip()]
        optional = sum(1 for p in params if DTS_OPTIONAL_RE.match(p))
        rest = any(p.startswith("...") for p in params)
        max_arity = None if rest else len(params)
        declarations[m.group(1)] = _Declaration(m.group(1), _line_of(text, m.start()), len(params) - optional - (1 if rest else 0), max_arity)
    return declarations


def _skip_string(text: str, start: int) -> int:
    quote = text[start]
    i = start + 1
    while i < len(text):
        if text[i] == "\\":
            i += 2
            continue
        if text[i] == quote:
            return i + 1
        i += 1
    return len(text)


def _count_arguments(text: str, open_index: int) -> tuple[int | None, int]:
    """(arity, index after the closing paren) of the call whose `(` is at open_index; None on a spread."""
    depth, commas, has_content, spread = 0, 0, False, False
    i = open_index
    while i < len(text):
        ch = text[i]
        if ch in "'\"`":
            if depth == 1:
                has_content = True
            i = _skip_string(text, i)
            continue
        if ch in "([{":
            if depth == 1:
                has_content = True
            depth += 1
        elif ch in ")]}":
            depth -= 1
            if depth == 0:
                return (None if spread else commas + (1 if has_content else 0)), i + 1
        elif depth == 1:
            if ch == ",":
                commas += 1
            elif not ch.isspace():
                has_content = True
                if text.startswith("...", i):
                    spread = True
        i += 1
    return None, len(text)


def _call_arities(text: str) -> list[tuple[str, int | None, int]]:
    """(function, arity, line) of every `native.<fn>(...)` call site; nested brackets/strings are honoured."""
    calls: list[tuple[str, int | None, int]] = []
    for m in NATIVE_CALL_RE.finditer(text):
        arity, _end = _count_arguments(text, m.end() - 1)
        calls.append((m.group(1), arity, _line_of(text, m.start())))
    return calls


def harmony_violations(root: Path) -> list[Violation]:
    # F-52d86722c9c0: _read() answers "" for a missing file, so a deleted or gutted ArkTS facade would
    # otherwise parse as "zero call sites, zero violations" and pass facade_harmony_napi_parity.
    texts = {rel: _read(root / rel) for rel in (HARMONY_MODULE, HARMONY_DTS, HARMONY_ETS)}
    violations: list[Violation] = [
        Violation(
            "harmony_source_missing", rel, 1,
            f"required HarmonyOS facade file is missing or empty: {rel}", HINT_MISSING_SOURCES,
        )
        for rel, text in texts.items() if not text.strip()
    ]
    module, dts, ets = texts[HARMONY_MODULE], texts[HARMONY_DTS], texts[HARMONY_ETS]
    exports = {m.group(1): _line_of(module, m.start()) for m in EXPORT_NAME_RE.finditer(module)}
    declared = _dts_declarations(dts)
    if not exports:
        violations.append(Violation(
            "harmony_exports_unparsed", HARMONY_MODULE, 1,
            "no `.utf8name = \"...\"` descriptor found in the NAPI module export table", HINT_HARMONY_EXPORT,
        ))
    for name, line in exports.items():
        if name not in declared:
            violations.append(Violation(
                "harmony_export_not_declared", HARMONY_MODULE, line,
                f'"{name}" is exported by the NAPI module but has no `export function` in {HARMONY_DTS}', HINT_HARMONY_EXPORT,
            ))
    for name, decl in declared.items():
        if name not in exports:
            violations.append(Violation(
                "harmony_export_missing", HARMONY_DTS, decl.line,
                f'"{name}" is declared in Index.d.ts but not exported by {HARMONY_MODULE}', HINT_HARMONY_EXPORT,
            ))
    calls = _call_arities(ets)
    if ets.strip() and not calls:
        violations.append(Violation(
            "harmony_ets_no_calls", HARMONY_ETS, 1,
            f"no native.<fn>(...) call sites found in {HARMONY_ETS}", HINT_HARMONY_ARITY,
        ))
    for fn, arity, line in calls:
        decl = declared.get(fn)
        if decl is None:
            violations.append(Violation(
                "harmony_native_call_unknown", HARMONY_ETS, line,
                f"native.{fn}(...) is called but not declared in {HARMONY_DTS}", HINT_HARMONY_ARITY,
            ))
        elif arity is None:
            violations.append(Violation(
                "harmony_native_call_unparsed", HARMONY_ETS, line,
                f"native.{fn}(...) uses a spread argument; its arity cannot be checked statically", HINT_HARMONY_ARITY,
            ))
        elif arity < decl.min_arity or (decl.max_arity is not None and arity > decl.max_arity):
            hi = "unbounded" if decl.max_arity is None else str(decl.max_arity)
            violations.append(Violation(
                "harmony_native_call_arity", HARMONY_ETS, line,
                f"native.{fn}(...) is called with {arity} argument(s); {HARMONY_DTS} declares {decl.min_arity}..{hi}", HINT_HARMONY_ARITY,
            ))
    return violations


def run_checks(ctx: ChangeContext) -> list[Violation]:
    root = ctx.repo_root.resolve()
    if not _enabled_facades(root)["harmony"]:
        return []
    return harmony_violations(root)


def _harmony_target(root: Path) -> TargetResult:
    started = time.monotonic()
    violations = harmony_violations(root)
    if violations:
        detail = "\n".join(f"{v.file}:{v.line}: {v.message}" for v in violations)
        summary = f"harmony parity violations: {len(violations)}: " + "; ".join(f"{v.file}:{v.line} {v.message}" for v in violations)
        return _failed(HARMONY_TARGET, summary, 1, detail, violations[0].fix_hint, SELFTEST_CMD, started)
    exports = len(EXPORT_NAME_RE.findall(_read(root / HARMONY_MODULE)))
    call_sites = len(NATIVE_CALL_RE.findall(_read(root / HARMONY_ETS)))
    stdout = f"facade_harmony_napi_parity PASS exports={exports} call_sites={call_sites}\n"
    return TargetResult(HARMONY_TARGET, True, False, 0, _elapsed(started), stdout, "", repro_cmd=SELFTEST_CMD)


# --------------------------------------------------------------------------------------------
# Android: javac -h headers vs adapters/android definitions + type proof + JVM facade test
# --------------------------------------------------------------------------------------------

def _android_target(root: Path, bdir: Path) -> TargetResult:
    started = time.monotonic()
    tools = {name: _tool_path(name) for name in (JAVAC, JAVA, CLANGXX)}
    missing = [name for name, path in tools.items() if not path]
    if missing:
        return _missing_tools(ANDROID_TARGET, missing, started)
    work = bdir / "android"
    classes, headers = work / "classes", work / "jni_headers"
    env = os.environ.copy()
    java_sources = sorted((root / ANDROID_JAVA_DIR).glob("*.java")) + [root / ANDROID_TEST]
    adapter_sources = sorted((root / ANDROID_ADAPTER_DIR).glob("*.cpp"))
    absent = [str(p.relative_to(root)) for p in [*java_sources, *adapter_sources] if not p.is_file()]
    if absent:
        return _failed(ANDROID_TARGET, f"android facade sources missing: {', '.join(absent)}", 127, "", HINT_MISSING_SOURCES, "", started)
    shutil.rmtree(headers, ignore_errors=True)  # a stale header would mask a removed native method
    classes.mkdir(parents=True, exist_ok=True)
    headers.mkdir(parents=True, exist_ok=True)
    javac_cmd = [tools[JAVAC], "-J-Duser.language=en", "-encoding", "UTF-8", "-Werror", "-d", str(classes), "-h", str(headers),
                 *(str(p.relative_to(root)) for p in java_sources)]
    proc = _run(javac_cmd, root, env)
    log = _combined(proc)
    if proc.returncode != 0:
        summary = f"javac failed {_classify_returncode(proc.returncode)}: {_first_diagnostic(log)}"
        return _failed(ANDROID_TARGET, summary, proc.returncode, log, HINT_JAVA, shlex.join(javac_cmd), started)

    declared: dict[str, str] = {}
    for header in sorted(headers.glob("*.h")):
        text = header.read_text(encoding="utf-8", errors="replace")
        for m in JNI_DECLARED_RE.finditer(text):
            declared.setdefault(f"Java_mde_{m.group(1)}", f"{header.name}:{_line_of(text, m.start())}")
    defined: dict[str, str] = {}
    for source in adapter_sources:
        rel = source.relative_to(root).as_posix()
        for lineno, line in enumerate(source.read_text(encoding="utf-8", errors="replace").splitlines(), start=1):
            if line.lstrip().startswith(COMMENT_PREFIXES):
                continue
            m = JNI_DEFINED_RE.search(line)
            if m:
                defined.setdefault(f"Java_mde_{m.group(1)}", f"{rel}:{lineno}")
    only_declared = sorted(declared.keys() - defined.keys())
    only_defined = sorted(defined.keys() - declared.keys())
    if only_declared or only_defined:
        detail = [f"{name}: declared in {declared[name]} but not defined in adapters/android/*.cpp" for name in only_declared]
        detail += [f"{name}: defined in {defined[name]} but not declared by platforms/android/java/mde/*.java" for name in only_defined]
        summary = f"jni symbol set mismatch: declared-not-defined={only_declared}; defined-not-declared={only_defined}"
        return _failed(ANDROID_TARGET, summary, 1, "\n".join(detail), HINT_ANDROID_SYMBOLS, shlex.join(javac_cmd), started)

    tu = work / "jni_parity_tu.cpp"
    tu.write_text(
        "".join(f'#include "{h.name}"\n' for h in sorted(headers.glob("*.h")))
        + "".join(f'#include "{s.relative_to(root).as_posix()}"\n' for s in adapter_sources),
        encoding="utf-8",
    )
    clang_cmd = [tools[CLANGXX], "-std=c++20", "-Wall", "-Wextra", "-Werror", "-fsyntax-only",
                 "-I", str(root), "-I", "tests/shims/sysroot", "-I", "include", "-I", str(headers), str(tu)]
    proc = _run(clang_cmd, root, env)
    log = _combined(proc)
    if proc.returncode != 0:
        summary = f"jni parity compile failed {_classify_returncode(proc.returncode)}: {_first_diagnostic(log)}"
        hint = HINT_ANDROID_TYPE if "conflicting types" in log else HINT_ANDROID_SYMBOLS
        return _failed(ANDROID_TARGET, summary, proc.returncode, log, hint, shlex.join(clang_cmd), started)

    java_cmd = [tools[JAVA], "-ea", "-cp", str(classes), ANDROID_TEST_MAIN]
    proc = _run(java_cmd, root, env)
    result = TargetResult(ANDROID_TARGET, proc.returncode == 0, False, proc.returncode, _elapsed(started),
                          proc.stdout, proc.stderr, repro_cmd=shlex.join(java_cmd))
    if proc.returncode != 0 or "PASS" not in proc.stdout:
        result.ok = False
        result.error_summary = f"AndroidFacadeTest failed {_classify_returncode(proc.returncode)}"
        result.fix_hint = HINT_ANDROID_TEST
    return result


# --------------------------------------------------------------------------------------------
# iOS: two-stage clang++ (ASan, ccache when available) + swiftc + codesign + golden-vector run
# --------------------------------------------------------------------------------------------

@dataclass
class _Compile:
    returncode: int
    output: str
    cmd: str


def _object_name(root: Path, source: Path) -> str:
    return source.relative_to(root).with_suffix("").as_posix().replace("/", "_") + ".o"


def _compile(clangxx: str, ccache: str | None, source: Path, out: Path, flags: list[str], cwd: Path,
             env: dict[str, str]) -> _Compile:
    cmd = [tool for tool in (ccache, clangxx) if tool] + flags + ["-c", source.relative_to(cwd).as_posix(), "-o", str(out)]
    proc = _run(cmd, cwd, env)
    return _Compile(proc.returncode, _combined(proc), shlex.join(cmd))


def _compile_hint(log: str) -> str:
    low = log.lower()
    if "conflicting types" in low:
        return HINT_ANDROID_TYPE
    if "has no member" in low or "unknown selector" in low or "unresolved identifier" in low:
        return HINT_IOS_SELECTOR
    if "undefined symbol" in low or "duplicate symbol" in low:
        return "Every core/src/*.cpp and the matching adapters/* are compiled and linked automatically; declare the extern \"C\" prototype instead of #include-ing a .cpp/.mm source file."
    return "Fix the first `error:` line only (the rest are cascading); re-run with the repro command."


def _quickjs_key(root: Path) -> str:
    """SHA-256 over the QuickJS flags + the five vendored sources (content addressed, copy/mtree safe)."""
    digest = hashlib.sha256()
    digest.update(("flags=" + " ".join(QUICKJS_CFLAGS) + "\n").encode("utf-8"))
    for name in QUICKJS_SOURCES:
        content = hashlib.sha256((root / QUICKJS_DIR / name).read_bytes()).hexdigest()
        digest.update(f"{name}={content}\n".encode("utf-8"))
    return digest.hexdigest()


def _quickjs_objects(root: Path, work: Path, clang: str, ccache: str | None, env: dict[str, str],
                     started: float) -> tuple[list[Path], TargetResult | None]:
    """(objects, None) once the five QuickJS sources are built under work/quickjs_obj, else ([], failure).

    Unlike work/obj (wiped every cold run) the QuickJS objects outlive a run: they are rebuilt only when
    the sources or flags change, so a core-only edit pays no upstream recompile.
    """
    qdir = work / QUICKJS_OBJ_DIRNAME
    key = _quickjs_key(root)
    stamp = qdir / QUICKJS_STAMP_NAME
    objects = [qdir / f"{name}.o" for name in QUICKJS_SOURCES]
    try:
        cached = stamp.read_text(encoding="utf-8").strip() == key and all(p.is_file() for p in objects)
    except OSError:
        cached = False
    if cached:
        return objects, None
    shutil.rmtree(qdir, ignore_errors=True)
    qdir.mkdir(parents=True, exist_ok=True)
    jobs = [(root / QUICKJS_DIR / name, out) for name, out in zip(QUICKJS_SOURCES, objects)]
    with ThreadPoolExecutor(max_workers=min(len(jobs), os.cpu_count() or 1)) as pool:
        compiles = list(pool.map(lambda job: _compile(clang, ccache, job[0], job[1], list(QUICKJS_CFLAGS), root, env), jobs))
    failed = [c for c in compiles if c.returncode != 0]
    if failed:
        log = "\n".join(c.output for c in failed)
        summary = f"ios quickjs compile failed {_classify_returncode(failed[0].returncode)}: {_first_diagnostic(log)}"
        return [], _failed(IOS_TARGET, summary, failed[0].returncode, log, _compile_hint(log), failed[0].cmd, started)
    stamp.write_text(key + "\n", encoding="utf-8")
    return objects, None


def _ios_target(root: Path, bdir: Path) -> TargetResult:
    started = time.monotonic()
    quickjs_present = (root / QUICKJS_DIR / "quickjs.c").is_file()
    required = [SWIFTC, CLANGXX] + ([CLANG] if quickjs_present else []) + ([CODESIGN] if sys.platform == "darwin" else [])
    tools = {name: _tool_path(name) for name in required}
    missing = [name for name, path in tools.items() if not path]
    if missing:
        return _missing_tools(IOS_TARGET, missing, started)
    ccache = _tool_path(CCACHE)  # optional accelerator only
    work = bdir / "ios"
    obj = work / "obj"
    shutil.rmtree(obj, ignore_errors=True)  # never link stale objects
    obj.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    env["CCACHE_BASEDIR"] = str(root)
    env["CCACHE_NOHASHDIR"] = "1"
    core_sources = sorted((root / "core" / "src").glob("*.cpp"))
    objcxx_sources = [root / p for p in IOS_OBJCXX_SOURCES] + sorted((root / "adapters" / "ios").glob("*.mm"))
    swift_sources = [root / p for p in IOS_SWIFT_SOURCES]
    absent = [str(p.relative_to(root)) for p in [*core_sources, *objcxx_sources, *swift_sources, root / IOS_HEADER,
                                                 root / IOS_TEST_SUPPORT_HEADER, root / VECTOR_FILE] if not p.is_file()]
    if absent:
        return _failed(IOS_TARGET, f"ios facade sources missing: {', '.join(absent)}", 127, "", HINT_MISSING_SOURCES, "", started)

    cxx_flags = ["-std=c++20", "-DMDE_TEST_ALLOC_COUNTERS=1", "-fsanitize=address",
                 "-fsanitize=undefined", "-fno-sanitize-recover=undefined", "-fno-sanitize=enum",
                 "-I", "include", "-I", "vendor/third_party", "-I", "tests/include"]
    quickjs_objects: list[Path] = []
    if quickjs_present:
        quickjs_objects, failure = _quickjs_objects(root, work, tools[CLANG], ccache, env, started)
        if failure:
            return failure
        cxx_flags += list(QUICKJS_CORE_FLAGS)
    objcxx_flags = cxx_flags + ["-ObjC++", "-fobjc-arc", "-I", "platforms/ios/include"]
    jobs = [(src, obj / _object_name(root, src), cxx_flags) for src in core_sources]
    jobs += [(src, obj / _object_name(root, src), objcxx_flags) for src in objcxx_sources]
    with ThreadPoolExecutor(max_workers=min(len(jobs), os.cpu_count() or 1)) as pool:
        compiles = list(pool.map(lambda job: _compile(tools[CLANGXX], ccache, job[0], job[1], job[2], root, env), jobs))
    failed = [c for c in compiles if c.returncode != 0]
    if failed:
        log = "\n".join(c.output for c in failed)
        summary = f"ios stage-1 compile failed {_classify_returncode(failed[0].returncode)}: {_first_diagnostic(log)}"
        return _failed(IOS_TARGET, summary, failed[0].returncode, log, _compile_hint(log), failed[0].cmd, started)

    binary = work / IOS_BINARY
    swift_cmd = [tools[SWIFTC], "-import-objc-header", IOS_HEADER,
                 "-Xcc", "-include", "-Xcc", IOS_TEST_SUPPORT_HEADER,
                 "-sanitize=address", "-lc++", "-framework", "Foundation",
                 *IOS_SWIFT_SOURCES, *(str(job[1]) for job in jobs), *(str(p) for p in quickjs_objects), "-o", str(binary)]
    proc = _run(swift_cmd, root, env)
    log = _combined(proc)
    if proc.returncode != 0:
        summary = f"swift compile failed {_classify_returncode(proc.returncode)}: {_first_diagnostic(log)}"
        return _failed(IOS_TARGET, summary, proc.returncode, log, _compile_hint(log), shlex.join(swift_cmd), started)
    if sys.platform == "darwin":
        cs_cmd = [tools[CODESIGN], "--force", "--sign", "-", str(binary)]
        cs = _run(cs_cmd, root, env)
        if cs.returncode != 0:
            return _failed(IOS_TARGET, "codesign failed", cs.returncode, _combined(cs),
                           "codesign is missing: run `xcode-select --install` (the only allowed signing tool on macOS).",
                           shlex.join(cs_cmd), started)

    run_cmd = [str(binary), VECTOR_FILE]
    env["ASAN_OPTIONS"] = ASAN_OPTIONS
    proc = _run(run_cmd, root, env)
    result = TargetResult(IOS_TARGET, proc.returncode == 0, False, proc.returncode, _elapsed(started),
                          proc.stdout, proc.stderr, repro_cmd=shlex.join(run_cmd))
    stats = STATS_RE.search(proc.stdout)
    declared = VECTOR_FILE_RE.search(proc.stdout)
    result.vectors_run = int(stats.group(1)) if stats else None
    if proc.returncode != 0:
        result.error_summary = f"runtime failed {_classify_returncode(proc.returncode)}"
        result.fix_hint = HINT_IOS_RUNTIME
        return result
    rel, expected, err = _resolve_vector_file(root, declared.group(1) if declared else VECTOR_FILE)
    if err:
        result.ok = False
        result.error_summary = err
        result.fix_hint = HINT_VECTOR_FILE if err.startswith("vector file mismatch") else HINT_VECTORS
        return result
    result.vector_file = rel if declared else None
    if result.vectors_run is None:
        result.ok = False
        result.error_summary = "missing [MDE_TEST_STATS] output"
        result.fix_hint = HINT_STATS
    elif result.vectors_run != expected:
        result.ok = False
        result.error_summary = f"vectors_run mismatch: got {result.vectors_run}, expected {expected} (vector file {rel})"
        result.fix_hint = HINT_VECTORS
    if result.ok and stats and int(stats.group(2)) <= 0:  # strictly after the vector-file and vectors_run checks
        result.ok = False
        result.error_summary = "zero assertions executed (checks_run=0)"
        result.fix_hint = HINT_ZERO_CHECKS
    return result


def _resolve_vector_file(root: Path, raw_path: str) -> tuple[str | None, int | None, str]:
    """(repo_relative_path, entry_count, error) for the declared golden file.

    Only VECTOR_FILE itself is accepted: the declared path (or the default when none is printed) must
    resolve to <root>/VECTOR_FILE, so a substitute JSON array planted anywhere in the tree is rejected
    instead of being replayed as a shorter golden set.
    """
    root = root.resolve()
    golden = (root / VECTOR_FILE).resolve()
    try:
        resolved = (root / raw_path).resolve()
    except OSError:
        return None, None, f"vector file unreadable: {raw_path} (unresolvable path)"
    if resolved != golden:
        return None, None, f"vector file mismatch: {raw_path} is not {VECTOR_FILE}"
    if not resolved.is_file():
        return None, None, f"vector file unreadable: {VECTOR_FILE} (not found)"
    try:
        data = json.loads(resolved.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        return None, None, f"vector file unreadable: {VECTOR_FILE} ({type(exc).__name__})"
    if not isinstance(data, list):
        return None, None, f"vector file invalid: {VECTOR_FILE} (expected a JSON array)"
    return VECTOR_FILE, len(data), ""


# --------------------------------------------------------------------------------------------
# Shared plumbing: results, content-hash stamp, lock, entry point
# --------------------------------------------------------------------------------------------

def _elapsed(started: float) -> float:
    return round(time.monotonic() - started, 3)


def _failed(name: str, summary: str, rc: int, output: str, hint: str, repro: str, started: float) -> TargetResult:
    return TargetResult(name=name, ok=False, cached=False, returncode=rc, duration_sec=_elapsed(started), stdout="", stderr=output,
                        error_summary=summary, fix_hint=hint, repro_cmd=repro)


def _missing_tools(target: str, missing: list[str], started: float) -> TargetResult:
    names = ", ".join(missing)
    fix_cmd = JAVA_FIX_CMD if any(name in (JAVAC, JAVA) for name in missing) else XCODE_FIX_CMD
    return _failed(target, f"tool missing: {names} not found on PATH", 127, "", fix_cmd, fix_cmd, started)


def build_dir(ctx: ChangeContext) -> Path:
    return ctx.repo_root.resolve() / ".harness" / "build" / ctx.worktree_hash / BUILD_DIRNAME


def _closure_files(root: Path) -> list[Path]:
    files: set[Path] = set()
    for pattern in CLOSURE_PATHS:
        if pattern.endswith("/**"):
            base = root / pattern[:-3]
            files.update(p for p in base.glob("**/*") if p.is_file() and not any(part.startswith(".") for part in p.relative_to(root).parts))
        elif (root / pattern).is_file():
            files.add(root / pattern)
    return sorted(files, key=lambda p: p.relative_to(root).as_posix())


def content_hash(root: Path) -> str:
    """SHA-256 over every closure file (length-prefixed relative path + content digest, so boundaries count)."""
    digest = hashlib.sha256()
    digest.update(f"schema={STAMP_SCHEMA}\n".encode("utf-8"))
    for path in _closure_files(root):
        rel = path.relative_to(root).as_posix()
        content = hashlib.sha256(path.read_bytes()).hexdigest()
        digest.update(f"{len(rel)}:{rel}={content}\n".encode("utf-8"))
    return digest.hexdigest()


def _load_stamp(bdir: Path, digest: str) -> list[TargetResult] | None:
    try:
        data = json.loads((bdir / STAMP_NAME).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    if not isinstance(data, dict) or data.get("schema") != STAMP_SCHEMA or data.get("hash") != digest:
        return None
    try:
        results = [TargetResult(**item) for item in data["results"]]
    except (KeyError, TypeError):
        return None
    if sorted(r.name for r in results) != sorted(TARGET_ORDER) or not all(r.ok for r in results):
        return None
    for result in results:
        result.cached = True
    return sorted(results, key=lambda r: TARGET_ORDER.index(r.name))


def _write_stamp(bdir: Path, digest: str, results: list[TargetResult]) -> None:
    bdir.mkdir(parents=True, exist_ok=True)
    payload = {"schema": STAMP_SCHEMA, "hash": digest, "results": [r.__dict__ for r in results]}
    tmp = bdir / f"{STAMP_NAME}.tmp"
    tmp.write_text(json.dumps(payload, indent=1), encoding="utf-8")
    os.replace(tmp, bdir / STAMP_NAME)


@contextmanager
def _build_lock(bdir: Path) -> Iterator[None]:
    """Serialises cold runs of one worktree so two referees never race the same facade build tree."""
    bdir.mkdir(parents=True, exist_ok=True)
    with open(bdir / LOCK_NAME, "a+", encoding="utf-8") as lock_file:
        fcntl.flock(lock_file.fileno(), fcntl.LOCK_EX)
        try:
            yield
        finally:
            fcntl.flock(lock_file.fileno(), fcntl.LOCK_UN)


def _stamp_key(root: Path, host_profile: str) -> str:
    self_sha = hashlib.sha256(Path(__file__).read_bytes()).hexdigest()[:16]
    return hashlib.sha256(f"{content_hash(root)}|profile={host_profile}|slot={self_sha}".encode("utf-8")).hexdigest()


def run_targets(ctx: ChangeContext, *, no_cache: bool = False, name_filter: str | None = None) -> list[TargetResult]:
    root = ctx.repo_root.resolve()
    host_profile = getattr(ctx, "host_profile", "macos-full")
    if host_profile == "linux-ci" and sys.platform == "darwin":
        return [_failed("host_profile", "linux-ci is forbidden on darwin", 2, "", "omit --host-profile linux-ci", "", time.monotonic())]
    facades = _enabled_facades(root)
    active_order = tuple(
        t for t in TARGET_ORDER
        if (t == HARMONY_TARGET and facades["harmony"])
        or (t == ANDROID_TARGET and facades["android"])
        or (t == IOS_TARGET and facades["ios"])
    )
    bdir = build_dir(ctx)
    wanted = [t for t in active_order if not name_filter or name_filter in t]
    digest = _stamp_key(root, host_profile)
    if not no_cache and host_profile != "linux-ci":
        cached = _load_stamp(bdir, digest)
        if cached is not None:
            return [r for r in cached if r.name in wanted]
    with _build_lock(bdir):
        if not no_cache and host_profile != "linux-ci":
            cached = _load_stamp(bdir, digest)
            if cached is not None:
                return [r for r in cached if r.name in wanted]
        results: list[TargetResult] = []
        if HARMONY_TARGET in wanted:
            results.append(_harmony_target(root))
        if ANDROID_TARGET in wanted:
            results.append(_android_target(root, bdir))
        if IOS_TARGET in wanted:
            if host_profile == "linux-ci":
                results.append(TargetResult(
                    name=IOS_TARGET, ok=True, cached=False, returncode=0, duration_sec=0.0,
                    stdout="", stderr="", error_summary="deferred under linux-ci", deferred=True,
                ))
            else:
                results.append(_ios_target(root, bdir))
        ordered = sorted(results, key=lambda r: TARGET_ORDER.index(r.name))
        if host_profile != "linux-ci" and len(wanted) == len(TARGET_ORDER) and all(r.ok for r in ordered):
            _write_stamp(bdir, digest, ordered)
        return ordered
