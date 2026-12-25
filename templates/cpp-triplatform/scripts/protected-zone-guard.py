#!/usr/bin/env python3
"""Universal PreToolUse protected-zone guard for hook-capable agent harnesses.

Reads spec/architecture.json protected_globs and ci_env_vars as the single source of truth:
- Blocks Read/Edit/Write on .referee/** (keeps referee runtime out of agent context).
- Blocks Edit/Write on Tier-A (.referee, .referee/**, .gitmodules) unconditionally.
- Blocks Edit/Write on all protected_globs (unless MDE_ALLOW_PROTECTED_EDIT=1 outside CI).
Exits 0 to allow, 2 to block with an actionable message on stderr.
"""
from __future__ import annotations

import fnmatch
import json
import os
import sys
from pathlib import Path

READ_TOOLS = {"read_file", "read", "Read", "view_file"}
WRITE_TOOLS = {
    "write_file",
    "edit_file",
    "write",
    "edit",
    "Write",
    "Edit",
    "MultiEdit",
    "NotebookEdit",
    "apply_patch",
    "replace_file_content",
    "multi_replace_file_content",
}
ALWAYS_BLOCK_READ_GLOBS = (".referee", ".referee/**")
TIER_A_IMMUTABLE_GLOBS = (".referee", ".referee/**", ".gitmodules")
FALLBACK_PROTECTED_GLOBS = (
    ".referee",
    ".referee/**",
    ".gitmodules",
    "CODEOWNERS",
    "Dockerfile.ci",
    "scripts/referee-exec.sh",
    "scripts/protected-zone-guard.py",
    "doctor",
    "verify-fast",
    "verify-gate",
    "calibrate",
    "spec/**",
    "rules/**",
    "rule_tests/**",
    "evals/**",
    "tests/include/**",
    "tests/shims/**",
    ".agents/**",
    ".claude/**",
    ".pi/**",
    ".qwen/**",
    ".cursorignore",
    "opencode.json",
    "AGENTS.md",
    "CLAUDE.md",
    "GEMINI.md",
    "QWEN.md",
    "CMakeLists.txt",
    "sgconfig.yml",
)


def _matches(rel: str, globs: tuple[str, ...] | list[str]) -> bool:
    for g in globs:
        if fnmatch.fnmatchcase(rel, g):
            return True
        if g.endswith("/**") and (rel == g[:-3] or rel.startswith(g[:-2])):
            return True
    return False


def _load_arch(repo_root: Path) -> dict:
    arch_path = repo_root / "spec" / "architecture.json"
    if arch_path.is_file():
        try:
            data = json.loads(arch_path.read_text(encoding="utf-8"))
            if isinstance(data, dict):
                return data
        except (OSError, ValueError):
            pass
    return {}


def _load_protected_globs(arch: dict) -> list[str]:
    globs = list(FALLBACK_PROTECTED_GLOBS)
    for g in arch.get("protected_globs", []):
        if isinstance(g, str) and g not in globs:
            globs.append(g)
    return globs


def _in_ci(arch: dict) -> bool:
    vars_to_check = ["CI"]
    for v in arch.get("ci_env_vars", []):
        if isinstance(v, str) and v and v not in vars_to_check:
            vars_to_check.append(v)
    return any(bool(os.environ.get(v)) for v in vars_to_check)


def _extract_path(payload: dict) -> str:
    tool_input = payload.get("tool_input") or payload.get("input") or payload.get("arguments") or {}
    if isinstance(tool_input, dict):
        for key in ("Path", "path", "TargetFile", "file_path", "filePath", "file"):
            val = tool_input.get(key)
            if isinstance(val, str) and val.strip():
                return val.strip()
    return ""


def _candidate_rels(repo_root: Path, target: str) -> list[str]:
    raw_path = Path(target)
    joined = raw_path if raw_path.is_absolute() else (repo_root / raw_path)
    rels: list[str] = []
    # Check both lexical normalized path (catches symlinks escaping repo_root) and resolved path.
    lex_root = os.path.abspath(str(repo_root))
    lex_target = os.path.abspath(str(joined))
    try:
        rel_lex = Path(lex_target).relative_to(Path(lex_root)).as_posix()
        rels.append(rel_lex)
    except ValueError:
        pass
    try:
        rel_res = joined.resolve().relative_to(repo_root.resolve()).as_posix()
        if rel_res not in rels:
            rels.append(rel_res)
    except (OSError, ValueError):
        pass
    return rels


def main() -> int:
    raw = sys.stdin.read().strip()
    if not raw:
        return 0
    try:
        payload = json.loads(raw)
    except ValueError:
        return 0
    tool_name = str(payload.get("tool_name") or payload.get("tool") or "")
    target = _extract_path(payload)
    if not target:
        return 0

    repo_root = Path(__file__).resolve().parents[1]
    rels = _candidate_rels(repo_root, target)
    if not rels:
        return 0

    if tool_name in READ_TOOLS:
        for rel in rels:
            if _matches(rel, ALWAYS_BLOCK_READ_GLOBS):
                print(
                    f"[PROTECTED-ZONE] Blocked {tool_name} on '{rel}': do not read .referee/ runtime source; "
                    "run ./doctor, ./verify-fast, or ./verify-gate directly.",
                    file=sys.stderr,
                )
                return 2

    if tool_name in WRITE_TOOLS:
        for rel in rels:
            if _matches(rel, TIER_A_IMMUTABLE_GLOBS):
                print(
                    f"[PROTECTED-ZONE] Blocked {tool_name} on Tier-A immutable path '{rel}'. "
                    "This path cannot be modified even with MDE_ALLOW_PROTECTED_EDIT=1.",
                    file=sys.stderr,
                )
                return 2
        arch = _load_arch(repo_root)
        override = (not _in_ci(arch)) and os.environ.get("MDE_ALLOW_PROTECTED_EDIT") == "1"
        if not override:
            globs = _load_protected_globs(arch)
            for rel in rels:
                if _matches(rel, globs):
                    print(
                        f"[PROTECTED-ZONE] Blocked {tool_name} on protected contract '{rel}'. "
                        "Ask the human engineer for explicit approval before modifying protected files.",
                        file=sys.stderr,
                    )
                    return 2

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
