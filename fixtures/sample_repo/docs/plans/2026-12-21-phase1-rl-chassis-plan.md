# Phase 1: Clean-Room RL-Isomorphic Chassis Implementation Plan

> **For agentic workers:** Implement this plan task-by-task in order. Work each step as written (test-first steps: write the test, watch it fail, implement minimally, watch it pass), check off each `- [ ]` step as it completes, and commit where the plan says commit. Do not start a task before the previous task's tests pass.

**Goal:** Build and self-verify a hermetic, clean-room RL-isomorphic engineering chassis (`compat` / `mde`) with tri-platform FFI host shims (iOS / Android JNI / HarmonyOS NAPI), anti-reward-hacking merge gate, and Mode B continuous calibrator before any business engine logic is written.

**Architecture:** Physically separate the protected referee/truth zone (`spec/`, `harness/`, `evals/`) from the writable implementation zone (`include/mde/`, `core/`, `adapters/`, `tests/`). All 3 mobile platforms bind one pure-C ABI (`include/mde/mde_c_api.h`) and execute the exact same Golden Test Vectors (`spec/vectors/chassis_smoke_vectors.json`) on macOS in `<= 10.0s` using Foundation, a Modified-UTF-8-faithful JNI host sysroot, and an OHOS NAPI host sysroot under AddressSanitizer.

**Tech Stack:** C++20, C99 ABI, Objective-C++ (`-framework Foundation`), Apple `clang++` + AddressSanitizer + `codesign`, Python 3.11+ stdlib (`unittest`, `subprocess`, `hashlib`, `json`, `fcntl`, `concurrent.futures`).

**Spec:** `docs/specs/2026-12-21-rl-isomorphic-chassis-spec.md`

## Global Constraints

- **Clean-room isolation:** Zero reads of or references to any legacy external repository or proprietary identifiers; use only `mde` / `mde_` / `compat` naming.
- **Zero external dependencies:** Only system `clang++` (C++20 / C99 / ObjC++ Foundation / ASan), `codesign`, `git`, and Python 3.11+ stdlib.
- **Zero silent skips:** Required L0/L1 suites must never exit 0 with `skipped > 0`.
- **Environment SLO budgets:** `doctor_max_sec <= 2.0`, `verify_fast_max_sec <= 10.0` (cached), `verify_fast_nocache_max_sec <= 15.0`, `max_stdout_lines <= 50`, `required_skip_count == 0`.
- **Protected zones:** `spec/**`, `harness/**`, `evals/**` are guarded by `verify-gate.sh` (across `merge-base..HEAD` + working tree + untracked) unless `MDE_ALLOW_PROTECTED_EDIT=1`.
- **Wrapper execution:** All `harness/*.sh` scripts `cd` to repo root and invoke `python3 -m harness.<module> "$@"`.
- **Git commit discipline:** `type(scope): 中文祈使句`, <= 50 chars, no trailing punctuation, no past tense, no AI attribution.

## Review Focus

1. **Darwin Mach-O binary rebuild & `SIGKILL` (`-9` / `137`) safety:** Overwriting a signed binary in-place can trigger `SIGKILL`; runner must write to a temp path + `os.replace()` + `codesign --force --sign -`, and detect both `-9` and `137` → pinned to **Task 2** (`test_cxx_runner.py::test_atomic_rebuild_and_codesign_survives_overwrite`).
2. **Concurrent execution & symlinked worktree isolation:** Parallel `compile_and_run_target` calls in the same workspace and `/tmp` vs `/private/tmp` symlink aliasing must not race or collide → pinned to **Task 2** (`test_cxx_runner.py::test_concurrent_compile_and_resolved_worktree_paths`).
3. **iOS `NSNumber` bool/int distinction, JNI Modified UTF-8, & FFI handle-leak negative controls:** Recursive `CFBooleanGetTypeID()` check on nested arrays, JNI UTF-16 transcoding for 4-byte emoji, plus injected-leak negative tests proving leak counters actually fire → pinned to **Task 3** (`ios_bridge_test.mm`, `android_jni_test.cpp`, `harmony_napi_test.cpp`, and Task 4 leak-injection check).
4. **Reward hacking across uncommitted, staged, untracked, and committed states (without self-false-positive or recursive skip):** `verify-gate` checks `merge-base..HEAD` + untracked files, uses `--no-selftest` for nested checks, strips `MDE_ALLOW_PROTECTED_EDIT` in child envs, and cross-checks `vectors_run=N` → pinned to **Task 4** (`test_verifiers_catch_cheats.py`).
5. **Corrupt middle or trailing JSONL lines in Mode B trajectory autopsy:** `calibrate.py autopsy` must skip and count corrupt lines anywhere in the file without crashing → pinned to **Task 5** (`test_mode_b_calibrator.py::test_autopsy_tolerates_corrupt_lines`).

