"""Protected-zone guard: Tier-B path policy, Tier-A kernel lock and skip/assertion sensors."""
from __future__ import annotations

import fnmatch
import hashlib
import os
import re
import subprocess
from dataclasses import dataclass, field
from pathlib import Path

from referee.kernel.contracts import ChangeContext

KERNEL_LOCK = "spec/kernel.lock"
KERNEL_DIR = "referee/kernel/"
ENV_PROTECTED, ENV_KERNEL = "MDE_ALLOW_PROTECTED_EDIT", "MDE_ALLOW_KERNEL_EDIT"
IMMUTABLE_PROTECTED_GLOBS = (
    ".referee", ".gitmodules", ".ci/**", ".github/workflows/**", "Dockerfile.ci",
    "scripts/referee-exec.sh", "doctor",
    "verify-fast", "verify-gate", "calibrate", "spec/**", "rules/**", "rule_tests/**", "evals/**",
    "tests/include/**", "tests/shims/**", ".claude/**", ".agents/**", ".cursorignore", "AGENTS.md",
    "CLAUDE.md", "CMakeLists.txt", "sgconfig.yml", "referee/**",
)
TEST_TREE = "tests/"


@dataclass
class GuardVerdict:
    ok: bool
    violations: list[str] = field(default_factory=list)
    protected_changed: list[str] = field(default_factory=list)
    override_active: bool = False
    kernel_override_active: bool = False

    def lines(self) -> list[str]:
        out = ["[KERNEL-LOCK] OVERRIDE ACTIVE"] if self.kernel_override_active else []
        out += ["[ANTI-CHEAT] OVERRIDE ACTIVE"] if self.override_active else []
        return out + [f"[ANTI-CHEAT] {v}" for v in self.violations]


