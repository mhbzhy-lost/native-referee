"""Tier-A kernel lock, kernel purity budgets and the v3 distiller header contract (Referee v4 Task 1)."""
from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
KERNEL_DIR = REPO_ROOT / "referee" / "kernel"
IGNORE = shutil.ignore_patterns(".git", ".harness", ".plans", "build", "__pycache__", "*.pyc")

FORBIDDEN_LITERALS = (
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


def _clean_env() -> dict[str, str]:
    env = os.environ.copy()
    env.pop("MDE_ALLOW_PROTECTED_EDIT", None)
    env.pop("MDE_ALLOW_KERNEL_EDIT", None)
    env["GIT_CONFIG_GLOBAL"] = os.devnull
    env["GIT_CONFIG_SYSTEM"] = os.devnull
    return env


def _git(cwd: Path, *args: str) -> str:
    proc = subprocess.run(["git", *args], cwd=cwd, capture_output=True, text=True, check=True, env=_clean_env())
    return proc.stdout


def _gate(cwd: Path, *extra_env: str) -> subprocess.CompletedProcess[str]:
    env = _clean_env()
    for kv in extra_env:
        k, v = kv.split("=", 1)
        env[k] = v
    return subprocess.run(
        [str(REPO_ROOT / "bin" / "verify-gate"), "--repo-root", str(cwd), "--base", "HEAD"],
        cwd=cwd,
        capture_output=True,
        text=True,
        check=False,
        env=env,
    )


def _baseline_repo(tmp: str) -> Path:
    dst = Path(tmp) / "repo"
    shutil.copytree(REPO_ROOT, dst, ignore=IGNORE)
    fixture = REPO_ROOT / "fixtures" / "sample_repo"
    for src in fixture.iterdir():
        tgt = dst / src.name
        if src.is_dir():
            shutil.copytree(src, tgt, dirs_exist_ok=True, ignore=IGNORE)
        elif src.is_symlink():
            if not tgt.exists() and not tgt.is_symlink():
                tgt.symlink_to(os.readlink(src))
        elif src.is_file() and not tgt.exists():
            shutil.copy2(src, tgt)
    arch_p = dst / "spec" / "architecture.json"
    arch = json.loads(arch_p.read_text(encoding="utf-8"))
    kt = set(arch.get("known_top_level_dirs", []))
    kt.update(("bin", "fixtures", "referee", "templates"))
    arch["known_top_level_dirs"] = sorted(kt)
    arch_p.write_text(json.dumps(arch, indent=2) + "\n", encoding="utf-8")
    _git(dst, "init", "-q", "-b", "main")
    _git(dst, "config", "user.name", "mde-selftest")
    _git(dst, "config", "user.email", "mde-selftest@local")
    _git(dst, "add", "-A")
    _git(dst, "commit", "-q", "-m", "chore(test): 初始化微内核锁基准仓")
    return dst


def _kernel_py_files(root: Path) -> list[Path]:
    return sorted(p for p in (root / "referee" / "kernel").glob("*.py"))


class TestKernelSha256Lock(unittest.TestCase):
    def test_protected_override_still_blocks_kernel_and_lock_edits(self) -> None:
        for rel in ("referee/kernel/guard.py", "spec/kernel.lock"):
            with self.subTest(target=rel), tempfile.TemporaryDirectory() as tmp:
                repo = _baseline_repo(tmp)
                target = repo / rel
                target.write_text(target.read_text(encoding="utf-8") + "\n# tamper\n", encoding="utf-8")

                blocked = _gate(repo)
                self.assertNotEqual(blocked.returncode, 0, msg=blocked.stdout + blocked.stderr)
                self.assertIn("[ANTI-CHEAT]", blocked.stdout + blocked.stderr)

                # Tier-B override alone must NOT unlock Tier A.
                still_blocked = _gate(repo, "MDE_ALLOW_PROTECTED_EDIT=1")
                self.assertNotEqual(still_blocked.returncode, 0, msg=still_blocked.stdout + still_blocked.stderr)
                self.assertIn("[ANTI-CHEAT]", still_blocked.stdout + still_blocked.stderr)
                self.assertIn(rel, still_blocked.stdout + still_blocked.stderr)

                # Tier-A override unlocks the kernel/lock and prints the explicit banner.
                allowed = _gate(repo, "MDE_ALLOW_PROTECTED_EDIT=1", "MDE_ALLOW_KERNEL_EDIT=1")
                self.assertEqual(allowed.returncode, 0, msg=allowed.stdout + allowed.stderr)
                self.assertIn("[KERNEL-LOCK] OVERRIDE ACTIVE", allowed.stdout)
                self.assertIn("skipped=0", allowed.stdout)

    def test_kernel_sha256_lock_ignores_pycache_and_catches_tamper(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = _baseline_repo(tmp)
            pycache = repo / "referee" / "kernel" / "__pycache__"
            pycache.mkdir(exist_ok=True)
            (pycache / "x.pyc").write_bytes(b"\x00\x01garbage")
            clean = _gate(repo)
            self.assertEqual(clean.returncode, 0, msg=clean.stdout + clean.stderr)

            (pycache / "x.pyc").unlink()
            contracts = repo / "referee" / "kernel" / "contracts.py"
            contracts.write_bytes(contracts.read_bytes() + b" ")
            tampered = _gate(repo)
            self.assertNotEqual(tampered.returncode, 0, msg=tampered.stdout + tampered.stderr)
            self.assertIn("[ANTI-CHEAT]", tampered.stdout + tampered.stderr)
            self.assertIn("referee/kernel/contracts.py", tampered.stdout + tampered.stderr)


class TestKernelPurity(unittest.TestCase):
    def test_kernel_loc_line_length_imports_and_purity(self) -> None:
        files = _kernel_py_files(REPO_ROOT)
        self.assertGreaterEqual(len(files), 5, msg="kernel must hold 5 modules + __init__")
        loc = 0
        longest = 0
        for path in files:
            for raw_line in path.read_text(encoding="utf-8").splitlines():
                stripped = raw_line.strip()
                longest = max(longest, len(raw_line))
                if not stripped or stripped.startswith("#"):
                    continue
                loc += 1
                for lit in FORBIDDEN_LITERALS:
                    self.assertNotRegex(
                        stripped.lower(),
                        rf"(?<![0-9a-z_]){lit}(?![0-9a-z_])",
                        msg=f"forbidden literal '{lit}' in {path.relative_to(REPO_ROOT)}: {stripped}",
                    )
        self.assertLessEqual(loc, 350, msg=f"kernel effective LOC {loc} > 350")
        self.assertLessEqual(longest, 100, msg=f"kernel line length {longest} > 100")

        import ast as _ast
        for path in files:
            for node in _ast.walk(_ast.parse(path.read_text(encoding="utf-8"))):
                names: list[str] = []
                if isinstance(node, _ast.Import):
                    names = [a.name for a in node.names]
                elif isinstance(node, _ast.ImportFrom) and node.module:
                    names = [node.module]
                for name in names:
                    if name.startswith("referee.kernel"):
                        continue  # sibling kernel modules are the one permitted in-repo import
                    self.assertFalse(name.startswith("referee"), msg=f"kernel imports {name} in {path.name}")
                    top = name.split(".")[0]
                    self.assertIn(top, __import__("sys").stdlib_module_names, msg=f"non-stdlib import {name}")

    def test_distiller_matches_v3_header_contract(self) -> None:
        from referee.kernel.contracts import TargetResult, Violation
        from referee.kernel.distiller import distill_output

        raw = Path(tempfile.gettempdir()) / "mde-kernel-distill-probe.log"
        ok_results = [
            TargetResult(
                name="core_chassis_test",
                ok=True,
                cached=True,
                returncode=0,
                duration_sec=0.012,
                stdout="",
                stderr="",
                vectors_run=8,
            ),
            TargetResult(
                name="ios_bridge_test",
                ok=True,
                cached=False,
                returncode=0,
                duration_sec=0.02,
                stdout="",
                stderr="",
                vectors_run=8,
            ),
        ]
        fast = distill_output(ok_results, [], raw, header_tag="VERIFY-FAST")
        self.assertRegex(fast.splitlines()[0], r"^\[VERIFY-FAST\] PASS \([\d.]+s\) \| targets=2/2 \| skipped=0$")
        self.assertEqual(len(fast.splitlines()), 3)

        bad = TargetResult(
            name="bad_test",
            ok=False,
            cached=False,
            returncode=1,
            duration_sec=0.01,
            stdout="",
            stderr="x.cpp:3:1: error: boom\n",
            error_summary="runtime failed EXIT:1",
            fix_hint="Fix the first error line.",
        )
        failing = distill_output(
            [*ok_results, bad], [], raw, header_tag="VERIFY-GATE", extra_suffix="selftest=7"
        )
        self.assertRegex(
            failing.splitlines()[0],
            r"^\[VERIFY-GATE\] FAIL \([\d.]+s\) \| targets=2/3 \| selftest=7 \| skipped=0$",
        )
        self.assertIn("  [FAIL] bad_test", failing)
        self.assertIn("    fix_hint: Fix the first error line.", failing)
        self.assertIn("    x.cpp:3:1: error: boom", failing)
        self.assertIn(f"raw_log: {raw}", failing)
        self.assertLessEqual(len(failing.splitlines()), 50)

        empty = distill_output([], [], raw, header_tag="VERIFY-FAST")
        self.assertTrue(empty.startswith("[VERIFY-FAST] FAIL"), msg="total == 0 must never PASS")
        self.assertRegex(empty.splitlines()[0], r"targets=0/0 \| skipped=0$")

        huge = [dict(name=f"t{i}", ok=False, error_summary="x") for i in range(80)]
        violations = [
            Violation(
                rule="public_header_purity",
                file="include/mde/mde_c_api.h",
                line=1,
                message="boom",
                fix_hint="",
            )
        ]
        many = distill_output(
            [
                TargetResult(
                    name=d["name"],
                    ok=False,
                    cached=False,
                    returncode=1,
                    duration_sec=0.0,
                    stdout="",
                    stderr="",
                    error_summary=d["error_summary"],
                )
                for d in huge
            ],
            violations,
            raw,
            header_tag="VERIFY-FAST",
        )
        self.assertLessEqual(len(many.splitlines()), 50)
        self.assertIn("fix_hint:", many, msg="distiller must backfill a fix_hint for violations lacking one")
        self.assertIn(f"raw_log: {raw}", many, msg="distiller must reference the caller-provided raw_log path")


def _lock_hashes(text: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for line in text.splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        digest, _, rel = line.partition("  ")
        out[rel.strip()] = digest.strip()
    return out


class TestKernelLockFileFormat(unittest.TestCase):
    def test_lock_file_pins_every_kernel_module(self) -> None:
        lock = REPO_ROOT / "spec" / "kernel.lock"
        self.assertTrue(lock.is_file(), msg="spec/kernel.lock must exist")
        pinned = _lock_hashes(lock.read_text(encoding="utf-8"))
        actual = {f"referee/kernel/{p.name}": hashlib.sha256(p.read_bytes()).hexdigest() for p in _kernel_py_files(REPO_ROOT)}
        self.assertEqual(pinned, actual, msg="spec/kernel.lock out of sync with referee/kernel/*.py")


if __name__ == "__main__":
    unittest.main()
