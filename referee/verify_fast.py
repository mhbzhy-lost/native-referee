"""Business fast lane: the Layer 1 kernel schedules every lane="fast" slot and distills the output.

This module owns no tool or rule knowledge: static sensors live in harness/slots/slot_01*/slot_02*,
the CMake + Ninja build in harness/slots/slot_03*, contracts and the 50-line distiller in harness/kernel.
"""
from __future__ import annotations

import argparse
import json
import os
import time
from dataclasses import asdict
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

from referee.kernel.contracts import SlotOutcome
from referee.kernel.distiller import distill_output
from referee.kernel.scheduler import compute_context, run_lane
from referee.kernel.telemetry import append_metric

DEFAULT_MODE = "verify-fast"


def _write_raw_log(root: Path, outcomes: list[SlotOutcome]) -> Path:
    """Full, never truncated slot / target output for post-mortems; the distiller only references it."""
    log_dir = root / ".harness" / "logs"
    log_dir.mkdir(parents=True, exist_ok=True)
    raw_log_path = log_dir / f"{os.getpid()}-{time.time_ns()}.log"
    chunks: list[str] = []
    for outcome in outcomes:
        chunks.append(
            f"=== slot {outcome.slot_id} elapsed_ms={outcome.elapsed_ms} "
            f"budget_exceeded={outcome.budget_exceeded} ==="
        )
        if outcome.violations:
            chunks.append(json.dumps([asdict(v) for v in outcome.violations], indent=2, ensure_ascii=False))
        for res in outcome.results:
            chunks.append(
                f"=== {res.name} ok={res.ok} cached={res.cached} rc={res.returncode} vectors_run={res.vectors_run} ==="
            )
            chunks.append(f"STDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}\n")
    raw_log_path.write_text("\n".join(chunks), encoding="utf-8")
    return raw_log_path


def run_verify_fast(
    repo_root: Path,
    no_cache: bool = False,
    name_filter: str | None = None,
    record_mode: str = DEFAULT_MODE,
    anti_cheat_override: bool = False,
    host_profile: str = "macos-full",
) -> dict[str, Any]:
    """Run the fast lane; ok only when no L0 violation, no failed target and at least one target ran."""
    start = time.monotonic()
    root = repo_root.resolve()
    ctx = compute_context(root, "HEAD", None, set(), set())
    ctx.host_profile = host_profile
    outcomes = run_lane(root, "fast", ctx, no_cache=no_cache, name_filter=name_filter)
    violations = [v for outcome in outcomes for v in outcome.violations]
    results = [r for outcome in outcomes for r in outcome.results]
    duration = round(time.monotonic() - start, 3)
    raw_log_path = _write_raw_log(root, outcomes)
    output = distill_output(results, violations, raw_log_path, header_tag="VERIFY-FAST")
    active = [r for r in results if not r.deferred]
    passed = sum(1 for r in active if r.ok)
    failed = len(active) - passed
    ok = not violations and failed == 0 and len(active) > 0
    metric = {
        "timestamp": datetime.now(timezone.utc).isoformat(),
        "mode": record_mode,
        "no_cache": no_cache,
        "duration_sec": duration,
        "stdout_lines": len(output.splitlines()),
        "passed": passed,
        "failed": failed,
        "ok": ok,
        "skipped": 0,
        "worktree_hash": ctx.worktree_hash,
        "anti_cheat_override": anti_cheat_override,
    }
    append_metric(root, metric)
    return {
        "ok": ok,
        "output": output,
        "raw_log_path": str(raw_log_path),
        "results": results,
        "l0_violations": violations,
        "duration_sec": duration,
        "metric": metric,
        "outcomes": outcomes,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="mde business fast lane (microkernel fast slots)")
    parser.add_argument("--no-cache", action="store_true", help="Force a rebuild before running")
    parser.add_argument("--filter", default=None, help="Run only targets whose name contains this substring")
    parser.add_argument("--repo-root", default=None, help="Explicit target repository root")
    parser.add_argument(
        "--host-profile",
        choices=("macos-full", "linux-ci"),
        default="macos-full",
        help="Host verification profile (linux-ci is rejected on darwin)",
    )
    args = parser.parse_args(argv)

    repo_root = Path(args.repo_root).resolve() if args.repo_root else Path(__file__).resolve().parents[1]
    result = run_verify_fast(
        repo_root, no_cache=args.no_cache, name_filter=args.filter, host_profile=args.host_profile
    )
    print(result["output"].rstrip("\n"))
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
