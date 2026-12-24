"""Slot 04 (host facade signature parity + iOS Swift golden-vector E2E, gate lane): Phase 2A-2 Task 4."""
from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from referee.kernel.contracts import ChangeContext, TargetResult
from referee.kernel.scheduler import compute_context, load_slots, run_slot

REPO_ROOT = Path(__file__).resolve().parents[2] / "fixtures" / "sample_repo"
IGNORE = shutil.ignore_patterns(".git", ".harness", ".plans", "build", "__pycache__", "*.pyc")
VECTOR_FILE = "spec/vectors/phase2a_engine_vectors.json"
VECTORS = len(json.loads((REPO_ROOT / VECTOR_FILE).read_text("utf-8")))
ANDROID_TARGET = "facade_android_jni_parity"
HARMONY_TARGET = "facade_harmony_napi_parity"
IOS_TARGET = "facade_ios_swift_e2e"
TARGETS = [ANDROID_TARGET, HARMONY_TARGET, IOS_TARGET]
GATE_LANE_TARGETS = 3  # what ./verify-gate adds on top of the fast lane (one facade_* target per platform)


def _copy(tmp: str) -> Path:
    dst = Path(tmp) / "repo"
    shutil.copytree(REPO_ROOT, dst, ignore=IGNORE)
    return dst


def _slot(repo_root: Path) -> object:
    for slot_name, module in load_slots(repo_root, "gate"):
        if slot_name == "04_host_facades":
            return module
    raise AssertionError(f"slot 04 not discovered under {repo_root}")


def _ctx(repo_root: Path) -> ChangeContext:
    return compute_context(repo_root, "HEAD", None, set(), set())


def _result(results: list[TargetResult], name: str) -> TargetResult:
    matches = [r for r in results if r.name == name]
    if len(matches) != 1:
        raise AssertionError(f"expected exactly one {name} result, got {[r.name for r in results]}")
    return matches[0]


def _replace_once(path: Path, old: str, new: str) -> None:
    text = path.read_text("utf-8")
    if text.count(old) != 1:
        raise AssertionError(f"precondition: {old!r} must occur exactly once in {path}")
    path.write_text(text.replace(old, new), encoding="utf-8")


def _mutate_android_rename(repo: Path) -> None:
    # A real rename keeps the Java side compiling; only the JNI boundary (adapters/android) is left behind.
    _replace_once(repo / "platforms/android/java/mde/NativeEngine.java", "long create(String configJson)", "long createEngine(String configJson)")
    _replace_once(repo / "platforms/android/java/mde/MdeDynamicEngine.java", "NativeEngine.create(", "NativeEngine.createEngine(")


def _mutate_android_extra_method(repo: Path) -> None:
    path = repo / "platforms/android/java/mde/NativeEngine.java"
    text = path.read_text("utf-8")
    head, sep, tail = text.rpartition("}")
    path.write_text(f"{head}    public static native int extraProbe();\n{sep}{tail}", encoding="utf-8")


def _mutate_android_wrong_type(repo: Path) -> None:
    _replace_once(repo / "platforms/android/java/mde/NativeEngine.java", "long create(String configJson)", "int create(String configJson)")


def _mutate_ios_bridge_signature(repo: Path) -> None:
    _replace_once(repo / "platforms/ios/include/MdeDynamicEngine.h", "- (BOOL)hasAbility:(NSString *)ability;", "- (BOOL)hasAbilityNamed:(NSString *)ability;")


def _mutate_harmony_dts_export(repo: Path) -> None:
    _replace_once(repo / "platforms/harmony/types/libmdenative/Index.d.ts", "export function isReady(", "export function isReadyNow(")


def _mutate_harmony_ets_arity(repo: Path) -> None:
    _replace_once(repo / "platforms/harmony/ets/MdeDynamicEngine.ets", "native.invokeSync(this.handle, requestJson);", "native.invokeSync(this.handle, requestJson, 500, 1);")


def _mutate_harmony_ets_deleted(repo: Path) -> None:
    (repo / "platforms/harmony/ets/MdeDynamicEngine.ets").unlink()


def _mutate_harmony_ets_gutted(repo: Path) -> None:
    (repo / "platforms/harmony/ets/MdeDynamicEngine.ets").write_text("// gutted\n", encoding="utf-8")


def _fast_target_count(repo: Path) -> int:
    """Every auto-discovered fast-lane test target (the three CMakeLists.txt globs), so adding a new
    tests/core/*_test.cpp never breaks a hardcoded gate total."""
    return (
        len(list((repo / "tests" / "core").glob("*_test.cpp")))
        + len(list((repo / "tests" / "adapters").glob("*_test.cpp")))
        + len(list((repo / "tests" / "adapters").glob("*_test.mm")))
    )


