from __future__ import annotations

import json
import tempfile
import unittest
from pathlib import Path

from referee.calibrate import audit_slo, autopsy_trajectory, validate_canaries

REPO_ROOT = Path(__file__).resolve().parents[2]


class TestModeBCalibrator(unittest.TestCase):
    def test_slo_audit_flags_latency_and_skip_breach(self) -> None:
        slo_cfg = {
            "doctor_max_sec": 2.0,
            "verify_fast_max_sec": 10.0,
            "verify_fast_nocache_max_sec": 15.0,
            "max_stdout_lines": 50,
            "required_skip_count": 0,
            "slo_window_runs": 10,
        }
        with tempfile.TemporaryDirectory() as tmp:
            metrics = Path(tmp) / "metrics.jsonl"
            records = [
                # Intentionally failed TDD run — must be excluded from latency window.
                {
                    "mode": "verify-fast",
                    "no_cache": False,
                    "duration_sec": 99.0,
                    "stdout_lines": 10,
                    "passed": 0,
                    "failed": 1,
                    "skipped": 0,
                },
                # Passed cached run exceeding 10.0s budget and reporting skipped=1.
                {
                    "mode": "verify-fast",
                    "no_cache": False,
                    "duration_sec": 14.2,
                    "stdout_lines": 12,
                    "passed": 4,
                    "failed": 0,
                    "skipped": 1,
                },
            ]
            metrics.write_text("\n".join(json.dumps(r) for r in records) + "\n", encoding="utf-8")

            report = audit_slo(metrics, slo_cfg)
            self.assertFalse(report["ok"])
            joined = " ".join(report["breaches"])
            self.assertIn("duration", joined.lower())
            self.assertIn("skip", joined.lower())
            self.assertNotIn("99.0", joined)

    def test_autopsy_classifies_all_six_failure_buckets(self) -> None:
        events = [
            # 1. discovery_friction: 3 consecutive search commands
            {"kind": "exec", "cmd": "rg foo core/", "exit_code": 0, "stdout_bytes": 100, "stderr_bytes": 0, "ts": 1, "verdict": "", "attempt": 1},
            {"kind": "exec", "cmd": "find core -name '*.cpp'", "exit_code": 0, "stdout_bytes": 100, "stderr_bytes": 0, "ts": 2, "verdict": "", "attempt": 1},
            {"kind": "exec", "cmd": "fd mini_json", "exit_code": 0, "stdout_bytes": 100, "stderr_bytes": 0, "ts": 3, "verdict": "", "attempt": 1},
            # 2. observation_noise: failing command with stdout+stderr > 8192
            {"kind": "exec", "cmd": "clang++ core/a.cpp", "exit_code": 1, "stdout_bytes": 6000, "stderr_bytes": 4000, "ts": 4, "verdict": "", "attempt": 1},
            # 3. action_trap: 2 consecutive non-zero exits on same prefix
            {"kind": "exec", "cmd": "python3 -m missing_mod a", "exit_code": 2, "stdout_bytes": 50, "stderr_bytes": 50, "ts": 5, "verdict": "", "attempt": 1},
            {"kind": "exec", "cmd": "python3 -m missing_mod b", "exit_code": 2, "stdout_bytes": 50, "stderr_bytes": 50, "ts": 6, "verdict": "", "attempt": 1},
            # 4. verifier_gap
            {"kind": "verify", "cmd": "./verify-fast", "exit_code": 0, "stdout_bytes": 120, "stderr_bytes": 0, "ts": 7, "verdict": "local_pass_review_reject", "attempt": 1},
            # 5. state_leakage: same cmd alternates pass/fail with no intervening edit
            {"kind": "verify", "cmd": "./verify-fast --filter flaky", "exit_code": 0, "stdout_bytes": 80, "stderr_bytes": 0, "ts": 8, "verdict": "", "attempt": 1},
            {"kind": "verify", "cmd": "./verify-fast --filter flaky", "exit_code": 1, "stdout_bytes": 80, "stderr_bytes": 0, "ts": 9, "verdict": "", "attempt": 2},
            # Edit resets sequence before genuine_model_limit
            {"kind": "edit", "cmd": "edit core/src/version_probe.cpp", "exit_code": 0, "stdout_bytes": 0, "stderr_bytes": 0, "ts": 10, "verdict": "", "attempt": 1},
            # 6. genuine_model_limit: clean failing attempt
            {"kind": "verify", "cmd": "./verify-fast --filter core", "exit_code": 1, "stdout_bytes": 200, "stderr_bytes": 100, "ts": 11, "verdict": "", "attempt": 1},
        ]
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "traj.jsonl"
            path.write_text("\n".join(json.dumps(e) for e in events) + "\n", encoding="utf-8")
            report = autopsy_trajectory(path)

        buckets = report["buckets"]
        for key in (
            "discovery_friction",
            "observation_noise",
            "action_trap",
            "verifier_gap",
            "state_leakage",
            "genuine_model_limit",
        ):
            self.assertGreater(buckets.get(key, 0), 0, msg=f"Missing bucket {key}: {buckets}")
        self.assertTrue(report["top_remediations"], msg="Expected non-empty top_remediations")

    def test_autopsy_tolerates_corrupt_lines(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "corrupt.jsonl"
            lines = [
                json.dumps({"kind": "exec", "cmd": "rg foo", "exit_code": 0, "stdout_bytes": 10, "stderr_bytes": 0, "ts": 1, "verdict": "", "attempt": 1}),
                "{corrupt middle line",
                json.dumps({"kind": "verify", "cmd": "./verify-fast", "exit_code": 0, "stdout_bytes": 10, "stderr_bytes": 0, "ts": 2, "verdict": "local_pass_review_reject", "attempt": 1}),
                '{"kind":"verify","cmd":"trun',
            ]
            path.write_text("\n".join(lines) + "\n", encoding="utf-8")
            report = autopsy_trajectory(path)

        self.assertEqual(report["corrupt_lines_skipped"], 2)
        self.assertEqual(report["buckets"]["verifier_gap"], 1)

    def test_canary_validator_passes_seed_task(self) -> None:
        res = validate_canaries(REPO_ROOT / "fixtures" / "sample_repo")
        self.assertTrue(res["ok"], msg=f"canary validation failed: {res}")
        self.assertGreaterEqual(res["count"], 1)

    def test_slo_audit_rejects_null_bool_empty_missing_and_corrupt_metrics(self) -> None:
        slo_cfg = {
            "doctor_max_sec": 2.0,
            "verify_fast_max_sec": 10.0,
            "verify_fast_nocache_max_sec": 15.0,
            "max_stdout_lines": 50,
            "required_skip_count": 0,
            "slo_window_runs": 10,
        }
        with tempfile.TemporaryDirectory() as tmp:
            # 1. Missing metrics file
            missing = Path(tmp) / "missing.jsonl"
            rep_missing = audit_slo(missing, slo_cfg)
            self.assertFalse(rep_missing["ok"])
            self.assertEqual(rep_missing["checked_runs"], 0)

            # 2. Empty metrics file
            empty = Path(tmp) / "empty.jsonl"
            empty.write_text("", encoding="utf-8")
            rep_empty = audit_slo(empty, slo_cfg)
            self.assertFalse(rep_empty["ok"])
            self.assertEqual(rep_empty["checked_runs"], 0)

            # 3. Null failed & bool impersonating numeric
            null_metrics = Path(tmp) / "null.jsonl"
            null_metrics.write_text(
                "\n".join([
                    '{"mode":"verify-fast","failed":null}',
                    '{"mode":"verify-fast","failed":false,"duration_sec":0.1,"stdout_lines":5,"skipped":0}',
                    '{"mode":"verify-fast","failed":0,"duration_sec":true,"stdout_lines":5,"skipped":0}',
                ]) + "\n",
                encoding="utf-8",
            )
            rep_null = audit_slo(null_metrics, slo_cfg)
            self.assertFalse(rep_null["ok"])
            self.assertEqual(rep_null["checked_runs"], 0)
            self.assertEqual(rep_null["corrupt_lines_skipped"], 3)

            # 4. Valid run mixed with corrupt line must still fail SLO
            mixed = Path(tmp) / "mixed.jsonl"
            mixed.write_text(
                "\n".join([
                    '{"mode":"verify-fast","failed":null}',
                    '{"mode":"verify-fast","no_cache":false,"duration_sec":0.5,"stdout_lines":5,"passed":4,"failed":0,"skipped":0}',
                ]) + "\n",
                encoding="utf-8",
            )
            rep_mixed = audit_slo(mixed, slo_cfg)
            self.assertFalse(rep_mixed["ok"])
            self.assertEqual(rep_mixed["checked_runs"], 1)
            self.assertEqual(rep_mixed["corrupt_lines_skipped"], 1)

    def test_autopsy_skips_bad_field_types_without_crashing(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "bad_types.jsonl"
            lines = [
                '{"kind":"exec","cmd":"rg foo","exit_code":null,"stdout_bytes":10,"stderr_bytes":0}',
                '{"kind":"exec","cmd":"rg bar","exit_code":0,"stdout_bytes":true,"stderr_bytes":0}',
                '{"kind":"verify","cmd":"./verify-fast","exit_code":0,"stdout_bytes":10,"stderr_bytes":0,"verdict":"local_pass_review_reject"}',
            ]
            path.write_text("\n".join(lines) + "\n", encoding="utf-8")
            report = autopsy_trajectory(path)
            self.assertEqual(report["corrupt_lines_skipped"], 2)
            self.assertEqual(report["buckets"]["verifier_gap"], 1)


if __name__ == "__main__":
    unittest.main()
