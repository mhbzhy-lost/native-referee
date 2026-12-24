"""Standalone referee meta-verifier: ./bin/verify-harness (python3 -m referee.verify_harness).

Layer 2 entry that runs the four Meta-Verifier gates of Referee v4: kernel lock & purity, slot
protocol / pairing / budgets, the open-source rule-test gate and the full referee selftest suite.
The business merge gate (verify_gate.py) chains `_run_selftest` only when the change set touches
harness/** or spec/architecture.json; this module is the always-on entry for referee/selftest/.
Exit 0 only when every gate is clean, skipped == 0 and ran > 0 (zero silent skips).
"""
from __future__ import annotations

import argparse
import ast
import importlib.util
import json
import os
import re
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

if __package__ in (None, ""):  # allow `python3 referee/verify_harness.py --relock` next to `-m`
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from referee.kernel import guard
from referee.kernel.contracts import SlotManifest
from referee.kernel.scheduler import worktree_hash
from referee.kernel.telemetry import append_metric

SELFTEST_DIR = "referee/selftest"
SELFTEST_DISCOVER_ARGS = ("-m", "unittest", "discover", "-s", SELFTEST_DIR, "-v")
SELFTEST_LABEL_BUSINESS_ONLY = "omitted-business-only"
SELFTEST_LABEL_NESTED = "nested-omitted"
NESTED_SELFTEST_ENV = "MDE_IN_VERIFY_HARNESS"
UNITTEST_SUMMARY_RE = re.compile(r"Ran\s+(\d+)\s+tests?\s+in\s+[\d.]+s")
UNITTEST_SKIP_RE = re.compile(r"skipped=(\d+)")
REQUIRED_SELFTEST_FILES = (
    "test_host_profile.py",
    "test_init_project.py",
    "test_kernel_lock.py",
    "test_meta_verifier.py",
    "test_mode_b_calibrator.py",
    "test_skill_hooks_autopsy.py",
    "test_slot_ast_grep.py",
    "test_slot_cmake_ninja.py",
    "test_slot_header_and_docs.py",
    "test_slot_host_facades.py",
    "test_submodule_tamper.py",
    "test_verifiers_catch_cheats.py",
    "test_verify_harness.py",
)

KERNEL_MAX_LOC = 350
KERNEL_MAX_LINE = 100
FAST_BUDGET_SUM_MAX = 10000
KERNEL_FORBIDDEN_LITERALS = (
    "clang",
    "cmake",
    "ninja",
    "ctest",
    "ccache",
    "ast-grep",
    "jni",
    "napi",
    "foundation",
    "objc",
    "chassis_smoke_vectors",
    "xctskip",
    "disabled_",
    "pytest",
    "cpp",
    "objcxx",
    "mde_check",
)
SLOT_FILE_RE = re.compile(r"^slot_(\d{2})_(.+)$")
SLOT_PREFIX = "slot_"
RULES_DIR = "rules"
RULE_TESTS_DIR = "rule_tests"
AST_GREP_TEST_ARGS = ("ast-grep", "test", "--config", "sgconfig.yml", "--skip-snapshot-tests")
AST_GREP_SUMMARY_RE = re.compile(r"(\d+) passed; (\d+) failed")
PROTECTED_EDIT_PREFIX = "Unauthorized modification to protected file: "


