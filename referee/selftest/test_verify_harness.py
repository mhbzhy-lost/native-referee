"""Standalone native-referee meta-verifier tests (`./bin/verify-harness`)."""
from __future__ import annotations

import os
import subprocess
import unittest
from pathlib import Path

from referee.kernel.guard import IMMUTABLE_PROTECTED_GLOBS
from referee.verify_harness import REQUIRED_SELFTEST_FILES, SELFTEST_DIR

REPO_ROOT = Path(__file__).resolve().parents[2]


class TestRefereeStandaloneLayout(unittest.TestCase):
    def test_required_selftest_files_match_directory(self) -> None:
        selftest_dir = REPO_ROOT / SELFTEST_DIR
        self.assertEqual(
            sorted(p.name for p in selftest_dir.glob("test_*.py")),
            sorted(REQUIRED_SELFTEST_FILES),
        )

    def test_immutable_protected_globs_cover_submodule_chassis(self) -> None:
        for expected in (
            ".referee",
            ".gitmodules",
            ".ci/**",
            "Dockerfile.ci",
            "scripts/referee-exec.sh",
            "doctor",
            "verify-fast",
            "verify-gate",
            "calibrate",
            "tests/include/**",
            "tests/shims/**",
            "rules/**",
            "rule_tests/**",
            ".claude/**",
            ".cursorignore",
        ):
            self.assertIn(expected, IMMUTABLE_PROTECTED_GLOBS)

    def test_bin_wrappers_are_executable(self) -> None:
        for name in ("doctor", "verify-fast", "verify-gate", "verify-harness", "calibrate", "init"):
            p = REPO_ROOT / "bin" / name
            self.assertTrue(p.is_file(), f"missing bin/{name}")
            self.assertTrue(os.access(p, os.X_OK), f"bin/{name} not executable")


if __name__ == "__main__":
    unittest.main()
