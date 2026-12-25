"""Test that `bin/init` creates a white-box tri-platform repo passing doctor, verify-fast, and verify-gate."""
from __future__ import annotations

import subprocess
import tempfile
import unittest
from pathlib import Path

REF_ROOT = Path(__file__).resolve().parents[2]


class InitProjectTests(unittest.TestCase):
    def test_init_project_passes_doctor_fast_and_gate(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            target = Path(tmp) / "demo-engine"
            res = subprocess.run(
                [str(REF_ROOT / "bin" / "init"), str(target), "--name", "demo_engine", "--prefix", "demo"],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            subprocess.run(["git", "init", "-b", "main"], cwd=target, check=True, capture_output=True)
            subprocess.run(["git", "config", "user.email", "t@example.com"], cwd=target, check=True)
            subprocess.run(["git", "config", "user.name", "Test"], cwd=target, check=True)
            subprocess.run(["git", "add", "."], cwd=target, check=True)
            subprocess.run(["git", "commit", "-m", "init"], cwd=target, check=True, capture_output=True)

            doc = subprocess.run(
                [str(REF_ROOT / "bin" / "doctor"), "--repo-root", str(target)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(doc.returncode, 0, doc.stdout + doc.stderr)
            self.assertIn("skipped=0", doc.stdout)

            fast = subprocess.run(
                [str(REF_ROOT / "bin" / "verify-fast"), "--repo-root", str(target)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(fast.returncode, 0, fast.stdout + fast.stderr)
            self.assertIn("skipped=0", fast.stdout)

            gate = subprocess.run(
                [str(REF_ROOT / "bin" / "verify-gate"), "--repo-root", str(target), "--base", "HEAD"],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(gate.returncode, 0, gate.stdout + gate.stderr)
            self.assertIn("skipped=0", gate.stdout)

            sg = subprocess.run(
                ["ast-grep", "test", "--config", "sgconfig.yml", "--skip-snapshot-tests"],
                cwd=target, capture_output=True, text=True, check=False,
            )
            self.assertEqual(sg.returncode, 0, sg.stdout + sg.stderr)

            canary = subprocess.run(
                [str(REF_ROOT / "bin" / "calibrate"), "--repo-root", str(target), "canary"],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(canary.returncode, 0, canary.stdout + canary.stderr)
            self.assertIn("PASS", canary.stdout)
            self.assertIn("skipped=0", canary.stdout)


if __name__ == "__main__":
    unittest.main()
