from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from typing import Any

from referee.kernel.contracts import ProbeResult
from referee.kernel.scheduler import load_slots, worktree_hash

PRE_COMMIT_HOOK = """#!/usr/bin/env bash
# Installed by `./doctor --install-hooks` (native-referee hook).
# Re-run that command to refresh it; a previous non-mde hook is kept as pre-commit.mde-backup.
set -euo pipefail
REPO_ROOT="$(git rev-parse --show-toplevel)"
cd "$REPO_ROOT"
exec ./verify-fast
"""
HOOK_BACKUP_SUFFIX = ".mde-backup"
ADVISORY_PROBES = frozenset({"atomic_shared_ptr", "git_hooks_active"})


def _check_python(deps_cfg: dict[str, Any]) -> dict[str, Any]:
    min_str = deps_cfg.get("python_min", "3.11")
    parts = [int(p) for p in min_str.split(".")[:2]]
    ok = (sys.version_info.major, sys.version_info.minor) >= (parts[0], parts[1])
    detail = f"{sys.version_info.major}.{sys.version_info.minor}.{sys.version_info.micro}"
    return {
        "name": "python_version",
        "required": True,
        "ok": ok,
        "status": "pass" if ok else "fail",
        "detail": detail,
        "fix_cmd": "" if ok else "brew install python@3.12",
    }


def _check_spec_configs(repo_root: Path) -> dict[str, Any]:
    deps_path = repo_root / "spec" / "dependencies.json"
    arch_path = repo_root / "spec" / "architecture.json"
    try:
        deps = json.loads(deps_path.read_text(encoding="utf-8"))
        arch = json.loads(arch_path.read_text(encoding="utf-8"))
        ok = (
            all(k in deps for k in ("cxx_standard", "python_min", "abi_version", "platforms"))
            and all(k in arch for k in ("baseline_ref", "protected_globs", "slo"))
        )
        detail = "valid" if ok else "missing required keys"
    except Exception as exc:
        ok = False
        detail = str(exc)
    return {
        "name": "spec_configs",
        "required": True,
        "ok": ok,
        "status": "pass" if ok else "fail",
        "detail": detail,
        "fix_cmd": "" if ok else "Restore spec/dependencies.json and spec/architecture.json from git",
    }


def _probe_dict(probe: ProbeResult) -> dict[str, Any]:
    """Advisory probes report a capability and never fail the doctor; every other probe is required."""
    required = probe.name not in ADVISORY_PROBES
    return {
        "name": probe.name,
        "required": required,
        "ok": probe.ok,
        "status": ("pass" if probe.ok else "fail") if required else ("supported" if probe.ok else "fallback_needed"),
        "detail": probe.detail,
        "fix_cmd": probe.fix_cmd,
    }


def _probe_with_profile(module: object, host_profile: str) -> list[ProbeResult]:
    fn = getattr(module, "probe_environment", None)
    if not callable(fn):
        return []
    try:
        return list(fn(host_profile=host_profile))
    except TypeError:
        return list(fn())


def _slot_probes(repo_root: Path, host_profile: str = "macos-full") -> list[dict[str, Any]]:
    """Every slot's probe_environment() (one thread per slot); the kernel owns no tool knowledge."""
    slots = load_slots(repo_root, "gate")
    if not slots:
        return [{
            "name": "slots",
            "required": True,
            "ok": False,
            "status": "fail",
            "detail": "no referee/slots/slot_*.py discovered",
            "fix_cmd": "Restore .referee/ submodule via git submodule update --init .referee",
        }]
    with ThreadPoolExecutor(max_workers=len(slots)) as pool:
        futures = [pool.submit(_probe_with_profile, module, host_profile) for _name, module in slots]
        probes = [probe for future in futures for probe in future.result()]
    return [_probe_dict(probe) for probe in probes]