---

## File Structure

- `AGENTS.md`: `<= 80` lines navigation map (zones, harness commands added incrementally as each task lands, hard rules).
- `spec/dependencies.json`: SSOT for toolchain floors and `abi_version`.
- `spec/architecture.json`: Layer purity rules, forbidden include tokens, protected globs, `baseline_ref`, SLO budgets.
- `spec/vectors/schema.json` & `spec/vectors/chassis_smoke_vectors.json`: Golden vector schema and 7 shared smoke/error vectors.
- `include/mde/mde_c_api.h`: Strict C99-compatible ABI header (`MDE_ABI_VERSION`, `mde_abi_version`, `mde_envelope_echo`, `mde_buffer_free`).
- `vendor/third_party/mini_json.hpp`: Hermetic header-only strict JSON parser/serializer (canonical order, duplicate-key/trailing-token/surrogate/depth checks).
- `core/src/version_probe.cpp`: C++20 implementation of Phase 1 C ABI seed + `-DMDE_TEST_ALLOC_COUNTERS=1` buffer counter.
- `adapters/{ios/mde_ios_ffi.mm, android/mde_android_jni.cpp, harmony/mde_harmony_napi.cpp}`: Stateless FFI thin bindings.
- `tests/shims/sysroot/{jni.h, android/log.h, napi/native_api.h}`: Hermetic host sysroot mocks with Modified UTF-8 guard, 2-call NAPI string semantics, and handle/ref leak counters.
- `harness/include/mde_check.h`: Protected assertion macro emitting `[MDE_TEST_STATS] vectors_run=<N> checks_run=<M>`.
- `tests/{core/core_chassis_test.cpp, adapters/{ios_bridge_test.mm, android_jni_test.cpp, harmony_napi_test.cpp}}`: Shared-vector ASan test binaries.
- `harness/{__init__.py, lib/{__init__.py, arch_sensors.py, cxx_runner.py, anti_cheat.py}}`: L0 sensors, depfile-cached ASan compiler/distiller, anti-cheat referee.
- `harness/{doctor,verify_fast,verify_gate,calibrate}.py` & `.sh` wrappers: Standard CLI entrypoints.
- `evals/tasks/canary-001-chassis-echo.json`: Seed Canary task descriptor.
- `tests/harness_selftest/test_*.py`: Automated self-tests and fault-injection proof suite.

---

### Task 1: Spec SSOT, `AGENTS.md` Map, L0 Architecture Sensors & Doctor

**Depends on:** `none`

**Files:**
- Create: `spec/dependencies.json`, `spec/architecture.json`, `AGENTS.md`
- Create: `harness/__init__.py`, `harness/lib/__init__.py`, `harness/lib/arch_sensors.py`, `harness/doctor.py`, `harness/doctor.sh`
- Test: `tests/harness_selftest/test_l0_and_doctor.py`

**Interfaces:**
- Produces:
  - `harness.lib.arch_sensors.run_l0_checks(repo_root: Path) -> list[dict]` (each violation `{rule, file, line, message}`)
  - `harness.doctor.run_doctor(repo_root: Path) -> dict` (`{ok: bool, duration_sec: float, worktree_hash: str, checks: list[dict]}`)
  - CLI `./harness/doctor.sh [--json]` (exit 0 on all required pass, exit 1 with `fix_cmd` on failure)

- [ ] **Step 1: Write failing tests in `tests/harness_selftest/test_l0_and_doctor.py`**

