"""Slot 02: non-AST structural & documentation L0 sensor (fast lane), v3 rule parity.

Rules: spec_missing, c99_abi_header, abi_version_mismatch, adapter_loc, adapter_core_private_include,
agents_map_lines, agents_map_links, claude_symlink, skill_dead_link. Concurrency and JNI Modified
UTF-8 checks are AST rules owned by slot 01 (rules/*.yml).
"""
from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
from pathlib import Path

from referee.kernel.contracts import ChangeContext, ProbeResult, SlotManifest, Violation

MANIFEST = SlotManifest(
    slot_id="slot_02_header_and_docs",
    lane="fast",
    budget_ms=1500,
    description="C99 ABI header, adapter LOC/private-include, AGENTS.md & SKILL.md link liveness",
)
CLANG = "clang"
CLANG_FIX_CMD = "xcode-select --install"
SPEC_FILES = ("spec/architecture.json", "spec/dependencies.json")
INCLUDE_RE = re.compile(r'^\s*#\s*(?:include|import)\s*([<"])([^>"]+)[>"]')
ABI_VERSION_RE = re.compile(r"^\s*#\s*define\s+MDE_ABI_VERSION\s+(\d+)u?\b")
BACKTICK_RE = re.compile(r"`([^`\n]+)`")
DIAG_LINE_RE = re.compile(r"^[^:\n]+:(\d+):\d+:\s*(?:fatal )?error:\s*(.+)$", re.MULTILINE)
PLACEHOLDER_CHARS = ("<", ">", "{", "}")
PRIVATE_INCLUDE_PREFIXES = ("core/src/", "core/private/")
ADAPTER_PLATFORMS = ("ios", "android", "harmony")

HINT_SPEC_MISSING = "Restore the spec file as valid JSON; the referee refuses to guess thresholds."
HINT_PURITY = (
    "{api_header} stays pure C99: no C++/platform headers; move platform glue into "
    "adapters/* and expose only pure C99 buffer contracts."
)
HINT_C99 = (
    "The public header must compile as C99 (-x c -std=c99 -pedantic -Werror): use (void) for "
    'zero-arg declarations and (void)param; for unused params; no C++ types, namespaces or templates.'
)
HINT_ABI = "Keep {abi_macro} in {api_header} in sync with spec/dependencies.json abi_version."
HINT_ADAPTER_LOC = "Shrink {rel} to <= {max_loc} lines: move transcoding/helpers into core/src/*.cpp."
HINT_PRIVATE_INCLUDE = (
    "Adapters never include core/src/* or core/private/*: put logic in core/src/*.cpp (auto-linked) "
    "and call it via {api_header}."
)
HINT_AGENTS_LINKS = (
    "Fix or remove the dead backticked path; every path containing '/' (without * or <placeholder>) "
    "must exist on disk."
)
HINT_SKILL_LINKS = (
    "Fix or remove the dead backticked path; every path containing '/' in .agents/skills/**/SKILL.md must "
    "exist (use * globs or <placeholder> for templates)."
)
HINT_CLAUDE_MD = "Restore the host map: CLAUDE.md -> AGENTS.md (symlink) so every agent host reads one guide."


def probe_environment() -> list[ProbeResult]:
    exe = shutil.which(CLANG)
    if not exe:
        return [ProbeResult(CLANG, False, f"{CLANG} not found on PATH (C99 ABI header check unavailable)", CLANG_FIX_CMD)]
    proc = subprocess.run([exe, "--version"], capture_output=True, text=True, check=False)
    lines = (proc.stdout or proc.stderr).strip().splitlines()
    detail = lines[0] if lines else f"{CLANG} exited {proc.returncode}"
    ok = proc.returncode == 0
    return [ProbeResult(CLANG, ok, detail, "" if ok else CLANG_FIX_CMD)]


def _load_spec(root: Path) -> tuple[dict, dict, list[Violation]]:
    """(architecture.json, dependencies.json, violations); a missing/unparseable spec falls back to defaults."""
    arch: dict = {}
    deps: dict = {}
    violations: list[Violation] = []
    for rel in SPEC_FILES:
        path = root / rel
        if not path.is_file():
            violations.append(Violation("spec_missing", rel, 1, f"Missing {rel}", HINT_SPEC_MISSING))
            continue
        try:
            parsed = json.loads(path.read_text(encoding="utf-8"))
        except (json.JSONDecodeError, UnicodeDecodeError) as exc:
            violations.append(Violation("spec_missing", rel, 1, f"Unparseable JSON in {rel}: {exc}", HINT_SPEC_MISSING))
            continue
        if rel.endswith("architecture.json"):
            arch = parsed
        else:
            deps = parsed
    return arch, deps, violations


