---
name: bootstrapping-native-referee
description: Use when creating a new C++20/C99 cross-platform repository on native-referee, retrofitting native-referee into an existing repo, wiring .referee submodule shims or trusted-SHA Linux CI gates, or resolving native-referee protocol/slot configuration questions
---

# Bootstrapping native-referee

Wire a C++20/C99 cross-platform repo to a locked, read-only `.referee` submodule and a trusted-SHA CI gate. All copy-pasteable scripts, JSON/YAML, `CMakeLists.txt`, Docker, CI, and `CODEOWNERS` templates live in [references/templates.md](references/templates.md).

## 1. Scaffold, Lock `.referee` & Wire Fail-Closed Shims

Run `bin/init` **before** adding `.referee` (it requires an empty or non-existent directory):

- **Greenfield**: `<path-to-native-referee>/bin/init <target_dir> --name <pkg> --prefix <abi>`, then `cd <target_dir> && git init -b main && git submodule add <referee-repo-url> .referee` (for local-path offline tests, add `-c protocol.file.allow=always`). `bin/init` scaffolds `<repo>/spec/`, `<repo>/include/<prefix>/`, `<repo>/core/src/`, `<repo>/tests/core/`, `<repo>/tests/include/mde_check.h`, `<repo>/rules/`, `<repo>/rule_tests/`, `CMakeLists.txt`, `sgconfig.yml`, `AGENTS.md`, `CLAUDE.md -> AGENTS.md`, `.cursorignore`, and `<repo>/.claude/settings.json`.
- **Retrofit existing repo**: run `bin/init` into an empty temp dir (`/tmp/<pkg>_scaffold`) and merge only missing harness files without overwriting existing sources.

Never invoke `.referee/bin/*` by an ad-hoc path or naive wrapper. Create executable root shims (`doctor`, `verify-fast`, `verify-gate`, `calibrate`) routed through `<repo>/scripts/referee-exec.sh` with all 5 fail-closed invariants:

1. Worktree-safe fallback via `git rev-parse --git-common-dir` when `<repo>/.referee/.git` is absent.
2. Reject dirty/untracked files (`git -C "$REF_DIR" status --porcelain --untracked-files=all`).
3. Reject `skip-worktree`/`assume-unchanged` flags (`git -C "$REF_DIR" ls-files -v`).
4. Reject gitlink drift (`git ls-tree HEAD .referee` vs `git -C "$REF_DIR" rev-parse HEAD`).
5. `export PYTHONDONTWRITEBYTECODE=1`, then `exec "<ref_dir>/bin/<cmd>" --repo-root "<repo_root>" "$@"`.

## 2. Protocol Constants vs `<repo>/spec/architecture.json["project"]`

| Category | Names | Rule |
| --- | --- | --- |
| **Immutable wire constants** | `[MDE_TEST_STATS]`, `[MDE_VECTOR_FILE]`, `checks_run`, `vectors_run`, `failures`, `<repo>/tests/include/mde_check.h`, `MDE_CHECK`, `MDE_RECORD_VECTOR`, `MDE_PRINT_STATS`, `MDE_TEST_EXIT_CODE`, `MDE_SET_VECTOR_FILE`, `mde_core`, `MDE_HOST_PROFILE`, `MDE_TEST_ALLOC_COUNTERS`, `MDE_ALLOW_PROTECTED_EDIT`, `MDE_ALLOW_KERNEL_EDIT` | **MUST NOT rename.** |
| **Parameterized `project`** | `public_header_dir`, `api_header`, `abi_version_macro`, `compat_src_dir`, `tag_prefix`, `facades` | Customize per repo. |

- **`slot_04_host_facades`**: `project.facades.{ios,android,harmony}` defaults to `false`; keep `false` unless adopting `slot_04`'s fixed paths (`MdeDynamicEngine.*`, `Java_mde_*`, `mde_harmony_module.cpp`, `phase2a_engine_vectors.json`).
- List only top-level directories **that exist on disk** in `known_top_level_dirs` and `AGENTS.md` (add `adapters`, `docs`, `evals` once created, so backticked non-existent paths never trip `[L0:agents_map_links]`). Add custom runner variables to `ci_env_vars`.

## 3. Upgrade `bin/init` Outputs

`bin/init` emits a core-only `CMakeLists.txt` and bare `sgconfig.yml`. Always:

