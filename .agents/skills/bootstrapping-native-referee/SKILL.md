---
name: bootstrapping-native-referee
description: Use when creating a new C++20/C99 cross-platform repository on native-referee, retrofitting native-referee into an existing repo, wiring .referee submodule shims or trusted-SHA Linux CI gates, or resolving native-referee protocol/slot configuration questions
---

# Bootstrapping native-referee

Wire a C++20/C99 cross-platform repo to a locked, read-only `.referee` submodule and a platform-agnostic trusted-SHA Linux CI gate. Copy-pasteable retrofit templates, the portable CI shell core, and custom rule recipes live in [references/templates.md](references/templates.md).

## 1. Scaffold, Lock `.referee` & Customize

Run `bin/init` **before** adding `.referee` (it requires an empty or non-existent directory):

```bash
<path-to-native-referee>/bin/init <target_dir> --name <pkg> --prefix <abi>
cd <target_dir>
git init -b main
git submodule add <referee-repo-url> .referee
# Local-path offline tests: git -c protocol.file.allow=always submodule add /path/to/native-referee .referee
```

`bin/init` generates the full chassis out of the box:

- Fail-closed `<repo>/scripts/referee-exec.sh` + 4 executable root shims (`doctor`, `verify-fast`, `verify-gate`, `calibrate`).
- Offline FFI sysroot (`<repo>/tests/shims/sysroot/`), full tri-platform `CMakeLists.txt`, and `sgconfig.yml` (`languageGlobs: cpp: ["*.mm", "*.h"]`).
- All 4 universal `ast-grep` rules & paired `<repo>/rule_tests/` (`no-test-cpp-include`, `no-adapter-concurrency`, `no-adapter-raw-engine`, `no-jni-modified-utf8`).
- Multi-harness PreToolUse guard (`<repo>/scripts/protected-zone-guard.py`, `<repo>/.claude/settings.json`, `<repo>/.pi/`, `<repo>/.qwen/`, `opencode.json`) + `<repo>/scripts/run-tsan-concurrency.sh`.
- Golden vectors (`<repo>/spec/vectors/`), canary seed (`<repo>/evals/tasks/`), project skills (`<repo>/.agents/skills/`), `AGENTS.md` (`<= 75` lines) + symlinks (`CLAUDE.md`, `GEMINI.md`, `QWEN.md`, `<repo>/.claude/skills`), 17-key `<repo>/spec/architecture.json`, `Dockerfile.ci`, `CODEOWNERS`, and `.gitignore`.

For **existing repos**, run `bin/init` into an empty temp dir (`/tmp/<pkg>_scaffold`) and merge only missing harness files without overwriting existing sources.

After scaffolding, customize:

1. `CODEOWNERS`: replace `@<codeowner>` with the real maintainer team.
2. `<repo>/spec/architecture.json`: register runner-specific variables in `ci_env_vars` and add the repo's real CI config path(s) to `protected_globs` (mirroring `CODEOWNERS`).
3. Keep `<repo>/scripts/referee-exec.sh` untouched with all 5 fail-closed invariants (worktree fallback, clean tree, no `skip-worktree`/`assume-unchanged`, gitlink SHA lock, `PYTHONDONTWRITEBYTECODE=1`).

## 2. Protocol Constants vs `<repo>/spec/architecture.json["project"]`

| Category | Names | Rule |
| --- | --- | --- |
| **Immutable wire constants** | `[MDE_TEST_STATS]`, `[MDE_VECTOR_FILE]`, `checks_run`, `vectors_run`, `failures`, `<repo>/tests/include/mde_check.h`, `MDE_CHECK`, `MDE_RECORD_VECTOR`, `MDE_PRINT_STATS`, `MDE_TEST_EXIT_CODE`, `MDE_SET_VECTOR_FILE`, `mde_core`, `MDE_HOST_PROFILE`, `MDE_TEST_ALLOC_COUNTERS`, `MDE_ALLOW_PROTECTED_EDIT`, `MDE_ALLOW_KERNEL_EDIT` | **MUST NOT rename.** |
| **Parameterized `project`** | `public_header_dir`, `api_header`, `abi_version_macro`, `compat_src_dir`, `tag_prefix`, `facades` | Customize per repo. |

- Keep `project.facades.{ios,android,harmony}` at `false` unless adopting `slot_04`'s fixed paths (`MdeDynamicEngine.*`, `Java_mde_*`, `mde_harmony_module.cpp`, `phase2a_engine_vectors.json`).
- List only existing top-level directories in `known_top_level_dirs` and `AGENTS.md` (backticked non-existent paths trip `[L0:agents_map_links]`).

