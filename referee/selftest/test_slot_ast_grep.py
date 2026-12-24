"""Slot 01 (ast-grep rule engine): rule-test gate, injection detection, budget and missing-tool probe (Referee v4 Task 2)."""
from __future__ import annotations

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from referee.kernel.contracts import SlotManifest, Violation
from referee.kernel.scheduler import compute_context, load_slots, run_slot

REPO_ROOT = Path(__file__).resolve().parents[2] / "fixtures" / "sample_repo"
IGNORE = shutil.ignore_patterns(".git", ".harness", ".plans", "build", "__pycache__", "*.pyc")
AST_GREP_TEST = ["ast-grep", "test", "--config", "sgconfig.yml", "--skip-snapshot-tests"]


def _copy(tmp: str) -> Path:
    dst = Path(tmp) / "repo"
    shutil.copytree(REPO_ROOT, dst, ignore=IGNORE)
    return dst


def _slot(repo_root: Path, name: str) -> object:
    for slot_name, module in load_slots(repo_root, "fast"):
        if slot_name == name:
            return module
    raise AssertionError(f"slot {name} not discovered under {repo_root}")


def _checks(repo_root: Path, name: str) -> list[Violation]:
    outcome = run_slot(_slot(repo_root, name), compute_context(repo_root, "HEAD", None, set(), set()))
    return outcome.violations


def _prepend(path: Path, text: str) -> None:
    path.write_text(text + path.read_text(encoding="utf-8"), encoding="utf-8")


class TestAstGrepRuleTestGate(unittest.TestCase):
    def test_ast_grep_test_passes_with_positive_test_count(self) -> None:
        proc = subprocess.run(AST_GREP_TEST, cwd=REPO_ROOT, capture_output=True, text=True, check=False)
        out = proc.stdout + proc.stderr
        self.assertEqual(proc.returncode, 0, msg=out)
        summary = re.search(r"(\d+) passed; (\d+) failed", out)
        self.assertIsNotNone(summary, msg=out)
        self.assertGreater(int(summary.group(1)), 0, msg="ast-grep test must execute > 0 rule tests")
        self.assertEqual(int(summary.group(2)), 0, msg=out)

    def test_sgconfig_resolves_rules_tests_and_language_globs_from_repo_root(self) -> None:
        text = (REPO_ROOT / "sgconfig.yml").read_text(encoding="utf-8")
        for needle in ("rules", "rule_tests", '"*.mm"', '"*.h"'):
            self.assertIn(needle, text)
        for rule in sorted((REPO_ROOT / "rules").glob("*.yml")):
            paired = REPO_ROOT / "rule_tests" / f"{rule.stem}-test.yml"
            self.assertTrue(paired.is_file(), msg=f"{rule.name} lacks paired fixture {paired.name}")
            body = rule.read_text(encoding="utf-8")
            self.assertIn("severity: error", body, msg=f"{rule.name} must be severity: error")
            self.assertRegex(body, r"\nnote: \S+", msg=f"{rule.name} must carry a non-empty note (fix_hint)")
            self.assertIn("id: " + rule.stem, body, msg=f"{rule.name} id must match its file name")


