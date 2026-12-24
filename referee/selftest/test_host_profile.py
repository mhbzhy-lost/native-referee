"""Tests for --host-profile linux-ci, darwin fail-closed, CI override rejection, and project overrides."""
from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from referee import verify_gate
from referee.kernel import contracts, distiller, guard
from referee.slots import slot_02_header_and_docs as slot_02
from referee.slots import slot_03_cmake_ninja as slot_03
from referee.slots import slot_04_host_facades as slot_04


def _init_git_repo(root: Path) -> None:
    subprocess.run(["git", "init", "-b", "main"], cwd=root, check=True, capture_output=True)
    subprocess.run(["git", "config", "user.email", "test@example.com"], cwd=root, check=True)
    subprocess.run(["git", "config", "user.name", "Test"], cwd=root, check=True)


def _write_minimal_repo(root: Path, *, abi_macro: str = "MDE_ABI_VERSION", compat_dir: str = "compat/src") -> None:
    (root / "spec").mkdir(parents=True, exist_ok=True)
    (root / "spec" / "architecture.json").write_text(
        json.dumps(
            {
                "baseline_ref": "main",
                "protected_globs": ["spec/**", "harness/**"],
                "skip_markers": ["DISABLED_"],
                "test_source_suffixes": [".cpp"],
                "assertion_regex": r"\bMDE_CHECK\s*\(",
                "strip_comments_regex": r"//[^\n]*",
                "core_max_loc": 800,
                "compat_max_loc": 20,
                "adapter_max_loc": 200,
                "agents_max_lines": 75,
                "project": {
                    "public_header_dir": "include/mde",
                    "api_header": "include/mde/mde_c_api.h",
                    "abi_version_macro": abi_macro,
                    "compat_src_dir": compat_dir,
                    "tag_prefix": "mde-",
                    "facades": {"ios": True, "android": True, "harmony": True},
                },
            }
        ),
        encoding="utf-8",
    )
    (root / "spec" / "dependencies.json").write_text(
        json.dumps({"cxx_standard": "c++20", "python_min": "3.11", "abi_version": 2, "platforms": ["ios", "android", "harmony"]}),
        encoding="utf-8",
    )
    (root / "referee" / "kernel").mkdir(parents=True, exist_ok=True)
    (root / "spec" / "kernel.lock").write_text("# lock\n", encoding="utf-8")


