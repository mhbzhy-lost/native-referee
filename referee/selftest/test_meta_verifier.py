"""Meta-Verifier gates (Referee v4 Task 4B): kernel purity, slot caps/pairing, rule fixture pairing,
non-recursive live pass and the explicit `--relock`. Every gate accepts in-memory fixtures so the
failure modes below never depend on mutating the protected real files.
"""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from referee.kernel import guard
from referee.kernel.contracts import SlotManifest
from referee.verify_harness import (
    FAST_BUDGET_SUM_MAX,
    KERNEL_MAX_LINE,
    KERNEL_MAX_LOC,
    NESTED_SELFTEST_ENV,
    kernel_purity_findings,
    rule_pairing_findings,
    run_meta_checks,
    slot_protocol_findings,
)

REPO_ROOT = Path(__file__).resolve().parents[2]
IGNORE = shutil.ignore_patterns(".git", ".harness", ".plans", "build", "__pycache__", "*.pyc")
CAPS = {"max_fast_slots": 6, "max_gate_slots": 6}
CLEAN_KERNEL = {"referee/kernel/x.py": "import os\n\n\ndef cpus() -> int:\n    return os.cpu_count() or 1\n"}
FIXTURE = "id: x\nvalid:\n  - |\n    int a = 1;\ninvalid:\n  - |\n    int a = 1;\n"


def _copy(tmp: str) -> Path:
    dst = Path(tmp) / "repo"
    shutil.copytree(REPO_ROOT, dst, ignore=IGNORE)
    return dst


def _manifest(slot_id: str, lane: str = "fast", budget_ms: int = 1000) -> SlotManifest:
    return SlotManifest(slot_id=slot_id, lane=lane, budget_ms=budget_ms, description="probe")


def _slots(count: int, *, lane: str = "fast", budget_ms: int = 1000) -> list[tuple[str, SlotManifest, bool]]:
    return [
        (f"referee/slots/slot_{i:02d}_s{i}.py", _manifest(f"{i:02d}_s{i}", lane, budget_ms), True)
        for i in range(count)
    ]


def _paired(*names: str) -> set[str]:
    return {f"test_slot_{name}.py" for name in names}


def _clean_env(**extra: str) -> dict[str, str]:
    env = {k: v for k, v in os.environ.items() if not k.startswith("MDE_")}
    env.update(extra)
    return env


def _relock(root: Path, **env: str) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(
        [sys.executable, "-m", "referee.verify_harness", "--relock"],
        cwd=root,
        env=_clean_env(**env),
        capture_output=True,
        text=True,
        check=False,
    )
    return proc


class TestKernelPurityGate(unittest.TestCase):
    def test_kernel_purity_loc_and_line_length(self) -> None:
        self.assertEqual(kernel_purity_findings(CLEAN_KERNEL), [])
        padded = dict(CLEAN_KERNEL)
        padded["referee/kernel/x.py"] = "\n".join(["# comment", ""] * 400) + CLEAN_KERNEL["referee/kernel/x.py"]
        self.assertEqual(kernel_purity_findings(padded), [], msg="comments and blank lines never count as LOC")

        tool = {"referee/kernel/x.py": 'import subprocess\nsubprocess.run(["clang++", "a.cpp"])\n'}
        hits = kernel_purity_findings(tool)
        self.assertIn("Forbidden literal 'clang' in referee/kernel/x.py", hits, msg=str(hits))
        commented = {"referee/kernel/x.py": "# run via cmake\n"}
        self.assertIn("Forbidden literal 'cmake' in referee/kernel/x.py", kernel_purity_findings(commented))

        fat = {"referee/kernel/x.py": "\n".join(f"v{i} = {i}" for i in range(KERNEL_MAX_LOC + 1)) + "\n"}
        self.assertEqual(
            kernel_purity_findings(fat), [f"Kernel effective LOC {KERNEL_MAX_LOC + 1} > {KERNEL_MAX_LOC}"]
        )

        long_line = {"referee/kernel/x.py": "x = 1  " + "#" * (KERNEL_MAX_LINE + 10) + "\n"}
        self.assertEqual(
            kernel_purity_findings(long_line), [f"Kernel line length {KERNEL_MAX_LINE + 17} > {KERNEL_MAX_LINE}"]
        )

        slot_import = {"referee/kernel/x.py": "from referee.slots.slot_01_ast_grep import run_checks\n"}
        self.assertEqual(
            kernel_purity_findings(slot_import), ["Kernel imports referee.slots.slot_01_ast_grep in referee/kernel/x.py"]
        )
        self.assertIn(
            "Non-stdlib import yaml in referee/kernel/x.py",
            kernel_purity_findings({"referee/kernel/x.py": "import yaml\n"}),
        )
        syntax = kernel_purity_findings({"referee/kernel/x.py": "def (:\n"})
        self.assertEqual(len(syntax), 1, msg=str(syntax))
        self.assertTrue(syntax[0].startswith("Kernel syntax error in referee/kernel/x.py"), msg=str(syntax))


