# native-referee Bootstrap Templates

Parameterized, domain-neutral reference templates. `bin/init` generates the full chassis out of the box; use these snippets when retrofitting an existing repository, adding custom `ast-grep` rules, or wiring your repository's native CI platform to the 6-Point CI Contract.

| Placeholder | Meaning | Example |
| --- | --- | --- |
| `<pkg>` | Repository / CMake project name | `acme_audio_engine` |
| `<prefix>` | Public header dir, file, and tag prefix | `aae` (gives `include/aae/aae_c_api.h`, `aae-`) |
| `<PREFIX>` | Uppercase macro prefix | `AAE` (gives `AAE_ABI_VERSION`) |
| `<codeowner>` | Maintainer / team handle for `CODEOWNERS` | `@org/platform-owners` |
| `<referee-repo-url>` | Git URL of your `native-referee` repository | `git@git.example.com:platform/native-referee.git` |
| `<target-branch>` | Protected default branch name | `main` |

Do **not** rename immutable wire constants (`MDE_CHECK`, `MDE_RECORD_VECTOR`, `MDE_PRINT_STATS`, `MDE_TEST_EXIT_CODE`, `MDE_SET_VECTOR_FILE`, `mde_core`, `MDE_HOST_PROFILE`, `MDE_TEST_ALLOC_COUNTERS`, `tests/include/mde_check.h`, `[MDE_TEST_STATS]`, `[MDE_VECTOR_FILE]`).

---

## 1. Submodule & Full-Chassis Init

Run `bin/init` first (on an empty/non-existent directory), then initialize git and add `.referee`:

```bash
<path-to-native-referee>/bin/init <target_dir> --name <pkg> --prefix <prefix>
cd <target_dir>
git init -b main
git submodule add <referee-repo-url> .referee
# For local-path offline tests:
# git -c protocol.file.allow=always submodule add /path/to/native-referee .referee
```

`bin/init` automatically creates:
- Fail-closed `scripts/referee-exec.sh` + 4 executable root shims (`doctor`, `verify-fast`, `verify-gate`, `calibrate`)
- Offline tri-platform FFI sysroot (`tests/shims/sysroot/`: `jni.h`, `napi/native_api.h`, `android/log.h`, `hilog/log.h`)
- Full tri-platform `CMakeLists.txt` + `sgconfig.yml` (with `languageGlobs: cpp: ["*.mm", "*.h"]`)
- All 4 universal `ast-grep` rules & paired `rule_tests/` (`no-test-cpp-include`, `no-adapter-concurrency`, `no-adapter-raw-engine`, `no-jni-modified-utf8`)
- Multi-harness PreToolUse guard (`scripts/protected-zone-guard.py` + `.claude/settings.json`, `.pi/`, `.qwen/`, `opencode.json`) + `scripts/run-tsan-concurrency.sh`
- `spec/vectors/{schema.json,chassis_smoke_vectors.json}` + `evals/tasks/` canary seed
- Project skills (`.agents/skills/{add-triplatform-api,evolve-referee-slot}/SKILL.md`), `AGENTS.md` (`<= 75` lines) + symlinks (`CLAUDE.md`, `GEMINI.md`, `QWEN.md`, `.claude/skills`)
- Complete 17-key `spec/architecture.json`, `Dockerfile.ci`, `CODEOWNERS`, and `.gitignore`

**Retrofitting an existing repo:** run `bin/init` into `/tmp/<pkg>_scaffold`, then copy only the missing harness files into your repository without overwriting existing sources.

After customizing `CODEOWNERS`, `spec/architecture.json["ci_env_vars"]`, and `protected_globs` (plus authoring your native CI pipeline), commit and verify:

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

## 2. `scripts/referee-exec.sh` (Retrofit Reference, `chmod +x`)

Generated automatically by `bin/init`. Keep this reference when auditing or retrofitting an existing repo — it implements all five fail-closed invariants: worktree-safe fallback, dirty/untracked check, `skip-worktree`/`assume-unchanged` check, HEAD gitlink SHA lock, and `PYTHONDONTWRITEBYTECODE=1`.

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

# 1. Worktree-safe fallback to the main worktree's .referee submodule.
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

# 2. Reject dirty or untracked files inside .referee.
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

