"""Business merge gate: kernel guard verdict (Tier-B paths + Tier-A lock) -> uncached fast lane -> referee suite.

The guard itself is harness/kernel/guard.py; this module only assembles the change set, feeds the
spec-driven globs / markers and renders the distilled verdict. It owns no tool or rule knowledge.
"""
from __future__ import annotations

import argparse
import json
import os
import sys
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

from referee.kernel import guard
from referee.kernel.contracts import ChangeContext, SlotOutcome, TargetResult, Violation
from referee.kernel.distiller import distill_output
from referee.kernel.scheduler import compute_context, load_slots, run_slot, worktree_hash
from referee.kernel.telemetry import append_metric
from referee.verify_fast import _write_raw_log, run_verify_fast

DEFAULT_BASELINE_REF = "main"
MAX_LINES = 50
GATE_LANE_TAG = "GATE-LANE"


def _assert_not_inside_referee(repo_root: Path) -> None:
    ref_dir = Path(__file__).resolve().parents[1]
    resolved = repo_root.resolve()
    if resolved != ref_dir and resolved.is_relative_to(ref_dir):
        raise ValueError(f"--repo-root ({repo_root}) must not be inside referee directory ({ref_dir})")


def _parse_json(text: str) -> dict[str, Any]:
    try:
        data = json.loads(text)
    except ValueError:
        return {}
    return data if isinstance(data, dict) else {}


def _union_globs(*groups: Any) -> list[str]:
    """Ordered union of glob lists/tuples; a missing / malformed group contributes nothing."""
    out: list[str] = []
    for group in groups:
        for g in group if isinstance(group, (list, tuple)) else []:
            if isinstance(g, str) and g not in out:
                out.append(g)
    return out


def anti_cheat(
    repo_root: Path, base_ref: str | None = None, *, host_profile: str = "macos-full"
) -> tuple[guard.GuardVerdict, str, str | None, dict[str, Any]]:
    """Kernel guard verdict for the change set vs base_ref (default: architecture.json baseline_ref).

    Protected globs are the union of the immutable set, the merge-base copy and the worktree copy of
    spec/architecture.json, so clearing the list in a working tree never widens what a change may touch.
    An unresolvable base ref is a violation (fail closed); the worktree is still scanned for skips.
    """
    root = repo_root.resolve()
    arch_path = root / "spec" / "architecture.json"
    arch = _parse_json(arch_path.read_text(encoding="utf-8")) if arch_path.is_file() else {}
    ref = base_ref or arch.get("baseline_ref", DEFAULT_BASELINE_REF)
    pre: list[str] = [] if arch else ["Missing spec/architecture.json"]
    if host_profile == "linux-ci" and sys.platform == "darwin":
        pre.append("host_profile='linux-ci' is forbidden on darwin (iOS checks cannot be deferred on macOS)")
    merge_base: str | None = None
    if arch:
        try:
            merge_base = guard.resolve_merge_base(root, ref)
        except RuntimeError as exc:
            pre.append(str(exc))
    tag_prefix = str(arch.get("project", {}).get("tag_prefix") or "mde-")
    if base_ref is None and merge_base:
        # Direct commits on a tagged line (no --base): fall back to the nearest reachable <tag_prefix>* tag so
        # protected-zone edits and assertion drops on main are still caught; no tag -> keep HEAD.
        try:
            if merge_base == guard.git("rev-parse", "HEAD", cwd=root).strip():
                tag = guard.git("describe", "--tags", "--match", f"{tag_prefix}*", "--abbrev=0", "HEAD", cwd=root).strip()
                merge_base = guard.resolve_merge_base(root, tag)
        except RuntimeError:
            pass
    base_arch: dict[str, Any] = {}
    if merge_base:
        try:
            base_arch = _parse_json(guard.git("show", f"{merge_base}:spec/architecture.json", cwd=root))
        except RuntimeError:
            base_arch = {}
    protected = _union_globs(
        guard.IMMUTABLE_PROTECTED_GLOBS, base_arch.get("protected_globs"), arch.get("protected_globs")
    )
    changed = guard.changed_paths(root, merge_base or "HEAD")
    untracked = {p for p in guard.git("ls-files", "--others", "--exclude-standard", "-z", cwd=root).split("\0") if p}
    suffixes = tuple(_union_globs(base_arch.get("test_source_suffixes"), arch.get("test_source_suffixes")))
    skip_markers = _union_globs(base_arch.get("skip_markers"), arch.get("skip_markers"))
    assertion_re = str(arch.get("assertion_regex") or base_arch.get("assertion_regex") or "")
    strip_re = str(arch.get("strip_comments_regex") or base_arch.get("strip_comments_regex") or "")
    ctx = ChangeContext(root, merge_base or "", merge_base, changed, untracked, worktree_hash(root), host_profile)
    ci_env_vars = tuple(_union_globs(base_arch.get("ci_env_vars"), arch.get("ci_env_vars")))
    verdict = guard.evaluate(ctx, protected, skip_markers, suffixes, assertion_re, strip_re, ci_env_vars)
    verdict.violations = pre + verdict.violations
    verdict.ok = not verdict.violations
    merged_arch = dict(arch)
    return verdict, ref, merge_base, merged_arch