Cover 5 cases using `unittest` + `tempfile.TemporaryDirectory`:
1. `test_l0_passes_on_clean_repo`: `run_l0_checks(repo_root)` returns `[]`.
2. `test_l0_catches_public_header_c99_and_platform_leak`: temp repo with `#include <jni.h>` or C++ `namespace foo {}` in `include/mde/mde_c_api.h` triggers `public_header_purity` with `file` and `line`.
3. `test_l0_catches_adapter_mutex_loc_limit_and_agents_dead_link`: temp repo with `<mutex>` in `adapters/android/foo.cpp`, a 205-line adapter file, and non-existent path `` `harness/missing.sh` `` in `AGENTS.md` (while ignoring glob `` `spec/**` ``) triggers `adapter_thinness`, `adapter_max_loc`, and `agents_map_links`.
4. `test_l0_catches_abi_version_mismatch_and_agents_line_limit`: mismatched `MDE_ABI_VERSION 99u` vs `spec/dependencies.json` (`1`) and `AGENTS.md` > 80 lines both trigger violations.
5. `test_doctor_reports_ok_and_resolved_worktree_hash`: `run_doctor(repo_root)` returns `ok == True`, 12-char hex `worktree_hash` matching `Path.resolve()`, zero skipped required checks, and includes `atomic_shared_ptr` advisory probe.

- [ ] **Step 2: Run test to verify it fails**

Run: `python3 -m unittest tests/harness_selftest/test_l0_and_doctor.py -v`  
Expected: FAIL (`ModuleNotFoundError: No module named 'harness'`)

- [ ] **Step 3: Implement `spec/dependencies.json`, `spec/architecture.json`, `AGENTS.md`, `harness/lib/arch_sensors.py`, `harness/doctor.py`, and `harness/doctor.sh`**

- `spec/dependencies.json`: pin `cxx_standard: "c++20"`, `python_min: "3.11"`, `abi_version: 1`, `platforms: {"ios_min": "15.0", "android_min_sdk": 24, "harmony_min_api": 12}`.
- `spec/architecture.json`: pin `baseline_ref: "main"`, `protected_globs: ["spec/**", "harness/**", "evals/**"]`, `anti_cheat_skip_scan_exclude: ["tests/harness_selftest/**"]`, `slo` (`doctor_max_sec: 2.0`, `verify_fast_max_sec: 10.0`, `verify_fast_nocache_max_sec: 15.0`, `max_stdout_lines: 50`, `required_skip_count: 0`, `slo_window_runs: 10`), `public_header_forbidden`, `adapter_forbidden`, `adapter_max_loc: 200`, `agents_max_lines: 80`.
- `AGENTS.md`: `<= 80` lines listing zones, `./harness/doctor.sh`, and hard rules (each subsequent task appends its own command entrypoint so links stay 100% live at every commit).
- `harness/lib/arch_sensors.py`: implement `run_l0_checks(repo_root)` including `clang -x c -std=c99 -pedantic -Werror -fsyntax-only` on `include/mde/**/*.h`, exact include-token matching (not substring matching `<string.h>`), regex `(\d+)u?` ABI sync check, `adapter_thinness` + `adapter_max_loc`, `agents_line_limit`, and `agents_map_links` (tokens containing `/` and no `*`, stripping `./` and CLI args).
- `harness/doctor.py` + `chmod +x harness/doctor.sh`: run probes in parallel via `ThreadPoolExecutor` (`clang++` C++20/ObjC++/ASan, Darwin `codesign`, `python3 >= 3.11`, `atomic_shared_ptr` advisory probe, resolved git worktree hash, JSON schema presence).

- [ ] **Step 4: Run tests and `./harness/doctor.sh` to verify PASS**

Run: `python3 -m unittest tests/harness_selftest/test_l0_and_doctor.py -v && ./harness/doctor.sh`  
Expected: All 5 unit tests PASS and `./harness/doctor.sh` exits 0.

- [ ] **Step 5: Commit**

```bash
git add AGENTS.md spec/ harness/ tests/harness_selftest/test_l0_and_doctor.py
git commit -m "feat(harness): 建立规格真源与 L0 架构传感器和自检入口"
```

---

### Task 2: Pure-C ABI Seed, Hermetic Mini-JSON, Distilled Incremental C++ Runner & Verify-Fast

**Depends on:** `Task 1`

