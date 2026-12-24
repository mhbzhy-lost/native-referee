from __future__ import annotations

import argparse
import json
import math
import os
import re
import shlex
import shutil
import time
from collections import defaultdict
from collections.abc import Iterator
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

from referee.kernel.scheduler import worktree_hash
from referee.kernel.telemetry import append_metric

REQUIRED_CANARY_FIELDS = ("id", "description", "f2p_command", "p2p_command", "protected_paths")
SEARCH_HEADS = {"rg", "find", "fd", "grep", "ls", "cat"}

# pi-worker *.events.jsonl lines look like {seq, round, kind, toolName, toolCallId, detail, isError, ...}.
# Only tool_start / tool_end pairs are trajectory steps; thinking / text_delta / status are not.
PI_WORKER_TOOL_KINDS = ("tool_start", "tool_end")
PI_WORKER_EXIT_RE = re.compile(r"Command exited with code (\d+)")
PI_WORKER_EDIT_TOOLS = frozenset({"edit", "write", "apply_patch", "codemod"})
PI_WORKER_SEARCH_TOOLS = frozenset({"read"})
PI_WORKER_PATCH_FILE_RE = re.compile(r"\*\*\* (?:Update|Add|Delete|Move to) File: ([^\s\\]+)")

REMEDIATIONS = {
    "discovery_friction": "Expand AGENTS.md path map or add targeted lookup helper scripts",
    "observation_noise": "Tighten distiller cap and print raw_log path instead of raw build logs",
    "action_trap": "Improve doctor/CLI usage diagnostics and concrete fix_cmd hints",
    "verifier_gap": "Promote the missed failure mode into a deterministic L0/L1 check or golden vector",
    "state_leakage": "Isolate temp workspaces, lock build dirs, and reset global state between runs",
    "genuine_model_limit": "Break task into smaller slices with clearer contracts and examples",
}


def _read_jsonl(path: Path) -> tuple[list[dict[str, Any]], int]:
    events: list[dict[str, Any]] = []
    corrupt = 0
    if not path.exists():
        return events, corrupt
    for raw in path.read_text(encoding="utf-8", errors="ignore").splitlines():
        line = raw.strip()
        if not line:
            continue
        try:
            obj = json.loads(line)
            if isinstance(obj, dict):
                events.append(obj)
            else:
                corrupt += 1
        except json.JSONDecodeError:
            corrupt += 1
    return events, corrupt


def _parse_int(val: Any) -> int:
    if isinstance(val, bool) or not isinstance(val, int):
        raise TypeError(f"expected int, got {type(val).__name__}")
    return val


def _parse_float(val: Any) -> float:
    if isinstance(val, bool) or not isinstance(val, (int, float)):
        raise TypeError(f"expected float, got {type(val).__name__}")
    f = float(val)
    if not math.isfinite(f):
        raise ValueError("non-finite float")
    return f


def _parse_str(val: Any) -> str:
    if not isinstance(val, str):
        raise TypeError(f"expected str, got {type(val).__name__}")
    return val


def audit_slo(metrics_path: Path, slo_cfg: dict[str, Any]) -> dict[str, Any]:
    window = int(slo_cfg.get("slo_window_runs", 10))
    max_cached = float(slo_cfg.get("verify_fast_max_sec", 10.0))
    max_nocache = float(slo_cfg.get("verify_fast_nocache_max_sec", 15.0))
    max_lines = int(slo_cfg.get("max_stdout_lines", 50))
    req_skip = int(slo_cfg.get("required_skip_count", 0))

    records, corrupt = _read_jsonl(metrics_path)
    passed_by_mode: dict[tuple[str, bool], list[tuple[float, int, int]]] = defaultdict(list)
    for rec in records:
        try:
            if "failed" not in rec:
                raise KeyError("missing failed")
            failed = _parse_int(rec["failed"])
            mode = _parse_str(rec.get("mode", "verify-fast"))
            no_cache_raw = rec.get("no_cache", False)
            if not isinstance(no_cache_raw, bool):
                raise TypeError(f"expected bool for no_cache, got {type(no_cache_raw).__name__}")
            ok_raw = rec.get("ok", True)
            if not isinstance(ok_raw, bool):
                raise TypeError(f"expected bool for ok, got {type(ok_raw).__name__}")
            dur = _parse_float(rec.get("duration_sec", 0.0))
            out_lines = _parse_int(rec.get("stdout_lines", 0))
            skipped = _parse_int(rec.get("skipped", 0))
        except (TypeError, ValueError, KeyError):
            corrupt += 1
            continue

        if failed == 0 and ok_raw:
            passed_by_mode[(mode, no_cache_raw)].append((dur, out_lines, skipped))

    breaches: list[str] = []
    checked_runs = 0
    for (mode, no_cache), group in sorted(passed_by_mode.items()):
        recent = group[-window:]
        for dur, out_lines, skipped in recent:
            checked_runs += 1
            if mode in ("verify-fast", "verify-gate-fast"):
                budget = max_nocache if no_cache else max_cached
                if dur > budget:
                    breaches.append(
                        f"duration breach in {mode}(no_cache={no_cache}): {dur:.3f}s > {budget:.1f}s"
                    )
            if out_lines > max_lines:
                breaches.append(
                    f"stdout_lines breach in {mode}: {out_lines} > {max_lines}"
                )
            if skipped > req_skip:
                breaches.append(
                    f"skipped breach in {mode}: skipped={skipped} > {req_skip}"
                )

    if checked_runs == 0:
        breaches.append("no valid passing runs found in metrics")
    if corrupt > 0:
        breaches.append(f"corrupt metric lines detected: {corrupt}")

    return {
        "ok": (len(breaches) == 0) and (checked_runs > 0) and (corrupt == 0),
        "breaches": breaches,
        "checked_runs": checked_runs,
        "corrupt_lines_skipped": corrupt,
    }