def git(*args: str, cwd: Path | None = None) -> str:
    # The only external subprocess the kernel may spawn.
    proc = subprocess.run(["git", *args], cwd=cwd, capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        raise RuntimeError(proc.stderr.strip() or f"git {args[0]} failed")
    return proc.stdout


def resolve_merge_base(repo_root: Path, base_ref: str) -> str:
    try:
        return git("merge-base", "HEAD", base_ref, cwd=repo_root).strip()
    except RuntimeError:
        raise RuntimeError(f"Unable to resolve base_ref '{base_ref}'") from None


def _zsplit(text: str) -> set[str]:
    return {p for p in text.split("\0") if p}
def changed_paths(root: Path, base_ref: str) -> set[str]:
    f = ("-c", "diff.ignoreSubmodules=none", "diff", "--ignore-submodules=none",
         "--no-renames", "--name-only", "-z")
    out = _zsplit(git(*f, f"{base_ref}...HEAD", cwd=root)) | _zsplit(git(*f, "HEAD", cwd=root))
    return out | _zsplit(git("ls-files", "--others", "--exclude-standard", "-z", cwd=root))


def matches(path: str, globs: tuple[str, ...] | list[str]) -> bool:
    return any(fnmatch.fnmatchcase(path, g) or (g.endswith("/**") and path.startswith(g[:-2]))
               for g in globs)
def compute_kernel_lock(repo_root: Path) -> dict[str, str]:
    files = sorted((repo_root / KERNEL_DIR).glob("*.py"))
    return {KERNEL_DIR + p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in files}


def parse_lock(text: str) -> dict[str, str]:
    pins: dict[str, str] = {}
    for line in text.splitlines():
        if line.strip() and not line.startswith("#"):
            digest, _, rel = line.partition("  ")
            pins[rel.strip()] = digest.strip()
    return pins


def render_lock(pins: dict[str, str]) -> str:
    body = "\n".join(f"{digest}  {rel}" for rel, digest in sorted(pins.items()))
    return "# referee Tier-A lock\n" + body + "\n"


def expected_kernel_lock(repo_root: Path, merge_base: str | None) -> dict[str, str]:
    # Trusted lock from the merge-base commit (anti self-approval); else the worktree copy.
    try:
        text = git("show", f"{merge_base}:{KERNEL_LOCK}", cwd=repo_root) if merge_base else ""
    except RuntimeError:
        text = ""
    return parse_lock(text or (repo_root / KERNEL_LOCK).read_text(encoding="utf-8"))
def verify_lock(repo_root: Path, merge_base: str | None) -> list[str]:
    if not (repo_root / KERNEL_DIR).is_dir():
        if not merge_base or not (repo_root / ".referee").exists():
            return []
        try:
            o = git("ls-tree", merge_base, ".referee", cwd=repo_root).split()
            c = git("ls-tree", "HEAD", ".referee", cwd=repo_root).split()
            return [f"Referee gitlink SHA changed: {o[2][:12]} -> {c[2][:12]}"] if (
                len(o) >= 3 and len(c) >= 3 and o[2] != c[2]) else []
        except RuntimeError:
            return []
    exp, act = expected_kernel_lock(repo_root, merge_base), compute_kernel_lock(repo_root)
    probs = [f"Kernel lock out of sync: {r}" for r in sorted(set(exp) ^ set(act))]
    return probs + [f"Kernel lock mismatch: {r}"
                    for r in sorted(set(exp) & set(act)) if exp[r] != act[r]]


def _scan_skip_markers(repo_root: Path, paths: set[str], markers: list[str]) -> list[str]:
    # Only tests/ text is scanned; unreadable (binary, missing, directory) paths never count.
    hits = []
    for rel in sorted(paths):
        try:
            lowered = (repo_root / rel).read_text(encoding="utf-8").lower()
        except (UnicodeDecodeError, OSError):
            continue
        if any(marker.lower() in lowered for marker in markers):
            hits.append(f"Skip marker in {rel}")
    return hits


def _assertion_delta(repo_root: Path, base_ref: str, changed: set[str],
                     suffixes: tuple[str, ...], assertion_re: str, strip_re: str = "") -> list[str]:
    if not suffixes or not assertion_re:
        return []
    pat = re.compile(assertion_re)
    clean = (lambda s: re.sub(strip_re, " ", s)) if strip_re else (lambda s: s)
    hits: list[str] = []
    for rel in sorted(p for p in changed if p.endswith(suffixes)):
        try:
            before = len(pat.findall(clean(git("show", f"{base_ref}:{rel}", cwd=repo_root))))
        except RuntimeError:
            continue
        path = repo_root / rel
        if not path.is_file():
            hits.append(f"Protected test file deleted: {rel}")
        elif len(pat.findall(clean(path.read_text("utf-8", errors="ignore")))) < before:
            hits.append(f"Net assertion count decreased in {rel}: {before} -> lower")
    return hits


def evaluate(ctx: ChangeContext, protected_globs: list[str], skip_markers: list[str],
             test_suffixes: tuple[str, ...] = (), assertion_regex: str = "",
             strip_regex: str = "", ci_env_vars: tuple[str, ...] = ()) -> GuardVerdict:
    # Combine Tier-B (protected paths + sensors) and Tier-A (kernel lock) into one verdict.
    root = ctx.repo_root
    merge_base = ctx.merge_base
    if merge_base is None and ctx.base_ref:
        merge_base = resolve_merge_base(root, ctx.base_ref)
    in_ci = any(os.environ.get(name) for name in ("CI", *ci_env_vars))
    override = (not in_ci) and os.environ.get(ENV_PROTECTED) == "1"
    kernel_override = override and os.environ.get(ENV_KERNEL) == "1"
    changed = ctx.changed_files | ctx.untracked_files
    protected = sorted(p for p in changed if matches(p, protected_globs))
    tier_a = [p for p in protected if p.startswith(KERNEL_DIR) or p in (KERNEL_LOCK, ".referee")]
    violations: list[str] = []
    if not override:
        violations += [f"Unauthorized modification to protected file: {p}" for p in protected]
    elif tier_a and not kernel_override:
        violations += [f"Unauthorized modification to kernel file (Tier-A): {p}" for p in tier_a]
    tests = {p for p in changed if p.startswith(TEST_TREE)}
    if ctx.base_ref:
        violations += _assertion_delta(root, ctx.base_ref, tests, test_suffixes,
                                       assertion_regex, strip_regex)
    violations += _scan_skip_markers(root, tests, skip_markers)
    if not kernel_override:
        violations += verify_lock(root, merge_base)
    return GuardVerdict(not violations, violations, protected, override, kernel_override)


def changed_paths_touching(repo_root: Path, base_ref: str,
                           globs: tuple[str, ...] | list[str]) -> list[str]:
    return sorted(p for p in changed_paths(repo_root, base_ref) if matches(p, globs))