def run_doctor(
    repo_root: Path,
    env: dict[str, str] | None = None,
    *,
    host_profile: str = "macos-full",
) -> dict[str, Any]:
    start = time.monotonic()
    root = repo_root.resolve()
    if host_profile == "linux-ci" and sys.platform == "darwin":
        return {
            "ok": False,
            "duration_sec": round(time.monotonic() - start, 3),
            "worktree_hash": worktree_hash(root),
            "checks": [{
                "name": "host_profile",
                "required": True,
                "ok": False,
                "status": "fail",
                "detail": "host_profile='linux-ci' is forbidden on darwin",
                "fix_cmd": "omit --host-profile linux-ci on macOS",
            }],
        }
    deps_path = root / "spec" / "dependencies.json"
    deps_cfg: dict[str, Any] = {}
    if deps_path.exists():
        try:
            deps_cfg = json.loads(deps_path.read_text(encoding="utf-8"))
        except Exception:
            deps_cfg = {}

    with ThreadPoolExecutor(max_workers=3) as pool:
        f_py = pool.submit(_check_python, deps_cfg)
        f_spec = pool.submit(_check_spec_configs, root)
        f_probes = pool.submit(_slot_probes, root, host_profile)
        f_hook = pool.submit(_check_git_hooks_active, root, env)
        checks: list[dict[str, Any]] = [f_py.result(), f_spec.result(), *f_probes.result(), f_hook.result()]

    duration = round(time.monotonic() - start, 3)
    ok = all(c["ok"] for c in checks if c["required"])
    return {
        "ok": ok,
        "duration_sec": duration,
        "worktree_hash": worktree_hash(root),
        "checks": checks,
    }


def _check_git_hooks_active(repo_root: Path, env: dict[str, str] | None = None) -> dict[str, Any]:
    """[ADVISORY] The pre-commit referee hook must resolve inside the repo's common git dir and be live."""
    git_env = os.environ.copy() if env is None else env
    detail = "pre-commit hook is installed inside the repository and active"
    failed = False
    try:
        hook = Path(_git_query(repo_root, git_env, "rev-parse", "--git-path", "hooks/pre-commit") or "")
        common = Path(_git_query(repo_root, git_env, "rev-parse", "--git-common-dir") or "")
        root = repo_root.resolve()
        hook = hook if hook.is_absolute() else root / hook
        common = common if common.is_absolute() else root / common
        inside = hook.resolve().is_relative_to(common.resolve())
        text = hook.read_text(encoding="utf-8", errors="ignore") if hook.is_file() else ""
        failed = not (
            inside and hook.is_file() and os.access(hook, os.X_OK)
            and (text.strip() == PRE_COMMIT_HOOK.strip()
                 or ("./verify-fast" in text and "harness/verify-fast.sh" not in text))
        )
        if failed:
            detail = "pre-commit hook is missing, not executable, foreign, or resolves outside the repo's common git dir"
    except (OSError, RuntimeError, ValueError):
        failed = True
        detail = "unable to resolve the git pre-commit hook path"
    probe = ProbeResult(
        name="git_hooks_active",
        ok=not failed,
        detail=detail,
        fix_cmd="" if not failed else "git config --local core.hooksPath .git/hooks && ./doctor --install-hooks",
    )
    return _probe_dict(probe)


def _git_query(repo_root: Path, env: dict[str, str], *args: str) -> str | None:
    proc = subprocess.run(["git", *args], cwd=repo_root, capture_output=True, text=True, env=env, check=False)
    if proc.returncode != 0:
        return None
    return proc.stdout.strip()


