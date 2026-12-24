"""Slot 02 (header / docs / skill-link sensor): v3 L0 parity with non-empty fix_hints (Referee v4 Task 2)."""
from __future__ import annotations

import json
import shutil
import tempfile
import unittest
from pathlib import Path

from referee.kernel.contracts import SlotManifest, Violation
from referee.kernel.scheduler import compute_context, load_slots, run_slot

REPO_ROOT = Path(__file__).resolve().parents[2] / "fixtures" / "sample_repo"
IGNORE = shutil.ignore_patterns(".git", ".harness", ".plans", "build", "__pycache__", "*.pyc")
API_HEADER = "include/mde/mde_c_api.h"


def _copy(tmp: str) -> Path:
    dst = Path(tmp) / "repo"
    shutil.copytree(REPO_ROOT, dst, ignore=IGNORE)
    return dst


def _slot(repo_root: Path) -> object:
    for slot_name, module in load_slots(repo_root, "fast"):
        if slot_name == "02_header_and_docs":
            return module
    raise AssertionError(f"slot 02 not discovered under {repo_root}")


def _checks(repo_root: Path) -> list[Violation]:
    return run_slot(_slot(repo_root), compute_context(repo_root, "HEAD", None, set(), set())).violations


def _of_rule(violations: list[Violation], rule: str) -> list[Violation]:
    hits = [v for v in violations if v.rule == rule]
    for v in hits:
        assert v.fix_hint, f"{rule} lacks fix_hint: {v.message}"
    return hits


def _rewrite(path: Path, old: str, new: str) -> None:
    text = path.read_text(encoding="utf-8")
    assert old in text, f"{old!r} not present in {path}"
    path.write_text(text.replace(old, new, 1), encoding="utf-8")