def _cmd_head(cmd: str) -> str:
    try:
        toks = shlex.split(cmd)
    except ValueError:
        toks = cmd.split()
    return toks[0] if toks else ""


def _cmd_prefix(cmd: str) -> str:
    try:
        toks = shlex.split(cmd)
    except ValueError:
        toks = cmd.split()
    if len(toks) >= 2:
        return f"{toks[0]} {toks[1]}"
    return toks[0] if toks else ""


def _is_pi_worker_event(ev: dict[str, Any]) -> bool:
    return "toolName" in ev or ev.get("kind") in PI_WORKER_TOOL_KINDS


def _pi_detail(ev: dict[str, Any] | None, key: str) -> str:
    if not isinstance(ev, dict):
        return ""
    val = ev.get(key)
    return val if isinstance(val, str) else ""


def _pi_json_object(text: str) -> dict[str, Any] | None:
    s = text.strip()
    if not s.startswith("{"):
        return None
    try:
        obj = json.loads(s)
    except json.JSONDecodeError:
        return None
    return obj if isinstance(obj, dict) else None


def _pi_command(tool: str, detail_in: str) -> str:
    """Canonical command string for a pi-worker tool call (what the model asked for)."""
    detail = detail_in.strip()
    if tool == "bash":
        obj = _pi_json_object(detail)
        if obj and isinstance(obj.get("command"), str):
            return obj["command"]
        return detail or "bash <?>"
    if tool in PI_WORKER_SEARCH_TOOLS:
        return f"read {detail}" if detail else "read <?>"
    if tool == "codemode":
        code = detail
        obj = _pi_json_object(detail)
        if obj and isinstance(obj.get("code"), str):
            code = obj["code"]
        first = next((ln.strip() for ln in code.splitlines() if ln.strip()), "")
        return f"codemode {first[:80]}".rstrip()
    if tool in PI_WORKER_EDIT_TOOLS:
        path = ""
        obj = _pi_json_object(detail)
        if obj:
            path = str(obj.get("path") or "")
            if not path:
                m = PI_WORKER_PATCH_FILE_RE.search(detail)
                path = m.group(1) if m else ""
        return f"{tool} {path}".rstrip()
    return tool


def _pi_exit_code(detail_out: str, is_error: bool) -> int:
    codes = PI_WORKER_EXIT_RE.findall(detail_out)
    if codes:
        try:
            return int(codes[-1])
        except ValueError:
            pass
    return 1 if is_error else 0


def _pi_tool_event(start: dict[str, Any] | None, end: dict[str, Any]) -> dict[str, Any]:
    """Fold one pi-worker tool call (start + end) into a canonical trajectory event."""
    tool = end.get("toolName") if isinstance(end.get("toolName"), str) else ""
    if not tool and isinstance(start, dict) and isinstance(start.get("toolName"), str):
        tool = start["toolName"]
    tool = tool or "tool"
    detail_out = _pi_detail(end, "detail")
    is_error = bool(end.get("isError", False))
    exit_code = _pi_exit_code(detail_out, is_error)
    cmd = _pi_command(tool, _pi_detail(start, "detail"))
    if tool == "bash":
        kind = "search" if _cmd_head(cmd) in SEARCH_HEADS else "exec"
    elif tool in PI_WORKER_SEARCH_TOOLS:
        kind = "search"
    elif tool in PI_WORKER_EDIT_TOOLS and exit_code == 0:
        kind = "edit"
    else:
        kind = "exec"
    return {
        "kind": kind,
        "cmd": cmd,
        "exit_code": exit_code,
        "stdout_bytes": len(detail_out.encode("utf-8")),
        "stderr_bytes": 0,
        "verdict": "",
        "tool": tool,
        "source": "pi-worker",
    }


