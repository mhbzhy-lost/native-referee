# native-referee

Independent, read-only, RL-isomorphic verification engine for C++20 / C99 ABI / iOS / Android / HarmonyOS repositories.

It runs as a pinned, read-only git submodule (`.referee`) inside a business repository so verification rules, build contracts, and anti-cheat guards stay decoupled from the code under test.

## Architecture (3 Layers)

| Layer | Location | Responsibility |
| --- | --- | --- |
| **Layer 1: Kernel** | `referee/kernel/` (`contracts.py`, `distiller.py`, `guard.py`, `scheduler.py`, `telemetry.py`) | Language-agnostic contracts, output distiller, Tier-A/Tier-B guard, slot scheduler, and metrics. Locked by `spec/kernel.lock`. |
| **Layer 2: CLI** | `bin/` (`doctor`, `verify-fast`, `verify-gate`, `calibrate`, `init`, `verify-harness`) | Thin entrypoints that parse flags, invoke kernel/slots, and emit distilled verdicts. |
| **Layer 3: Slots & Rules** | `referee/slots/` + business repo `rules/` | Built-in verification slots (`slot_01_ast_grep`, `slot_02_header_and_docs`, `slot_03_cmake_ninja`, `slot_04_host_facades`) paired with repo-owned `ast-grep` rules. |

---

## Quick Start: Bootstrapping a Business Repository

> **Using an AI coding agent?** Open this repository directly — it ships [`.agents/skills/bootstrapping-native-referee/SKILL.md`](.agents/skills/bootstrapping-native-referee/SKILL.md) (symlinked under `.claude/skills` with `AGENTS.md` / `CLAUDE.md` / `GEMINI.md`), so your agent auto-loads the full bootstrap recipe, platform-agnostic CI contract, and copy-pasteable templates.

### Prerequisites

- `clang++` (C++20 / C99 / ASan; Xcode CLT on macOS)
- `cmake >= 3.20`
- `ninja >= 1.10`
- `ccache >= 4.0`
- `ast-grep` (the `ast-grep` binary, not legacy `sg`)
- Python `3.11+` (stdlib only)
- JDK `8+` (`javac` and `java` on `PATH` for Android facade parity)

### Step 1: Scaffold the Full Chassis

```bash
./bin/init <target_dir> --name <pkg> --prefix <abi>
```

`<target_dir>` must be non-existent or empty. `bin/init` generates the complete chassis out of the box:

- Fail-closed `scripts/referee-exec.sh` + 4 executable root shims (`doctor`, `verify-fast`, `verify-gate`, `calibrate`)
- Offline tri-platform FFI sysroot (`tests/shims/sysroot/`: `jni.h`, `napi/native_api.h`, `android/log.h`, `hilog/log.h`)
- Full tri-platform `CMakeLists.txt` + `sgconfig.yml` (with `languageGlobs: cpp: ["*.mm", "*.h"]`)
- All 4 universal `ast-grep` rules & paired `rule_tests/` (`no-test-cpp-include`, `no-adapter-concurrency`, `no-adapter-raw-engine`, `no-jni-modified-utf8`)
- Multi-harness PreToolUse protection (`scripts/protected-zone-guard.py` + `.claude/settings.json`, `.pi/`, `.qwen/`, `opencode.json`) + `scripts/run-tsan-concurrency.sh`
- `spec/vectors/{schema.json,chassis_smoke_vectors.json}` + `evals/tasks/` canary seed (so `./calibrate canary` passes out of the box)
- Project-level skills (`.agents/skills/{add-triplatform-api,evolve-referee-slot}/SKILL.md`), `AGENTS.md` (`<= 75` lines) + symlinks (`CLAUDE.md`, `GEMINI.md`, `QWEN.md`, `.claude/skills`)
- Complete 17-key `spec/architecture.json`, `Dockerfile.ci`, `CODEOWNERS`, and `.gitignore`

To **retrofit an existing repository**, run `bin/init` into an empty temp directory (`/tmp/<pkg>_scaffold`) and merge only the missing harness files without overwriting existing sources.

### Step 2: Pin `native-referee` as a Read-Only Submodule

From the target repository root, initialize git (if new) and pin a tagged release SHA under `.referee`:

```bash
cd <target_dir>
git init -b main
git submodule add <native-referee-repo-url> .referee
git -C .referee checkout <tagged-release-sha>
```

For local-path offline tests, add `-c protocol.file.allow=always` before `submodule add`.

### Step 3: Customize Protection & CI Config Paths

