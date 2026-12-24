"""Slot 03 (CMake + Ninja + CTest + ccache zero-config ASan builder/runner): Referee v4 Task 3."""
from __future__ import annotations

import json
import shutil
import subprocess
import tempfile
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from unittest import mock

from referee.kernel.contracts import ChangeContext, TargetResult
from referee.kernel.scheduler import compute_context, load_slots, run_slot

REPO_ROOT = Path(__file__).resolve().parents[2] / "fixtures" / "sample_repo"
IGNORE = shutil.ignore_patterns(".git", ".harness", ".plans", "build", "__pycache__", "*.pyc")
TOOL_FIX_CMD = "brew install cmake ninja ccache"
VECTORS = len(json.loads((REPO_ROOT / "spec" / "vectors" / "chassis_smoke_vectors.json").read_text("utf-8")))


def _expected_targets(repo_root: Path) -> list[str]:
    """Mirror CMakeLists.txt auto-discovery naming so selftests stay valid as business tests grow."""
    taken: list[str] = []
    for path in sorted((repo_root / "tests" / "core").glob("*_test.cpp")):
        taken.append(path.stem)
    adapter_files = sorted((repo_root / "tests" / "adapters").glob("*_test.cpp")) + sorted(
        (repo_root / "tests" / "adapters").glob("*_test.mm")
    )
    for path in adapter_files:
        name = f"adapters_{path.stem}" if path.stem in taken else path.stem
        taken.append(name)
    return sorted(taken)

# Zero-config fixtures: dropped into place without touching CMakeLists.txt.
PROBE_CORE_SRC = """\
#include "mde/mde_c_api.h"

extern "C" int mde_probe_cmake_value(void) {
    return (int)MDE_ABI_VERSION;
}
"""
PROBE_TEST_SRC = f"""\
#include "mde/mde_c_api.h"
#include "mde_check.h"

extern "C" int mde_probe_cmake_value(void);

int main(int argc, char** argv) {{
    (void)argv;
    MDE_CHECK(argc == 2);
    MDE_CHECK(mde_probe_cmake_value() == (int)MDE_ABI_VERSION);
    for (int i = 0; i < {VECTORS}; ++i) {{
        MDE_RECORD_VECTOR();
    }}
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}}
"""


def _copy(tmp: str) -> Path:
    dst = Path(tmp) / "repo"
    shutil.copytree(REPO_ROOT, dst, ignore=IGNORE)
    return dst


def _slot(repo_root: Path) -> object:
    for slot_name, module in load_slots(repo_root, "fast"):
        if slot_name == "03_cmake_ninja":
            return module
    raise AssertionError(f"slot 03 not discovered under {repo_root}")


def _ctx(repo_root: Path) -> ChangeContext:
    return compute_context(repo_root, "HEAD", None, set(), set())


def _names(results: list[TargetResult]) -> list[str]:
    return sorted(r.name for r in results)


def _assert_all_pass(
    test: unittest.TestCase,
    results: list[TargetResult],
    expected: list[str],
    repo_root: Path = REPO_ROOT,
) -> None:
    test.assertEqual(_names(results), sorted(expected))
    for r in results:
        test.assertTrue(r.ok, msg=f"{r.name}: {r.error_summary}\n{r.stderr}")
        expected_vectors = (
            len(json.loads((repo_root / r.vector_file).read_text("utf-8"))) if r.vector_file else VECTORS
        )
        test.assertEqual(r.vectors_run, expected_vectors, msg=r.name)


