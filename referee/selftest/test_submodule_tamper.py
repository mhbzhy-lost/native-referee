"""Tests that anti_cheat catches .referee gitlink, .gitmodules, shim, and mde_check.h tampering."""
from __future__ import annotations

import json
import subprocess
import tempfile
import unittest
from pathlib import Path

from referee import verify_gate


def _init_repo(root: Path) -> None:
    subprocess.run(["git", "init", "-b", "main"], cwd=root, check=True, capture_output=True)
    subprocess.run(["git", "config", "user.email", "t@example.com"], cwd=root, check=True)
    subprocess.run(["git", "config", "user.name", "Test"], cwd=root, check=True)
    (root / "spec").mkdir(parents=True, exist_ok=True)
    (root / "spec" / "architecture.json").write_text(
        json.dumps({"baseline_ref": "main", "protected_globs": [], "skip_markers": ["DISABLED_"]}),
        encoding="utf-8",
    )
    (root / ".gitmodules").write_text("[submodule \".referee\"]\n\tpath = .referee\n", encoding="utf-8")
    (root / "verify-fast").write_text("#!/usr/bin/env bash\necho ok\n", encoding="utf-8")
    (root / "tests" / "include").mkdir(parents=True, exist_ok=True)
    (root / "tests" / "include" / "mde_check.h").write_text("#pragma once\n", encoding="utf-8")
    subprocess.run(["git", "add", "."], cwd=root, check=True)
    subprocess.run(["git", "commit", "-m", "init"], cwd=root, check=True, capture_output=True)


class SubmoduleTamperTests(unittest.TestCase):
    def test_catches_gitmodules_shim_and_mde_check_edits_even_when_protected_globs_empty(self) -> None:
        for rel in (".gitmodules", "verify-fast", "tests/include/mde_check.h"):
            with self.subTest(rel=rel), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                _init_repo(root)
                (root / rel).write_text("tampered\n", encoding="utf-8")
                verdict, _ref, _mb, _arch = verify_gate.anti_cheat(root, "HEAD")
                self.assertFalse(verdict.ok)
                self.assertTrue(any(rel in v for v in verdict.violations), verdict.violations)

    def test_catches_referee_gitlink_even_with_diff_ignore_submodules_all(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            sub = base / "sub"
            sub.mkdir()
            subprocess.run(["git", "init", "-b", "main"], cwd=sub, check=True, capture_output=True)
            subprocess.run(["git", "config", "user.email", "t@example.com"], cwd=sub, check=True)
            subprocess.run(["git", "config", "user.name", "Test"], cwd=sub, check=True)
            (sub / "a.txt").write_text("v1\n", encoding="utf-8")
            subprocess.run(["git", "add", "."], cwd=sub, check=True)
            subprocess.run(["git", "commit", "-m", "v1"], cwd=sub, check=True, capture_output=True)

            root = base / "biz"
            root.mkdir()
            _init_repo(root)
            subprocess.run(
                ["git", "-c", "protocol.file.allow=always", "submodule", "add", str(sub), ".referee"],
                cwd=root, check=True, capture_output=True,
            )
            subprocess.run(["git", "commit", "-m", "add sub"], cwd=root, check=True, capture_output=True)
            subprocess.run(["git", "config", "diff.ignoreSubmodules", "all"], cwd=root, check=True)

            # Advance submodule working tree
            (root / ".referee" / "a.txt").write_text("v2\n", encoding="utf-8")
            subprocess.run(["git", "add", "a.txt"], cwd=root / ".referee", check=True)
            subprocess.run(["git", "commit", "-m", "v2"], cwd=root / ".referee", check=True, capture_output=True)

            verdict, _ref, _mb, _arch = verify_gate.anti_cheat(root, "HEAD")
            self.assertFalse(verdict.ok)
            self.assertTrue(any(".referee" in v for v in verdict.violations), verdict.violations)


if __name__ == "__main__":
    unittest.main()