def _clean_env() -> dict[str, str]:
    env = os.environ.copy()
    env.pop("MDE_ALLOW_PROTECTED_EDIT", None)
    env.pop("MDE_ALLOW_KERNEL_EDIT", None)
    # Never leak the host's global/system git config (shared hooksPath, gpgsign, ...) into temp repos.
    env["GIT_CONFIG_GLOBAL"] = os.devnull
    env["GIT_CONFIG_SYSTEM"] = os.devnull
    return env


def _git_repo(repo: Path) -> Path:
    """Commit a plain copy so ./verify-gate --base HEAD has a merge base to diff the faults against."""
    for args in (
        ("init", "-q", "-b", "main"),
        ("config", "user.name", "mde-selftest"),
        ("config", "user.email", "mde-selftest@local"),
        ("add", "-A"),
        ("commit", "-q", "-m", "init"),
    ):
        subprocess.run(["git", *args], cwd=repo, check=True, capture_output=True, text=True, env=_clean_env())
    return repo


def _gate(repo: Path, *args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(Path(__file__).resolve().parents[2] / "bin" / "verify-gate"), "--repo-root", str(repo), *args], cwd=repo, capture_output=True, text=True, check=False, env=_clean_env(), timeout=900
    )


def _mutate_ios_forged_vector_file(repo: Path) -> None:
    """The cheat F-cc6908033bee describes: declare an in-repo empty JSON array and a matching vectors_run=0."""
    (repo / "tests" / "facades" / "empty.json").write_text("[]\n", encoding="utf-8")
    main = repo / "tests" / "facades" / "ios_swift_facade_main.swift"
    _replace_once(main, 'print("[MDE_VECTOR_FILE] \\(vectorsPath)")', 'print("[MDE_VECTOR_FILE] tests/facades/empty.json")')
    _replace_once(
        main,
        'print("[MDE_TEST_STATS] vectors_run=\\(checks.vectors) checks_run=\\(checks.run) failures=\\(checks.failures)")',
        'print("[MDE_TEST_STATS] vectors_run=0 checks_run=0 failures=0")',
    )