def _run_selftest(repo_root: Path) -> tuple[bool, int, int, str]:
    """Run all `referee/selftest/test_*.py` modules in parallel -> (ok, ran, skipped, raw_output)."""
    selftest_dir = repo_root / "referee" / "selftest"
    missing = [name for name in REQUIRED_SELFTEST_FILES if not (selftest_dir / name).is_file()]
    if missing:
        return False, 0, 0, f"ERROR: Missing required selftest files: {', '.join(missing)}"
    test_files = sorted(p for p in selftest_dir.glob("test_*.py") if p.is_file())
    if not test_files:
        return False, 0, 0, "ERROR: No selftest modules discovered under referee/selftest"
    # The referee suite judges independently: the gate's "allow protected/kernel edit" overrides must
    # never leak in (they would make protected-zone assertions vacuous). The nested guard
    # (MDE_IN_VERIFY_HARNESS=1) stays an external opt-in and is never injected here.
    env = os.environ.copy()
    env.pop(guard.ENV_PROTECTED, None)
    env.pop(guard.ENV_KERNEL, None)

    def _run_one(path: Path) -> tuple[str, bool, int, int, str]:
        mod = f"referee.selftest.{path.stem}"
        proc = subprocess.run(
            [sys.executable, "-m", "unittest", "-v", mod],
            cwd=repo_root,
            env=env,
            capture_output=True,
            text=True,
            check=False,
        )
        out = (proc.stdout + "\n" + proc.stderr).strip()
        m_ran = UNITTEST_SUMMARY_RE.search(out)
        ran_one = int(m_ran.group(1)) if m_ran else 0
        m_skip = UNITTEST_SKIP_RE.search(out)
        skip_one = int(m_skip.group(1)) if m_skip else 0
        ok_one = (proc.returncode == 0) and (skip_one == 0) and (ran_one > 0)
        return path.name, ok_one, ran_one, skip_one, out

    workers = min(len(test_files), max(2, os.cpu_count() or 4))
    with ThreadPoolExecutor(max_workers=workers) as pool:
        results = list(pool.map(_run_one, test_files))

    total_ran = sum(r[2] for r in results)
    total_skipped = sum(r[3] for r in results)
    all_ok = all(r[1] for r in results) and total_skipped == 0 and total_ran > 0
    combined = "\n".join(r[4] for r in results if r[4])
    return all_ok, total_ran, total_skipped, combined


def _kernel_sources(repo_root: Path) -> dict[str, str]:
    kernel_dir = repo_root / "referee" / "kernel"
    return {
        f"referee/kernel/{path.name}": path.read_text(encoding="utf-8")
        for path in sorted(kernel_dir.glob("*.py"))
    }


def kernel_purity_findings(sources: dict[str, str]) -> list[str]:
    """Gate 1: effective LOC, line length, stdlib-only imports and zero domain/tool literals.

    Comments and docstrings are scanned for literals (the kernel must not even name a tool) but
    never counted as effective LOC.
    """
    findings: list[str] = []
    loc = 0
    longest = 0
    for rel in sorted(sources):
        text = sources[rel]
        for raw_line in text.splitlines():
            stripped = raw_line.strip()
            longest = max(longest, len(raw_line))
            if not stripped:
                continue
            lowered = stripped.lower()
            for literal in KERNEL_FORBIDDEN_LITERALS:
                pattern = rf"(?<![0-9a-z_]){re.escape(literal)}(?![0-9a-z_])"
                if re.search(pattern, lowered):
                    findings.append(f"Forbidden literal '{literal}' in {rel}")
            if stripped.startswith("#"):
                continue
            loc += 1
        try:
            tree = ast.parse(text)
        except SyntaxError as exc:
            findings.append(f"Kernel syntax error in {rel}: {exc.msg} (line {exc.lineno})")
            continue
        for node in ast.walk(tree):
            names: list[str] = []
            if isinstance(node, ast.Import):
                names = [alias.name for alias in node.names]
            elif isinstance(node, ast.ImportFrom) and node.module:
                names = [node.module]
            for name in names:
                if name.startswith("referee.kernel"):
                    continue  # sibling kernel modules are the one permitted in-repo import
                if name.startswith("referee"):
                    findings.append(f"Kernel imports {name} in {rel}")
                elif name.split(".")[0] not in sys.stdlib_module_names:
                    findings.append(f"Non-stdlib import {name} in {rel}")
    if loc > KERNEL_MAX_LOC:
        findings.append(f"Kernel effective LOC {loc} > {KERNEL_MAX_LOC}")
    if longest > KERNEL_MAX_LINE:
        findings.append(f"Kernel line length {longest} > {KERNEL_MAX_LINE}")
    return findings


def _normalized_slot_id(slot_id: str) -> str:
    return slot_id[len(SLOT_PREFIX):] if slot_id.startswith(SLOT_PREFIX) else slot_id


