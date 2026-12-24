"""Slot 01: ast-grep declarative AST rules (fast lane).

Rules are the single source of truth in ``rules/*.yml`` (paired fixtures in
``rule_tests/*-test.yml``). Exit-code contract of ``ast-grep scan --json``:
0 = no findings (JSON ``[]``), 1 = findings (JSON array on stdout), anything else or
non-JSON output = tool crash. Every outcome is reported, never silently skipped.
"""
from __future__ import annotations

import json
import shutil
import subprocess

from referee.kernel.contracts import ChangeContext, ProbeResult, SlotManifest, Violation

MANIFEST = SlotManifest(
    slot_id="slot_01_ast_grep",
    lane="fast",
    budget_ms=1500,
    description="ast-grep declarative AST rules (sgconfig.yml + rules/*.yml)",
)
TOOL = "ast-grep"  # the blessed binary name; never the legacy `sg` alias
SGCONFIG = "sgconfig.yml"
FIX_CMD = "brew install ast-grep"
HINT_MISSING = "Install the blessed rule engine, then rerun: brew install ast-grep"
HINT_CRASH = "ast-grep itself crashed or emitted non-JSON output; rerun it by hand from the repo root."
HINT_FALLBACK = "Fix the AST match; see the matched rule in rules/<ruleId>.yml for the rationale."


def probe_environment() -> list[ProbeResult]:
    exe = shutil.which(TOOL)
    if not exe:
        return [ProbeResult(TOOL, False, f"{TOOL} not found on PATH", FIX_CMD)]
    proc = subprocess.run([exe, "--version"], capture_output=True, text=True, check=False)
    detail = (proc.stdout or proc.stderr).strip() or f"{TOOL} exited {proc.returncode}"
    ok = proc.returncode == 0
    return [ProbeResult(TOOL, ok, detail, "" if ok else FIX_CMD)]


def _finding_to_violation(finding: dict) -> Violation:
    rule_id = str(finding.get("ruleId") or "ast_grep")
    start = finding.get("range", {}).get("start", {})
    line = int(start.get("line", 0)) + 1  # ast-grep lines are 0-based
    message = str(finding.get("message") or rule_id).strip()
    hint = str(finding.get("note") or "").strip() or HINT_FALLBACK
    return Violation(rule_id, str(finding.get("file") or ""), line, message, hint)


def run_checks(ctx: ChangeContext) -> list[Violation]:
    probes = probe_environment()
    if not probes[0].ok:
        return [Violation("tool_missing", SGCONFIG, 1, probes[0].detail, HINT_MISSING)]
    proc = subprocess.run(
        [TOOL, "scan", "--config", SGCONFIG, "--json"],
        cwd=ctx.repo_root,
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode in (0, 1):
        try:
            findings = json.loads(proc.stdout or "[]")
        except json.JSONDecodeError:
            findings = None
        if isinstance(findings, list):
            return [_finding_to_violation(f) for f in findings if isinstance(f, dict)]
    lines = (proc.stderr or proc.stdout).strip().splitlines()
    summary = lines[-1] if lines else "no output"
    return [Violation("ast_grep_crash", SGCONFIG, 1, f"{TOOL} exit {proc.returncode}: {summary}", HINT_CRASH)]