class TestSlotCapsAndPairingGate(unittest.TestCase):
    def test_slot_caps_budget_sum_and_pairing(self) -> None:
        names = ("s0", "s1", "s2")
        self.assertEqual(slot_protocol_findings(_slots(3), CAPS, _paired(*names)), [])

        over_count = slot_protocol_findings(_slots(7), CAPS, _paired(*(f"s{i}" for i in range(7))))
        self.assertEqual(over_count, ["fast slots 7 exceed max_fast_slots 6"])
        over_gate = slot_protocol_findings(_slots(7, lane="gate"), CAPS, _paired(*(f"s{i}" for i in range(7))))
        self.assertEqual(over_gate, ["gate slots 7 exceed max_gate_slots 6"])

        wide = FAST_BUDGET_SUM_MAX // 2 + 1
        over_budget = slot_protocol_findings(_slots(3, budget_ms=wide), CAPS, _paired(*names))
        self.assertEqual(over_budget, [f"fast lane budget_ms sum {3 * wide} > {FAST_BUDGET_SUM_MAX}"])
        self.assertEqual(
            slot_protocol_findings(_slots(3, lane="gate", budget_ms=9000), CAPS, _paired(*names)), [],
            msg="gate-lane budgets sit outside the verify-fast SLO",
        )

        missing_test = slot_protocol_findings(_slots(3), CAPS, _paired("s0", "s2"))
        self.assertEqual(missing_test, ["Slot 01_s1 lacks paired referee/selftest/test_slot_s1.py"])

        no_probe = slot_protocol_findings([(rel, m, False) for rel, m, _ in _slots(3)], CAPS, _paired(*names))
        self.assertEqual(len(no_probe), 3, msg=str(no_probe))
        for rel, finding in zip((r for r, _, _ in _slots(3)), no_probe):
            self.assertEqual(finding, f"Slot {rel} does not expose probe_environment()")

        rest = _slots(3)[1:]
        bad_cases = {
            "referee/slots/slot_00_s0.py has no MANIFEST": (None, True),
            "referee/slots/slot_00_s0.py has an invalid MANIFEST (budget_ms must be a positive int)": (
                _manifest("00_s0", budget_ms=0),
                True,
            ),
            "referee/slots/slot_00_s0.py has an invalid MANIFEST (lane must be fast or gate)": (
                _manifest("00_s0", lane="slow"),
                True,
            ),
            "referee/slots/slot_00_s0.py has an invalid MANIFEST (slot_id must match slot_<NN>_<name>.py)": (
                _manifest("99_other"),
                True,
            ),
        }
        for expected, (manifest, has_probe) in bad_cases.items():
            with self.subTest(expected=expected):
                findings = slot_protocol_findings([("referee/slots/slot_00_s0.py", manifest, has_probe), *rest], CAPS, _paired(*names))
                self.assertIn(expected, findings, msg=str(findings))