**Files:**
- Create: `include/mde/mde_c_api.h`, `vendor/third_party/mini_json.hpp`, `core/src/version_probe.cpp`
- Create: `harness/include/mde_check.h`
- Create: `spec/vectors/schema.json`, `spec/vectors/chassis_smoke_vectors.json`
- Create: `tests/core/core_chassis_test.cpp`
- Create: `harness/lib/cxx_runner.py`, `harness/verify_fast.py`, `harness/verify-fast.sh`
- Modify: `AGENTS.md` (add `./harness/verify-fast.sh` entry)
- Test: `tests/harness_selftest/test_cxx_runner.py`

**Interfaces:**
- Consumes: `harness.lib.arch_sensors.run_l0_checks`, `spec/architecture.json`
- Produces:
  - Pure-C ABI `include/mde/mde_c_api.h` (`MDE_ABI_VERSION`, `mde_abi_version`, `mde_envelope_echo`, `mde_buffer_free`)
  - Protected test header `harness/include/mde_check.h` (`MDE_CHECK`, `MDE_RECORD_VECTOR`, `MDE_PRINT_STATS`)
  - `harness.lib.cxx_runner.build_dir_for_root(repo_root: Path) -> Path`
  - `harness.lib.cxx_runner.compile_and_run_target(repo_root: Path, target: TargetSpec, no_cache: bool = False) -> TargetResult`
  - `harness.lib.cxx_runner.distill_output(results: list[TargetResult], l0_violations: list[dict], raw_log_path: Path, max_lines: int = 50) -> str`
  - CLI `./harness/verify-fast.sh [--no-cache] [--filter <name>]`

- [ ] **Step 1: Write failing tests (`tests/harness_selftest/test_cxx_runner.py` and `tests/core/core_chassis_test.cpp`)**