def _merge_gate_lane(
    fast_results: list[TargetResult], fast_violations: list[Violation], outcomes: list[SlotOutcome]
) -> tuple[list[TargetResult], list[Violation], list[TargetResult], list[Violation]]:
    """Fold the gate lane into the fast verdict: (results, violations, gate_only_results, new_violations).

    Only gate-lane slots run here (the uncached fast lane above already paid for slot_01..03), yet a
    target the fast lane already reported is still only counted again when the gate run failed it: a
    repeated pass is dropped, a repeated failure is never hidden. L0 violations are de-duplicated by
    identity.
    """
    results = list(fast_results)
    known = {r.name for r in fast_results}
    gate_only: list[TargetResult] = []
    for outcome in outcomes:
        for res in outcome.results:
            if res.ok and res.name in known:
                continue
            results.append(res)
            gate_only.append(res)
            known.add(res.name)
    violations = list(fast_violations)
    seen = {(v.rule, v.file, v.line, v.message) for v in violations}
    new_violations: list[Violation] = []
    for outcome in outcomes:
        for violation in outcome.violations:
            key = (violation.rule, violation.file, violation.line, violation.message)
            if key in seen:
                continue
            violations.append(violation)
            new_violations.append(violation)
            seen.add(key)
    return results, violations, gate_only, new_violations


def _run_gate_only_slots(root: Path, *, host_profile: str = "macos-full") -> list[SlotOutcome]:
    """Run exactly the slots whose MANIFEST.lane == "gate" (uncached), with run_lane's crash policy.

    The uncached fast lane right above already rebuilt and ran slot_01..03, so re-running those slots
    here only paid for a second cold CMake/Ninja build per gate run. Gate slots read the tree, not the
    diff, so they get an empty change set like scheduler.run_lane does by default. A crashing slot is
    reported as a slot_crash violation (a failure, never a silent skip) instead of aborting the gate.
    """
    ctx = compute_context(root, "HEAD", None, set(), set())
    ctx.host_profile = host_profile
    outcomes: list[SlotOutcome] = []
    for _name, module in load_slots(root, "gate"):
        manifest = getattr(module, "MANIFEST", None)
        if getattr(manifest, "lane", None) != "gate":
            continue
        slot_id = str(getattr(manifest, "slot_id", "slot"))
        try:
            outcomes.append(run_slot(module, ctx, no_cache=True))
        except Exception as exc:  # a crashing slot is a failure, never a silent skip
            outcomes.append(SlotOutcome(
                slot_id=slot_id, elapsed_ms=0,
                violations=[Violation(
                    "slot_crash", f"harness/slots/{slot_id}", 1, f"slot raised {type(exc).__name__}: {exc}",
                    "Fix the slot exception shown; a crashed slot is always a failure.",
                )],
            ))
    return outcomes


