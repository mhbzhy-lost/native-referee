# Renders one deterministic, capped summary block from slot outcomes (the v3 output contract).
from __future__ import annotations

import re
from pathlib import Path

from referee.kernel.contracts import ProbeResult, TargetResult, Violation

MAX_LINES = 50
MAX_FIELD = 200
DEFAULT_HINT = "Fix the violation reported above."
DIAG_LINE_RE = re.compile(r"^[^:\n]+:\d+:\d+:\s*(?:fatal )?error:\s*.+$", re.M)


def first_error_line(stderr: str) -> str:
    match = DIAG_LINE_RE.search(stderr)
    return (match.group(0) if match else (stderr.strip().splitlines() or [""])[0])[:MAX_FIELD]


def _ok(results: list[TargetResult], violations: list[Violation],
        probes: list[ProbeResult]) -> bool:
    active = [r for r in results if not r.deferred]
    return bool(active) and not violations and all(r.ok for r in active) and all(
        p.ok for p in probes)


def _result_lines(results: list[TargetResult]) -> list[str]:
    lines: list[str] = []
    for r in results:
        if r.deferred:
            lines.append(f"  [DEFERRED] {r.name} ({r.error_summary or 'host-profile'})")
            continue
        if r.ok:
            mode = "cached" if r.cached else "built"
            vec = f" vectors={r.vectors_run}" if r.vectors_run is not None else ""
            vf = f" file={r.vector_file}" if r.vector_file else ""
            lines.append(f"  [PASS] {r.name} ({r.duration_sec:.3f}s, {mode}{vec}{vf})")
            continue
        lines.append(f"  [FAIL] {r.name} ({r.duration_sec:.3f}s): {r.error_summary}")
        if r.returncode != 0:
            lines.append(f"    {first_error_line(r.stderr)}")
        if r.repro_cmd:
            lines.append(f"    repro: {r.repro_cmd}")
        if r.fix_hint:
            lines.append(f"    fix_hint: {r.fix_hint}")
    return lines


def distill_output(results: list[TargetResult], violations: list[Violation], raw_log_path: Path,
                   *, header_tag: str, extra_suffix: str = "",
                   probes: list[ProbeResult] | None = None) -> str:
    # Header + capped detail (<= MAX_LINES); the caller writes raw_log_path when this fails.
    probes = probes or []
    active = [r for r in results if not r.deferred]
    deferred = len(results) - len(active)
    failed = not _ok(results, violations, probes)
    passed = sum(1 for r in active if r.ok)
    status = "PASS" if not failed else "FAIL"
    duration = sum(r.duration_sec for r in active)
    head = f"[{header_tag}] {status} ({duration:.3f}s) | targets={passed}/{len(active)}"
    tail = (f" | {extra_suffix}" if extra_suffix else "") + (
        f" | deferred={deferred}" if deferred else "") + " | skipped=0"
    lines = [head + tail]
    for v in violations:
        lines.append(f"  [L0:{v.rule}] {v.file}:{v.line}: {v.message[:MAX_FIELD]}")
        lines.append(f"    fix_hint: {v.fix_hint or DEFAULT_HINT}")
    lines += _result_lines(results)
    for p in probes:
        if not p.ok:
            lines.append(f"  [FAIL] probe {p.name}: {p.detail[:MAX_FIELD]}")
            if p.fix_cmd:
                lines.append(f"    fix_cmd: {p.fix_cmd}")
    if failed:
        lines.append(f"raw_log: {raw_log_path}")
    if len(lines) > MAX_LINES:
        keep_tail = 2 if failed else 1
        head_n = max(1, MAX_LINES - keep_tail - 1)
        omitted = len(lines) - head_n - keep_tail
        lines = lines[:head_n] + [f"  ... ({omitted} lines truncated) ..."] + lines[-keep_tail:]
    return "\n".join(lines)
