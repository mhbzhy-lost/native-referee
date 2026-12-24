"""Phase 1.5 project Skill + host map, protected globs, pre-commit hook install and pi-worker autopsy."""
from __future__ import annotations

import contextlib
import inspect
import io
import json
import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from referee.calibrate import autopsy_trajectory, main as calibrate_main
from referee import doctor
from referee.doctor import install_hooks, run_doctor
from referee.kernel import guard
from referee.kernel.contracts import Violation
from referee.kernel.scheduler import compute_context, load_slots, run_slot
from referee.verify_gate import _union_globs, anti_cheat
from referee.verify_harness import PROTECTED_EDIT_PREFIX

REPO_ROOT = Path(__file__).resolve().parents[2] / "fixtures" / "sample_repo"
IGNORE = shutil.ignore_patterns(".git", ".harness", ".plans", "build", "__pycache__", "*.pyc")
SKILL_REL = ".agents/skills/add-triplatform-api/SKILL.md"
HOST_MAP_GLOBS = (".agents/**", ".claude/**", "AGENTS.md", "CLAUDE.md")
IMMUTABLE_PROTECTED_GLOBS = guard.IMMUTABLE_PROTECTED_GLOBS


def _l0_checks(root: Path) -> list[Violation]:
    """Slot 02 (header + docs sensors) is the v4 replacement of the retired run_l0_checks()."""
    for name, module in load_slots(root, "gate"):
        if name == "02_header_and_docs":
            return list(run_slot(module, compute_context(root, "HEAD", None, set(), set())).violations)
    raise AssertionError("slot 02_header_and_docs not discovered")


def _protected_paths(violations: list[str]) -> set[str]:
    return {v[len(PROTECTED_EDIT_PREFIX):] for v in violations if v.startswith(PROTECTED_EDIT_PREFIX)}


def _copy_repo(dst: Path) -> Path:
    shutil.copytree(REPO_ROOT, dst, dirs_exist_ok=True, ignore=IGNORE)
    return dst.resolve()


def _git_env() -> dict[str, str]:
    env = os.environ.copy()
    env.pop("MDE_ALLOW_PROTECTED_EDIT", None)
    # Never leak the host's global/system git config (e.g. a shared core.hooksPath) into selftests.
    env["GIT_CONFIG_GLOBAL"] = os.devnull
    env["GIT_CONFIG_SYSTEM"] = os.devnull
    return env


def _git(cwd: Path, env: dict[str, str], *args: str, check: bool = True) -> subprocess.CompletedProcess[str]:
    return subprocess.run(["git", *args], cwd=cwd, capture_output=True, text=True, env=env, check=check)


def _baseline_repo(tmp: Path) -> tuple[Path, dict[str, str]]:
    root = Path(tmp) / "repo"
    shutil.copytree(REPO_ROOT, root, ignore=IGNORE)
    env = _git_env()
    _git(root, env, "init", "-q", "-b", "main")
    _git(root, env, "config", "user.name", "mde-selftest")
    _git(root, env, "config", "user.email", "mde-selftest@local")
    _git(root, env, "add", "-A")
    _git(root, env, "commit", "-q", "-m", "init")
    return root.resolve(), env