class TestSlot03CMakeNinja(unittest.TestCase):
    def test_cmake_ninja_builds_and_runs_all_5_existing_targets(self) -> None:
        manifest = _slot(REPO_ROOT).MANIFEST  # type: ignore[attr-defined]
        self.assertEqual(
            (manifest.slot_id, manifest.lane, manifest.budget_ms),
            ("slot_03_cmake_ninja", "fast", 7000),
        )
        expected = _expected_targets(REPO_ROOT)
        cold = run_slot(_slot(REPO_ROOT), _ctx(REPO_ROOT))
        _assert_all_pass(self, cold.results, expected, REPO_ROOT)

        warm = run_slot(_slot(REPO_ROOT), _ctx(REPO_ROOT))
        _assert_all_pass(self, warm.results, expected, REPO_ROOT)
        self.assertTrue(all(r.cached for r in warm.results), msg=[(r.name, r.cached) for r in warm.results])
        self.assertLessEqual(warm.elapsed_ms, 2500, msg=f"warm cached run took {warm.elapsed_ms}ms")
        self.assertFalse(warm.budget_exceeded)

    def test_configure_depends_add_delete_and_nocache(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = _copy(tmp)
            base_targets = _expected_targets(repo)
            _assert_all_pass(self, run_slot(_slot(repo), _ctx(repo)).results, base_targets, repo)

            # Add core/src/*.cpp + tests/core/*_test.cpp without touching CMakeLists.txt -> +1 target.
            (repo / "core" / "src" / "_probe_cmake.cpp").write_text(PROBE_CORE_SRC, encoding="utf-8")
            (repo / "tests" / "core" / "_probe_cmake_test.cpp").write_text(PROBE_TEST_SRC, encoding="utf-8")
            _assert_all_pass(
                self,
                run_slot(_slot(repo), _ctx(repo)).results,
                [*base_targets, "_probe_cmake_test"],
                repo,
            )

            # Delete both -> back to base_targets; the stale binary lingers on disk but is never executed.
            (repo / "core" / "src" / "_probe_cmake.cpp").unlink()
            (repo / "tests" / "core" / "_probe_cmake_test.cpp").unlink()
            third = run_slot(_slot(repo), _ctx(repo)).results
            _assert_all_pass(self, third, base_targets, repo)
            stale = repo / ".harness" / "build" / _ctx(repo).worktree_hash / "cmake" / "_probe_cmake_test"
            self.assertTrue(stale.is_file(), "precondition: the deleted probe binary lingers on disk")
            self.assertNotIn("_probe_cmake_test", _names(third))

            # --no-cache forces a rebuild of every target.
            fourth = run_slot(_slot(repo), _ctx(repo), no_cache=True).results
            _assert_all_pass(self, fourth, base_targets, repo)
            self.assertFalse(any(r.cached for r in fourth), msg=[(r.name, r.cached) for r in fourth])

    def test_concurrent_worktree_build_isolation(self) -> None:
        expected = _expected_targets(REPO_ROOT)
        with ThreadPoolExecutor(max_workers=2) as pool:
            outcomes = list(pool.map(lambda _: run_slot(_slot(REPO_ROOT), _ctx(REPO_ROOT)), range(2)))
        for outcome in outcomes:
            _assert_all_pass(self, outcome.results, expected, REPO_ROOT)

    def test_zero_checks_run_with_zero_exit_fails(self) -> None:
        """A binary that prints checks_run=0 and exits 0 executed no assertions: the referee fails it."""
        slot = _slot(REPO_ROOT)
        test = slot._Test("dummy_test", ["./dummy_test", "spec/vectors/chassis_smoke_vectors.json"])  # type: ignore[attr-defined]
        proc = subprocess.CompletedProcess(
            test.command, 0,
            "[MDE_TEST_STATS] vectors_run=8 checks_run=0 failures=0\n",
            "",
        )
        with mock.patch.object(slot, "_run", return_value=proc):
            result = slot._run_test(test, False, REPO_ROOT)  # type: ignore[attr-defined]
        self.assertFalse(result.ok, msg=result.error_summary)
        self.assertEqual(result.vectors_run, 8)
        self.assertIn("zero assertions executed (checks_run=0)", result.error_summary)
        self.assertTrue(result.fix_hint, msg="checks_run=0 needs an actionable fix_hint")

    def test_missing_ccache_probe_returns_fix_cmd(self) -> None:
        slot = _slot(REPO_ROOT)
        real_tool_path = slot._tool_path  # type: ignore[attr-defined]

        def without_ccache(name: str) -> str | None:
            return None if name == "ccache" else real_tool_path(name)

        with mock.patch.object(slot, "_tool_path", new=without_ccache):
            probes = slot.probe_environment()  # type: ignore[attr-defined]
            ccache = [p for p in probes if p.name == "ccache"]
            self.assertEqual(len(ccache), 1)
            self.assertFalse(ccache[0].ok)
            self.assertIn("ccache", ccache[0].detail)
            self.assertEqual(ccache[0].fix_cmd, TOOL_FIX_CMD)
            for name in ("cmake", "ninja"):
                self.assertTrue(next(p for p in probes if p.name == name).ok, msg=name)

            results = slot.run_targets(_ctx(REPO_ROOT))  # type: ignore[attr-defined]
        self.assertEqual(len(results), 1)
        self.assertFalse(results[0].ok)
        self.assertIn("ccache", results[0].error_summary)
        self.assertEqual(results[0].fix_hint, TOOL_FIX_CMD)


if __name__ == "__main__":
    unittest.main()
