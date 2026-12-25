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

> **Using an AI coding agent?** Open this repository directly — it ships [`.agents/skills/bootstrapping-native-referee/SKILL.md`](.agents/skills/bootstrapping-native-referee/SKILL.md) (symlinked under `.claude/skills` with `AGENTS.md` / `CLAUDE.md` / `GEMINI.md`), so your agent auto-loads the full bootstrap recipe and copy-pasteable templates.

### Prerequisites

- `clang++` (C++20 / C99 / ASan; Xcode CLT on macOS)
- `cmake >= 3.20`
- `ninja >= 1.10`
- `ccache >= 4.0`
- `ast-grep` (the `ast-grep` binary, not legacy `sg`)
- Python `3.11+` (stdlib only)
- JDK `8+` (`javac` and `java` on `PATH` for Android facade parity)

### Step 1: Scaffold the Project Skeleton

```bash
./bin/init <target_dir> --name <pkg> --prefix <abi>
```

`<target_dir>` must be non-existent or empty. To retrofit an existing repository, scaffold into a temporary directory first and manually merge the missing harness files (`spec/`, `rules/`, `rule_tests/`, `tests/include/mde_check.h`, `CMakeLists.txt`, `sgconfig.yml`, `AGENTS.md`, `CLAUDE.md`).

### Step 2: Pin `native-referee` as a Read-Only Submodule

From the target repository root, pin a tagged release SHA (or verified commit) under `.referee`:

```bash
git submodule add <native-referee-repo-url> .referee
git -C .referee checkout <tagged-release-sha>
```

Add ephemeral build and harness directories to `.gitignore`:

```gitignore
.harness/
build/
```

### Step 3: Add `scripts/referee-exec.sh` and Root Shims

Create `scripts/referee-exec.sh` (`chmod +x`) so local checkouts and git worktrees invoke `.referee` fail-closed:

```bash
#!/usr/bin/env bash
# Worktree-safe, fail-closed wrapper for the read-only .referee/ submodule.
set -euo pipefail

if [[ $# -lt 1 ]]; then
  echo "usage: scripts/referee-exec.sh <doctor|verify-fast|verify-gate|calibrate> [args...]" >&2
  exit 2
fi
CMD="$1"
shift

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
cd "$REPO_ROOT"

REF_DIR="$REPO_ROOT/.referee"
if [[ ! -e "$REF_DIR/.git" ]]; then
  COMMON_DIR="$(git rev-parse --git-common-dir)"
  if [[ "$COMMON_DIR" != /* ]]; then
    COMMON_DIR="$REPO_ROOT/$COMMON_DIR"
  fi
  MAIN_REF="$(cd "$COMMON_DIR/.." && pwd)/.referee"
  if [[ -e "$MAIN_REF/.git" ]]; then
    REF_DIR="$MAIN_REF"
  else
    echo "[REFEREE] FAIL: .referee submodule is not initialized" >&2
    echo "  fix_hint: git submodule update --init .referee" >&2
    exit 2
  fi
fi

# Fail closed if the submodule working tree is dirty or hides edits via skip-worktree / assume-unchanged.
if ! SUB_STATUS="$(git -C "$REF_DIR" status --porcelain --untracked-files=all)"; then
  echo "[REFEREE] FAIL: unable to inspect .referee working tree status" >&2
  echo "  fix_hint: git submodule update --init --force .referee" >&2
  exit 2
fi
if [[ -n "$SUB_STATUS" ]]; then
  echo "[REFEREE] FAIL: .referee working tree is dirty (tamper or local edits detected)" >&2
  echo "  fix_hint: git -C \"$REF_DIR\" status && git submodule update --init --force .referee" >&2
  exit 2
fi
if ! HIDDEN_FLAGS="$(git -C "$REF_DIR" ls-files -v | awk '/^[a-zS] / {print $0; exit 0}')"; then
  echo "[REFEREE] FAIL: unable to inspect .referee index flags" >&2
  echo "  fix_hint: git -C \"$REF_DIR\" update-index --no-skip-worktree --no-assume-unchanged && git submodule update --init --force .referee" >&2
  exit 2
fi
if [[ -n "$HIDDEN_FLAGS" ]]; then
  echo "[REFEREE] FAIL: .referee contains skip-worktree or assume-unchanged entries ($HIDDEN_FLAGS)" >&2
  echo "  fix_hint: git -C \"$REF_DIR\" update-index --no-skip-worktree --no-assume-unchanged && git submodule update --init --force .referee" >&2
  exit 2
fi

# Fail closed if the submodule HEAD SHA drifts from the gitlink recorded in HEAD.
EXPECTED_SHA="$({ git ls-tree HEAD .referee 2>/dev/null || true; } | awk '{print $3}')"
ACTUAL_SHA="$(git -C "$REF_DIR" rev-parse HEAD)"
if [[ -n "$EXPECTED_SHA" && "$EXPECTED_SHA" != "$ACTUAL_SHA" ]]; then
  echo "[REFEREE] FAIL: .referee SHA drift (expected=$EXPECTED_SHA actual=$ACTUAL_SHA)" >&2
  echo "  fix_hint: git submodule update --init .referee" >&2
  exit 2
fi

export PYTHONDONTWRITEBYTECODE=1
exec "$REF_DIR/bin/$CMD" --repo-root "$REPO_ROOT" "$@"
```