# 3. Reject hidden index flags (skip-worktree / assume-unchanged).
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

# 4. Reject HEAD gitlink SHA drift (safe on unborn HEAD).
EXPECTED_SHA="$({ git ls-tree HEAD .referee 2>/dev/null || true; } | awk '{print $3}')"
ACTUAL_SHA="$(git -C "$REF_DIR" rev-parse HEAD)"
if [[ -n "$EXPECTED_SHA" && "$EXPECTED_SHA" != "$ACTUAL_SHA" ]]; then
  echo "[REFEREE] FAIL: .referee SHA drift (expected=$EXPECTED_SHA actual=$ACTUAL_SHA)" >&2
  echo "  fix_hint: git submodule update --init .referee" >&2
  exit 2
fi

# 5. Prevent __pycache__ writes from dirtying .referee and execute.
export PYTHONDONTWRITEBYTECODE=1
exec "$REF_DIR/bin/$CMD" --repo-root "$REPO_ROOT" "$@"
```

Four identical executable root shims (`doctor`, `verify-fast`, `verify-gate`, `calibrate`; replace `<cmd>`):

```bash
#!/usr/bin/env bash
set -euo pipefail
SHIM_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
exec "$SHIM_DIR/scripts/referee-exec.sh" <cmd> "$@"
```

---

## 3. `spec/architecture.json` (18-Key Retrofit Reference)

Generated automatically by `bin/init`. Replace `<your-ci-config-path>` in `protected_globs` with your repository's **actual** CI platform config path(s) (e.g. `.github/workflows/**`, `.gitlab-ci.yml`, `Jenkinsfile`, `.buildkite/**`). Keep `project.facades.*` set to `false` unless you adopt `slot_04_host_facades`'s fixed facade paths (`MdeDynamicEngine.*`, `Java_mde_*`, `mde_harmony_module.cpp`, `phase2a_engine_vectors.json`).

```json
{
  "baseline_ref": "main",
  "ci_env_vars": [
    "GITHUB_ACTIONS",
    "GITLAB_CI",
    "BUILD_ID"
  ],
  "protected_globs": [
    "spec/**",
    "evals/**",
    ".agents/**",
    ".claude/**",
    ".pi/**",
    ".qwen/**",
    "AGENTS.md",
    "CLAUDE.md",
    "GEMINI.md",
    "QWEN.md",
    "CMakeLists.txt",
    "sgconfig.yml",
    ".referee",
    ".gitmodules",
    "<your-ci-config-path>",
    "CODEOWNERS",
    "Dockerfile.ci",
    "scripts/referee-exec.sh",
    "scripts/protected-zone-guard.py",
    "doctor",
    "verify-fast",
    "verify-gate",
    "calibrate",
    "rules/**",
    "rule_tests/**",
    "tests/include/**",
    "tests/shims/**",
    ".cursorignore",
    "opencode.json"
  ],
  "anti_cheat_skip_scan_exclude": [],
  "slo": {
    "doctor_max_sec": 2.0,
    "verify_fast_max_sec": 10.0,
    "verify_fast_nocache_max_sec": 15.0,
    "max_stdout_lines": 50,
    "required_skip_count": 0,
    "slo_window_runs": 10
  },
  "public_header_forbidden": {
    "includes": [
      "string",
      "vector",
      "memory",
      "mutex",
      "thread",
      "cstdint",
      "cstddef",
      "jni.h",
      "napi/native_api.h",
      "Foundation/Foundation.h",
      "android/log.h",
      "hilog/log.h"
    ],
    "include_prefixes": [
      "core/"
    ]
  },
  "adapter_max_loc": 200,
  "core_max_loc": 800,
  "compat_max_loc": 800,
  "agents_max_lines": 75,
  "skip_markers": [
    "XCTSkip",
    "DISABLED_",
    "disabled_test",
    ".skip(",
    "@Ignore",
    "unittest.skip",
    "pytest.mark.skip"
  ],
  "test_source_suffixes": [
    ".c",
    ".cc",
    ".cpp",
    ".cxx",
    ".h",
    ".mm",
    ".java",
    ".swift",
    ".ets",
    ".py",
    ".hpp"
  ],
  "known_top_level_dirs": [
    "core",
    "evals",
    "include",
    "rule_tests",
    "rules",
    "scripts",
    "spec",
    "tests"
  ],
  "ignored_top_level_dirs": [
    "build"
  ],
  "assertion_regex": "\\bMDE_CHECK\\s*\\(",
  "strip_comments_regex": "//[^\\n]*|/\\*[\\s\\S]*?\\*/|\\\"(?:\\\\.|[^\\\"\\\\])*\\\"|\\x27(?:\\\\.|[^\\x27\\\\])*\\x27",
  "slot_caps": {
    "max_fast_slots": 6,
    "max_gate_slots": 6
  },
  "project": {
    "public_header_dir": "include/<prefix>",
    "api_header": "include/<prefix>/<prefix>_c_api.h",
    "abi_version_macro": "<PREFIX>_ABI_VERSION",
    "compat_src_dir": "compat/src",
    "tag_prefix": "<prefix>-",
    "facades": {
      "ios": false,
      "android": false,
      "harmony": false
    }
  }
}
```

---

## 4. `sgconfig.yml` & Custom `ast-grep` Rules

`bin/init` generates `sgconfig.yml` with `languageGlobs` (required so ObjC++ `.mm` and C99 `.h` files scan as C++) and all 4 universal rules.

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

### Adding a custom rule (`rules/no-stdout-printf.yml` + `rule_tests/no-stdout-printf-test.yml`)

Use qualified/specific AST patterns (never bare `pattern: cout`). In `ast-grep 0.51.4`, standalone `pattern: std::cout` parses `cout` as `type_identifier` and does not match `std::cout << 1;` — use `context` + `selector: qualified_identifier`. Note that `files:` globs do **not** apply to inline snippets in `ast-grep test` — verify path scoping with `ast-grep scan`.

```yaml
# rules/no-stdout-printf.yml
id: no-stdout-printf
language: cpp
severity: error
# Optional path scope (verified via `ast-grep scan`; `ast-grep test` ignores `files:` on inline snippets):
# files:
#   - "core/**"
message: Avoid direct stdout/stderr logging in core; return status codes instead.
rule:
  any:
    - pattern:
        context: "std::cout << 0;"
        selector: qualified_identifier
    - pattern:
        context: "std::cerr << 0;"
        selector: qualified_identifier
    - pattern: printf($$$)