def install_hooks(repo_root: Path, env: dict[str, str] | None = None) -> dict[str, Any]:
    """Install the executable git pre-commit referee hook (runs ./verify-fast).

    The hook path comes from ``git rev-parse --git-path hooks/pre-commit`` so linked worktrees
    share one hook in the common git dir. A ``core.hooksPath`` that resolves outside the repository
    (a shared, cross-repo hooks dir) is never written to: the hook lands in the repo's own hooks
    dir instead and ``note`` explains how to activate it. A differing pre-existing hook is kept
    as ``pre-commit.mde-backup`` rather than destroyed.
    """
    root = repo_root.resolve()
    run_env = os.environ.copy() if env is None else dict(env)
    result: dict[str, Any] = {
        "name": "git_pre_commit_hook",
        "required": True,
        "ok": False,
        "status": "fail",
        "path": "",
        "changed": False,
        "backup": "",
        "note": "",
        "detail": "",
        "fix_cmd": "",
    }
    common_raw = _git_query(root, run_env, "rev-parse", "--git-common-dir")
    if common_raw is None:
        result["detail"] = "not a git repository (git rev-parse --git-common-dir failed)"
        result["fix_cmd"] = "git init"
        return result
    common = Path(common_raw)
    if not common.is_absolute():
        common = root / common
    common = common.resolve()

    hook_raw = _git_query(root, run_env, "rev-parse", "--git-path", "hooks/pre-commit") or ""
    hook_path = Path(hook_raw) if Path(hook_raw).is_absolute() else root / hook_raw
    note = ""
    try:
        inside_repo = hook_path.resolve().is_relative_to(common)
    except OSError:
        inside_repo = False
    if not inside_repo:
        note = (
            f"core.hooksPath resolves outside this repository ({hook_path}); left it untouched and installed "
            "into the repo's own hooks dir. Activate with: git config core.hooksPath .git/hooks"
        )
        hook_path = common / "hooks" / "pre-commit"

    hook_path.parent.mkdir(parents=True, exist_ok=True)
    changed = False
    backup = ""
    current: str | None = None
    if hook_path.is_symlink() or hook_path.exists():
        try:
            current = hook_path.read_text(encoding="utf-8")
        except OSError:
            current = None
    if current != PRE_COMMIT_HOOK:
        if current is not None or hook_path.is_symlink():
            backup_path = hook_path.with_name(hook_path.name + HOOK_BACKUP_SUFFIX)
            backup_path.unlink(missing_ok=True)
            os.replace(hook_path, backup_path)
            backup = str(backup_path)
        hook_path.write_text(PRE_COMMIT_HOOK, encoding="utf-8")
        changed = True
    if not os.access(hook_path, os.X_OK):
        os.chmod(hook_path, 0o755)
        changed = True

    result.update(
        {
            "ok": True,
            "status": "pass",
            "path": str(hook_path),
            "changed": changed,
            "backup": backup,
            "note": note,
            "detail": ("installed " if changed else "up-to-date ") + str(hook_path)
            + (f" (previous hook kept at {backup})" if backup else ""),
        }
    )
    return result


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="mde environment doctor")
    parser.add_argument("--json", action="store_true", help="Emit JSON output")
    parser.add_argument(
        "--install-hooks",
        action="store_true",
        help="Install the executable git pre-commit referee hook (runs ./verify-fast)",
    )
    parser.add_argument("--repo-root", default=None, help="Explicit target repository root")
    parser.add_argument(
        "--host-profile",
        choices=("macos-full", "linux-ci"),
        default="macos-full",
        help="Host verification profile (linux-ci is rejected on darwin)",
    )
    args = parser.parse_args(argv)

    repo_root = Path(args.repo_root).resolve() if args.repo_root else Path(__file__).resolve().parents[1]
    result = run_doctor(repo_root, host_profile=args.host_profile)
    if args.install_hooks:
        result["hook"] = install_hooks(repo_root)
        result["ok"] = result["ok"] and bool(result["hook"]["ok"])
    if args.json:
        print(json.dumps(result, indent=2))
    else:
        status = "PASS" if result["ok"] else "FAIL"
        req_total = sum(1 for c in result["checks"] if c["required"])
        req_pass = sum(1 for c in result["checks"] if c["required"] and c["ok"])
        print(
            f"[DOCTOR] {status} ({result['duration_sec']:.3f}s) | "
            f"checks={req_pass}/{req_total} | skipped=0 | worktree={result['worktree_hash']}"
        )
        for c in result["checks"]:
            tag = "OK" if c["ok"] else ("ADVISORY" if not c["required"] else "FAIL")
            line = f"  [{tag}] {c['name']}: {c['detail']}"
            if not c["ok"] and c["required"] and c.get("fix_cmd"):
                line += f" | fix: {c['fix_cmd']}"
            print(line)
        if args.install_hooks:
            hook = result["hook"]
            print(f"  [{'OK' if hook['ok'] else 'FAIL'}] {hook['name']}: {hook['detail']}")
            if hook.get("note"):
                print(f"         note: {hook['note']}")
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