Add the four executable root shims (`doctor`, `verify-fast`, `verify-gate`, `calibrate`):

```bash
for cmd in doctor verify-fast verify-gate calibrate; do
  printf '#!/usr/bin/env bash\nset -euo pipefail\nexec "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/scripts/referee-exec.sh" %s "$@"\n' "$cmd" > "$cmd"
  chmod +x "$cmd"
done
```

### Step 4: Configure `spec/architecture.json`, `sgconfig.yml`, and `AGENTS.md`

1. Update `spec/architecture.json`:
   - Add `"scripts"` (and any other top-level directories you introduce) to `known_top_level_dirs`.
   - Protect `.referee`, `.gitmodules`, and `scripts/referee-exec.sh` inside `protected_globs`.
   - Set the `project.*` fields (`public_header_dir`, `api_header`, `abi_version_macro`, `compat_src_dir`, `tag_prefix`, `facades`). Leave `project.facades` flags `false` until you adopt the built-in facade layout (see caveat below).
   - If your CI runner sets provider-specific environment variables instead of `CI`, list them in `ci_env_vars` (the guard always treats `CI` plus `ci_env_vars` as CI mode).
2. Update `sgconfig.yml` so Objective-C++ and C/C++ headers are scanned:
   ```yaml
   ruleDirs:
     - rules
   testConfigs:
     - testDir: rule_tests
   languageGlobs:
     cpp:
       - "*.mm"
       - "*.h"
   ```
3. Keep `AGENTS.md` at `<= 75` lines (enforced by `agents_max_lines`) and maintain `CLAUDE.md -> AGENTS.md` as a symlink so all tools share one guide.

### Step 5: Initial Commit & Verification Loop