class TestSlot02HeaderAndDocs(unittest.TestCase):
    def test_manifest_is_fast_lane_with_1500ms_budget(self) -> None:
        manifest: SlotManifest = _slot(REPO_ROOT).MANIFEST  # type: ignore[attr-defined]
        self.assertEqual(
            (manifest.slot_id, manifest.lane, manifest.budget_ms),
            ("slot_02_header_and_docs", "fast", 1500),
        )

    def test_clean_repo_has_no_violations_within_budget(self) -> None:
        outcome = run_slot(_slot(REPO_ROOT), compute_context(REPO_ROOT, "HEAD", None, set(), set()))
        self.assertEqual(outcome.violations, [])
        self.assertLessEqual(outcome.elapsed_ms, 1500, msg=f"slot 02 took {outcome.elapsed_ms}ms")
        self.assertFalse(outcome.budget_exceeded)

    def test_spec_missing_reports_absent_and_unparseable_json(self) -> None:
        for rel, payload in (("spec/architecture.json", None), ("spec/dependencies.json", "{not json")):
            with self.subTest(target=rel), tempfile.TemporaryDirectory() as tmp:
                repo = _copy(tmp)
                target = repo / rel
                if payload is None:
                    target.unlink()
                else:
                    target.write_text(payload, encoding="utf-8")
                hits = _of_rule(_checks(repo), "spec_missing")
                self.assertEqual([v.file for v in hits], [rel])
                self.assertEqual(hits[0].line, 1)

    def test_c99_abi_header_rejects_cpp_constructs_and_forbidden_includes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = _copy(tmp)
            _rewrite(repo / API_HEADER, "#define MDE_ABI_VERSION", "#include <vector>\nnamespace mde {}\n#define MDE_ABI_VERSION")
            hits = _of_rule(_checks(repo), "c99_abi_header")
            self.assertEqual({v.file for v in hits}, {API_HEADER})
            self.assertTrue(any("Forbidden include <vector>" in v.message for v in hits), msg=[v.message for v in hits])
            self.assertTrue(any("C99 check failed" in v.message for v in hits), msg=[v.message for v in hits])

    def test_abi_version_mismatch_and_missing_define(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = _copy(tmp)
            _rewrite(repo / API_HEADER, "#define MDE_ABI_VERSION 1u", "#define MDE_ABI_VERSION 2u")
            hits = _of_rule(_checks(repo), "abi_version_mismatch")
            self.assertEqual([(v.file, v.line) for v in hits], [(API_HEADER, 11)])
            self.assertIn("abi_version=1", hits[0].message)

            _rewrite(repo / API_HEADER, "#define MDE_ABI_VERSION 2u", "// no abi version")
            missing = _of_rule(_checks(repo), "abi_version_mismatch")
            self.assertEqual(len(missing), 1)
            self.assertIn("Missing #define MDE_ABI_VERSION", missing[0].message)

    def test_adapter_loc_over_200_lines(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = _copy(tmp)
            adapter = repo / "adapters" / "ios" / "mde_ios_ffi.mm"
            adapter.write_text("\n".join(adapter.read_text(encoding="utf-8").splitlines() + ["// pad"] * 149) + "\n", encoding="utf-8")
            self.assertEqual(len(adapter.read_text(encoding="utf-8").splitlines()), 201)
            hits = _of_rule(_checks(repo), "adapter_loc")
            self.assertEqual([(v.file, v.line) for v in hits], [("adapters/ios/mde_ios_ffi.mm", 201)])
            self.assertIn("201 lines (limit 200)", hits[0].message)

    def test_core_loc_over_limit_reports_fix_hint(self) -> None:
        """core/src/*.cpp beyond spec/architecture.json core_max_loc is a `core_loc` violation with a fix_hint."""
        arch = json.loads((REPO_ROOT / "spec" / "architecture.json").read_text(encoding="utf-8"))
        self.assertEqual(arch.get("core_max_loc"), 800)
        with tempfile.TemporaryDirectory() as tmp:
            repo = _copy(tmp)
            core = repo / "core" / "src" / "version_probe.cpp"
            lines = core.read_text(encoding="utf-8").splitlines()
            core.write_text("\n".join(lines + ["// pad"] * (801 - len(lines))) + "\n", encoding="utf-8")
            self.assertEqual(len(core.read_text(encoding="utf-8").splitlines()), 801)
            hits = _of_rule(_checks(repo), "core_loc")
            self.assertEqual([(v.file, v.line) for v in hits], [("core/src/version_probe.cpp", 801)])
            self.assertIn("801 lines (limit 800)", hits[0].message)
            self.assertIn("core/src", hits[0].fix_hint)

    def test_core_loc_boundary_inclusive(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = _copy(tmp)
            core = repo / "core" / "src" / "version_probe.cpp"
            lines = core.read_text(encoding="utf-8").splitlines()
            core.write_text("\n".join(lines + ["// pad"] * (800 - len(lines))) + "\n", encoding="utf-8")
            self.assertEqual(_of_rule(_checks(repo), "core_loc"), [])

    def test_compat_loc_over_limit_reports_fix_hint(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = _copy(tmp)
            compat = repo / "compat" / "src" / "serial_queue.cpp"
            lines = compat.read_text(encoding="utf-8").splitlines()
            compat.write_text("\n".join(lines + ["// pad"] * (801 - len(lines))) + "\n", encoding="utf-8")
            hits = _of_rule(_checks(repo), "compat_loc")
            self.assertEqual([(v.file, v.line) for v in hits], [("compat/src/serial_queue.cpp", 801)])
            self.assertIn("801 lines (limit 800)", hits[0].message)

    def test_unregistered_top_level_dir_reports_fix_hint(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = _copy(tmp)
            (repo / "rogue_zone").mkdir()
            hits = _of_rule(_checks(repo), "unregistered_top_level_dir")
            self.assertEqual([(v.file, v.line) for v in hits], [("rogue_zone", 1)])
            self.assertIn("rogue_zone", hits[0].fix_hint)

    def test_adapter_core_private_include(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = _copy(tmp)
            _rewrite(repo / "adapters/android/mde_android_jni.cpp", "#include <jni.h>", '#include "../../core/src/mde_core.cpp"')
            hits = _of_rule(_checks(repo), "adapter_core_private_include")
            self.assertEqual([(v.file, v.line) for v in hits], [("adapters/android/mde_android_jni.cpp", 1)])

    def test_agents_map_links_dead_link_and_line_limit(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = _copy(tmp)
            agents = repo / "AGENTS.md"
            agents.write_text(agents.read_text(encoding="utf-8") + "See `docs/does/not/exist.md` for details.\n", encoding="utf-8")
            dead = _of_rule(_checks(repo), "agents_map_links")
            self.assertEqual([(v.file, v.line) for v in dead], [("AGENTS.md", agents.read_text(encoding="utf-8").count("\n"))])
            self.assertIn("docs/does/not/exist.md", dead[0].message)

            agents.write_text(agents.read_text(encoding="utf-8") + "filler\n" * 60, encoding="utf-8")
            limit = _of_rule(_checks(repo), "agents_map_lines")
            self.assertEqual(len(limit), 1)
            self.assertIn("lines (limit 75)", limit[0].message)

            agents.unlink()
            self.assertEqual([v.message for v in _of_rule(_checks(repo), "agents_map_links")], ["AGENTS.md is missing"])

    def test_claude_symlink_broken(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = _copy(tmp)
            claude = repo / "CLAUDE.md"
            # copytree materialised the symlink as a regular file that mentions AGENTS.md: still a valid host map.
            self.assertFalse(claude.is_symlink())
            self.assertEqual(_of_rule(_checks(repo), "claude_symlink"), [])
            claude.unlink()
            claude.symlink_to("AGENTS.md")
            self.assertEqual(_of_rule(_checks(repo), "claude_symlink"), [])

            claude.unlink()
            claude.write_text("# unrelated host guide\n", encoding="utf-8")
            hits = _of_rule(_checks(repo), "claude_symlink")
            self.assertEqual(len(hits), 1)
            self.assertEqual(hits[0].file, "CLAUDE.md")
            self.assertIn("does not point at AGENTS.md", hits[0].message)

            claude.unlink()
            self.assertEqual([v.message for v in _of_rule(_checks(repo), "claude_symlink")], ["CLAUDE.md is missing"])

    def test_skill_dead_link(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = _copy(tmp)
            skill = repo / ".agents" / "skills" / "add-triplatform-api" / "SKILL.md"
            skill.write_text(skill.read_text(encoding="utf-8") + "\nTemplate lives in `core/src/does_not_exist.cpp`.\n", encoding="utf-8")
            hits = _of_rule(_checks(repo), "skill_dead_link")
            self.assertEqual(len(hits), 1)
            self.assertEqual(hits[0].file, ".agents/skills/add-triplatform-api/SKILL.md")
            self.assertIn("core/src/does_not_exist.cpp", hits[0].message)
            self.assertEqual(hits[0].line, len(skill.read_text(encoding="utf-8").splitlines()))


if __name__ == "__main__":
    unittest.main()