def _project_cfg(arch: dict) -> dict:
    proj = arch.get("project")
    return proj if isinstance(proj, dict) else {}


def _check_public_headers(root: Path, arch: dict, deps: dict, clang: str | None) -> list[Violation]:
    out: list[Violation] = []
    proj = _project_cfg(arch)
    public_dir_rel = str(proj.get("public_header_dir") or "include/mde")
    api_header_rel = str(proj.get("api_header") or f"{public_dir_rel}/mde_c_api.h")
    abi_macro = str(proj.get("abi_version_macro") or "MDE_ABI_VERSION")
    public_dir = root / public_dir_rel
    if not public_dir.is_dir():
        return out
    forbidden_cfg = arch.get("public_header_forbidden", {})
    forbidden_includes = set(forbidden_cfg.get("includes", []))
    forbidden_prefixes = tuple(forbidden_cfg.get("include_prefixes", []))
    for header in sorted(public_dir.rglob("*.h")):
        rel = header.relative_to(root).as_posix()
        text = header.read_text(encoding="utf-8")
        for lineno, raw_line in enumerate(text.splitlines(), start=1):
            m = INCLUDE_RE.match(raw_line)
            if m and (m.group(2) in forbidden_includes or m.group(2).startswith(forbidden_prefixes)):
                out.append(Violation("c99_abi_header", rel, lineno, f"Forbidden include <{m.group(2)}> in public C header", HINT_PURITY.format(api_header=api_header_rel)))
        if clang is None:
            out.append(Violation("c99_abi_header", rel, 1, "C99 check unavailable: clang not found on PATH", CLANG_FIX_CMD))
            continue
        proc = subprocess.run(
            [clang, "-x", "c", "-std=c99", "-pedantic", "-Werror", "-fsyntax-only", str(header)],
            capture_output=True,
            text=True,
            check=False,
        )
        if proc.returncode != 0:
            stderr = proc.stderr.strip()
            dm = DIAG_LINE_RE.search(stderr)
            err_line = int(dm.group(1)) if dm else 1
            err_msg = dm.group(2).strip() if dm else (stderr.splitlines()[0] if stderr else "C99 syntax check failed")
            out.append(Violation("c99_abi_header", rel, err_line, f"C99 check failed: {err_msg}", HINT_C99))

    abi_re = re.compile(rf"^\s*#\s*define\s+{re.escape(abi_macro)}\s+(\d+)u?\b")
    api_header = root / api_header_rel
    if api_header.is_file() and "abi_version" in deps:
        expected = int(deps["abi_version"])
        rel = api_header.relative_to(root).as_posix()
        found_line: int | None = None
        found_ver: int | None = None
        for lineno, raw_line in enumerate(api_header.read_text(encoding="utf-8").splitlines(), start=1):
            m = abi_re.match(raw_line)
            if m:
                found_line, found_ver = lineno, int(m.group(1))
                break
        if found_ver is None:
            out.append(Violation("abi_version_mismatch", rel, 1, f"Missing #define {abi_macro} in public ABI header", HINT_ABI.format(abi_macro=abi_macro, api_header=api_header_rel)))
        elif found_ver != expected:
            msg = f"{abi_macro}={found_ver} does not match spec/dependencies.json abi_version={expected}"
            out.append(Violation("abi_version_mismatch", rel, found_line or 1, msg, HINT_ABI.format(abi_macro=abi_macro, api_header=api_header_rel)))
    return out


HINT_CORE_LOC = (
    "Shrink {rel} to <= {max_loc} lines: extract one cohesive responsibility (pure, reusable, no new "
    "state) into its own core/src/*.cpp translation unit declared in an internal header."
)
HINT_COMPAT_LOC = (
    "Shrink {rel} to <= {max_loc} lines: split cohesive compat/runtime responsibilities into separate "
    "compat/src/*.cpp translation units."
)
HINT_TOP_LEVEL_DIR = (
    "Register '{name}' in spec/architecture.json known_top_level_dirs and AGENTS.md Repository Zones "
    "(or add build output directories to ignored_top_level_dirs)."
)