class HostProfileTests(unittest.TestCase):
    def test_linux_ci_rejected_on_darwin_in_anti_cheat(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _init_git_repo(root)
            _write_minimal_repo(root)
            subprocess.run(["git", "add", "."], cwd=root, check=True)
            subprocess.run(["git", "commit", "-m", "init"], cwd=root, check=True, capture_output=True)
            with mock.patch.object(sys, "platform", "darwin"):
                verdict, _ref, _mb, _arch = verify_gate.anti_cheat(root, "HEAD", host_profile="linux-ci")
            self.assertFalse(verdict.ok)
            self.assertTrue(any("linux-ci" in v and "darwin" in v for v in verdict.violations), verdict.violations)
            self.assertTrue(any(ln.startswith("[ANTI-CHEAT]") for ln in verdict.lines()))

    def test_ci_env_rejects_override(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _init_git_repo(root)
            _write_minimal_repo(root)
            subprocess.run(["git", "add", "."], cwd=root, check=True)
            subprocess.run(["git", "commit", "-m", "init"], cwd=root, check=True, capture_output=True)
            # Modify a protected file
            (root / "spec" / "dependencies.json").write_text(
                json.dumps({"cxx_standard": "c++20", "python_min": "3.11", "abi_version": 3, "platforms": ["ios"]}),
                encoding="utf-8",
            )
            with mock.patch.dict(os.environ, {"CI": "true", "MDE_ALLOW_PROTECTED_EDIT": "1", "MDE_ALLOW_KERNEL_EDIT": "1"}):
                verdict, _ref, _mb, _arch = verify_gate.anti_cheat(root, "HEAD")
            self.assertFalse(verdict.ok)
            self.assertFalse(verdict.override_active)
            self.assertTrue(any("spec/dependencies.json" in v for v in verdict.violations), verdict.violations)

    def test_partition_by_profile_pure(self) -> None:
        active, deferred = slot_03.partition_by_profile(
            ["core_chassis_test", "ios_engine_test", "android_jni_test"],
            "linux-ci",
            "linux",
        )
        self.assertEqual(active, ["core_chassis_test", "android_jni_test"])
        self.assertEqual(deferred, ["ios_engine_test"])
        with self.assertRaises(ValueError):
            slot_03.partition_by_profile(["core_chassis_test", "ios_engine_test"], "linux-ci", "darwin")

    def test_doctor_defers_ios_probes_under_linux_ci(self) -> None:
        def fake_which(name: str) -> str | None:
            return None if name == "swiftc" else f"/usr/bin/{name}"

        fake_proc = subprocess.CompletedProcess([], 0, stdout="openjdk version \"17.0.2\"\n", stderr="")
        with mock.patch.object(slot_04.shutil, "which", side_effect=fake_which), \
             mock.patch.object(slot_04.subprocess, "run", return_value=fake_proc):
            probes = slot_04.probe_environment(host_profile="linux-ci")
        swift_probes = [p for p in probes if p.name == "swiftc"]
        self.assertTrue(all(p.ok for p in probes), probes)
        self.assertTrue(all("deferred" in p.detail.lower() for p in swift_probes) or len(swift_probes) == 0, swift_probes)

    def test_slot02_runtime_project_overrides(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _write_minimal_repo(root, abi_macro="DEMO_ABI_VERSION", compat_dir="custom_compat/src")
            (root / "include" / "mde").mkdir(parents=True)
            (root / "include" / "mde" / "mde_c_api.h").write_text(
                "#ifndef DEMO_C_API_H\n#define DEMO_C_API_H\n#define DEMO_ABI_VERSION 99\n#endif\n",
                encoding="utf-8",
            )
            (root / "custom_compat" / "src").mkdir(parents=True)
            (root / "custom_compat" / "src" / "big.cpp").write_text("int x = 0;\n" * 25, encoding="utf-8")
            (root / "AGENTS.md").write_text("# Agents\n", encoding="utf-8")
            (root / "CLAUDE.md").write_text("See AGENTS.md\n", encoding="utf-8")
            ctx = contracts.ChangeContext(root, "HEAD", None, set(), set(), "abc123")
            violations = slot_02.run_checks(ctx)
            rules = [v.rule for v in violations]
            self.assertIn("abi_version_mismatch", rules, violations)
            self.assertIn("compat_loc", rules, violations)

    def test_linux_ci_forces_asan_detect_leaks_zero(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            test = slot_03._Test(name="core_smoke_test", command=[sys.executable, "-c", "print('ok')"])
            captured_env: dict[str, str] = {}

            def fake_run(cmd: list[str], cwd: Path, env: dict[str, str]) -> subprocess.CompletedProcess:
                captured_env.update(env)
                return subprocess.CompletedProcess(cmd, 0, stdout="[MDE_TEST_STATS] vectors_run=1 checks_run=1\n", stderr="")

            with mock.patch.dict(os.environ, {"ASAN_OPTIONS": "detect_leaks=1"}), \
                 mock.patch.object(slot_03, "_run", side_effect=fake_run):
                slot_03._run_test(test, cached=False, root=root)
            self.assertIn("detect_leaks=0", captured_env.get("ASAN_OPTIONS", ""))

    def test_distiller_reports_deferred_separately(self) -> None:
        results = [
            contracts.TargetResult("core_ok", True, False, 0, 0.1, "", ""),
            contracts.TargetResult("ios_deferred", True, False, 0, 0.0, "", "", deferred=True),
        ]
        out = distiller.distill_output(results, [], Path("/tmp/raw.log"), header_tag="VERIFY-GATE")
        self.assertIn("targets=1/1", out)
        self.assertIn("deferred=1", out)
        self.assertIn("[DEFERRED] ios_deferred", out)


if __name__ == "__main__":
    unittest.main()