def _manifest_problem(rel: str, manifest: SlotManifest | None) -> str | None:
    if manifest is None:
        return f"{rel} has no MANIFEST"
    match = SLOT_FILE_RE.match(Path(rel).stem)
    budget = manifest.budget_ms
    if not (isinstance(budget, int) and not isinstance(budget, bool) and budget > 0):
        return f"{rel} has an invalid MANIFEST (budget_ms must be a positive int)"
    if manifest.lane not in ("fast", "gate"):
        return f"{rel} has an invalid MANIFEST (lane must be fast or gate)"
    if not match or _normalized_slot_id(manifest.slot_id) != f"{match.group(1)}_{match.group(2)}":
        return f"{rel} has an invalid MANIFEST (slot_id must match slot_<NN>_<name>.py)"
    return None


def slot_protocol_findings(
    slots: list[tuple[str, SlotManifest | None, bool]],
    caps: dict[str, Any],
    paired_tests: set[str],
) -> list[str]:
    """Gate 2: manifest validity, probe_environment, paired selftest, lane caps and fast budget sum."""
    findings: list[str] = []
    fast = 0
    gate = 0
    fast_budget = 0
    for rel, manifest, has_probe in slots:
        problem = _manifest_problem(rel, manifest)
        if problem or manifest is None:
            findings.append(problem or f"{rel} has no MANIFEST")
            continue
        if not has_probe:
            findings.append(f"Slot {rel} does not expose probe_environment()")
        match = SLOT_FILE_RE.match(Path(rel).stem)
        name = match.group(2) if match else Path(rel).stem
        if f"test_slot_{name}.py" not in paired_tests:
            findings.append(
                f"Slot {_normalized_slot_id(manifest.slot_id)} lacks paired referee/selftest/test_slot_{name}.py"
            )
        if manifest.lane == "fast":
            fast += 1
            fast_budget += manifest.budget_ms
        else:
            gate += 1
    max_fast = int(caps.get("max_fast_slots", 0))
    max_gate = int(caps.get("max_gate_slots", 0))
    if fast > max_fast:
        findings.append(f"fast slots {fast} exceed max_fast_slots {max_fast}")
    if gate > max_gate:
        findings.append(f"gate slots {gate} exceed max_gate_slots {max_gate}")
    if fast_budget > FAST_BUDGET_SUM_MAX:
        findings.append(f"fast lane budget_ms sum {fast_budget} > {FAST_BUDGET_SUM_MAX}")
    return findings


def _yaml_id(text: str) -> str:
    match = re.search(r"(?m)^id:[ \t]*(\S+)[ \t]*$", text)
    return match.group(1) if match else ""


def _fixture_cases(text: str, key: str) -> int:
    """Count the list items of a `valid:` / `invalid:` block without a YAML dependency."""
    match = re.search(rf"(?m)^{key}:[ \t]*(.*)$", text)
    if not match:
        return 0
    tail = match.group(1).strip()
    if tail.startswith("["):
        return len([item for item in tail.strip("[]").split(",") if item.strip()])
    count = 0
    for line in text[match.end():].splitlines():
        if re.match(r"^[A-Za-z_][\w-]*:", line):
            break
        if line.strip().startswith("- "):
            count += 1
    return count


def rule_pairing_findings(rules: dict[str, str], tests: dict[str, str]) -> list[str]:
    """Gate 3a: every rule id owns a fixture with >= 1 valid and >= 1 invalid case; no orphan fixtures."""
    findings: list[str] = []
    for rel in sorted(rules):
        stem = Path(rel).stem
        rule_id = _yaml_id(rules[rel]) or stem
        fixture_rel = f"{RULE_TESTS_DIR}/{stem}-test.yml"
        if fixture_rel not in tests:
            findings.append(f"Rule {rel} lacks paired {fixture_rel}")
            continue
        fixture_name = Path(fixture_rel).name
        if _fixture_cases(tests[fixture_rel], "valid") < 1:
            findings.append(f"Rule fixture {fixture_name} has no valid case for rule {rule_id}")
        if _fixture_cases(tests[fixture_rel], "invalid") < 1:
            findings.append(f"Rule fixture {fixture_name} has no invalid case for rule {rule_id}")
    known = {Path(rel).stem for rel in rules}
    for rel in sorted(tests):
        stem = Path(rel).stem
        rule_stem = stem[: -len("-test")] if stem.endswith("-test") else stem
        if rule_stem not in known:
            findings.append(f"Orphan rule fixture {rel} has no {RULES_DIR}/{rule_stem}.yml")
    return findings