def run_verify_gate(
    repo_root: Path,
    base_ref: str | None = None,
    host_profile: str = "macos-full",
) -> dict[str, Any]:
    start = time.monotonic()
    root = repo_root.resolve()
    _assert_not_inside_referee(root)
    verdict, effective_ref, merge_base, arch = anti_cheat(root, base_ref, host_profile=host_profile)
    referee_touched = False

    if not verdict.ok:
        duration = round(time.monotonic() - start, 3)
        header = f"[VERIFY-GATE] FAIL ({duration:.3f}s) | targets=0/0 | skipped=0"
        lines = [header] + [f"  {ln}" for ln in verdict.lines()]
        metric = {
            "timestamp": datetime.now(timezone.utc).isoformat(),
            "mode": "verify-gate",
            "no_cache": True,
            "duration_sec": duration,
            "stdout_lines": len(lines),
            "passed": 0,
            "failed": len(verdict.violations),
            "ok": False,
            "skipped": 0,
            "worktree_hash": worktree_hash(root),
            "anti_cheat_override": verdict.override_active,
            "gate_lane_passed": 0,
            "gate_lane_failed": 0,
            "gate_lane_violations": 0,
        }
        append_metric(root, metric)
        return {
            "ok": False,
            "output": "\n".join(lines) + "\n",
            "metric": metric,
            "anti_cheat": verdict,
            "effective_ref": effective_ref,
            "merge_base": merge_base,
            "referee_touched": referee_touched,
            "fast": None,
            "gate": {"outcomes": [], "results": [], "violations": [], "raw_log_path": ""},
        }

    vf = run_verify_fast(
        root, no_cache=True, record_mode="verify-gate-fast",
        anti_cheat_override=verdict.override_active, host_profile=host_profile,
    )
    gate_outcomes = _run_gate_only_slots(root, host_profile=host_profile)
    results, _, gate_only, gate_violations = _merge_gate_lane(vf["results"], vf["l0_violations"], gate_outcomes)
    active_gate = [r for r in gate_only if not r.deferred]
    active_results = [r for r in results if not r.deferred]
    deferred_count = len(results) - len(active_results)
    gate_ok = not gate_violations and all(r.ok for r in active_gate)
    passed = sum(1 for r in active_results if r.ok)
    failed = len(active_results) - passed
    ok = verdict.ok and vf["ok"] and gate_ok
    skipped = 0
    if not verdict.ok:
        failed += 1
    failed += len(gate_violations)
    gate_raw_log = _write_raw_log(root, gate_outcomes)
    if not gate_only and not gate_violations:
        gate_block = f"[{GATE_LANE_TAG}] PASS (0.000s) | targets=0/0 | skipped=0"
    else:
        gate_block = distill_output(gate_only, gate_violations, gate_raw_log, header_tag=GATE_LANE_TAG)

    duration = round(time.monotonic() - start, 3)
    def_part = f" | deferred={deferred_count}" if deferred_count else ""
    header = (
        f"[VERIFY-GATE] {'PASS' if ok else 'FAIL'} ({duration:.3f}s) | targets={passed}/{len(active_results)}"
        f"{def_part} | skipped={skipped}"
    )
    lines = [header] + [f"  {ln}" for ln in verdict.lines()]
    if host_profile == "linux-ci":
        try:
            changed_ios = guard.changed_paths_touching(
                root, merge_base or "HEAD", ("adapters/ios/**", "platforms/ios/**", "tests/adapters/ios_*")
            )
            if changed_ios:
                lines.append("  [NOTICE] iOS paths changed under linux-ci; run macOS verify-gate locally before merge")
                lines.append("    fix_hint: run ./verify-gate on macOS to verify ObjC++/Swift targets")
        except RuntimeError:
            pass
    lines += [f"  {ln}" for ln in vf["output"].splitlines()]
    lines += [f"  {ln}" for ln in gate_block.splitlines()]
    if not ok:
        lines.append(f"raw_log: {vf['raw_log_path']} | {GATE_LANE_TAG.lower()}: {gate_raw_log}")
    if len(lines) > MAX_LINES:
        hidden = len(lines) - MAX_LINES
        lines = lines[:MAX_LINES] + [f"  ... {hidden} more line(s) in raw_log: {vf['raw_log_path']}"]
    metric = {
        "timestamp": datetime.now(timezone.utc).isoformat(),
        "mode": "verify-gate",
        "no_cache": True,
        "duration_sec": duration,
        "stdout_lines": len(lines),
        "passed": passed,
        "failed": failed,
        "ok": ok,
        "skipped": skipped,
        "worktree_hash": vf["metric"]["worktree_hash"],
        "anti_cheat_override": verdict.override_active,
        "gate_lane_passed": sum(1 for r in gate_only if r.ok),
        "gate_lane_failed": sum(1 for r in gate_only if not r.ok),
        "gate_lane_violations": len(gate_violations),
    }
    append_metric(root, metric)
    return {
        "ok": ok,
        "output": "\n".join(lines) + "\n",
        "metric": metric,
        "anti_cheat": verdict,
        "effective_ref": effective_ref,
        "merge_base": merge_base,
        "referee_touched": referee_touched,
        "fast": vf,
        "gate": {
            "outcomes": gate_outcomes,
            "results": gate_only,
            "violations": gate_violations,
            "raw_log_path": gate_raw_log,
        },
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="mde business merge gate")
    parser.add_argument("--base", default=None, help="Base ref for the change set (default: spec baseline_ref)")
    parser.add_argument("--repo-root", required=True, help="Explicit target repository root")
    parser.add_argument(
        "--host-profile",
        choices=("macos-full", "linux-ci"),
        default="macos-full",
        help="Host verification profile (linux-ci is rejected on darwin)",
    )
    args = parser.parse_args(argv)

    repo_root = Path(args.repo_root).resolve()
    result = run_verify_gate(repo_root, base_ref=args.base, host_profile=args.host_profile)
    print(result["output"].rstrip("\n"))
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