1. **`CODEOWNERS`**: replace `@<codeowner>` with the maintainer team handle.
2. **`spec/architecture.json`**:
   - Register any runner-specific environment variables in `ci_env_vars` (the guard always treats `CI` plus `ci_env_vars` as CI mode).
   - Add your repository's actual CI workflow/pipeline config path(s) to `protected_globs` (and mirror them in `CODEOWNERS`).
   - Customize `project.*` fields if needed; keep `project.facades.*` at `false` unless adopting `slot_04_host_facades`'s fixed layout.
3. **Native CI pipeline**: detect your repository's CI platform and author its native pipeline file satisfying the 6-Point CI Contract below.

### Step 4: Initial Commit & 6-Command Verification Gate

```bash
git add -A && git commit -m "chore: bootstrap native-referee harness"
./doctor --install-hooks
./verify-fast
./verify-fast --no-cache
ast-grep test --config sgconfig.yml --skip-snapshot-tests
./calibrate canary
./verify-gate --base HEAD
```

---

## Protocol Constants vs Parameterized Project Fields

### Immutable Referee Wire Constants

These identifiers form the contract between `native-referee` slots and test binaries. Do **not** rename them in generated projects.

| Constant | Role |
| --- | --- |
| `[MDE_TEST_STATS]` | Stdout summary line parsed by slots (`vectors_run=`, `checks_run=`, optional `failures=`). |
| `[MDE_VECTOR_FILE]` | Stdout line declaring which golden vector file a test binary consumed. |
| `mde_check.h` | Shared C/C++ test assertion header under `tests/include/`. |
| `MDE_CHECK` | Assertion macro matched by `assertion_regex` to prevent silent assertion deletion. |
| `MDE_RECORD_VECTOR` | Macro called once per consumed golden vector entry. |
| `MDE_PRINT_STATS` | Macro emitting `[MDE_TEST_STATS]` at test exit. |
| `MDE_TEST_EXIT_CODE` | Macro returning the process exit code from test stats. |
| `mde_core` | CMake `OBJECT` library target compiled by `slot_03_cmake_ninja`. |
| `MDE_HOST_PROFILE` | CMake definition passed by `slot_03_cmake_ninja` (`macos-full` or `linux-ci`). |
| `MDE_TEST_ALLOC_COUNTERS` | Preprocessor flag (`-DMDE_TEST_ALLOC_COUNTERS=1`) enabling buffer-leak tracking. |

### Parameterized `spec/architecture.json["project"]` Fields

| Field | Default Template Value | Purpose |
| --- | --- | --- |
| `public_header_dir` | `include/<prefix>` | Directory holding pure C99 public headers. |
| `api_header` | `include/<prefix>/<prefix>_c_api.h` | Primary C99 ABI header path. |
| `abi_version_macro` | `<PREFIX>_ABI_VERSION` | ABI version macro checked for consistency. |
| `compat_src_dir` | `compat/src` | Compatibility layer source directory. |
| `tag_prefix` | `<prefix>-` | Release tag prefix. |
| `facades` | `{"ios": false, "android": false, "harmony": false}` | Enables/disables `slot_04_host_facades` targets. |

> **Caveat (`slot_04_host_facades`):** When `project.facades` flags are all `false`, `slot_04_host_facades` runs no targets and passes cleanly. When any flag is set to `true`, the slot currently enforces fixed paths and symbol conventions (`adapters/harmony/mde_harmony_module.cpp`, `platforms/harmony/types/libmdenative/Index.d.ts`, `platforms/harmony/ets/MdeDynamicEngine.ets`, `platforms/android/java/mde/Native*.java` / `Java_mde_*`, `platforms/ios/include/MdeDynamicEngine.h`, `platforms/ios/swift/MdeDynamicEngine.swift`, and `spec/vectors/phase2a_engine_vectors.json`).

---

## Extending Verification Without Editing `.referee`

- **Declarative AST rules:** Add paired `rules/<id>.yml` and `rule_tests/<id>-test.yml`. Run `ast-grep test --config sgconfig.yml --skip-snapshot-tests` to verify fixtures; `slot_01_ast_grep` automatically scans every rule during `./verify-fast`. (In `ast-grep 0.51.4`, use `context` + `selector: qualified_identifier` for qualified names like `std::cout`.)
- **Tri-platform builds & golden vectors:** `CMakeLists.txt` auto-discovers `core/src/*.cpp`, `adapters/{ios,android,harmony}/*.{cpp,mm}`, and `tests/{core,adapters}/*_test.{cpp,mm}` against `tests/shims/sysroot` and `spec/vectors/`. Register any new top-level directory in `spec/architecture.json` `known_top_level_dirs`.
- **Zero-skip policy:** Keep `required_skip_count: 0`. `guard.py` rejects `skip_markers` (`XCTSkip`, `DISABLED_`, `disabled_test`, `.skip(`, `@Ignore`, `unittest.skip`, `pytest.mark.skip`) added to test sources.