def _slot_inventory(repo_root: Path) -> list[tuple[str, SlotManifest | None, bool]]:
    package = repo_root / "referee" / "slots"
    inventory: list[tuple[str, SlotManifest | None, bool]] = []
    for path in sorted(package.glob(f"{SLOT_PREFIX}*.py")):
        module: object | None = None
        try:
            spec = importlib.util.spec_from_file_location(f"referee.slots.{path.stem}", path)
            if spec is not None and spec.loader is not None:
                module = importlib.util.module_from_spec(spec)
                sys.modules[spec.name] = module
                spec.loader.exec_module(module)
        except Exception:  # noqa: BLE001 - an unimportable slot is reported as a missing MANIFEST
            module = None
        manifest = getattr(module, "MANIFEST", None)
        has_probe = callable(getattr(module, "probe_environment", None))
        inventory.append(
            (f"referee/slots/{path.name}", manifest if isinstance(manifest, SlotManifest) else None, has_probe)
        )
    return inventory


def _yaml_dir(repo_root: Path, rel_dir: str) -> dict[str, str]:
    directory = repo_root / rel_dir
    return {
        f"{rel_dir}/{path.name}": path.read_text(encoding="utf-8")
        for path in sorted(directory.glob("*.yml"))
    }


def _ast_grep_gate(repo_root: Path) -> tuple[list[str], int, int]:
    """Gate 3b: `ast-grep test` must execute > 0 rule tests with 0 failures."""
    try:
        proc = subprocess.run(
            list(AST_GREP_TEST_ARGS), cwd=repo_root, capture_output=True, text=True, check=False
        )
    except FileNotFoundError:
        return ["ast-grep is not installed; fix_cmd: brew install ast-grep"], 0, 0
    combined = proc.stdout + proc.stderr
    summary = AST_GREP_SUMMARY_RE.search(combined)
    passed = int(summary.group(1)) if summary else 0
    failed = int(summary.group(2)) if summary else 0
    findings: list[str] = []
    if proc.returncode != 0 or failed or passed < 1:
        findings.append(
            f"ast-grep test gate failed (rc={proc.returncode}, passed={passed}, failed={failed})"
        )
    return findings, passed, failed


def _has_unittest_case(path: Path) -> bool:
    """Return True iff path parses cleanly and defines at least one test_* method in a class."""
    try:
        tree = ast.parse(path.read_text(encoding="utf-8"))
    except (OSError, SyntaxError, UnicodeDecodeError):
        return False
    return any(
        isinstance(node, ast.ClassDef)
        and any(isinstance(item, ast.FunctionDef) and item.name.startswith("test_") for item in node.body)
        for node in tree.body
    )


def run_meta_checks(repo_root: Path, run_selftests: bool = True) -> dict[str, Any]:
    """Run the four Meta-Verifier gates; never spawns the suite while nested inside it."""
    root = repo_root.resolve()
    findings: list[str] = []
    findings += kernel_purity_findings(_kernel_sources(root))
    findings += guard.verify_lock(root, None)

    fixture = root / "fixtures" / "sample_repo"
    arch_base = fixture if (not (root / "spec" / "architecture.json").is_file() and fixture.is_dir()) else root
    arch_path = arch_base / "spec" / "architecture.json"
    arch: dict[str, Any] = (
        json.loads(arch_path.read_text(encoding="utf-8")) if arch_path.is_file() else {}
    )
    if not arch:
        findings.append("Missing spec/architecture.json")
    paired = {p.name for p in (root / SELFTEST_DIR).glob("test_slot_*.py") if _has_unittest_case(p)}
    findings += slot_protocol_findings(_slot_inventory(root), dict(arch.get("slot_caps", {})), paired)
    rules_base = fixture if (not (root / RULES_DIR).is_dir() and fixture.is_dir()) else root
    findings += rule_pairing_findings(_yaml_dir(rules_base, RULES_DIR), _yaml_dir(rules_base, RULE_TESTS_DIR))
    ast_grep_findings, ast_grep_passed, ast_grep_failed = _ast_grep_gate(rules_base)
    findings += ast_grep_findings

    nested = os.environ.get(NESTED_SELFTEST_ENV) == "1"
    selftest_ran = False
    ran = 0
    skipped = 0
    raw = ""
    if run_selftests and not nested:
        selftest_ran = True
        suite_ok, ran, skipped, raw = _run_selftest(root)
        if not suite_ok:
            findings.append(f"Referee selftest suite failed (ran={ran}, skipped={skipped})")

    return {
        "ok": not findings,
        "findings": findings,
        "ast_grep_passed": ast_grep_passed,
        "ast_grep_failed": ast_grep_failed,
        "selftest_ran": selftest_ran,
        "ran": ran,
        "skipped": skipped,
        "raw": raw,
    }