```bash
git add -A && git commit -m "chore: bootstrap native-referee harness"
./doctor --install-hooks
./verify-fast
./verify-fast --no-cache
ast-grep test --config sgconfig.yml --skip-snapshot-tests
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

- **Declarative AST rules:** Add paired `rules/<id>.yml` and `rule_tests/<id>-test.yml`. Run `ast-grep test --config sgconfig.yml --skip-snapshot-tests` to verify fixtures; `slot_01_ast_grep` automatically scans every rule during `./verify-fast`.
- **Tri-platform builds & golden vectors:** Extend `CMakeLists.txt` with globbed adapter targets (`adapters/ios/*.mm`, `adapters/android/*.cpp`, `adapters/harmony/*.cpp`), add compile-only shims under `tests/shims/sysroot`, and add golden vector files under `spec/vectors/`. Register any new top-level directory in `spec/architecture.json` `known_top_level_dirs`.
- **Zero-skip policy:** Keep `required_skip_count: 0`. `guard.py` rejects `skip_markers` (`XCTSkip`, `DISABLED_`, `disabled_test`, `.skip(`, `@Ignore`, `unittest.skip`, `pytest.mark.skip`) added to test sources.

---

## Trusted-SHA Linux CI Gate & Governance

Never execute the pull request branch's own `.referee` checkout in CI — a PR could otherwise tamper with the verifier that grades it.

1. Fetch the target branch (`origin/$TARGET_BRANCH`) and resolve the trusted referee gitlink SHA:
   ```bash
   TRUSTED_SHA="$({ git ls-tree "origin/$TARGET_BRANCH" .referee 2>/dev/null || true; } | awk '{print $3}')"
   GATE_BASE="origin/$TARGET_BRANCH"
   if [[ -z "$TRUSTED_SHA" ]]; then
     HEAD_SHA="$(git ls-tree HEAD .referee | awk '{print $3}')"
     test -n "${CI_REFEREE_BOOTSTRAP_SHA:-}" && test "$CI_REFEREE_BOOTSTRAP_SHA" = "$HEAD_SHA"
     TRUSTED_SHA="$CI_REFEREE_BOOTSTRAP_SHA"
     GATE_BASE="HEAD"
   fi
   ```
   `CI_REFEREE_BOOTSTRAP_SHA` is used only for the initial bootstrap PR before `.referee` exists on the target branch (setting `GATE_BASE=HEAD` prevents `CI=true` from rejecting the newly added protected bootstrap files; delete the variable once merged).
2. Clone `native-referee` outside `$PWD` to `/tmp/trusted-referee`, check out `"$TRUSTED_SHA"`, and run the gate against the PR working tree with `CI=true`:
   ```bash
   rm -rf /tmp/trusted-referee
   git clone --no-checkout <native-referee-repo-url> /tmp/trusted-referee
   git -C /tmp/trusted-referee checkout --detach "$TRUSTED_SHA"
   CI=true PYTHONDONTWRITEBYTECODE=1 /tmp/trusted-referee/bin/verify-gate \
     --repo-root "$PWD" \
     --host-profile linux-ci \
     --base "$GATE_BASE"
   ```
   Note: `--host-profile linux-ci` is intentionally rejected on `darwin` (macOS must run `macos-full`).
3. Protect truth, referee, and CI governance files in `CODEOWNERS`:
   `.referee`, `.gitmodules`, `scripts/referee-exec.sh`, `spec/`, `rules/`, `rule_tests/`, `tests/include/`, `CMakeLists.txt`, `sgconfig.yml`, `AGENTS.md`, `CLAUDE.md`, and your CI workflow file.

---

## CLI Reference & Maintainer Self-Test

| Command | Flags & Behavior |
| --- | --- |
| `./bin/init <target_dir> --name <pkg> --prefix <abi>` | Generates a white-box C++20 tri-platform skeleton in an empty directory. |
| `./bin/doctor [--repo-root <repo>] [--host-profile {macos-full,linux-ci}] [--json] [--install-hooks]` | Probes toolchain prerequisites and optionally installs the git `pre-commit` hook (`./verify-fast`). |
| `./bin/verify-fast [--repo-root <repo>] [--host-profile {macos-full,linux-ci}] [--no-cache] [--filter <sub_str>]` | Runs all fast-lane slots (ast-grep, header/docs sensors, CMake + Ninja + ccache build and tests). |
| `./bin/verify-gate --repo-root <repo> [--host-profile {macos-full,linux-ci}] [--base <ref>]` | Runs anti-cheat guard checks plus uncached fast/gate verification against `--base` (default: `spec/architecture.json` `baseline_ref`). |
| `./bin/calibrate [--repo-root <repo>] <subcommand>` | Subcommands: `slo [--json]`, `autopsy <path> [--json]`, `canary [--json]`. |
| `./bin/verify-harness [--relock]` | Maintainer self-test verifying `spec/kernel.lock` integrity, kernel purity, slot protocol, and selftests against `fixtures/sample_repo/`. `--relock` rewrites `spec/kernel.lock` (Tier-A override). |