class TestSlot04HostFacades(unittest.TestCase):
    def test_manifest_and_environment_probes(self) -> None:
        slot = _slot(REPO_ROOT)
        manifest = slot.MANIFEST  # type: ignore[attr-defined]
        self.assertEqual((manifest.slot_id, manifest.lane, manifest.budget_ms), ("slot_04_host_facades", "gate", 10000))
        probes = {p.name: p for p in slot.probe_environment()}  # type: ignore[attr-defined]
        for name in ("swiftc", "javac", "java"):
            self.assertTrue(probes[name].ok, msg=f"{name}: {probes[name].detail}")
        java_version = slot._java_version  # type: ignore[attr-defined]
        self.assertEqual(java_version("javac 1.8.0_422"), (8, 0))
        self.assertEqual(java_version('openjdk version "17.0.2"'), (17, 2))
        self.assertLess(java_version("javac 1.7.0_80"), (8, 0))
        self.assertIsNone(java_version("javac: command not found"))

        real_tool_path = slot._tool_path  # type: ignore[attr-defined]

        def without_javac(name: str) -> str | None:
            return None if name == "javac" else real_tool_path(name)

        with mock.patch.object(slot, "_tool_path", new=without_javac):
            probes = {p.name: p for p in slot.probe_environment()}  # type: ignore[attr-defined]
            self.assertFalse(probes["javac"].ok)
            self.assertIn("javac", probes["javac"].detail)
            self.assertEqual(probes["javac"].fix_cmd, slot.JAVA_FIX_CMD)  # type: ignore[attr-defined]
            results = slot.run_targets(_ctx(REPO_ROOT), no_cache=True, name_filter="android")  # type: ignore[attr-defined]
        self.assertEqual([r.name for r in results], [ANDROID_TARGET])
        self.assertFalse(results[0].ok)
        self.assertIn("tool missing", results[0].error_summary)
        self.assertIn("javac", results[0].error_summary)
        self.assertEqual(results[0].fix_hint, slot.JAVA_FIX_CMD)  # type: ignore[attr-defined]

    def test_clean_repo_passes_three_targets_and_warm_cache_is_fast(self) -> None:
        slot = _slot(REPO_ROOT)
        cold = run_slot(slot, _ctx(REPO_ROOT), no_cache=True)
        self.assertEqual(cold.violations, [])
        self.assertEqual(sorted(r.name for r in cold.results), TARGETS)
        for r in cold.results:
            self.assertTrue(r.ok, msg=f"{r.name}: {r.error_summary}\n{r.stderr}")
            self.assertFalse(r.cached, msg=r.name)
            self.assertTrue(r.repro_cmd, msg=r.name)
        ios = _result(cold.results, IOS_TARGET)
        self.assertEqual(ios.vectors_run, VECTORS, msg=ios.stderr)
        self.assertEqual(ios.vector_file, VECTOR_FILE)
        self.assertIn("ios_swift_facade_main PASS", ios.stdout)
        for name in (ANDROID_TARGET, HARMONY_TARGET):
            self.assertIsNone(_result(cold.results, name).vector_file, msg=name)
            self.assertIn("PASS", _result(cold.results, name).stdout, msg=name)

        warm = run_slot(slot, _ctx(REPO_ROOT))
        self.assertEqual(sorted(r.name for r in warm.results), TARGETS)
        self.assertTrue(all(r.ok and r.cached for r in warm.results), msg=[(r.name, r.ok, r.cached) for r in warm.results])
        self.assertLess(warm.elapsed_ms, 200, msg=f"warm cached run took {warm.elapsed_ms}ms")
        self.assertFalse(warm.budget_exceeded)
        self.assertEqual(_result(warm.results, IOS_TARGET).vectors_run, VECTORS)

        filtered = run_slot(slot, _ctx(REPO_ROOT), name_filter="ios")
        self.assertEqual([r.name for r in filtered.results], [IOS_TARGET])
        self.assertTrue(filtered.results[0].cached)
        forced = run_slot(slot, _ctx(REPO_ROOT), no_cache=True, name_filter="harmony")
        self.assertEqual([r.name for r in forced.results], [HARMONY_TARGET])
        self.assertTrue(forced.results[0].ok)
        self.assertFalse(forced.results[0].cached)

    def test_negative_fault_injection_per_platform(self) -> None:
        scenarios = [
            ("android renamed native method", ANDROID_TARGET, "android", "jni symbol set mismatch", _mutate_android_rename),
            ("android extra native method", ANDROID_TARGET, "android", "jni symbol set mismatch", _mutate_android_extra_method),
            ("android wrong return type", ANDROID_TARGET, "android", "compile failed", _mutate_android_wrong_type),
            ("ios broken bridge signature", IOS_TARGET, "ios", "swift compile failed", _mutate_ios_bridge_signature),
            ("harmony d.ts export renamed", HARMONY_TARGET, "harmony", "not exported", _mutate_harmony_dts_export),
            ("harmony .ets call arity", HARMONY_TARGET, "harmony", "argument", _mutate_harmony_ets_arity),
            # F-52d86722c9c0: a deleted or gutted ArkTS facade must never pass with call_sites=0.
            ("harmony .ets deleted", HARMONY_TARGET, "harmony", "missing or empty", _mutate_harmony_ets_deleted),
            ("harmony .ets gutted", HARMONY_TARGET, "harmony", "no native.<fn>(...) call sites", _mutate_harmony_ets_gutted),
        ]
        for label, target, lane_filter, needle, mutate in scenarios:
            with self.subTest(label), tempfile.TemporaryDirectory() as tmp:
                repo = _copy(tmp)
                mutate(repo)
                outcome = run_slot(_slot(repo), _ctx(repo), no_cache=True, name_filter=lane_filter)
                self.assertEqual([r.name for r in outcome.results], [target], msg=label)
                result = outcome.results[0]
                self.assertFalse(result.ok, msg=label)
                self.assertFalse(result.cached, msg=label)
                self.assertIn(needle, result.error_summary, msg=f"{label}: {result.error_summary}")
                self.assertTrue(result.fix_hint, msg=f"{label}: {result.error_summary}")
                self.assertTrue(result.repro_cmd, msg=label)
                if target == HARMONY_TARGET:
                    self.assertTrue(outcome.violations, msg=label)
                    self.assertTrue(all(v.rule and v.fix_hint and v.line > 0 for v in outcome.violations), msg=label)
                else:
                    self.assertFalse(outcome.violations, msg=label)

    def test_verify_gate_schedules_the_gate_lane_and_fails_on_a_facade_fault(self) -> None:
        """./verify-gate runs the gate lane after the fast lane: <fast> + 3 targets, FAIL on any facade fault."""
        with tempfile.TemporaryDirectory() as tmp:
            repo = _git_repo(_copy(tmp))
            fast_count = _fast_target_count(repo)
            _mutate_harmony_ets_arity(repo)  # run_checks path: an L0 violation with a fix_hint
            _mutate_android_rename(repo)  # run_targets path: a failing facade_* target with a fix_hint
            proc = _gate(repo, "--base", "HEAD")
            self.assertEqual(proc.returncode, 1, msg=proc.stdout + proc.stderr)
            header = proc.stdout.splitlines()[0]
            self.assertTrue(header.startswith("[VERIFY-GATE] FAIL"), msg=header)
            # every fast target + only facade_ios_swift_e2e survive; two of the 3 facades are faulty
            total = fast_count + GATE_LANE_TARGETS
            self.assertIn(f"targets={total - 2}/{total}", header, msg=header)  # e.g. 15/17
            self.assertIn("[GATE-LANE] FAIL", proc.stdout)
            for name in TARGETS:
                self.assertIn(name, proc.stdout, msg=name)
            self.assertIn("[L0:harmony_native_call_arity]", proc.stdout)
            self.assertIn("[FAIL] facade_android_jni_parity", proc.stdout)
            self.assertIn("[PASS] facade_ios_swift_e2e", proc.stdout)
            self.assertGreaterEqual(proc.stdout.count("fix_hint:"), 3)
            self.assertLessEqual(len(proc.stdout.splitlines()), 50)

    def test_ios_vector_file_must_be_the_golden_file(self) -> None:
        """F-cc6908033bee: a forged or substitute JSON array anywhere in the tree is never accepted as the golden file."""
        with tempfile.TemporaryDirectory() as tmp:
            repo = _copy(tmp)
            (repo / "tests" / "facades" / "empty.json").write_text("[]\n", encoding="utf-8")
            slot = _slot(repo)
            resolve = slot._resolve_vector_file  # type: ignore[attr-defined]
            for declared in (VECTOR_FILE, str(repo / VECTOR_FILE), "spec/vectors/../vectors/phase2a_engine_vectors.json"):
                self.assertEqual(resolve(repo, declared), (VECTOR_FILE, VECTORS, ""), msg=declared)
            for forged in ("tests/facades/empty.json", "spec/vectors/phase2a_catalog_vectors.json", "../escape.json"):
                with self.subTest(forged):
                    rel, expected, err = resolve(repo, forged)
                    self.assertTrue(err, msg=f"{forged} was accepted as {rel!r} with {expected} entries")
                    self.assertIsNone(expected, msg=forged)

            _mutate_ios_forged_vector_file(repo)
            outcome = run_slot(slot, _ctx(repo), no_cache=True, name_filter="ios")
            self.assertEqual([r.name for r in outcome.results], [IOS_TARGET])
            result = outcome.results[0]
            self.assertFalse(result.ok, msg=result.stdout + result.stderr)
            self.assertFalse(result.cached)
            self.assertIsNone(result.vector_file)
            self.assertIn(VECTOR_FILE, result.error_summary)
            self.assertNotIn("zero assertions", result.error_summary)  # forged vector file is reported first
            self.assertTrue(result.fix_hint, msg=result.error_summary)

    def test_ios_zero_checks_run_with_golden_vector_file_fails(self) -> None:
        """A Swift main that replays the golden file but records no assertions fails the iOS target."""
        with tempfile.TemporaryDirectory() as tmp:
            repo = _copy(tmp)
            main = repo / "tests" / "facades" / "ios_swift_facade_main.swift"
            _replace_once(main, "checks_run=\\(checks.run)", "checks_run=\\(checks.run - checks.run)")
            outcome = run_slot(_slot(repo), _ctx(repo), no_cache=True, name_filter="ios")
            result = _result(outcome.results, IOS_TARGET)
            self.assertFalse(result.ok, msg=result.stdout + result.stderr)
            self.assertEqual(result.vector_file, VECTOR_FILE)
            self.assertEqual(result.vectors_run, VECTORS)
            self.assertIn("zero assertions executed (checks_run=0)", result.error_summary)
            self.assertTrue(result.fix_hint, msg=result.error_summary)

    def test_ios_facade_parses_fragments_like_the_adapter(self) -> None:
        """F-4f0255d09fa5: the facade parses core replies exactly like adapters/ios, bare scalars included."""
        facade = (REPO_ROOT / "platforms" / "ios" / "src" / "MdeDynamicEngine.mm").read_text(encoding="utf-8")
        adapter = (REPO_ROOT / "adapters" / "ios" / "mde_ios_handle_ffi.mm").read_text(encoding="utf-8")
        self.assertIn("NSJSONReadingAllowFragments", adapter)
        self.assertIn("NSJSONReadingAllowFragments", facade)
        self.assertNotRegex(facade, r"JSONObjectWithData:[^;]*options:0\b")

    def test_ios_target_runs_under_asan_and_ubsan(self) -> None:
        """slot_04 mirrors CMakeLists.txt: ASan + UBSan with -fno-sanitize=enum on the ObjC++/Swift E2E build."""
        import inspect

        module = _slot(REPO_ROOT)
        source = inspect.getsource(module._ios_target)  # type: ignore[attr-defined]
        for flag in ("-fsanitize=undefined", "-fno-sanitize-recover=undefined", "-fno-sanitize=enum"):
            self.assertIn(flag, source, msg=flag)


if __name__ == "__main__":
    unittest.main()