class TestProjectSkillAndHostMap(unittest.TestCase):
    def test_skill_frontmatter_and_required_templates(self) -> None:
        text = (REPO_ROOT / SKILL_REL).read_text(encoding="utf-8")
        self.assertTrue(text.startswith("---\n"), msg="SKILL.md must start with YAML frontmatter")
        frontmatter = text.split("---\n", 2)[1]
        self.assertRegex(frontmatter, r"(?m)^name:\s*add-triplatform-api\s*$")
        desc = next(ln for ln in frontmatter.splitlines() if ln.startswith("description:"))
        self.assertTrue(desc[len("description:"):].strip().startswith("Use when"), msg=desc)
        self.assertIn("add-triplatform-api", frontmatter)
        for needle in (
            "MDE_SET_VECTOR_FILE",
            "MDE_RECORD_VECTOR",
            "MDE_PRINT_STATS",
            "mde_test_note_buffer_alloc",
            "mde_test_live_buffers",
            "GetArrayLength",
            "napi_handle_scope",
            "napi_get_value_string_utf8",
            "GetStringChars",
            "NewString(",
            "(void)",
            "tests/shims/sysroot",
            "no-test-cpp-include",
            "c99_abi_header",
        ):
            self.assertIn(needle, text, msg=f"SKILL.md lacks {needle}")
        steps = [ln for ln in text.splitlines() if re.match(r"^\d+\.\s+\S", ln)]
        self.assertGreaterEqual(len(steps), 5, msg="expected a numbered 5-step checklist")
        self.assertNotIn("MDE_ALLOW_PROTECTED_EDIT", text)

    def test_agents_md_within_limit_routes_to_skill_and_host_symlinks(self) -> None:
        agents = (REPO_ROOT / "AGENTS.md").read_text(encoding="utf-8")
        self.assertLessEqual(len(agents.splitlines()), 75)
        self.assertIn(SKILL_REL, agents)
        self.assertIn("AGENTS.md", agents)
        self.assertNotIn("MDE_ALLOW_PROTECTED_EDIT", agents)
        self.assertIn("fix_hint", agents)
        self.assertIn("doctor", agents)

        claude = REPO_ROOT / "CLAUDE.md"
        self.assertTrue(claude.is_symlink(), msg="CLAUDE.md must be a symlink")
        self.assertEqual(os.readlink(claude), "AGENTS.md")
        skills_link = REPO_ROOT / ".claude" / "skills"
        self.assertTrue(skills_link.is_symlink(), msg=".claude/skills must be a symlink")
        self.assertEqual(os.readlink(skills_link), "../.agents/skills")
        self.assertTrue((skills_link / "add-triplatform-api" / "SKILL.md").is_file())

        arch = json.loads((REPO_ROOT / "spec" / "architecture.json").read_text(encoding="utf-8"))
        self.assertEqual(arch["agents_max_lines"], 75)
        self.assertEqual(_l0_checks(REPO_ROOT), [])

    def test_l0_catches_dead_skill_links_and_broken_claude_map(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = _copy_repo(Path(tmp))
            skill = root / SKILL_REL
            skill.write_text(
                skill.read_text(encoding="utf-8")
                + "\nDead: `harness/nope.sh` | placeholder ok: `core/src/<name>.cpp` | glob ok: `adapters/*/*.mm`\n",
                encoding="utf-8",
            )
            violations = _l0_checks(root)
            dead = [v for v in violations if v.rule == "skill_dead_link"]
            self.assertEqual(len(dead), 1, msg=f"dead={dead} violations={violations}")
            self.assertEqual((dead[0].file, dead[0].line), (SKILL_REL, skill.read_text(encoding="utf-8").count("\n")))
            self.assertIn("harness/nope.sh", dead[0].message)
            self.assertTrue(dead[0].fix_hint)

            # copytree materialised CLAUDE.md as a regular file; a regular file that points at
            # AGENTS.md is accepted, one that does not (or a missing one) is flagged.
            claude = root / "CLAUDE.md"
            claude.unlink()
            claude.write_text("See AGENTS.md\n", encoding="utf-8")
            self.assertEqual([v for v in _l0_checks(root) if v.rule == "claude_symlink"], [])
            claude.write_text("nothing here\n", encoding="utf-8")
            self.assertEqual(len([v for v in _l0_checks(root) if v.rule == "claude_symlink"]), 1)
            claude.unlink()
            missing = [v for v in _l0_checks(root) if v.rule == "claude_symlink"]
            self.assertEqual(len(missing), 1)
            self.assertIn("missing", missing[0].message.lower())
            self.assertTrue(missing[0].fix_hint)


class TestHostMapIsProtectedTruth(unittest.TestCase):
    def test_agent_map_files_are_in_immutable_and_spec_globs(self) -> None:
        arch = json.loads((REPO_ROOT / "spec" / "architecture.json").read_text(encoding="utf-8"))
        # v4: the kernel immutable set stays language-agnostic (harness/** + spec/**); the gate unions
        # it with the spec globs, and that effective set is what must keep the host map protected.
        effective = _union_globs(IMMUTABLE_PROTECTED_GLOBS, arch["protected_globs"])
        for g in HOST_MAP_GLOBS:
            self.assertIn(g, effective, msg=f"{g} must stay protected truth")
            self.assertIn(g, arch["protected_globs"])
        self.assertEqual(arch["agents_max_lines"], 75)

    def test_gate_flags_uncommitted_skill_or_agents_edits(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root, _env = _baseline_repo(Path(tmp))
            (root / SKILL_REL).write_text("tampered\n", encoding="utf-8")
            (root / "AGENTS.md").write_text("tampered\n", encoding="utf-8")
            # The gate's override must never leak into this in-process verdict: assert the no-override
            # policy explicitly, whatever the outer runner exported.
            with mock.patch.dict(os.environ):
                os.environ.pop("MDE_ALLOW_PROTECTED_EDIT", None)
                os.environ.pop("MDE_ALLOW_KERNEL_EDIT", None)
                verdict, _ref, _merge_base, _arch = anti_cheat(root, base_ref="HEAD")
            files = _protected_paths(verdict.violations)
            self.assertEqual(files, {SKILL_REL, "AGENTS.md"}, msg=f"violations={verdict.violations}")


class TestPreCommitHookInstall(unittest.TestCase):
    def test_installs_executable_hook_idempotently_and_in_common_dir_of_worktrees(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root, env = _baseline_repo(Path(tmp))
            res = install_hooks(root, env=env)
            self.assertTrue(res["ok"], msg=json.dumps(res, indent=2))
            self.assertTrue(res["changed"])
            self.assertEqual(res["note"], "")
            hook = root / ".git" / "hooks" / "pre-commit"
            self.assertEqual(Path(res["path"]), hook)
            self.assertTrue(os.access(hook, os.X_OK))
            self.assertIn("./verify-fast", hook.read_text(encoding="utf-8"))

            again = install_hooks(root, env=env)
            self.assertFalse(again["changed"], msg="second install must be a no-op")
            self.assertEqual(Path(again["path"]), hook)

            wt = Path(tmp) / "wt"
            _git(root, env, "worktree", "add", "-q", str(wt), "-b", "wt-branch")
            res_wt = install_hooks(wt, env=env)
            self.assertTrue(res_wt["ok"])
            self.assertEqual(Path(res_wt["path"]), hook, msg="hooks live in the common dir, not the worktree")
            self.assertFalse((wt / ".git" / "hooks").exists())

    def test_never_writes_into_a_shared_core_hooks_path(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root, env = _baseline_repo(Path(tmp))
            shared = Path(tmp) / "shared-hooks"
            shared.mkdir()
            env_shared = {**env, "GIT_CONFIG_COUNT": "1", "GIT_CONFIG_KEY_0": "core.hooksPath", "GIT_CONFIG_VALUE_0": str(shared)}
            res = install_hooks(root, env=env_shared)
            self.assertTrue(res["ok"])
            self.assertEqual(list(shared.iterdir()), [], msg="shared hooks dir must stay untouched")
            self.assertEqual(Path(res["path"]), root / ".git" / "hooks" / "pre-commit")
            self.assertIn("core.hooksPath", res["note"])

    def test_external_core_hookspath_is_advisory_only(self) -> None:
        """git_hooks_active is [ADVISORY]: an external core.hooksPath never fails doctor.ok or checks=13/13."""
        with tempfile.TemporaryDirectory() as tmp:
            root, env = _baseline_repo(Path(tmp))
            install_hooks(root, env=env)
            self.assertIn("git_hooks_active", doctor.ADVISORY_PROBES)

            installed = doctor._check_git_hooks_active(root, env=env)  # type: ignore[attr-defined]
            self.assertTrue(installed["ok"], msg=json.dumps(installed))

            shared = Path(tmp) / "shared-hooks"
            shared.mkdir()
            env_shared = {**env, "GIT_CONFIG_COUNT": "1", "GIT_CONFIG_KEY_0": "core.hooksPath", "GIT_CONFIG_VALUE_0": str(shared)}
            external = doctor._check_git_hooks_active(root, env=env_shared)  # type: ignore[attr-defined]
            self.assertFalse(external["ok"])
            self.assertIn("--install-hooks", external["fix_cmd"])

            report = run_doctor(root, env=env_shared) if "env" in inspect.signature(run_doctor).parameters else None
            if report is None:
                with mock.patch.dict(os.environ, {"GIT_CONFIG_COUNT": "1", "GIT_CONFIG_KEY_0": "core.hooksPath",
                                                   "GIT_CONFIG_VALUE_0": str(shared)}):
                    report = run_doctor(root)
            self.assertTrue(report["ok"], msg=json.dumps(report, indent=2))
            probe = next(c for c in report["checks"] if c["name"] == "git_hooks_active")
            self.assertFalse(probe["required"])
            self.assertFalse(probe["ok"])

            buf = io.StringIO()
            with mock.patch.dict(os.environ, {"GIT_CONFIG_COUNT": "1", "GIT_CONFIG_KEY_0": "core.hooksPath",
                                              "GIT_CONFIG_VALUE_0": str(shared)}), contextlib.redirect_stdout(buf):
                rc = doctor.main(["--repo-root", str(root)])
            self.assertEqual(rc, 0, msg=buf.getvalue())
            self.assertIn("[DOCTOR] PASS", buf.getvalue())
            self.assertIn("checks=13/13", buf.getvalue())
            self.assertIn("[ADVISORY] git_hooks_active", buf.getvalue())

            res = install_hooks(root, env=env)
            self.assertTrue(res["ok"], msg=json.dumps(res, indent=2))
            report_ok = run_doctor(root, env=env)
            self.assertTrue(report_ok["ok"], msg=json.dumps(report_ok, indent=2))
            self.assertEqual(sum(1 for c in report_ok["checks"] if c["required"]), 13)
            self.assertTrue(all(c["ok"] for c in report_ok["checks"]), msg=json.dumps(report_ok["checks"], indent=2))
            probe_ok = next(c for c in report_ok["checks"] if c["name"] == "git_hooks_active")
            self.assertTrue(probe_ok["ok"], msg=json.dumps(report_ok["checks"], indent=2))

    def test_existing_foreign_hook_is_backed_up_not_destroyed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root, env = _baseline_repo(Path(tmp))
            hook = root / ".git" / "hooks" / "pre-commit"
            hook.parent.mkdir(parents=True, exist_ok=True)
            hook.write_text("#!/bin/sh\necho foreign\n", encoding="utf-8")
            res = install_hooks(root, env=env)
            self.assertTrue(res["ok"])
            self.assertTrue(res["changed"])
            self.assertTrue(res["backup"].endswith("pre-commit.mde-backup"), msg=res["backup"])
            self.assertEqual(Path(res["backup"]).read_text(encoding="utf-8"), "#!/bin/sh\necho foreign\n")
            self.assertIn("./verify-fast", hook.read_text(encoding="utf-8"))

    def test_doctor_cli_installs_hook_and_git_rejects_l0_violating_commit(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root, env = _baseline_repo(Path(tmp))
            proc = subprocess.run(
                [str(Path(__file__).resolve().parents[2] / "bin" / "doctor"), "--repo-root", str(root), "--install-hooks", "--json"],
                cwd=root,
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)
            report = json.loads(proc.stdout)
            self.assertTrue(report["ok"], msg=proc.stdout)
            self.assertTrue(report["hook"]["ok"])
            self.assertTrue(report["hook"]["changed"])
            self.assertEqual(Path(report["hook"]["path"]), root / ".git" / "hooks" / "pre-commit")

            # Non-JSON mode prints the hook as a check line.
            proc2 = subprocess.run(
                [str(Path(__file__).resolve().parents[2] / "bin" / "doctor"), "--repo-root", str(root), "--install-hooks"],
                cwd=root,
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertEqual(proc2.returncode, 0, msg=proc2.stdout + proc2.stderr)
            self.assertIn("[OK] git_pre_commit_hook", proc2.stdout)

            vf_shim = root / "verify-fast"
            vf_shim.write_text(f"#!/usr/bin/env bash\nexec {Path(__file__).resolve().parents[2]}/bin/verify-fast --repo-root \"{root}\" \"$@\"\n", encoding="utf-8")
            vf_shim.chmod(0o755)
            # The hook is live: a commit introducing an L0 violation is refused by ./verify-fast.
            agents = root / "AGENTS.md"
            agents.write_text(agents.read_text(encoding="utf-8") + "\n- Dead: `harness/nope.sh`\n", encoding="utf-8")
            _git(root, env, "add", "AGENTS.md")
            commit = _git(root, env, "commit", "-q", "-m", "bad", check=False)
            self.assertNotEqual(commit.returncode, 0, msg="pre-commit hook must reject an L0-violating commit")
            self.assertIn("[L0:agents_map_links]", commit.stdout + commit.stderr)
            self.assertIn("fix_hint:", commit.stdout + commit.stderr)
            log = _git(root, env, "log", "--oneline")
            self.assertEqual(len(log.stdout.strip().splitlines()), 1, msg=f"commit must not have landed:\n{log.stdout}")


class TestPiWorkerAutopsy(unittest.TestCase):
    @staticmethod
    def _ev(seq: int, kind: str, tool: str | None = None, cid: str | None = None, detail: str = "", is_error: bool = False) -> dict:
        ev: dict = {"seq": seq, "round": 1, "kind": kind, "title": tool or kind, "timestamp": "2026-12-21T00:00:00Z"}
        if tool is not None:
            ev.update({"toolName": tool, "toolCallId": cid, "detail": detail, "preview": detail[:40]})
        if kind == "tool_end":
            ev.update({"isError": is_error, "durationMs": 1})
        return ev

    def _write(self, path: Path, events: list[dict], extra_lines: tuple[str, ...] = ()) -> None:
        path.write_text("\n".join([json.dumps(e) for e in events] + list(extra_lines)) + "\n", encoding="utf-8")

    def test_pi_worker_tool_events_map_to_existing_six_buckets(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "worker.events.jsonl"
            seq = iter(range(1, 10_000))
            E: list[dict] = [self._ev(next(seq), "session"), self._ev(next(seq), "thinking", detail="...")]

            def call(tool: str, start_detail: str, end_detail: str, is_error: bool = False) -> None:
                cid = f"call_{next(seq)}"
                E.append(self._ev(next(seq), "tool_start", tool, cid, start_detail))
                E.append(self._ev(next(seq), "tool_end", tool, cid, end_detail, is_error))

            for f in ("a.ts", "b.ts", "c.ts"):  # 3 consecutive reads -> discovery_friction
                call("read", f"/repo/src/{f}", "export const x = 1;")
            for _ in range(2):  # same failing prefix twice -> action_trap
                call("bash", "python3 -m pytest tests/x.py", "(no output)\n\nCommand exited with code 1", True)
            call("bash", "cat big.log", "x" * 9000 + "\n\nCommand exited with code 2", True)  # observation_noise
            call("edit", json.dumps({"path": "/repo/src/x.ts", "edits": []}), "Successfully replaced 1 block(s).")  # reset
            call("bash", "make build", "(no output)\n\nCommand exited with code 1", True)  # genuine_model_limit
            call("bash", "make test", "ok")
            call("bash", "make test", "(no output)\n\nCommand exited with code 1", True)  # state_leakage
            E.append(self._ev(next(seq), "tool_start", "bash", "call_aborted", "sleep 1000"))  # aborted in-flight call
            E.append(self._ev(next(seq), "aborted"))
            E.append({"seq": next(seq), "kind": "turn_end"})
            self._write(path, E, extra_lines=("not json", "[1,2]"))

            res = autopsy_trajectory(path)
            self.assertEqual(res["format"], "pi-worker")
            self.assertEqual(res["tool_calls"], 10)
            self.assertEqual(res["corrupt_lines_skipped"], 2)
            self.assertEqual(
                res["buckets"],
                {
                    "discovery_friction": 1,
                    "observation_noise": 1,
                    "action_trap": 1,
                    "verifier_gap": 0,
                    "state_leakage": 1,
                    "genuine_model_limit": 2,
                },
            )
            self.assertEqual(len(res["top_remediations"]), 5)

            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = calibrate_main(["autopsy", str(path)])
            self.assertEqual(rc, 0)
            self.assertIn("format=pi-worker", out.getvalue())
            self.assertIn("tool_calls=10", out.getvalue())

    def test_pi_worker_detail_parsing_and_json_command_form(self) -> None:
        from referee.calibrate import _pi_command, _pi_exit_code

        self.assertEqual(_pi_command("bash", json.dumps({"command": "ls -la", "timeout": 30})), "ls -la")
        self.assertEqual(_pi_command("bash", "cd /repo && rg foo"), "cd /repo && rg foo")
        self.assertEqual(_pi_command("read", "/repo/AGENTS.md"), "read /repo/AGENTS.md")
        self.assertEqual(_pi_command("write", json.dumps({"path": "/repo/a.ts", "content": "x"})), "write /repo/a.ts")
        self.assertEqual(
            _pi_command("apply_patch", json.dumps({"patch": "*** Begin Patch\n*** Update File: src/a.ts\n@@\n-x\n+y\n*** End Patch"})),
            "apply_patch src/a.ts",
        )
        self.assertTrue(_pi_command("codemode", json.dumps({"code": "const rs = await Promise.allSettled([tools.read({path: 'x'})]);\nreturn 1;"})).startswith("codemode "))
        self.assertEqual(_pi_exit_code("(no output)\n\nCommand exited with code 3", True), 3)
        self.assertEqual(_pi_exit_code("partial output without trailer", True), 1)
        self.assertEqual(_pi_exit_code("all good", False), 0)

        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "mixed.events.jsonl"
            pi = [
                self._ev(1, "tool_start", "bash", "call_1/1", "rg foo"),
                self._ev(2, "tool_end", "bash", "call_1/1", "no matches\nCommand exited with code 1", True),
                self._ev(3, "tool_start", "bash", "call_2/2", "rg foo"),
                self._ev(4, "tool_end", "bash", "call_2/2", "no matches\nCommand exited with code 1", True),
            ]
            canonical = [
                {"kind": "exec", "cmd": "rg foo", "exit_code": 1, "stdout_bytes": 0, "stderr_bytes": 0, "verdict": ""},
            ]
            self._write(path, pi[:2] + canonical + pi[2:])
            res = autopsy_trajectory(path)
            self.assertEqual(res["format"], "mixed")
            self.assertEqual(res["tool_calls"], 2)
            self.assertEqual(res["buckets"]["action_trap"], 2)


if __name__ == "__main__":
    unittest.main()