---

## Platform-Agnostic 6-Point CI Contract

Never execute the pull request branch's own `.referee` or `scripts/referee-exec.sh` in CI — a PR could otherwise tamper with the verifier that grades it. Because CI platforms vary (GitHub Actions, GitLab CI, Jenkins, Buildkite, internal CI), detect your repository's CI platform first and author its native pipeline file satisfying **all 6 invariants** (portable bash core script in [`.agents/skills/bootstrapping-native-referee/references/templates.md`](.agents/skills/bootstrapping-native-referee/references/templates.md)):

1. **Full git history & no PR submodule checkout:** fetch full history + tags (for merge-base diff) with `submodules: false`.
2. **Target-branch Trusted-SHA bootstrap:** resolve the `.referee` gitlink SHA from `origin/<target-branch>`, clone `native-referee` outside `$PWD` (e.g. `/tmp/trusted-referee`), check out that exact SHA detached, and invoke `/tmp/trusted-referee/bin/doctor` and `verify-gate` directly. Only on the initial onboarding PR (when `origin/<target-branch>` has no `.referee` yet), allow a one-time verified fallback (`CI_REFEREE_BOOTSTRAP_SHA == HEAD_SHA` → `GATE_BASE=HEAD`), then delete `CI_REFEREE_BOOTSTRAP_SHA` immediately after merge.
3. **Override-proof CI environment:** set `CI=true`, register any runner-specific env vars in `spec/architecture.json["ci_env_vars"]`, export `PYTHONDONTWRITEBYTECODE=1`, and set container-safe `ASAN_OPTIONS="detect_leaks=0:abort_on_error=0:halt_on_error=1:use_sigaltstack=0"`.
4. **Pinned Linux toolchain + `--host-profile linux-ci`:** run inside a pinned Linux environment built from `Dockerfile.ci` (or equivalent pinned `clang++`, `cmake >= 3.20`, `ninja >= 1.10`, `ccache >= 4.0`, `python3 >= 3.11`, JDK `8+`, pinned `ast-grep`) and pass `--host-profile linux-ci` (rejected on `darwin`).
5. **Double-protected CI config & branch protection:** add the platform's CI config path(s) (e.g. `.github/workflows/**`, `.gitlab-ci.yml`, `Jenkinsfile`) and `Dockerfile.ci` to **both** `spec/architecture.json["protected_globs"]` and `CODEOWNERS`, and require this check on the protected default branch.
6. **Failure log retention:** upload `.harness/logs/*.log` as build artifacts on failure for post-mortem (`./calibrate autopsy`).

---

## CLI Reference & Maintainer Self-Test

| Command | Flags & Behavior |
| --- | --- |
| `./bin/init <target_dir> --name <pkg> --prefix <abi>` | Generates the full C++20 tri-platform chassis (shims, sysroot, rules, guards, skills, vectors, canary seed, CI Dockerfile) in an empty directory. |
| `./bin/doctor [--repo-root <repo>] [--host-profile {macos-full,linux-ci}] [--json] [--install-hooks]` | Probes toolchain prerequisites and optionally installs the git `pre-commit` hook (`./verify-fast`). |
| `./bin/verify-fast [--repo-root <repo>] [--host-profile {macos-full,linux-ci}] [--no-cache] [--filter <sub_str>]` | Runs all fast-lane slots (ast-grep, header/docs sensors, CMake + Ninja + ccache build and tests). |
| `./bin/verify-gate --repo-root <repo> [--host-profile {macos-full,linux-ci}] [--base <ref>]` | Runs anti-cheat guard checks plus uncached fast/gate verification against `--base` (default: `spec/architecture.json` `baseline_ref`). |
| `./bin/calibrate [--repo-root <repo>] <subcommand>` | Subcommands: `slo [--json]`, `autopsy <path> [--json]`, `canary [--json]`. |
| `./bin/verify-harness [--relock]` | Maintainer self-test verifying `spec/kernel.lock` integrity, kernel purity, slot protocol, and selftests against `fixtures/sample_repo/`. `--relock` rewrites `spec/kernel.lock` (Tier-A override). |