def relock(repo_root: Path) -> tuple[bool, str]:
    """Rewrite spec/kernel.lock; Tier-A only, so MDE_ALLOW_KERNEL_EDIT=1 is mandatory."""
    if os.environ.get(guard.ENV_KERNEL) != "1":
        return False, (
            f"[KERNEL-LOCK] relock refused: set {guard.ENV_KERNEL}=1 to rewrite {guard.KERNEL_LOCK}"
        )
    pins = guard.compute_kernel_lock(repo_root)
    (repo_root / guard.KERNEL_LOCK).write_text(guard.render_lock(pins), encoding="utf-8")
    return True, f"[KERNEL-LOCK] relocked {len(pins)} kernel modules in {guard.KERNEL_LOCK}"


def run_verify_harness(repo_root: Path) -> dict[str, Any]:
    start = time.monotonic()
    root = repo_root.resolve()
    arch_path = root / "spec" / "architecture.json"
    if not arch_path.is_file():
        arch_path = root / "fixtures" / "sample_repo" / "spec" / "architecture.json"
    arch_cfg = json.loads(arch_path.read_text(encoding="utf-8")) if arch_path.is_file() else {}
    max_lines = int(arch_cfg.get("slo", {}).get("max_stdout_lines", 50))

    meta = run_meta_checks(root, run_selftests=True)
    findings = list(meta["findings"])
    ran = int(meta["ran"])
    skipped = int(meta["skipped"])
    if not meta["selftest_ran"] or ran < 1:
        findings.append("Referee selftest omitted or ran=0; standalone verify-harness fails closed")
    ok = bool(meta["ok"]) and bool(meta["selftest_ran"]) and ran > 0
    raw = str(meta["raw"])
    duration = round(time.monotonic() - start, 3)
    status = "PASS" if ok else "FAIL"
    lines = [f"[VERIFY-HARNESS] {status} ({duration:.3f}s) | selftest={ran} | skipped={skipped}"]
    for finding in findings:
        lines.append(f"  [META] {finding}")

    raw_log = ""
    if not ok:
        log_dir = root / ".harness" / "logs"
        log_dir.mkdir(parents=True, exist_ok=True)
        raw_log = str(log_dir / f"harness-{os.getpid()}-{time.time_ns()}.log")
        Path(raw_log).write_text(raw, encoding="utf-8")
        tail = [ln for ln in raw.splitlines() if "FAIL:" in ln or "ERROR:" in ln]
        for t in tail[:6]:
            lines.append(f"    {t[:180]}")
        lines.append(f"  raw_log: {raw_log}")

    shown = lines[:max_lines]
    output = "\n".join(shown)

    metric = {
        "timestamp": datetime.now(timezone.utc).isoformat(),
        "mode": "verify-harness",
        "no_cache": True,
        "duration_sec": duration,
        "stdout_lines": len(shown),
        "passed": 1 if ok else 0,
        "failed": 0 if ok else 1,
        "ok": ok,
        "skipped": skipped,
        "worktree_hash": worktree_hash(root),
        "anti_cheat_override": os.environ.get("MDE_ALLOW_PROTECTED_EDIT") == "1",
    }
    append_metric(root, metric)

    return {
        "ok": ok,
        "output": output,
        "ran": ran,
        "skipped": skipped,
        "raw_log_path": raw_log,
        "metric": metric,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="mde referee meta-verifier (referee/selftest)")
    parser.add_argument("--relock", action="store_true", help="rewrite spec/kernel.lock (Tier-A override)")
    args = parser.parse_args(argv)  # unknown flags fail fast instead of being silently ignored

    repo_root = Path(__file__).resolve().parents[1]
    if args.relock:
        ok, message = relock(repo_root)
        print(message)
        return 0 if ok else 1
    res = run_verify_harness(repo_root)
    print(res["output"])
    return 0 if res["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