class TestSlot01AstGrep(unittest.TestCase):
    def test_manifest_is_fast_lane_with_1500ms_budget(self) -> None:
        manifest: SlotManifest = _slot(REPO_ROOT, "01_ast_grep").MANIFEST  # type: ignore[attr-defined]
        self.assertEqual(
            (manifest.slot_id, manifest.lane, manifest.budget_ms),
            ("slot_01_ast_grep", "fast", 1500),
        )

    def test_ast_grep_catches_objcpp_mm_and_cpp_and_import(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = _copy(tmp)
            ios = repo / "adapters" / "ios" / "mde_ios_ffi.mm"
            _prepend(
                ios,
                '#import <mutex>\nstatic void ios_lock(NSString* req) { std::mutex m; '
                '[NSString stringWithFormat:@"%@", req]; }\n',
            )
            _prepend(
                repo / "adapters" / "android" / "mde_android_jni.cpp",
                "jstring mde_android_new(JNIEnv* env, jobject o, const char* s) { return env->NewStringUTF(s); }\n",
            )
            _prepend(repo / "tests" / "core" / "core_chassis_test.cpp", '#include "../../core/src/x.cpp"\n')
            _prepend(
                repo / "adapters" / "ios" / "mde_ios_ffi.mm",
                "static int32_t raw_call(mde_engine_t* engine, const char* req) { uint32_t s = 0; "
                "return mde_engine_invoke_sync(engine, req, 1, 0, &s, nullptr); }\n"
                "static uint64_t handle_call(uint64_t h) { return mde_engine_handle_invoke_sync(h, 1, 0, nullptr, 0); }\n",
            )
            _prepend(
                repo / "platforms" / "ios" / "src" / "MdeDynamicEngine.mm",
                "static bool raw_get(uint64_t h) { return mde_engine_handle_get(h) != nullptr; }\n",
            )

            violations = _checks(repo, "01_ast_grep")
            hits = {(v.rule, v.file, v.line) for v in violations}
            self.assertIn(("no-adapter-raw-engine", "adapters/ios/mde_ios_ffi.mm", 1), hits)  # mde_engine_t* as identifier
            self.assertNotIn(("no-adapter-raw-engine", "adapters/ios/mde_ios_ffi.mm", 2), hits, msg="mde_engine_handle_* must stay allowed")
            self.assertIn(("no-adapter-raw-engine", "platforms/ios/src/MdeDynamicEngine.mm", 1), hits)  # mde_engine_handle_get
            self.assertIn(("no-adapter-concurrency", "adapters/ios/mde_ios_ffi.mm", 3), hits)  # #import <mutex>
            self.assertIn(("no-adapter-concurrency", "adapters/ios/mde_ios_ffi.mm", 4), hits)  # std::mutex in [obj msg:]
            self.assertIn(("no-jni-modified-utf8", "adapters/android/mde_android_jni.cpp", 1), hits)
            self.assertIn(("no-test-cpp-include", "tests/core/core_chassis_test.cpp", 1), hits)
            self.assertEqual(
                {v.rule for v in violations},
                {"no-adapter-concurrency", "no-jni-modified-utf8", "no-test-cpp-include", "no-adapter-raw-engine"},
            )
            for v in violations:
                self.assertTrue(v.message, msg=f"{v.rule} lacks message")
                self.assertTrue(v.fix_hint, msg=f"{v.rule} lacks fix_hint")

    def test_clean_repo_passes_within_budget(self) -> None:
        outcome = run_slot(_slot(REPO_ROOT, "01_ast_grep"), compute_context(REPO_ROOT, "HEAD", None, set(), set()))
        self.assertEqual(outcome.violations, [])
        self.assertLessEqual(outcome.elapsed_ms, 1500, msg=f"slot 01 took {outcome.elapsed_ms}ms")
        self.assertFalse(outcome.budget_exceeded)

    def test_missing_ast_grep_probe_returns_fix_cmd(self) -> None:
        module = _slot(REPO_ROOT, "01_ast_grep")
        with mock.patch.object(shutil, "which", return_value=None):
            probes = module.probe_environment()  # type: ignore[attr-defined]
            self.assertEqual(len(probes), 1)
            self.assertEqual(probes[0].name, "ast-grep")
            self.assertFalse(probes[0].ok)
            self.assertEqual(probes[0].fix_cmd, "brew install ast-grep")
            # A missing tool is a reported failure, never a silent pass.
            violations = module.run_checks(compute_context(REPO_ROOT, "HEAD", None, set(), set()))  # type: ignore[attr-defined]
        self.assertEqual(len(violations), 1)
        self.assertTrue(violations[0].fix_hint)
        self.assertIn("ast-grep", violations[0].message)


if __name__ == "__main__":
    unittest.main()