def _iter_trajectory_events(events: list[dict[str, Any]]) -> Iterator[dict[str, Any]]:
    """Yield canonical trajectory events in file order.

    Canonical JSONL lines pass through untouched (they are strictly parsed by the caller).
    pi-worker tool_start/tool_end pairs become one canonical event at the tool_end position;
    calls that never ended (aborted in flight) have no outcome and are dropped.
    """
    pending: dict[str, dict[str, Any]] = {}
    for ev in events:
        if not _is_pi_worker_event(ev):
            yield ev
            continue
        kind = ev.get("kind")
        cid = str(ev.get("toolCallId") or "")
        if kind == "tool_start":
            if cid:
                pending[cid] = ev
            continue
        if kind == "tool_end":
            start = pending.pop(cid, None)
            if start is None and "/" in cid:
                start = pending.pop(cid.split("/", 1)[0], None)
            yield _pi_tool_event(start, ev)


def autopsy_trajectory(jsonl_path: Path) -> dict[str, Any]:
    events, corrupt = _read_jsonl(jsonl_path)
    pi_lines = sum(1 for ev in events if _is_pi_worker_event(ev))
    canonical_lines = sum(1 for ev in events if "cmd" in ev and not _is_pi_worker_event(ev))
    if pi_lines and canonical_lines:
        source_format = "mixed"
    elif pi_lines:
        source_format = "pi-worker"
    else:
        source_format = "canonical"
    buckets = {
        "discovery_friction": 0,
        "observation_noise": 0,
        "action_trap": 0,
        "verifier_gap": 0,
        "state_leakage": 0,
        "genuine_model_limit": 0,
    }

    search_streak = 0
    prev_fail_prefix: str | None = None
    fail_prefix_streak = 0
    last_outcome_by_cmd: dict[str, int] = {}
    tool_calls = 0

    for ev in _iter_trajectory_events(events):
        if ev.get("source") == "pi-worker":
            tool_calls += 1
        try:
            kind = _parse_str(ev.get("kind", ""))
            cmd = _parse_str(ev.get("cmd", ""))
            exit_code = _parse_int(ev.get("exit_code", 0))
            stdout_bytes = _parse_int(ev.get("stdout_bytes", 0))
            stderr_bytes = _parse_int(ev.get("stderr_bytes", 0))
            verdict = _parse_str(ev.get("verdict", ""))
        except (TypeError, ValueError):
            corrupt += 1
            continue

        triggered = False
        head = _cmd_head(cmd)
        is_search = (kind == "search") or (head in SEARCH_HEADS)

        if kind == "edit":
            search_streak = 0
            prev_fail_prefix = None
            fail_prefix_streak = 0
            last_outcome_by_cmd.clear()
            continue

        if is_search:
            search_streak += 1
            if search_streak == 3:
                buckets["discovery_friction"] += 1
                triggered = True
        else:
            search_streak = 0

        if verdict == "local_pass_review_reject":
            buckets["verifier_gap"] += 1
            triggered = True

        if exit_code != 0 and (stdout_bytes + stderr_bytes) > 8192:
            buckets["observation_noise"] += 1
            triggered = True

        prefix = _cmd_prefix(cmd)
        if exit_code != 0:
            if prev_fail_prefix == prefix:
                fail_prefix_streak += 1
            else:
                prev_fail_prefix = prefix
                fail_prefix_streak = 1
            if fail_prefix_streak >= 2:
                buckets["action_trap"] += 1
                triggered = True
        else:
            prev_fail_prefix = None
            fail_prefix_streak = 0

        if cmd:
            if cmd in last_outcome_by_cmd:
                prev_ok = (last_outcome_by_cmd[cmd] == 0)
                cur_ok = (exit_code == 0)
                if prev_ok != cur_ok:
                    buckets["state_leakage"] += 1
                    triggered = True
            last_outcome_by_cmd[cmd] = exit_code

        if exit_code != 0 and not triggered:
            buckets["genuine_model_limit"] += 1

    top_remediations = [REMEDIATIONS[k] for k, v in buckets.items() if v > 0]
    return {
        "buckets": buckets,
        "top_remediations": top_remediations,
        "corrupt_lines_skipped": corrupt,
        "format": source_format,
        "tool_calls": tool_calls,
    }


def _command_exists(repo_root: Path, cmd: str) -> bool:
    try:
        toks = shlex.split(cmd)
    except ValueError:
        return False
    if not toks:
        return False
    exe = toks[0]
    if "/" in exe:
        return (repo_root / exe).exists()
    return shutil.which(exe) is not None


