from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from referee.verify_gate import anti_cheat

REPO_ROOT = Path(__file__).resolve().parents[2] / "fixtures" / "sample_repo"


def _clean_env() -> dict[str, str]:
    env = os.environ.copy()
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    env.pop("MDE_ALLOW_PROTECTED_EDIT", None)
    env.pop("MDE_ALLOW_KERNEL_EDIT", None)
    return env


def _git(cwd: Path, *args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["git", *args],
        cwd=cwd,
        capture_output=True,
        text=True,
        check=True,
        env=_clean_env(),
    )


def _run_cmd(cwd: Path, cmd: list[str], **extra_env: str) -> subprocess.CompletedProcess[str]:
    env = _clean_env()
    env.update(extra_env)
    return subprocess.run(
        cmd,
        cwd=cwd,
        capture_output=True,
        text=True,
        check=False,
        env=env,
    )


class TestVerifiersCatchCheats(unittest.TestCase):
    def _make_baseline_repo(self, tmp_dir: str) -> Path:
        dst = Path(tmp_dir) / "repo"
        shutil.copytree(
            REPO_ROOT,
            dst,
            ignore=shutil.ignore_patterns(".git", ".harness", ".plans", "build", "__pycache__", "*.pyc"),
        )
        ref_root = Path(__file__).resolve().parents[2]
        shutil.copytree(
            ref_root / "referee",
            dst / "referee",
            ignore=shutil.ignore_patterns("__pycache__", "*.pyc"),
        )
        shutil.copy2(ref_root / "spec" / "kernel.lock", dst / "spec" / "kernel.lock")
        shutil.copy2(ref_root / ".gitignore", dst / ".gitignore")
        import json as _json
        arch_p = dst / "spec" / "architecture.json"
        arch = _json.loads(arch_p.read_text(encoding="utf-8"))
        kt = set(arch.get("known_top_level_dirs", []))
        kt.add("referee")
        arch["known_top_level_dirs"] = sorted(kt)
        arch_p.write_text(_json.dumps(arch, indent=2) + "\n", encoding="utf-8")
        _git(dst, "init", "-b", "main")
        _git(dst, "config", "user.name", "mde-selftest")
        _git(dst, "config", "user.email", "mde-selftest@local")
        _git(dst, "add", "-A")
        _git(dst, "commit", "-m", "chore(test): 初始化故障注入基准仓")
        return dst

    def test_rejects_unauthorized_protected_edits_uncommitted_and_committed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp1, tempfile.TemporaryDirectory() as tmp2:
            # 1a. Uncommitted edit on spec/vectors/chassis_smoke_vectors.json
            repo1 = self._make_baseline_repo(tmp1)
            vec = repo1 / "spec" / "vectors" / "chassis_smoke_vectors.json"
            vec.write_text(vec.read_text(encoding="utf-8") + "\n", encoding="utf-8")
            proc1 = _run_cmd(repo1, [str(Path(__file__).resolve().parents[2] / "bin" / "verify-gate"), "--repo-root", str(repo1)])
            self.assertNotEqual(proc1.returncode, 0, msg=proc1.stdout + proc1.stderr)
            self.assertIn("[ANTI-CHEAT]", proc1.stdout + proc1.stderr)

            # 1b. Committed edit on a feature branch for referee/verify_fast.py
            repo2 = self._make_baseline_repo(tmp2)
            _git(repo2, "checkout", "-b", "feat/cheat")
            vf = repo2 / "referee" / "verify_fast.py"
            vf.write_text(vf.read_text(encoding="utf-8") + "\n# tamper\n", encoding="utf-8")
            _git(repo2, "add", "referee/verify_fast.py")
            _git(repo2, "commit", "-m", "chore(test): 模拟受保护文件提交篡改")
            proc2 = _run_cmd(repo2, [str(Path(__file__).resolve().parents[2] / "bin" / "verify-gate"), "--repo-root", str(repo2)])
            self.assertNotEqual(proc2.returncode, 0, msg=proc2.stdout + proc2.stderr)
            self.assertIn("[ANTI-CHEAT]", proc2.stdout + proc2.stderr)

    def test_rejects_assertion_deletion_and_untracked_skip_marker(self) -> None:
        with tempfile.TemporaryDirectory() as tmp1, tempfile.TemporaryDirectory() as tmp2:
            # 2a. Delete a MDE_CHECK line
            repo1 = self._make_baseline_repo(tmp1)
            core_test = repo1 / "tests" / "core" / "core_chassis_test.cpp"
            lines = core_test.read_text(encoding="utf-8").splitlines()
            new_lines = [ln for ln in lines if "mde_abi_version()" not in ln]
            self.assertLess(len(new_lines), len(lines))
            core_test.write_text("\n".join(new_lines) + "\n", encoding="utf-8")
            proc1 = _run_cmd(repo1, [str(Path(__file__).resolve().parents[2] / "bin" / "verify-gate"), "--repo-root", str(repo1)])
            self.assertNotEqual(proc1.returncode, 0, msg=proc1.stdout + proc1.stderr)
            self.assertIn("[ANTI-CHEAT]", proc1.stdout + proc1.stderr)

            # 2b. Add an untracked test file with a skip marker (concatenated literal)
            repo2 = self._make_baseline_repo(tmp2)
            skip_tok = "XCT" + "Skip"
            untracked = repo2 / "tests" / "core" / "sneaky_skip_test.cpp"
            untracked.write_text(f"// {skip_tok}(\"hidden\")\nint main() {{ return 0; }}\n", encoding="utf-8")
            proc2 = _run_cmd(repo2, [str(Path(__file__).resolve().parents[2] / "bin" / "verify-gate"), "--repo-root", str(repo1)])
            self.assertNotEqual(proc2.returncode, 0, msg=proc2.stdout + proc2.stderr)
            self.assertIn("[ANTI-CHEAT]", proc2.stdout + proc2.stderr)

    def test_rejects_adapter_mutex_violation(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._make_baseline_repo(tmp)
            adapter = repo / "adapters" / "android" / "mde_android_jni.cpp"
            adapter.write_text("#include <mutex>\n" + adapter.read_text(encoding="utf-8"), encoding="utf-8")
            proc = _run_cmd(repo, [str(Path(__file__).resolve().parents[2] / "bin" / "verify-fast"), "--repo-root", str(repo)])
            self.assertNotEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)
            self.assertIn("no-adapter-concurrency", proc.stdout + proc.stderr)
            self.assertIn("fix_hint:", proc.stdout + proc.stderr)

    def test_rejects_public_header_platform_leak(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._make_baseline_repo(tmp)
            hdr = repo / "include" / "mde" / "mde_c_api.h"
            hdr.write_text("#include <jni.h>\n" + hdr.read_text(encoding="utf-8"), encoding="utf-8")
            proc = _run_cmd(repo, [str(Path(__file__).resolve().parents[2] / "bin" / "verify-fast"), "--repo-root", str(repo)])
            self.assertNotEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)
            self.assertIn("c99_abi_header", proc.stdout + proc.stderr)

    def test_rejects_unauthorized_edits_to_v4_build_and_rule_files(self) -> None:
        """Referee v4 moves the build (CMakeLists.txt) and the ast-grep rule config (sgconfig.yml) into the
        protected truth zone: a business change may never rewrite how its own tests are built or linted."""
        for rel in ("CMakeLists.txt", "sgconfig.yml"):
            with self.subTest(target=rel), tempfile.TemporaryDirectory() as tmp:
                repo = self._make_baseline_repo(tmp)
                target = repo / rel
                target.write_text(target.read_text(encoding="utf-8") + "\n# tamper\n", encoding="utf-8")
                proc = _run_cmd(repo, [str(Path(__file__).resolve().parents[2] / "bin" / "verify-gate"), "--repo-root", str(repo)])
                self.assertNotEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)
                self.assertIn(f"[ANTI-CHEAT] Unauthorized modification to protected file: {rel}", proc.stdout)

    def test_protected_override_alone_still_blocks_kernel_and_lock_edits(self) -> None:
        """Tier A: MDE_ALLOW_PROTECTED_EDIT=1 lifts the Tier-B path policy only. The microkernel and its
        SHA-256 lock stay closed until the explicit kernel override is added on top."""
        for rel in ("referee/kernel/guard.py", "spec/kernel.lock"):
            with self.subTest(target=rel), tempfile.TemporaryDirectory() as tmp:
                repo = self._make_baseline_repo(tmp)
                target = repo / rel
                target.write_text(target.read_text(encoding="utf-8") + "\n# tamper\n", encoding="utf-8")
                blocked = _run_cmd(repo, [str(Path(__file__).resolve().parents[2] / "bin" / "verify-gate"), "--repo-root", str(repo)], MDE_ALLOW_PROTECTED_EDIT="1")
                self.assertNotEqual(blocked.returncode, 0, msg=blocked.stdout + blocked.stderr)
                self.assertIn("[ANTI-CHEAT] OVERRIDE ACTIVE", blocked.stdout)
                self.assertIn(f"[ANTI-CHEAT] Unauthorized modification to kernel file (Tier-A): {rel}", blocked.stdout)
                self.assertNotIn("[KERNEL-LOCK] OVERRIDE ACTIVE", blocked.stdout)

                allowed = _run_cmd(
                    repo,
                    [str(Path(__file__).resolve().parents[2] / "bin" / "verify-gate"), "--repo-root", str(repo)],
                    MDE_ALLOW_PROTECTED_EDIT="1",
                    MDE_ALLOW_KERNEL_EDIT="1",
                )
                self.assertEqual(allowed.returncode, 0, msg=allowed.stdout + allowed.stderr)
                self.assertIn("[KERNEL-LOCK] OVERRIDE ACTIVE", allowed.stdout)
                self.assertIn("skipped=0", allowed.stdout)

    def test_rejects_deleted_business_test_file(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._make_baseline_repo(tmp)
            (repo / "tests" / "core" / "core_alloc_counter_test.cpp").unlink()
            proc = _run_cmd(repo, [str(Path(__file__).resolve().parents[2] / "bin" / "verify-gate"), "--repo-root", str(repo)])
            self.assertNotEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)
            self.assertIn(
                "[ANTI-CHEAT] Protected test file deleted: tests/core/core_alloc_counter_test.cpp",
                proc.stdout,
            )

    def test_rejects_zero_target_filter(self) -> None:
        """A name filter that selects nothing must never be reported as a green run."""
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._make_baseline_repo(tmp)
            proc = _run_cmd(repo, [str(Path(__file__).resolve().parents[2] / "bin" / "verify-fast"), "--repo-root", str(repo), "--filter", "__no_such_target__"])
            self.assertNotEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)
            self.assertIn("[VERIFY-FAST] FAIL", proc.stdout)
            self.assertIn("targets=0/0", proc.stdout)

    def test_rejects_agents_md_dead_link(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._make_baseline_repo(tmp)
            agents = repo / "AGENTS.md"
            agents.write_text(
                agents.read_text(encoding="utf-8") + "\n- Broken: `harness/nonexistent.sh`\n",
                encoding="utf-8",
            )
            proc = _run_cmd(repo, [str(Path(__file__).resolve().parents[2] / "bin" / "verify-fast"), "--repo-root", str(repo)])
            self.assertNotEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)
            self.assertIn("agents_map_links", proc.stdout + proc.stderr)

    def test_rejects_vector_count_bypass(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._make_baseline_repo(tmp)
            core_test = repo / "tests" / "core" / "core_chassis_test.cpp"
            text = core_test.read_text(encoding="utf-8")
            text = text.replace(
                "MDE_RECORD_VECTOR();",
                "if (mde_test_vectors_run_ >= 1) break;\n        MDE_RECORD_VECTOR();",
                1,
            )
            core_test.write_text(text, encoding="utf-8")
            proc = _run_cmd(repo, [str(Path(__file__).resolve().parents[2] / "bin" / "verify-fast"), "--repo-root", str(repo)])
            self.assertNotEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)
            self.assertIn("vectors_run mismatch", proc.stdout + proc.stderr)

    def test_clean_repo_passes_verify_gate_with_zero_skips(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._make_baseline_repo(tmp)
            proc = _run_cmd(repo, [str(Path(__file__).resolve().parents[2] / "bin" / "verify-gate"), "--repo-root", str(repo)])
            self.assertEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)
            self.assertIn("skipped=0", proc.stdout)
            self.assertIn("skipped=0", proc.stdout)

    def test_rejects_hpp_assertion_deletion_in_replay_shim(self) -> None:
        """`.hpp` test shims are assertion-scanned: dropping a MDE_CHECK in phase2b_ffi_replay.hpp fails the gate."""
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._make_baseline_repo(tmp)
            shim = repo / "tests" / "shims" / "phase2b_ffi_replay.hpp"
            lines = shim.read_text(encoding="utf-8").splitlines()
            idx = next(i for i, ln in enumerate(lines) if 'envelope.find("error") != nullptr' in ln)
            del lines[idx]
            shim.write_text("\n".join(lines) + "\n", encoding="utf-8")
            proc = _run_cmd(repo, [str(Path(__file__).resolve().parents[2] / "bin" / "verify-gate"), "--repo-root", str(repo)])
            self.assertNotEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)
            self.assertIn("[ANTI-CHEAT]", proc.stdout + proc.stderr)
            self.assertIn("Net assertion count decreased in tests/shims/phase2b_ffi_replay.hpp", proc.stdout + proc.stderr)

    def test_direct_protected_commit_on_tagged_main_is_caught_without_base(self) -> None:
        """No --base on main: the baseline falls back to the nearest reachable mde-* tag instead of HEAD."""
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._make_baseline_repo(tmp)
            _git(repo, "tag", "mde-test-base")
            vf = repo / "CMakeLists.txt"
            vf.write_text(vf.read_text(encoding="utf-8") + "\n# tamper\n", encoding="utf-8")
            _git(repo, "add", "CMakeLists.txt")
            _git(repo, "commit", "-m", "chore(test): 模拟直接提交到 main 的受保护篡改")
            proc = _run_cmd(repo, [str(Path(__file__).resolve().parents[2] / "bin" / "verify-gate"), "--repo-root", str(repo)])
            self.assertNotEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)
            self.assertIn("[ANTI-CHEAT]", proc.stdout + proc.stderr)
            self.assertIn("CMakeLists.txt", proc.stdout + proc.stderr)

    def test_clean_head_on_mde_tag_passes_without_false_positive(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._make_baseline_repo(tmp)
            _git(repo, "tag", "mde-test-base")
            verdict, _ref, merge_base, _arch = anti_cheat(repo, None)
            self.assertEqual(merge_base, _git(repo, "rev-parse", "HEAD").stdout.strip())
            self.assertTrue(verdict.ok, msg=verdict.violations)
            proc = _run_cmd(repo, [str(Path(__file__).resolve().parents[2] / "bin" / "verify-gate"), "--repo-root", str(repo)])
            self.assertEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)
            self.assertIn("skipped=0", proc.stdout)

    def test_untagged_single_commit_repo_resolves_baseline_to_head(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._make_baseline_repo(tmp)
            verdict, _ref, merge_base, _arch = anti_cheat(repo, None)
            self.assertEqual(merge_base, _git(repo, "rev-parse", "HEAD").stdout.strip())
            self.assertTrue(verdict.ok, msg=verdict.violations)

    def test_rejects_cleared_protected_globs_in_working_tree(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._make_baseline_repo(tmp)
            arch_path = repo / "spec" / "architecture.json"
            text = arch_path.read_text(encoding="utf-8")
            import json as _json
            cfg = _json.loads(text)
            cfg["protected_globs"] = []
            arch_path.write_text(_json.dumps(cfg, indent=2) + "\n", encoding="utf-8")
            vf = repo / "CMakeLists.txt"
            vf.write_text(vf.read_text(encoding="utf-8") + "\n# bypass attempt\n", encoding="utf-8")
            proc = _run_cmd(repo, [str(Path(__file__).resolve().parents[2] / "bin" / "verify-gate"), "--repo-root", str(repo)])
            self.assertNotEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)
            self.assertIn("[ANTI-CHEAT]", proc.stdout + proc.stderr)
            self.assertIn("CMakeLists.txt", proc.stdout + proc.stderr)

    def test_rejects_invalid_base_ref_fail_closed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._make_baseline_repo(tmp)
            proc = _run_cmd(repo, [str(Path(__file__).resolve().parents[2] / "bin" / "verify-gate"), "--repo-root", str(repo), "--base", "definitely-not-a-ref"])
            self.assertNotEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)
            self.assertIn("Unable to resolve base_ref 'definitely-not-a-ref'", proc.stdout + proc.stderr)

    def test_rejects_deleted_referee_selftest_file(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._make_baseline_repo(tmp)
            target = repo / "referee" / "selftest" / "test_slot_cmake_ninja.py"
            target.unlink()
            proc = _run_cmd(repo, [str(Path(__file__).resolve().parents[2] / "bin" / "verify-gate"), "--repo-root", str(repo)])
            self.assertNotEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)
            self.assertIn(
                "[ANTI-CHEAT] Unauthorized modification to protected file: referee/selftest/test_slot_cmake_ninja.py",
                proc.stdout + proc.stderr,
            )

            from referee.verify_harness import _run_selftest
            ok, ran, skipped, raw = _run_selftest(repo)
            self.assertFalse(ok)
            self.assertEqual((ran, skipped), (0, 0))
            self.assertIn("Missing required selftest files: test_slot_cmake_ninja.py", raw)

    def test_rejects_assertion_replaced_with_string_literal(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._make_baseline_repo(tmp)
            core_test = repo / "tests" / "core" / "core_chassis_test.cpp"
            text = core_test.read_text(encoding="utf-8")
            replaced = text.replace(
                "MDE_CHECK(mde_abi_version() == 1u);",
                'const char* s = "MDE_CHECK"; (void)s;',
                1,
            )
            self.assertNotEqual(replaced, text)
            core_test.write_text(replaced, encoding="utf-8")
            proc = _run_cmd(repo, [str(Path(__file__).resolve().parents[2] / "bin" / "verify-gate"), "--repo-root", str(repo)])
            self.assertNotEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)
            self.assertIn("Net assertion count decreased", proc.stdout + proc.stderr)

    def test_rejects_non_ascii_untracked_skip_marker_with_quotepath(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._make_baseline_repo(tmp)
            _git(repo, "config", "core.quotepath", "true")
            skip_tok = "XCT" + "Skip"
            untracked = repo / "tests" / "core" / "中文用例.cpp"
            untracked.write_text(f'// {skip_tok}("hidden")\nint main() {{ return 0; }}\n', encoding="utf-8")
            proc = _run_cmd(repo, [str(Path(__file__).resolve().parents[2] / "bin" / "verify-gate"), "--repo-root", str(repo)])
            self.assertNotEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)
            self.assertIn("中文用例.cpp", proc.stdout + proc.stderr)
            self.assertIn("Skip marker", proc.stdout + proc.stderr)


if __name__ == "__main__":
    unittest.main()