def _check_core_loc(root: Path, arch: dict) -> list[Violation]:
    max_loc = int(arch.get("core_max_loc", 800))
    out: list[Violation] = []
    cdir = root / "core" / "src"
    if not cdir.is_dir():
        return out
    for src in sorted(p for p in cdir.iterdir() if p.is_file() and p.suffix in (".cpp", ".hpp", ".h")):
        rel = src.relative_to(root).as_posix()
        lines = src.read_text(encoding="utf-8").splitlines()
        if len(lines) > max_loc:
            out.append(
                Violation(
                    "core_loc",
                    rel,
                    len(lines),
                    f"Core file has {len(lines)} lines (limit {max_loc})",
                    HINT_CORE_LOC.format(rel=rel, max_loc=max_loc),
                )
            )
    return out


def _check_compat_loc(root: Path, arch: dict) -> list[Violation]:
    max_loc = int(arch.get("compat_max_loc", 800))
    proj = _project_cfg(arch)
    compat_dir_rel = str(proj.get("compat_src_dir") or "compat/src")
    out: list[Violation] = []
    cdir = root / compat_dir_rel
    if not cdir.is_dir():
        return out
    for src in sorted(p for p in cdir.iterdir() if p.is_file() and p.suffix in (".cpp", ".hpp", ".h")):
        rel = src.relative_to(root).as_posix()
        lines = src.read_text(encoding="utf-8").splitlines()
        if len(lines) > max_loc:
            out.append(
                Violation(
                    "compat_loc",
                    rel,
                    len(lines),
                    f"Compat file has {len(lines)} lines (limit {max_loc})",
                    HINT_COMPAT_LOC.format(rel=rel, max_loc=max_loc),
                )
            )
    return out


def _check_top_level_dirs(root: Path, arch: dict) -> list[Violation]:
    known = set(arch.get("known_top_level_dirs", []))
    if not known:
        return []
    ignored = set(arch.get("ignored_top_level_dirs", []))
    out: list[Violation] = []
    for entry in sorted(root.iterdir()):
        if not entry.is_dir() or entry.name.startswith(".") or entry.name in ignored:
            continue
        if entry.name not in known:
            out.append(
                Violation(
                    "unregistered_top_level_dir",
                    entry.name,
                    1,
                    f"Top-level directory '{entry.name}/' is not registered in spec/architecture.json",
                    HINT_TOP_LEVEL_DIR.format(name=entry.name),
                )
            )
    return out


def _check_adapters(root: Path, arch: dict) -> list[Violation]:
    out: list[Violation] = []
    max_loc = int(arch.get("adapter_max_loc", 200))
    proj = _project_cfg(arch)
    api_header_rel = str(proj.get("api_header") or "include/mde/mde_c_api.h")
    for platform in ADAPTER_PLATFORMS:
        pdir = root / "adapters" / platform
        if not pdir.is_dir():
            continue
        for src in sorted(p for p in pdir.rglob("*") if p.is_file()):
            rel = src.relative_to(root).as_posix()
            lines = src.read_text(encoding="utf-8").splitlines()
            if len(lines) > max_loc:
                out.append(
                    Violation(
                        "adapter_loc",
                        rel,
                        len(lines),
                        f"Adapter file has {len(lines)} lines (limit {max_loc})",
                        HINT_ADAPTER_LOC.format(rel=rel, max_loc=max_loc),
                    )
                )
            for lineno, raw_line in enumerate(lines, start=1):
                m = INCLUDE_RE.match(raw_line)
                if m and any(prefix in m.group(2) for prefix in PRIVATE_INCLUDE_PREFIXES):
                    out.append(
                        Violation("adapter_core_private_include", rel, lineno, f"Adapter includes private core path '{m.group(2)}'", HINT_PRIVATE_INCLUDE.format(api_header=api_header_rel))
                    )
    return out


def _strip_cli_token(token: str) -> str:
    candidate = token.strip().split()[0]
    if candidate.startswith("./"):
        candidate = candidate[2:]
    return candidate.rstrip(".,:;)")