```

```yaml
# rule_tests/no-stdout-printf-test.yml
id: no-stdout-printf
valid:
  - "int cout = 0; return cout;"
  - "return 0;"
invalid:
  - "std::cout << 1;"
  - "std::cerr << 2;"
  - 'printf("debug\n");'
```

Validate with:

```bash
ast-grep test --config sgconfig.yml --skip-snapshot-tests
```

---

## 5. Tri-Platform `CMakeLists.txt` (Retrofit Reference)

Generated automatically by `bin/init`. Auto-discovers `core/src/*.cpp`, `tests/core/*_test.cpp`, and `tests/adapters/*_test.{cpp,mm}` while preserving `mde_core`, `MDE_HOST_PROFILE`, and `MDE_TEST_ALLOC_COUNTERS=1`.

```cmake
cmake_minimum_required(VERSION 3.20)

if(NOT DEFINED CMAKE_CXX_COMPILER AND NOT DEFINED ENV{CXX})
  set(CMAKE_CXX_COMPILER clang++)
endif()
if(NOT DEFINED CMAKE_C_COMPILER AND NOT DEFINED ENV{CC})
  set(CMAKE_C_COMPILER clang)
endif()

project(<pkg> LANGUAGES C CXX)

set(MDE_HOST_PROFILE "macos-full" CACHE STRING "Host verification profile (macos-full or linux-ci)")
set(MDE_ENABLE_OBJCXX OFF)
if(APPLE AND NOT MDE_HOST_PROFILE STREQUAL "linux-ci")
  set(MDE_ENABLE_OBJCXX ON)
endif()

if(MDE_ENABLE_OBJCXX)
  if(NOT DEFINED CMAKE_OBJCXX_COMPILER AND NOT DEFINED ENV{OBJCXX})
    set(CMAKE_OBJCXX_COMPILER clang++)
  endif()
  enable_language(OBJCXX)
endif()

enable_testing()

set(MDE_REPO_ROOT "${CMAKE_SOURCE_DIR}")
set(MDE_VECTORS_FILE "${MDE_REPO_ROOT}/spec/vectors/chassis_smoke_vectors.json")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(MDE_ENABLE_OBJCXX)
  set(CMAKE_OBJCXX_STANDARD 20)
  set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
  set(CMAKE_OBJCXX_EXTENSIONS OFF)
endif()

add_compile_options(-g -O1 -fsanitize=address -fno-omit-frame-pointer)
add_compile_options("$<$<COMPILE_LANGUAGE:CXX,OBJCXX>:-Wall;-Wextra;-Werror>")
# -fno-sanitize=enum: C99 ABI boundaries may receive arbitrary integer enum values and reject them gracefully.
add_compile_options(
  "$<$<COMPILE_LANGUAGE:CXX,OBJCXX>:-fsanitize=undefined;-fno-sanitize-recover=undefined;-fno-sanitize=enum>"
)
add_link_options(-fsanitize=address -fsanitize=undefined)

find_program(MDE_CCACHE_PROGRAM ccache)
if(MDE_CCACHE_PROGRAM)
  if(NOT DEFINED CMAKE_CXX_COMPILER_LAUNCHER)
    set(CMAKE_CXX_COMPILER_LAUNCHER "${MDE_CCACHE_PROGRAM}")
  endif()
  if(NOT DEFINED CMAKE_C_COMPILER_LAUNCHER)
    set(CMAKE_C_COMPILER_LAUNCHER "${MDE_CCACHE_PROGRAM}")
  endif()
  if(MDE_ENABLE_OBJCXX AND NOT DEFINED CMAKE_OBJCXX_COMPILER_LAUNCHER)
    set(CMAKE_OBJCXX_COMPILER_LAUNCHER "${MDE_CCACHE_PROGRAM}")
  endif()
endif()

file(GLOB_RECURSE MDE_CORE_SOURCES CONFIGURE_DEPENDS "${MDE_REPO_ROOT}/core/src/*.cpp")
if(MDE_ENABLE_OBJCXX)
  file(GLOB_RECURSE MDE_IOS_SOURCES CONFIGURE_DEPENDS
    "${MDE_REPO_ROOT}/adapters/ios/*.cpp" "${MDE_REPO_ROOT}/adapters/ios/*.mm")
  file(GLOB MDE_ADAPTER_TESTS_MM CONFIGURE_DEPENDS "${MDE_REPO_ROOT}/tests/adapters/*_test.mm")
else()
  set(MDE_IOS_SOURCES "")
  set(MDE_ADAPTER_TESTS_MM "")
endif()
file(GLOB_RECURSE MDE_ANDROID_SOURCES CONFIGURE_DEPENDS
  "${MDE_REPO_ROOT}/adapters/android/*.cpp" "${MDE_REPO_ROOT}/adapters/android/*.mm")
file(GLOB_RECURSE MDE_HARMONY_SOURCES CONFIGURE_DEPENDS
  "${MDE_REPO_ROOT}/adapters/harmony/*.cpp" "${MDE_REPO_ROOT}/adapters/harmony/*.mm")
file(GLOB MDE_CORE_TESTS CONFIGURE_DEPENDS "${MDE_REPO_ROOT}/tests/core/*_test.cpp")
file(GLOB MDE_ADAPTER_TESTS_CPP CONFIGURE_DEPENDS "${MDE_REPO_ROOT}/tests/adapters/*_test.cpp")

add_library(mde_core OBJECT ${MDE_CORE_SOURCES})
target_include_directories(mde_core PRIVATE
  "${MDE_REPO_ROOT}/include"
  "${MDE_REPO_ROOT}/tests/include")
target_compile_definitions(mde_core PRIVATE MDE_TEST_ALLOC_COUNTERS=1)

function(mde_add_test name)
  set(options SYSROOT FOUNDATION)
  set(multiValueArgs SOURCES)
  cmake_parse_arguments(ARG "${options}" "" "${multiValueArgs}" ${ARGN})
  add_executable(${name} $<TARGET_OBJECTS:mde_core> ${ARG_SOURCES})
  target_include_directories(${name} PRIVATE
    "${MDE_REPO_ROOT}/include"
    "${MDE_REPO_ROOT}/tests/include")
  if(ARG_SYSROOT)
    target_include_directories(${name} PRIVATE "${MDE_REPO_ROOT}/tests/shims/sysroot")
  endif()
  target_compile_definitions(${name} PRIVATE MDE_TEST_ALLOC_COUNTERS=1)
  target_compile_options(${name} PRIVATE "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc;-std=c++20>")
  if(ARG_FOUNDATION AND MDE_ENABLE_OBJCXX)
    target_link_libraries(${name} PRIVATE "-framework Foundation")
  endif()
  if(APPLE)
    add_custom_command(TARGET ${name} POST_BUILD
      COMMAND codesign --force --sign - $<TARGET_FILE:${name}>
      VERBATIM)
  endif()
  if(EXISTS "${MDE_VECTORS_FILE}")
    add_test(NAME ${name} COMMAND $<TARGET_FILE:${name}> "${MDE_VECTORS_FILE}")
  else()
    add_test(NAME ${name} COMMAND $<TARGET_FILE:${name}>)
  endif()
endfunction()

set(MDE_TAKEN_NAMES)
foreach(test_src IN LISTS MDE_CORE_TESTS)
  get_filename_component(stem "${test_src}" NAME_WE)
  mde_add_test("${stem}" SOURCES "${test_src}")
  list(APPEND MDE_TAKEN_NAMES "${stem}")
endforeach()

set(MDE_ALL_ADAPTER_SOURCES ${MDE_IOS_SOURCES} ${MDE_ANDROID_SOURCES} ${MDE_HARMONY_SOURCES})
foreach(test_src IN LISTS MDE_ADAPTER_TESTS_CPP MDE_ADAPTER_TESTS_MM)
  get_filename_component(stem "${test_src}" NAME_WE)
  get_filename_component(filename "${test_src}" NAME)
  set(platform "")
  foreach(candidate IN ITEMS ios android harmony)
    if(filename MATCHES "^${candidate}_")
      set(platform "${candidate}")
    endif()
  endforeach()
  if(platform STREQUAL "ios")
    set(adapter_sources ${MDE_IOS_SOURCES})
    set(extra_args FOUNDATION)
  elseif(platform STREQUAL "android")
    set(adapter_sources ${MDE_ANDROID_SOURCES})
    set(extra_args SYSROOT)
  elseif(platform STREQUAL "harmony")
    set(adapter_sources ${MDE_HARMONY_SOURCES})
    set(extra_args SYSROOT)
  else()
    set(adapter_sources ${MDE_ALL_ADAPTER_SOURCES})
    set(extra_args SYSROOT FOUNDATION)
  endif()
  if(stem IN_LIST MDE_TAKEN_NAMES)
    set(name "adapters_${stem}")
  else()
    set(name "${stem}")
  endif()
  list(APPEND MDE_TAKEN_NAMES "${name}")
  mde_add_test("${name}" SOURCES ${adapter_sources} "${test_src}" ${extra_args})
endforeach()
```

---

## 6. `Dockerfile.ci` (Retrofit Reference)

Generated automatically by `bin/init`. Build and push this image (or provide an equivalent pinned Linux toolchain) for your CI platform.

```dockerfile
FROM ubuntu:24.04

ARG DEBIAN_FRONTEND=noninteractive
ARG AST_GREP_VERSION=0.51.4
ARG AST_GREP_ARCH=x86_64-unknown-linux-gnu
# Set AST_GREP_SHA256 to pin an exact release digest in mirror builds.
ARG AST_GREP_SHA256=""

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    curl \
    unzip \
    git \
    clang-18 \
    libclang-rt-18-dev \
    lld-18 \
    llvm-18 \
    cmake \
    ninja-build \
    ccache \
    python3 \
    openjdk-17-jdk-headless \
    && rm -rf /var/lib/apt/lists/* \
    && ln -sf /usr/bin/clang-18 /usr/local/bin/clang \
    && ln -sf /usr/bin/clang++-18 /usr/local/bin/clang++

RUN curl -fsSL -o /tmp/ast-grep.zip \
    "https://github.com/ast-grep/ast-grep/releases/download/${AST_GREP_VERSION}/app-${AST_GREP_ARCH}.zip" \
    && if [ -n "${AST_GREP_SHA256}" ]; then echo "${AST_GREP_SHA256}  /tmp/ast-grep.zip" | sha256sum -c -; fi \
    && unzip -o /tmp/ast-grep.zip -d /usr/local/bin \
    && rm -f /tmp/ast-grep.zip \
    && chmod +x /usr/local/bin/ast-grep \
    && ast-grep --version

ENV ASAN_OPTIONS=detect_leaks=0:abort_on_error=0:halt_on_error=1:use_sigaltstack=0 \
    CC=clang \
    CXX=clang++ \
    PYTHONDONTWRITEBYTECODE=1

WORKDIR /workspace
```

---

## 7. Platform-Agnostic Trusted-SHA CI Core Script

**Do not assume a specific CI provider's YAML format.** First detect or ask the target repository's CI platform (GitHub Actions, GitLab CI, Jenkins, Buildkite, or internal CI), author its native pipeline file, and drop this portable POSIX/bash script into its shell step.

### Portable Trusted-SHA CI Core Script

```bash
#!/usr/bin/env bash
# Runs unchanged inside ANY CI platform's shell step.
# Required env vars:
#   REFEREE_REPO_URL   - git URL of the native-referee repository
#   TARGET_BRANCH      - protected default branch (default: main)
# Optional env var (initial onboarding PR ONLY; delete immediately after merge):
#   CI_REFEREE_BOOTSTRAP_SHA - reviewed .referee gitlink SHA matching HEAD
set -euo pipefail

export CI=true
export PYTHONDONTWRITEBYTECODE=1
export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0:abort_on_error=0:halt_on_error=1:use_sigaltstack=0}"

TARGET_BRANCH="${TARGET_BRANCH:-main}"
REFEREE_REPO_URL="${REFEREE_REPO_URL:?REFEREE_REPO_URL must be set}"

# Fetch target branch metadata (checkout step must already have full history + tags, submodules disabled).
git fetch origin "$TARGET_BRANCH"

TRUSTED_SHA="$({ git ls-tree "origin/$TARGET_BRANCH" .referee 2>/dev/null || true; } | awk '{print $3}')"
GATE_BASE="origin/$TARGET_BRANCH"

if [ -z "$TRUSTED_SHA" ]; then
  HEAD_SHA="$(git ls-tree HEAD .referee | awk '{print $3}')"
  if [ -n "${CI_REFEREE_BOOTSTRAP_SHA:-}" ] && [ "$CI_REFEREE_BOOTSTRAP_SHA" = "$HEAD_SHA" ]; then
    echo "[CI] NOTICE: bootstrapping initial .referee gitlink via CI_REFEREE_BOOTSTRAP_SHA=$CI_REFEREE_BOOTSTRAP_SHA"
    TRUSTED_SHA="$CI_REFEREE_BOOTSTRAP_SHA"
    GATE_BASE="HEAD"
  else
    echo "[CI] FAIL: unable to resolve trusted .referee gitlink SHA from origin/$TARGET_BRANCH" >&2
    echo "  fix_hint: for the initial PR adding .referee, set CI_REFEREE_BOOTSTRAP_SHA=$HEAD_SHA, then delete it after merge" >&2
    exit 2
  fi
fi

# Clone native-referee outside $PWD so the PR working tree stays clean.
TRUSTED_DIR="/tmp/trusted-referee"
rm -rf "$TRUSTED_DIR"
git clone --no-checkout "$REFEREE_REPO_URL" "$TRUSTED_DIR"
git -C "$TRUSTED_DIR" checkout --detach "$TRUSTED_SHA"

# Invoke the trusted referee directly with --host-profile linux-ci (never invoke ./verify-gate or scripts/referee-exec.sh).
"$TRUSTED_DIR/bin/doctor" --repo-root "$PWD" --host-profile linux-ci --json
"$TRUSTED_DIR/bin/verify-gate" --repo-root "$PWD" --host-profile linux-ci --base "$GATE_BASE"
```

### 6-Point CI Verification Checklist

Confirm every item against the native CI file you authored before merging:

- [ ] **1. Full history, no PR submodule checkout**: checkout fetches full git history + tags (for merge-base diff) with `submodules: false`.
- [ ] **2. Target-branch Trusted-SHA bootstrap**: runs the portable script above; never executes the PR branch's `.referee/` or `scripts/referee-exec.sh`. On initial onboarding PR only, `CI_REFEREE_BOOTSTRAP_SHA == HEAD_SHA` → `GATE_BASE=HEAD`, and the variable is removed immediately after merge.
- [ ] **3. Override-proof CI environment**: sets `CI=true`, registers any runner-specific env vars in `spec/architecture.json["ci_env_vars"]`, exports `PYTHONDONTWRITEBYTECODE=1`, and sets container-safe `ASAN_OPTIONS="detect_leaks=0:abort_on_error=0:halt_on_error=1:use_sigaltstack=0"`.
- [ ] **4. Pinned Linux toolchain + `--host-profile linux-ci`**: executes inside an image built from `Dockerfile.ci` (or equivalent pinned `clang++`, `cmake >= 3.20`, `ninja >= 1.10`, `ccache >= 4.0`, `python3 >= 3.11`, JDK `8+`, pinned `ast-grep`) and passes `--host-profile linux-ci`.
- [ ] **5. Double-protected CI config & branch protection**: the platform's actual CI config path(s) (e.g. `.github/workflows/**`, `.gitlab-ci.yml`, `Jenkinsfile`) and `Dockerfile.ci` are listed in **both** `spec/architecture.json["protected_globs"]` and `CODEOWNERS`, and this check is required on the protected default branch.
- [ ] **6. Failure log retention**: `.harness/logs/*.log` is uploaded as a build artifact on failure for post-mortem (`./calibrate autopsy`).

---

## 8. `CODEOWNERS` (Retrofit Reference)

Mirror every protected path in `spec/architecture.json["protected_globs"]`. Replace `<your-ci-config-path>` with the repository's actual CI workflow/pipeline path(s).

```text
CODEOWNERS <codeowner>

# Truth & specification
spec/** <codeowner>
rules/** <codeowner>
rule_tests/** <codeowner>
tests/include/** <codeowner>
tests/shims/** <codeowner>
evals/** <codeowner>

# Build & static analysis contracts
CMakeLists.txt <codeowner>
sgconfig.yml <codeowner>

# Agent maps, skills & harness guards
AGENTS.md <codeowner>
CLAUDE.md <codeowner>
GEMINI.md <codeowner>
QWEN.md <codeowner>
.agents/** <codeowner>
.claude/** <codeowner>
.pi/** <codeowner>
.qwen/** <codeowner>
opencode.json <codeowner>
.cursorignore <codeowner>

# Referee submodule, shims & CI gate
.referee <codeowner>
.gitmodules <codeowner>
<your-ci-config-path> <codeowner>
Dockerfile.ci <codeowner>
scripts/referee-exec.sh <codeowner>
scripts/protected-zone-guard.py <codeowner>
doctor <codeowner>
verify-fast <codeowner>
verify-gate <codeowner>
calibrate <codeowner>
```

---

## 9. Agent Map Symlinks

Generated automatically by `bin/init`. Keep this snippet for retrofits:

```bash
ln -sf AGENTS.md CLAUDE.md
ln -sf AGENTS.md GEMINI.md
ln -sf AGENTS.md QWEN.md
mkdir -p .claude && ln -sfn ../.agents/skills .claude/skills
```

---

## 10. Minimal First Test (`tests/core/core_smoke_test.cpp`)

Use the immutable macros from `tests/include/mde_check.h`. Call `MDE_RECORD_VECTOR()` once per vector consumed when reading a `spec/vectors/*.json` file so `vectors_run` matches the file's entry count.

```cpp
#include "<prefix>/<prefix>_c_api.h"
#include "mde_check.h"

int main(void) {
  MDE_CHECK(<prefix>_abi_version() == <PREFIX>_ABI_VERSION);
  // When consuming a golden vector file (via argv[1] or MDE_SET_VECTOR_FILE):
  // MDE_RECORD_VECTOR();
  MDE_PRINT_STATS();
  return MDE_TEST_EXIT_CODE();
}
```