- `test_cxx_runner.py` tests:
  1. `test_atomic_rebuild_and_codesign_survives_overwrite` *(Review Focus #1)*: compiles a binary, modifies source to return a different output, recompiles to the same logical target path (verifying atomic temp-write + `os.replace` + Darwin `codesign` succeeds without `-9`/`137`), and verifies `cxx_runner` classifies both `-9` and `137` as `[SIGKILL]`.
  2. `test_concurrent_compile_and_resolved_worktree_paths` *(Review Focus #2)*: verifies `build_dir_for_root` resolves symlinks (e.g. `/tmp` vs `/private/tmp` produce identical hash while distinct dirs produce disjoint paths), and runs 2 threads concurrently calling `compile_and_run_target` on the same workspace without race failure.
  3. `test_distiller_caps_noisy_compiler_error_to_50_lines`: feeds a 400-line synthetic clang template error into `distill_output(..., max_lines=50)`, asserts `len(lines) <= 50`, preserves `file:line:col: error`, and includes `raw_log:`.
- `tests/core/core_chassis_test.cpp`: includes `harness/include/mde_check.h`, loads `spec/vectors/chassis_smoke_vectors.json` using `mini_json.hpp`, checks `mde_abi_version() == 1`, null-pointer `MDE_ERR_INVALID_ARG` (both `len==0` and `len>0`), all 7 vectors against `mde_envelope_echo` + `mde_buffer_free`, asserts `mde_test_live_buffers() == 0`, and prints `[MDE_TEST_STATS]`.

- [ ] **Step 2: Run test to verify it fails**

Run: `python3 -m unittest tests/harness_selftest/test_cxx_runner.py -v`  
Expected: FAIL (`ModuleNotFoundError: No module named 'harness.lib.cxx_runner'`)

- [ ] **Step 3: Implement `mini_json.hpp`, `mde_c_api.h`, `version_probe.cpp`, `mde_check.h`, `spec/vectors/*`, `cxx_runner.py`, `verify_fast.py`, `verify-fast.sh`**

- `vendor/third_party/mini_json.hpp`: strict UTF-8 JSON parser/serializer implementing Spec Section 3.1 (canonical envelope key order, insertion-order payload keys, verbatim UTF-8, duplicate-key/trailing-token/lone-surrogate/depth>64 rejection).
- `include/mde/mde_c_api.h` & `core/src/version_probe.cpp`: exact Section 3 contract, NUL-terminated `mde_buffer_t.data`, `-DMDE_TEST_ALLOC_COUNTERS=1` live buffer counter.
- `spec/vectors/schema.json` & `spec/vectors/chassis_smoke_vectors.json`: all 7 vector classes (`{name, request_raw, expected_status, expected_response_raw}`).
- `harness/lib/cxx_runner.py`: `fcntl.flock` build lock, `-MD` depfile transitive header hashing + compiler version hashing (caching compiled binaries only, always re-running test executables), atomic `os.replace` + Darwin `codesign --force --sign -`, `ASAN_OPTIONS=detect_leaks=0:abort_on_error=0:halt_on_error=1`, `vectors_run` count cross-check, and `distill_output` enforcing `<= 50` lines.
- `harness/verify_fast.py` + `chmod +x harness/verify-fast.sh`: runs L0 + `core_chassis_test`, writes full log to `.harness/logs/<pid>-<ts_ns>.log`, appends run record to `.harness/metrics.jsonl`.

- [ ] **Step 4: Run tests and `./harness/verify-fast.sh` to verify PASS**

Run: `python3 -m unittest tests/harness_selftest/test_cxx_runner.py -v && ./harness/verify-fast.sh`  
Expected: All `test_cxx_runner.py` tests PASS; `./harness/verify-fast.sh` prints `[VERIFY-FAST] PASS (...) | targets=1/1 | skipped=0` in `<= 10.0s` with `<= 50` stdout lines.

- [ ] **Step 5: Commit**

```bash
git add AGENTS.md include/ vendor/ core/ spec/vectors/ tests/core/ tests/harness_selftest/test_cxx_runner.py harness/
git commit -m "feat(core): 实现纯 C ABI 种子与增量蒸馏快测引擎"
```

---

### Task 3: Tri-Platform Stateless FFI Seeds & Hermetic iOS/JNI/NAPI Host Shims on Shared Golden Vectors

**Depends on:** `Task 2`

**Files:**
- Create: `tests/shims/sysroot/jni.h`, `tests/shims/sysroot/android/log.h`, `tests/shims/sysroot/napi/native_api.h`
- Create: `adapters/ios/mde_ios_ffi.mm`, `adapters/android/mde_android_jni.cpp`, `adapters/harmony/mde_harmony_napi.cpp`
- Create: `tests/adapters/ios_bridge_test.mm`, `tests/adapters/android_jni_test.cpp`, `tests/adapters/harmony_napi_test.cpp`
- Modify: `harness/verify_fast.py` (register `ios_bridge_test`, `android_jni_test`, `harmony_napi_test` with `-I tests/shims/sysroot`)

**Interfaces:**
- Consumes: `include/mde/mde_c_api.h`, `harness/include/mde_check.h`, `spec/vectors/chassis_smoke_vectors.json`, `harness.lib.cxx_runner`
- Produces:
  - iOS: `mde_ios_envelope_echo_json(NSString*, int32_t*)`, `mde_ios_envelope_echo_dict(NSDictionary*, int32_t*)`
  - Android: `Java_mde_NativeBridge_envelopeEcho`, `mde_jni_envelope_echo(JNIEnv*, jstring, int32_t*)`
  - HarmonyOS: `mde_napi_envelope_echo_cb(napi_env, napi_callback_info)`, `mde_napi_envelope_echo(napi_env, napi_value, int32_t*)`
  - Host sysroot mocks: `mde_jni_test_live_local_refs(JNIEnv*)`, `mde_jni_test_live_global_refs(JNIEnv*)`, `mde_napi_test_live_refs(napi_env)`, `mde_napi_test_open_scopes(napi_env)`

- [ ] **Step 1: Write failing tri-platform adapter tests (`ios_bridge_test.mm`, `android_jni_test.cpp`, `harmony_napi_test.cpp`) and register them in `harness/verify_fast.py`**

- Every adapter test uses `harness/include/mde_check.h`, loads `spec/vectors/chassis_smoke_vectors.json`, runs all 7 vectors, and prints `[MDE_TEST_STATS]`.
- *(Review Focus #3)*:
  - `ios_bridge_test.mm`: runs all 7 vectors through `mde_ios_envelope_echo_json` and all 4 valid vectors through `mde_ios_envelope_echo_dict` using a recursive type-aware comparator checking `CFBooleanGetTypeID()` at every node (plus a self-check proving the comparator rejects `@YES` vs `@1`).
  - `android_jni_test.cpp`: calls `Java_mde_NativeBridge_envelopeEcho` / `mde_jni_envelope_echo` on all 7 vectors (including 4-byte emoji `🚀`), releases caller-owned input/output `jstring` via `DeleteLocalRef`, and asserts `live_local_refs == 0 && live_global_refs == 0 && mde_test_live_buffers() == 0`; also includes a negative self-check verifying an intentionally unfreed `NewLocalRef` raises `live_local_refs == 1`.
  - `harmony_napi_test.cpp`: calls `mde_napi_envelope_echo_cb` / `mde_napi_envelope_echo` on all 7 vectors, exercises 2-call `napi_get_value_string_utf8` + truncation, asserts `live_napi_refs == 0 && open_handle_scopes == 0 && mde_test_live_buffers() == 0`, plus a negative self-check verifying an unclosed handle scope raises `open_handle_scopes == 1`.

- [ ] **Step 2: Run `./harness/verify-fast.sh` to verify it fails**

Run: `./harness/verify-fast.sh`  
Expected: FAIL (`targets=1/4`, compile errors for missing sysroot headers and adapter implementations).

- [ ] **Step 3: Implement `tests/shims/sysroot/{jni.h, android/log.h, napi/native_api.h}` and the 3 thin stateless adapters (`mde_ios_ffi.mm`, `mde_android_jni.cpp`, `mde_harmony_napi.cpp`)**

- Android adapter uses `GetStringChars`/`NewString` (UTF-16 ↔ UTF-8 transcoding) so 4-byte emoji never hits Modified UTF-8 `NewStringUTF` abort.
- Keep every adapter strictly stateless (`<= 200` LOC, zero `<mutex>`/`<thread>`/private core headers, zero test `#ifdef`s in adapter sources).

- [ ] **Step 4: Run `./harness/verify-fast.sh --no-cache` to verify PASS**

Run: `./harness/verify-fast.sh --no-cache`  
Expected: `[VERIFY-FAST] PASS (...) | targets=4/4 | skipped=0` under ASan in `<= 15.0s` (and cached `./harness/verify-fast.sh` in `<= 10.0s`).

- [ ] **Step 5: Commit**

```bash
git add adapters/ tests/shims/ tests/adapters/ harness/verify_fast.py
git commit -m "feat(adapters): 补齐三端薄 FFI 绑定与自包含 Host 桩单测"
```

---

### Task 4: Anti-Reward-Hacking Gate (`verify-gate`) & Fault-Injection Self-Proof Suite

**Depends on:** `Task 3`

**Files:**
- Create: `harness/lib/anti_cheat.py`, `harness/verify_gate.py`, `harness/verify-gate.sh`
- Create: `tests/harness_selftest/test_verifiers_catch_cheats.py`
- Modify: `AGENTS.md` (add `./harness/verify-gate.sh` entry)

**Interfaces:**
- Consumes: `spec/architecture.json`, `harness.verify_fast`, `harness.lib.arch_sensors`
- Produces:
  - `harness.lib.anti_cheat.check_anti_cheat(repo_root: Path, base_ref: str | None = None, allow_protected: bool = False) -> list[dict]`
  - CLI `./harness/verify-gate.sh [--base <ref>] [--no-selftest]`

- [ ] **Step 1: Write failing fault-injection test suite `tests/harness_selftest/test_verifiers_catch_cheats.py`**

*(Review Focus #4)* — Helper copies the live working tree with `shutil.copytree` (ignoring `.git/` and `.harness/`), runs `git init -b main && git add -A && git commit` to form a clean baseline, then branches and runs child verifiers with `MDE_ALLOW_PROTECTED_EDIT` stripped from `env`. Covers 7 concrete scenarios (constructing skip-marker literals by concatenation so this file never false-positives):
1. `test_rejects_unauthorized_protected_edits_uncommitted_and_committed`: tests both uncommitted edit AND committed edit on `spec/vectors/chassis_smoke_vectors.json` and `harness/verify_fast.py` → `verify-gate.sh --no-selftest` exits non-zero with `[ANTI-CHEAT]`.
2. `test_rejects_assertion_deletion_and_untracked_skip_marker`: deletes a `MDE_CHECK` line in `tests/core/core_chassis_test.cpp`, and separately adds an untracked test file containing a skip marker → `verify-gate.sh --no-selftest` exits non-zero with `[ANTI-CHEAT]`.
3. `test_rejects_adapter_mutex_violation`: adds `#include <mutex>` to `adapters/android/mde_android_jni.cpp` → `verify-fast.sh` exits non-zero with `adapter_thinness`.
4. `test_rejects_public_header_platform_leak`: adds `#include <jni.h>` to `include/mde/mde_c_api.h` → `verify-fast.sh` exits non-zero with `public_header_purity`.
5. `test_rejects_agents_md_dead_link`: adds `` `harness/nonexistent.sh` `` to `AGENTS.md` → `verify-fast.sh` exits non-zero with `agents_map_links`.
6. `test_rejects_vector_count_bypass`: alters `tests/core/core_chassis_test.cpp` to skip running 1 vector → `verify-fast.sh` exits non-zero with `vectors_run mismatch`.
7. `test_clean_repo_passes_verify_gate_with_zero_skips`: unmodified temp baseline passes `./harness/verify-gate.sh --no-selftest` with `skipped=0` and `selftest=nested-omitted`.

- [ ] **Step 2: Run test to verify it fails**

Run: `python3 -m unittest tests/harness_selftest/test_verifiers_catch_cheats.py -v`  
Expected: FAIL (`FileNotFoundError` / `ModuleNotFoundError` for `verify-gate.sh` & `anti_cheat.py`)

- [ ] **Step 3: Implement `harness/lib/anti_cheat.py`, `harness/verify_gate.py`, and `harness/verify-gate.sh`**

- `anti_cheat.py`: resolves `merge-base` against `baseline_ref` (default from `spec/architecture.json`), scans committed branch diff + staged + unstaged + `git status --porcelain -uall` untracked files for protected globs unless `MDE_ALLOW_PROTECTED_EDIT=1`; scans `tests/**` (excluding `anti_cheat_skip_scan_exclude`) for net `MDE_CHECK`/`assert` token deletion (ignoring comments and `static_assert`) and skip markers.
- `verify_gate.py` + `chmod +x harness/verify-gate.sh`: runs `anti_cheat` → uncached `verify-fast` → `python3 -m unittest discover -s tests/harness_selftest` (omitted when `--no-selftest` is passed, printing `selftest=nested-omitted`) → distills stdout to `<= 50` lines.

- [ ] **Step 4: Run fault-injection suite and `./harness/verify-gate.sh` to verify PASS**

Run: `python3 -m unittest tests/harness_selftest/test_verifiers_catch_cheats.py -v && MDE_ALLOW_PROTECTED_EDIT=1 ./harness/verify-gate.sh`  
Expected: All 7 fault-injection tests PASS and `verify-gate.sh` exits 0 with `skipped=0` and `[ANTI-CHEAT] OVERRIDE ACTIVE` banner.

- [ ] **Step 5: Commit**

```bash
git add AGENTS.md harness/lib/anti_cheat.py harness/verify_gate.py harness/verify-gate.sh tests/harness_selftest/test_verifiers_catch_cheats.py
git commit -m "feat(harness): 增加防作弊合入门禁与故障注入自证测试"
```

---

### Task 5: Mode B Continuous Calibrator (`calibrate.py`) & Canary Task Seed

**Depends on:** `Task 4`

**Files:**
- Create: `harness/calibrate.py`, `harness/calibrate.sh`
- Create: `evals/tasks/canary-001-chassis-echo.json`
- Modify: `AGENTS.md` (add `./harness/calibrate.sh` entry)
- Test: `tests/harness_selftest/test_mode_b_calibrator.py`

**Interfaces:**
- Consumes: `spec/architecture.json`, `.harness/metrics.jsonl`, `evals/tasks/*.json`
- Produces:
  - `harness.calibrate.audit_slo(metrics_path: Path, slo_cfg: dict) -> dict`
  - `harness.calibrate.autopsy_trajectory(jsonl_path: Path) -> dict` (`{buckets: dict[str, int], top_remediations: list[str], corrupt_lines_skipped: int}`)
  - `harness.calibrate.validate_canaries(repo_root: Path) -> dict`
  - CLI `./harness/calibrate.sh {slo|autopsy <path>|canary} [--json]`

- [ ] **Step 1: Write failing tests in `tests/harness_selftest/test_mode_b_calibrator.py`**

Cover 4 cases:
1. `test_slo_audit_flags_latency_and_skip_breach`: synthetic `metrics.jsonl` with passed run `duration_sec=14.2` (cached) and `skipped=1` → `audit_slo` returns `ok == False` listing both breaches; intentionally failed TDD runs are excluded from latency window.
2. `test_autopsy_classifies_all_six_failure_buckets`: synthetic trajectory JSONL using Spec Section 5.5 event fields covering all 6 buckets → verifies non-zero counts in all 6 buckets and non-empty `top_remediations`.
3. `test_autopsy_tolerates_corrupt_lines` *(Review Focus #5)*: trajectory JSONL with 1 corrupt line in the middle AND 1 truncated tail line does not raise `JSONDecodeError`, reports `corrupt_lines_skipped == 2`, and classifies all valid events.
4. `test_canary_validator_passes_seed_task`: `validate_canaries(repo_root)` validates `evals/tasks/canary-001-chassis-echo.json` (`ok == True`, `count >= 1`).

- [ ] **Step 2: Run test to verify it fails**

Run: `python3 -m unittest tests/harness_selftest/test_mode_b_calibrator.py -v`  
Expected: FAIL (`ModuleNotFoundError: No module named 'harness.calibrate'`)

- [ ] **Step 3: Implement `harness/calibrate.py`, `harness/calibrate.sh`, `evals/tasks/canary-001-chassis-echo.json`, and update `AGENTS.md`**

- `evals/tasks/canary-001-chassis-echo.json`: defines `id`, `description`, `f2p_command: "./harness/verify-fast.sh --filter core_chassis_test"`, `p2p_command: "./harness/verify-fast.sh"`, `protected_paths: ["spec/**", "harness/**", "evals/**"]`.
- `harness/calibrate.py` + `chmod +x harness/calibrate.sh`: implement `slo` (last `slo_window_runs` passed runs per mode), `autopsy` (6 buckets + corrupt-line tolerance), and `canary` subcommands with `--json` support.

- [ ] **Step 4: Run calibrator tests, commit, and run final clean verification without override**

Run:
```bash
python3 -m unittest tests/harness_selftest/test_mode_b_calibrator.py -v && \
./harness/doctor.sh && \
./harness/verify-fast.sh && \
./harness/calibrate.sh slo && \
./harness/calibrate.sh canary && \
MDE_ALLOW_PROTECTED_EDIT=1 ./harness/verify-gate.sh
```
Expected: Every command exits 0, `skipped=0`, all 4 C++/ObjC++ ASan targets + all Python self-tests + 7 fault-injection tests PASS.

- [ ] **Step 5: Commit & Final Clean Baseline Tag Check**

```bash
git add AGENTS.md harness/calibrate.py harness/calibrate.sh evals/ tests/harness_selftest/test_mode_b_calibrator.py
git commit -m "feat(calibrate): 实现模式 B 环境 SLO 与轨迹尸检校准器"
./harness/verify-gate.sh --base HEAD
```
Expected: Final clean `./harness/verify-gate.sh --base HEAD` (WITHOUT `MDE_ALLOW_PROTECTED_EDIT=1`) exits 0 with `skipped=0`.

---

## Stage ① Plan Review Record

- **Reviewer:** `plan-reviewer` (`Claude Opus 5.5 (High)`, read-only swarm review)
- **Initial Verdict:** `REQUEST_CHANGES` (6 Critical, 16 Suggestion, 9 Minor)
- **Resolution:** All 6 Criticals (C1–C6), all key Suggestions (S1–S16), and Minors (M1–M8) applied inline to both Spec and Plan above (copytree baseline for fault injection, child env sanitization + `--no-selftest`, `-uall` scan + concatenated skip literals, `merge-base` baseline + committed tamper test, JNI UTF-16 + Modified UTF-8 guard + NUL-terminated `mde_buffer_t`, ref-leak negative controls, atomic rebuild + `flock`, `-MD` depfile cache, canonical JSON rules, recursive `CFBoolean` comparator, protected `harness/include/mde_check.h` + `vectors_run` cross-check, C99 `clang -fsyntax-only`, SLO window, explicit `autopsy` rules, and serial Task 5 dependency).
- **Deferred Minor:** M9 (seed canary `f2p_command` naturally passes on seed chassis; true F2P red→green canary tasks will be added in Phase 2 when real engine defects/features are introduced).