def _dead_backtick_paths(root: Path, text: str) -> list[tuple[int, str, str]]:
    """(lineno, raw_token, candidate) for every backticked in-repo path that does not exist.

    Tokens without '/', with a '*' glob, a URL scheme or a <placeholder> are templates, not paths.
    """
    dead: list[tuple[int, str, str]] = []
    for lineno, raw_line in enumerate(text.splitlines(), start=1):
        for match in BACKTICK_RE.finditer(raw_line):
            raw_tok = match.group(1).strip()
            if "/" not in raw_tok or "*" in raw_tok or "://" in raw_tok:
                continue
            if any(ch in raw_tok for ch in PLACEHOLDER_CHARS):
                continue
            rel_candidate = _strip_cli_token(raw_tok)
            if not rel_candidate or rel_candidate.startswith(("/", "-")):
                continue
            if not (root / rel_candidate).exists():
                dead.append((lineno, raw_tok, rel_candidate))
    return dead


def _check_agents(root: Path, arch: dict) -> list[Violation]:
    agents_path = root / "AGENTS.md"
    if not agents_path.is_file():
        return [
            Violation(
                "agents_map_links",
                "AGENTS.md",
                1,
                "AGENTS.md is missing",
                "Restore AGENTS.md (single agent guide) and keep CLAUDE.md -> AGENTS.md.",
            )
        ]
    out: list[Violation] = []
    max_lines = int(arch.get("agents_max_lines", 75))
    text = agents_path.read_text(encoding="utf-8")
    lines = text.splitlines()
    if len(lines) > max_lines:
        out.append(
            Violation(
                "agents_map_lines",
                "AGENTS.md",
                len(lines),
                f"AGENTS.md has {len(lines)} lines (limit {max_lines})",
                f"Trim AGENTS.md to <= {max_lines} lines; move detail into .agents/skills/**/SKILL.md.",
            )
        )
    for lineno, _raw_tok, rel_candidate in _dead_backtick_paths(root, text):
        out.append(Violation("agents_map_links", "AGENTS.md", lineno, f"Dead path reference in AGENTS.md: {rel_candidate}", HINT_AGENTS_LINKS))
    return out


def _check_skill_docs(root: Path) -> list[Violation]:
    """Project Skill liveness + host map: SKILL.md backticked paths must exist, CLAUDE.md -> AGENTS.md."""
    out: list[Violation] = []
    skills_dir = root / ".agents" / "skills"
    if skills_dir.is_dir():
        for skill in sorted(skills_dir.rglob("SKILL.md")):
            rel = skill.relative_to(root).as_posix()
            text = skill.read_text(encoding="utf-8", errors="ignore")
            for lineno, _raw_tok, rel_candidate in _dead_backtick_paths(root, text):
                out.append(Violation("skill_dead_link", rel, lineno, f"Dead path reference in {rel}: {rel_candidate}", HINT_SKILL_LINKS))

    claude = root / "CLAUDE.md"
    agents = root / "AGENTS.md"
    if not claude.exists() and not claude.is_symlink():
        out.append(Violation("claude_symlink", "CLAUDE.md", 1, "CLAUDE.md is missing", HINT_CLAUDE_MD))
        return out
    if claude.is_symlink():
        target = Path(os.readlink(claude))
        points_to_agents = target.name == "AGENTS.md" and claude.resolve() == agents.resolve()
    else:
        points_to_agents = "AGENTS.md" in claude.read_text(encoding="utf-8", errors="ignore")
    if not points_to_agents:
        out.append(Violation("claude_symlink", "CLAUDE.md", 1, "CLAUDE.md does not point at AGENTS.md", HINT_CLAUDE_MD))
    return out


def run_checks(ctx: ChangeContext) -> list[Violation]:
    root = ctx.repo_root.resolve()
    arch, deps, violations = _load_spec(root)
    clang = shutil.which(CLANG)
    violations.extend(_check_public_headers(root, arch, deps, clang))
    violations.extend(_check_adapters(root, arch))
    violations.extend(_check_core_loc(root, arch))
    violations.extend(_check_compat_loc(root, arch))
    violations.extend(_check_top_level_dirs(root, arch))
    violations.extend(_check_agents(root, arch))
    violations.extend(_check_skill_docs(root))
    return violations