def validate_canaries(repo_root: Path) -> dict[str, Any]:
    root = repo_root.resolve()
    task_dir = root / "evals" / "tasks"
    errors: list[str] = []
    if not task_dir.exists():
        return {"ok": False, "count": 0, "errors": ["Missing evals/tasks directory"]}

    files = sorted(task_dir.glob("*.json"))
    if not files:
        return {"ok": False, "count": 0, "errors": ["No canary task JSON files found"]}

    for path in files:
        rel = path.relative_to(root).as_posix()
        try:
            data = json.loads(path.read_text(encoding="utf-8"))
        except Exception as exc:
            errors.append(f"{rel}: invalid JSON ({exc})")
            continue
        for field in REQUIRED_CANARY_FIELDS:
            if field not in data:
                errors.append(f"{rel}: missing required field '{field}'")
        for cmd_field in ("f2p_command", "p2p_command"):
            val = data.get(cmd_field)
            if isinstance(val, str) and not _command_exists(root, val):
                errors.append(f"{rel}: command not found for {cmd_field}: {val}")

    return {"ok": len(errors) == 0, "count": len(files), "errors": errors}


def _emit(repo_root: Path, mode: str, ok: bool, lines: list[str], start: float, as_json: bool, payload: Any) -> None:
    """Print the report (human or --json) and append one telemetry record through the kernel."""
    print(json.dumps(payload, indent=2) if as_json else "\n".join(lines))
    append_metric(repo_root, {
        "timestamp": datetime.now(timezone.utc).isoformat(),
        "mode": f"calibrate-{mode}",
        "no_cache": False,
        "duration_sec": round(time.monotonic() - start, 3),
        "stdout_lines": len(lines),
        "passed": 1 if ok else 0,
        "failed": 0 if ok else 1,
        "ok": ok,
        "skipped": 0,
        "worktree_hash": worktree_hash(repo_root),
        "anti_cheat_override": os.environ.get("MDE_ALLOW_PROTECTED_EDIT") == "1",
    })


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="mde Mode B continuous calibrator")
    parser.add_argument("--repo-root", default=None, help="Target business repository root")
    sub = parser.add_subparsers(dest="subcommand", required=True)

    p_slo = sub.add_parser("slo", help="Audit .harness/metrics.jsonl against SLO budgets")
    p_slo.add_argument("--json", action="store_true")

    p_aut = sub.add_parser("autopsy", help="Classify trajectory JSONL failure buckets")
    p_aut.add_argument("path", help="Path to trajectory JSONL")
    p_aut.add_argument("--json", action="store_true")

    p_can = sub.add_parser("canary", help="Validate evals/tasks/*.json canary descriptors")
    p_can.add_argument("--json", action="store_true")

    args = parser.parse_args(argv)
    repo_root = Path(args.repo_root).resolve() if args.repo_root else Path(__file__).resolve().parents[1]
    start = time.monotonic()

    if args.subcommand == "slo":
        arch_cfg = json.loads((repo_root / "spec" / "architecture.json").read_text(encoding="utf-8"))
        res = audit_slo(repo_root / ".harness" / "metrics.jsonl", arch_cfg.get("slo", {}))
        status = "PASS" if res["ok"] else "FAIL"
        _emit(repo_root, "slo", res["ok"], [
                f"[CALIBRATE:SLO] {status} | checked_runs={res['checked_runs']} | "
                f"breaches={len(res['breaches'])} | corrupt={res['corrupt_lines_skipped']} | skipped=0"
            ] + [f"  [BREACH] {b}" for b in res["breaches"]], start, args.json, res)
        return 0 if res["ok"] else 1

    if args.subcommand == "autopsy":
        res = autopsy_trajectory(Path(args.path))
        _emit(repo_root, "autopsy", True, [
                f"[CALIBRATE:AUTOPSY] format={res['format']} tool_calls={res['tool_calls']} | "
                f"corrupt_lines_skipped={res['corrupt_lines_skipped']} | buckets={res['buckets']}"
            ] + [f"  - {rem}" for rem in res["top_remediations"]], start, args.json, res)
        return 0

    if args.subcommand == "canary":
        res = validate_canaries(repo_root)
        status = "PASS" if res["ok"] else "FAIL"
        _emit(repo_root, "canary", res["ok"], [
            f"[CALIBRATE:CANARY] {status} | count={res['count']} | errors={len(res['errors'])} | skipped=0"
            ] + [f"  [ERROR] {err}" for err in res["errors"]], start, args.json, res)
        return 0 if res["ok"] else 1

    return 1


if __name__ == "__main__":
    raise SystemExit(main())