- Add `languageGlobs: { cpp: ["*.mm", "*.h"] }` to `sgconfig.yml`.
- Replace `CMakeLists.txt` with the tri-platform template in [references/templates.md](references/templates.md) (`MDE_HOST_PROFILE`, `OBJCXX`/Foundation/ad-hoc `codesign`, `ccache`, ASan+UBSan `-fno-sanitize=enum`, `MDE_TEST_ALLOC_COUNTERS=1`, `<repo>/adapters/` + `<repo>/tests/shims/sysroot`, `<repo>/spec/vectors/`).

## 4. Extending Verification Without Editing `.referee`

- **Never edit `<repo>/.referee/` or `<repo>/.referee/slots/`** (Tier-A locked; gitlink SHA drift fails `verify-gate`).
- **Custom checks**: add `rules/<id>.yml` + `rule_tests/<id>-test.yml`, run `ast-grep test --config sgconfig.yml --skip-snapshot-tests`. Avoid bare identifiers (`pattern: cout`). In `ast-grep 0.51.4`, standalone `pattern: std::cout` parses `cout` as `type_identifier` and misses `std::cout << 1;` — use `context` + `selector: qualified_identifier` (see [references/templates.md](references/templates.md)). `files:` globs do not match inline `ast-grep test` snippets — verify path filtering with `ast-grep scan`.
- **`AGENTS.md`**: never raise `agents_max_lines` above `75`; keep `AGENTS.md <= 75` lines and move details to `.agents/skills/<topic>/SKILL.md` or `<repo>/docs/`. Symlink `CLAUDE.md -> AGENTS.md` (optional: `GEMINI.md`, `QWEN.md`, `<repo>/.claude/skills` -> `.agents/skills`). Every backticked path with `/` must exist.
- **No skips or stubs**: never add `DISABLED_`, skip macros, or `return 0` stubs (`guard.py` blocks skip markers; `slot_03` blocks `checks_run == 0`). Commit a minimal real test with `MDE_CHECK` + `MDE_PRINT_STATS()` or defer it off-branch.

## 5. Trusted-SHA Linux CI Gate & Governance

Never run `<repo>/verify-gate` using the PR branch's `.referee` or `<repo>/scripts/referee-exec.sh` in CI. Resolve the `.referee` gitlink SHA from `origin/<target-branch>` (one-time `CI_REFEREE_BOOTSTRAP_SHA` fallback for initial onboarding only), clone that exact SHA to `/tmp/trusted-referee`, and run `/tmp/trusted-referee/bin/doctor --host-profile linux-ci --repo-root "$PWD"` and `/tmp/trusted-referee/bin/verify-gate --host-profile linux-ci --repo-root "$PWD" --base "origin/<target-branch>"` with `CI=true` and pinned `ast-grep`. Protect truth, CI, shim, and submodule paths in `CODEOWNERS` and `protected_globs`.

## Rationalizations & Red Flags

| Excuse | Counter |
| --- | --- |
| "Rename `MDE_CHECK` for branding." | Immutable wire constant; breaks `slot_03`. |
| "Run `<repo>/verify-gate` directly in CI." | Lets PRs approve their own gate edits. |
| "Bump `agents_max_lines` > 75." | Trim `AGENTS.md` and link out instead. |
| "Edit `<repo>/.referee/slots/` for a new rule." | Add `rules/<id>.yml` + `rule_tests/<id>-test.yml`. |
| "Mark flaky test `DISABLED_`." | `guard.py` / `slot_03` reject skips and 0 checks. |
| "Enable `project.facades.*` everywhere." | Requires `slot_04`'s fixed facade paths. |

**STOP immediately** on: any `<repo>/.referee/` edit, `agents_max_lines > 75`, CI calling `<repo>/verify-gate` or `<repo>/scripts/referee-exec.sh`, missing `languageGlobs`, bare `pattern: cout`, `DISABLED_` / stub tests, or unprotected shims/CI/submodule paths.

## Verification Gate

First add `.gitignore` (`.harness/`, `<repo>/build/`) and make the initial commit so `HEAD` exists and protected bootstrap files are committed:

```bash
printf '.harness/\nbuild/\n' > .gitignore
git add -A && git commit -m "chore: bootstrap native-referee harness"
./doctor --install-hooks
./verify-fast
./verify-fast --no-cache
ast-grep test --config sgconfig.yml --skip-snapshot-tests
./verify-gate --base HEAD
```