class TestRulePairingGate(unittest.TestCase):
    def test_rule_test_pairing_and_ast_grep_test(self) -> None:
        rules = {"rules/a.yml": "id: a\n", "rules/b.yml": "id: b\n"}
        tests = {"rule_tests/a-test.yml": FIXTURE, "rule_tests/b-test.yml": FIXTURE}
        self.assertEqual(rule_pairing_findings(rules, tests), [])

        missing = rule_pairing_findings(rules, {"rule_tests/a-test.yml": FIXTURE})
        self.assertEqual(missing, ["Rule rules/b.yml lacks paired rule_tests/b-test.yml"])

        no_invalid = rule_pairing_findings(
            rules, {**tests, "rule_tests/a-test.yml": "id: a\nvalid:\n  - |\n    int a = 1;\ninvalid: []\n"}
        )
        self.assertEqual(no_invalid, ["Rule fixture a-test.yml has no invalid case for rule a"])
        no_valid = rule_pairing_findings(
            rules, {**tests, "rule_tests/a-test.yml": "id: a\nvalid: []\ninvalid:\n  - |\n    int a = 1;\n"}
        )
        self.assertEqual(no_valid, ["Rule fixture a-test.yml has no valid case for rule a"])

        orphan = rule_pairing_findings(rules, {**tests, "rule_tests/z-test.yml": FIXTURE})
        self.assertEqual(orphan, ["Orphan rule fixture rule_tests/z-test.yml has no rules/z.yml"])

        # Live repo: every rule id is paired and `ast-grep test` executes > 0 tests with 0 failures.
        res = run_meta_checks(REPO_ROOT, run_selftests=False)
        self.assertEqual(res["findings"], [], msg=str(res))
        self.assertTrue(res["ok"], msg=str(res))
        self.assertGreater(res["ast_grep_passed"], 0, msg=str(res))
        self.assertEqual(res["ast_grep_failed"], 0, msg=str(res))

        # A weakened fixture fails the gate end-to-end on a repo copy.
        with tempfile.TemporaryDirectory() as tmp:
            root = _copy(tmp)
            fixture_repo = REPO_ROOT / "fixtures" / "sample_repo"
            for item in ("rules", "rule_tests", "sgconfig.yml", "spec"):
                src = fixture_repo / item
                tgt = root / item
                if src.is_dir():
                    shutil.copytree(src, tgt, dirs_exist_ok=True, ignore=IGNORE)
                elif src.is_file():
                    shutil.copy2(src, tgt)
            fixture = root / "rule_tests" / "no-test-cpp-include-test.yml"
            fixture.write_text(fixture.read_text(encoding="utf-8").split("invalid:")[0] + "invalid: []\n", encoding="utf-8")
            weakened = run_meta_checks(root, run_selftests=False)
            self.assertFalse(weakened["ok"], msg=str(weakened))
            self.assertIn(
                "Rule fixture no-test-cpp-include-test.yml has no invalid case for rule no-test-cpp-include",
                weakened["findings"],
            )

    def test_meta_verifier_catches_live_kernel_slot_and_lock_tamper(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = _copy(tmp)
            self.assertTrue(run_meta_checks(root, run_selftests=False)["ok"])

            module = root / "referee" / "kernel" / "telemetry.py"
            module.write_text(module.read_text(encoding="utf-8") + "\n# orchestrated by cmake\n", encoding="utf-8")
            (root / "referee" / "selftest" / "test_slot_cmake_ninja.py").unlink()
            findings = run_meta_checks(root, run_selftests=False)["findings"]
            self.assertIn("Forbidden literal 'cmake' in referee/kernel/telemetry.py", findings, msg=str(findings))
            self.assertIn("Kernel lock mismatch: referee/kernel/telemetry.py", findings, msg=str(findings))
            self.assertIn("Slot 03_cmake_ninja lacks paired referee/selftest/test_slot_cmake_ninja.py", findings, msg=str(findings))


class TestMetaVerifierNonRecursive(unittest.TestCase):
    def test_meta_verifier_non_recursive_pass(self) -> None:
        with mock.patch.dict(os.environ, {NESTED_SELFTEST_ENV: "1"}):
            res = run_meta_checks(REPO_ROOT, run_selftests=False)
            self.assertTrue(res["ok"], msg=str(res))
            self.assertEqual(res["findings"], [])
            self.assertEqual(res["skipped"], 0)
            self.assertFalse(res["selftest_ran"], msg="run_selftests=False must never spawn the suite")
            self.assertGreater(res["ast_grep_passed"], 0)

            # Even an explicit request is suppressed while nested: the suite must never discover itself.
            guarded = run_meta_checks(REPO_ROOT, run_selftests=True)
            self.assertTrue(guarded["ok"], msg=str(guarded))
            self.assertFalse(guarded["selftest_ran"], msg="nested meta checks must not recurse into unittest discover")
            self.assertEqual(guarded["skipped"], 0)

        # Outside the nested guard the suite runs (sentinel-free: the real suite, counted by unittest).
        with mock.patch.dict(os.environ, {NESTED_SELFTEST_ENV: "0"}), mock.patch(
            "referee.verify_harness._run_selftest", return_value=(True, 7, 0, "Ran 7 tests")
        ):
            res = run_meta_checks(REPO_ROOT, run_selftests=True)
            self.assertTrue(res["selftest_ran"], msg=str(res))
            self.assertEqual((res["ran"], res["skipped"]), (7, 0))
            self.assertTrue(res["ok"], msg=str(res))
            failing = mock.patch("referee.verify_harness._run_selftest", return_value=(False, 7, 1, "Ran 7 tests\nskipped=1"))
            with failing:
                res = run_meta_checks(REPO_ROOT, run_selftests=True)
                self.assertFalse(res["ok"], msg="skipped=1 must fail the meta verdict")
                self.assertEqual(res["skipped"], 1)


class TestRelock(unittest.TestCase):
    def test_relock_refuses_without_kernel_override_and_rewrites_with_it(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = _copy(tmp)
            module = root / "referee" / "kernel" / "telemetry.py"
            module.write_text(module.read_text(encoding="utf-8") + "\n# relock probe\n", encoding="utf-8")
            self.assertTrue(guard.verify_lock(root, None), msg="lock must be out of sync before relock")

            refused = _relock(root)
            self.assertNotEqual(refused.returncode, 0, msg=refused.stdout + refused.stderr)
            self.assertIn("MDE_ALLOW_KERNEL_EDIT=1", refused.stdout)
            self.assertIn("refused", refused.stdout)
            self.assertTrue(guard.verify_lock(root, None), msg="a refused relock must not touch spec/kernel.lock")

            tier_b_only = _relock(root, MDE_ALLOW_PROTECTED_EDIT="1")
            self.assertNotEqual(tier_b_only.returncode, 0, msg="Tier-B override alone must not relock the kernel")

            allowed = _relock(root, MDE_ALLOW_KERNEL_EDIT="1")
            self.assertEqual(allowed.returncode, 0, msg=allowed.stdout + allowed.stderr)
            self.assertIn("[KERNEL-LOCK]", allowed.stdout)
            self.assertEqual(guard.verify_lock(root, None), [], msg="relock must pin every referee/kernel/*.py")
            lock_text = (root / "spec" / "kernel.lock").read_text(encoding="utf-8")
            self.assertIn("# referee Tier-A lock", lock_text)
            self.assertEqual(
                [ln.split("  ")[1] for ln in lock_text.splitlines() if not ln.startswith("#")],
                sorted(f"referee/kernel/{p.name}" for p in (root / "referee" / "kernel").glob("*.py")),
            )


if __name__ == "__main__":
    unittest.main()