## 3. Extending Verification Without Editing `.referee`

- **Never edit `<repo>/.referee/`** (Tier-A locked; gitlink drift fails `verify-gate`).
- **Custom rules**: add `rules/<id>.yml` + `rule_tests/<id>-test.yml` and run `ast-grep test --config sgconfig.yml --skip-snapshot-tests`. Avoid bare identifiers (`pattern: cout`). In `ast-grep 0.51.4`, standalone `pattern: std::cout` misses `std::cout << 1;` — use `context` + `selector: qualified_identifier` (see [references/templates.md](references/templates.md)). Verify `files:` globs with `ast-grep scan`.
- **`AGENTS.md`**: keep `<= 75` lines; never raise `agents_max_lines`. Move details to `<repo>/.agents/skills/<topic>/SKILL.md` or `<repo>/docs/`.
- **Zero skips/stubs**: never add `DISABLED_`, skip macros, or `return 0` stubs.

## 4. Platform-Agnostic 6-Point CI Contract

**First detect or ask** the target repository's CI platform (never guess or hardcode another provider's YAML syntax), then author its native CI workflow/pipeline file satisfying **all 6 invariants** (portable bash core script in [references/templates.md](references/templates.md)):

1. **Full git history & no PR submodule checkout**: fetch full history + tags (for merge-base diff) with `submodules: false`.
2. **Target-branch Trusted-SHA bootstrap**: never execute the PR branch's `<repo>/.referee/` or `<repo>/scripts/referee-exec.sh`; resolve `.referee` gitlink SHA from `origin/<target-branch>`, clone `native-referee` outside `$PWD` (`/tmp/trusted-referee`), checkout that SHA detached, and invoke `/tmp/trusted-referee/bin/doctor` & `verify-gate`. Initial onboarding PR only (`origin/<target-branch>` lacks `.referee`): allow `CI_REFEREE_BOOTSTRAP_SHA == HEAD_SHA` → `GATE_BASE=HEAD`, then delete it after merge.
3. **Override-proof CI environment**: set `CI=true`, register any runner-specific env vars in `<repo>/spec/architecture.json["ci_env_vars"]`, export `PYTHONDONTWRITEBYTECODE=1`, and set container-safe `ASAN_OPTIONS="detect_leaks=0:abort_on_error=0:halt_on_error=1:use_sigaltstack=0"`.
4. **Pinned Linux toolchain + `--host-profile linux-ci`**: run inside a pinned Linux environment built from `Dockerfile.ci` (or equivalent pinned `clang++`, `cmake >= 3.20`, `ninja >= 1.10`, `ccache >= 4.0`, `python3 >= 3.11`, JDK `8+`, pinned `ast-grep`) and pass `--host-profile linux-ci`.
5. **Double-protected CI config & branch protection**: add the platform's actual CI config path(s) and `Dockerfile.ci` to **both** `<repo>/spec/architecture.json["protected_globs"]` and `CODEOWNERS`, and require this check on the protected default branch.
6. **Failure log retention**: upload `.harness/logs/*.log` as build artifacts on failure for post-mortem (`<repo>/calibrate autopsy`).

## Rationalizations & Red Flags

| Excuse | Counter |
| --- | --- |
| "Rename `MDE_CHECK` for branding." | Immutable wire constant; breaks `slot_03`. |
| "Run `<repo>/verify-gate` directly in CI." | Lets PRs approve their own gate edits. |
| "Hardcode a generic CI YAML template." | Detect/ask the actual CI platform first. |
| "Bump `agents_max_lines` > 75." | Trim `AGENTS.md` and link out instead. |
| "Edit `<repo>/.referee/slots/` for a new rule." | Add `rules/<id>.yml` + `rule_tests/<id>-test.yml`. |
| "Mark flaky test `DISABLED_`." | `guard.py` / `slot_03` reject skips and 0 checks. |

**STOP immediately** on: any `<repo>/.referee/` edit, `agents_max_lines > 75`, CI calling `<repo>/verify-gate` or `<repo>/scripts/referee-exec.sh`, guessed CI YAML syntax, bare `pattern: cout`, `DISABLED_` / stub tests, or unprotected CI/shim/submodule paths.

## Verification Gate

Commit the baseline first so `HEAD` exists and protected files are tracked:

```bash
git add -A && git commit -m "chore: bootstrap native-referee harness"
./doctor --install-hooks
./verify-fast
./verify-fast --no-cache
ast-grep test --config sgconfig.yml --skip-snapshot-tests
./calibrate canary
./verify-gate --base HEAD
```
