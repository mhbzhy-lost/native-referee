# Phase 2C-0: Referee Layer 3, Runtime Scoping & ABI Hardening Implementation Plan

> **For agentic workers:** Implement this plan task-by-task in order. Work each step as written (test-first steps: write the test, watch it fail, implement minimally, watch it pass), check off each `- [ ]` step as it completes, and commit where the plan says commit. Do not start a task before the previous task's tests pass.

**Goal:** Close Phase 2B audit gaps before Phase 2C-1: fix catalog targeting operators (Option A) and `meta.semver` validation, add runtime-agnostic uniform `"ability:"` lexical scoping above `mde_js_runtime_port_t` (with `test_js_vm` unwrap so delegating proxy ports stay intact), pin zero-silent-fallback runtime behavior, split `core/src/engine_c_api.cpp` from `engine_actor.cpp`, harden raw `mde_engine_*` lifetime retention (`const` + mutable `RawEngineRef`) and C-linkage exception boundaries (`guard_c`), retire `adapters/ios/mde_ios_engine_ffi.mm` onto `uint64_t` handles, and close Layer 3 referee blind spots (`.hpp`/host-language scan suffixes, `core_max_loc`, `checks_run > 0`, UBSan with `-fno-sanitize=enum` across CMake and `slot_04`, tagged-main anti-cheat fallback on `HEAD`, `git_hooks_active` advisory probe, and verified `no-adapter-raw-engine` AST rule).

**Architecture:** Tasks 1–3 touch only writable implementation/test/header-comment zones (`core/src/`, `include/mde/mde_c_api.h` comments only, `adapters/ios/`, `platforms/ios/`, `tests/`), keeping `verify-fast.sh` green at every commit. Task 4 touches protected Layer 3 referee/config files (`spec/architecture.json`, `CMakeLists.txt`, `harness/slots/`, `harness/rules/`, `harness/verify_gate.py`, `harness/doctor.py`, `harness/selftest/`) and runs **only after** human approval and explicit `MDE_ALLOW_PROTECTED_EDIT=1` grant (Stage ② / `evolve-referee-slot` Checkpoint #1). Note on ordering: `adapters/ios/mde_ios_engine_ffi.mm` is retired in Task 3 while `harness/selftest/test_slot_host_facades.py:291` is updated in Task 4 — `verify-fast.sh` does not invoke `harness/selftest/`, so Task 3 stays 100% green under `verify-fast.sh`, and Task 4 makes `verify-harness.sh` and `verify-gate.sh` 100% green. (Do not run standalone `./harness/verify-harness.sh` between Task 3 and Task 4.)

**Tech Stack:** C++20 / ObjC++20 ARC (`clang++`, ASan + UBSan `-fno-sanitize=enum`, `-Wall -Wextra -Werror`, `-DMDE_TEST_ALLOC_COUNTERS=1`), C99 ABI (`include/mde/mde_c_api.h`), optional built-in QuickJS (test/gym only), Python 3.11+ stdlib (`unittest`), CMake + Ninja + ccache, `ast-grep`, `mde-referee-v4`.

**Spec:** [2026-12-23-phase2c0-hardening-spec.md](docs/specs/2026-12-23-phase2c0-hardening-spec.md)

## Global Constraints

- **Tier-A Microkernel Immutable**: NEVER edit `harness/kernel/**` or `spec/kernel.lock` (never set `MDE_ALLOW_KERNEL_EDIT=1`).
- **Public C99 ABI Layout & Frozen Vectors Unchanged**: Do NOT change any struct layout or function signature in `include/mde/mde_c_api.h` (`MDE_ABI_VERSION == 1u`; doc comments only in Task 2) and do NOT modify `spec/vectors/*.json`.
- **Zero Silent Internal Runtime Fallback**: Each engine instance binds strictly to its single `mde_js_runtime_port_t`; unknown/unavailable `"runtime"` in `mde_engine_create_json` returns `nullptr`, and runtime failures surface deterministically without swapping runtimes inside `core/src/`.
- **Clean-Room Isolation**: Only `mde` / `mde_` / `compat` naming; zero legacy repository paths, identifiers, or runtime names.
- **Protected-Zone Discipline**: Tasks 1–3 touch zero protected files. Task 4 edits `harness/`, `spec/architecture.json`, and `CMakeLists.txt` strictly after human-granted `MDE_ALLOW_PROTECTED_EDIT=1`.
- **Adapter Hard Rules**: Every file under `adapters/**` stays `<= 200` LOC, stateless, zero `std::mutex`/`std::thread`, zero `#include "core/..."`.
- **Lock Hierarchy**: `g_handle_mu` and `port_mu` remain strictly leaf mutexes; never hold either across `mbox->post`, `run_sync`, `actor.join()`, or callbacks.
- **Test Micro-Contracts**: Every C++ test calls `MDE_RECORD_VECTOR()` once per consumed golden vector, asserts `mde_test_live_buffers() == 0 && mde_test_live_engines() == 0`, and ends with `MDE_PRINT_STATS(); return MDE_TEST_EXIT_CODE();`.
- **Commit Convention**: `type(scope): 中文祈使句` (<= 50 chars, no trailing period, zero AI signature).

## Review Focus

1. **Ability lexical wrapper + delegating proxy ports** *(Task 2)*: Ability script ending with `// trailing comment` (no newline), leading `"use strict";` Directive Prologue, line-1 `Error.stack` preservation, two abilities declaring colliding top-level `var` / `function` on QuickJS, custom external `mde_js_runtime_port_t` receiving wrapped `"ability:"` and unwrapped `"base:"` scripts, delegating proxy port (`counting_port` in `engine_concurrency_test.cpp`) wrapping `test_js_vm` continuing to pass JSON-DSL without `MALFORMED_JSON`, unknown `"runtime"` failing without fallback, and failing injected port surfacing deterministic errors without silent fallback.
2. **Catalog targeting comparator & strict `meta.semver`** *(Task 1)*: `"9"` vs `"14"` and `"9.5.0"` vs `"10.0.0"` under `gte`/`gt`/`lte`/`lt`, non-numeric `"prod"` returning `TriBool::Unknown` (fail-closed skip), explicit invalid string `"not-a-ver"` AND non-string (`2`, `true`) `meta.semver` skipping the entry while missing/`null`/`""` still falls back to `out.version` and leading-zero stripping (`"007"`) stays intact across the 14 frozen catalog vectors.
3. **Raw `mde_engine_*` concurrent destroy vs entry borrow + `engine_c_api.cpp` split** *(Task 3)*: Racing `mde_engine_destroy` against raw `mde_engine_invoke_sync` / `mde_engine_is_ready` (`const` overload) / `mde_engine_eval_script` / `mde_engine_set_*_port` must acquire `RawEngineRef` before dereferencing `engine` and never trigger ASan/UBSan or UAF; C++ exceptions never cross C-linkage boundaries (`engine_c_api.cpp`, `engine_pump.cpp`, `quickjs_runtime.cpp` ON/OFF, `version_probe.cpp`).
4. **Tagged-main anti-cheat fallback (`HEAD`, not `HEAD^`) vs clean tagged release vs 1-commit untagged repo** *(Task 4)*: Direct protected-zone commit after a `mde-*` tag on `main` (no `--base`) MUST fail `verify-gate.sh`; a clean HEAD sitting ON a `mde-*` tag MUST pass without false positive; an untagged 1-commit selftest repo still resolves cleanly to `HEAD`.
5. **`.hpp` assertion drop, `checks_run=0`, UBSan enum tolerance & forged vector precedence** *(Task 4)*: Deleting a `MDE_CHECK(...)` line in `tests/shims/phase2b_ffi_replay.hpp` fails `guard._assertion_delta`; a dummy `checks_run=0` binary fails both `slot_03` and `slot_04`; `slot_04` forged-vector-file test still reports `VECTOR_FILE` mismatch first; `engine_pump_test.cpp:422` (`static_cast<mde_sync_outcome_t>(77)`) passes under UBSan with `-fno-sanitize=enum`.

---

## File Structure

- `core/src/catalog_parser.cpp` — Route `gte`/`gt`/`lte`/`lt`/`semver_gte`/`semver_gt`/`semver_lte`/`semver_lt` through `compare_versions`; reject non-string/non-null and non-empty invalid `meta.semver`; preserve leading-zero stripping.
- `tests/core/catalog_parser_test.cpp` — Regression tests for Option A ordering operators, non-numeric fail-closed `Unknown`, and explicit invalid/non-string `meta.semver`.
- `core/src/mde_internal.hpp` — Declare `is_ability_module_key`, `wrap_ability_script`, `unwrap_ability_script`, `guard_c`, and `guard_c_void`.
- `core/src/js_bundle_envelope.cpp` — New small TU implementing `is_ability_module_key`, `wrap_ability_script`, and `unwrap_ability_script`.
- `core/src/test_js_vm.cpp` — Unwrap `"ability:"` envelope in `vm_eval_script` before `mini_json::parse`.
- `core/src/engine_actor.cpp` — Wrap all `"ability:"` scripts uniformly before `js.eval_script` (`ensure_modules` `:442` and `mde_engine_eval_script` path `:1010`); move the 38 C99 public trampolines + handle table / `RawEngineRef` / `ScopedEngineRef` out to `core/src/engine_c_api.cpp` (bringing `engine_actor.cpp` to ~850 LOC).
- `core/src/engine_internal.hpp` — Share internal engine declarations (`run_sync`, `on_actor_thread`, `destroy_claimed_engine`, etc.) between `engine_actor.cpp` and `engine_c_api.cpp`.
- `core/src/engine_c_api.cpp` — New auto-discovered TU housing the 38 C99 public trampolines (`mde_engine_*` / `mde_engine_handle_*`), handle table, `RawEngineRef` (with `const mde_engine*` overload), `ScopedEngineRef`, and `guard_c` wrappers.
- `core/src/engine_pump.cpp` — Wrap all 5 C-linkage `mde_engine_handle_pump_*` functions in `guard_c`.
- `core/src/quickjs_runtime.cpp` — Wrap `extern "C"` entries (`#if MDE_WITH_BUILTIN_QUICKJS` and `#else` branches) in `guard_c`.
- `core/src/version_probe.cpp` — Wrap `mde_envelope_echo` and `mde_buffer_free` in `guard_c` / `guard_c_void`.
- `include/mde/mde_c_api.h` — Doc-comment-only update on `mde_engine_eval_script` / `mde_engine_handle_eval_script` documenting `"ability:*"` lexical wrapping.
- `tests/core/quickjs_runtime_test.cpp` — Tests for per-ability lexical isolation, leading `"use strict"`, trailing `// comment`, and line-1 stack trace preservation.
- `tests/core/engine_actor_test.cpp` — Tests for custom external port receiving wrapped `"ability:"` / unwrapped `"base:"`, delegating proxy port around `test_js_vm`, unknown `"runtime"` returning `nullptr`, and failing injected port surfacing deterministic error with zero silent fallback.
- `adapters/ios/mde_ios_handle_ffi.h` & `adapters/ios/mde_ios_handle_ffi.mm` — Export `mde_ios_normalize_result` and `mde_ios_handle_invoke_sync_dict` (`<= 200` LOC, `NSJSONReadingAllowFragments`).
- `adapters/ios/mde_ios_engine_ffi.mm` — **Delete** (retire legacy raw-pointer iOS adapter).
- `platforms/ios/src/MdeDynamicEngine.mm` — Remove forward declaration at lines 17–19, call `mde_ios_normalize_result` from `mde_ios_handle_ffi.h`, and update stale comments referencing `mde_ios_engine_ffi.mm`.
- `tests/adapters/ios_engine_test.mm` — Migrate from `mde_ios_engine_*` raw pointers to `mde_ios_handle_*` `uint64_t` handles (including `mde_ios_handle_invoke_sync_dict`).
- `tests/facades/ios_swift_test_support.mm`, `tests/shims/phase2a_ffi_replay.hpp`, `tests/adapters/android_engine_test.cpp`, `tests/adapters/harmony_engine_test.cpp` (`:87`), `tests/adapters/harmony_module_test.cpp` — Replace `mde_engine_handle_get` + raw calls with `mde_engine_handle_set_host_port` / `mde_engine_handle_*`.
- `tests/core/engine_concurrency_test.cpp` — Add raw `mde_engine_*` borrow-vs-destroy safety checks (including `const` query entries).
- *(Task 4 — Protected Zone, requires `MDE_ALLOW_PROTECTED_EDIT=1`)*:
  - `spec/architecture.json` — Expand `test_source_suffixes` to include `.hpp`, `.java`, `.swift`, `.ets`, `.py`; add `"core_max_loc": 1600`.
  - `CMakeLists.txt` — Enable `-fsanitize=undefined -fno-sanitize-recover=undefined -fno-sanitize=enum` on C++20/ObjC++ targets (`mde_quickjs` C99 stays `-fsanitize=address`).
  - `harness/slots/slot_02_header_and_docs.py` — Enforce `core_max_loc` across `core/src/*.{cpp,hpp,h}` (`core_loc`).
  - `harness/slots/slot_03_cmake_ninja.py` & `harness/slots/slot_04_host_facades.py` — Add UBSan (`-fno-sanitize=enum`) to `slot_04` `cxx_flags` (`:568`); fail `returncode == 0` when `checks_run <= 0` (in `slot_04`, check strictly **after** `_resolve_vector_file` and `vectors_run != expected`).
  - `harness/verify_gate.py` — Fallback to `git describe --tags --match mde-* --abbrev=0 HEAD` when `base_ref is None` and `merge_base == HEAD`.
  - `harness/doctor.py` — Add advisory probe `git_hooks_active` to `ADVISORY_PROBES` and `run_doctor`.
  - `harness/rules/no-adapter-raw-engine.yml` & `harness/rule_tests/no-adapter-raw-engine-test.yml` — Exact verified AST rule banning `mde_engine_t`, `mde_engine_handle_get`, and non-handle `mde_engine_*` calls in `adapters/**` and `platforms/**`.
  - `harness/selftest/{test_verifiers_catch_cheats.py,test_slot_header_and_docs.py,test_slot_cmake_ninja.py,test_slot_host_facades.py,test_slot_ast_grep.py,test_skill_hooks_autopsy.py}` — Update `test_slot_host_facades.py:291` to `adapters/ios/mde_ios_handle_ffi.mm` and add negative fault-injection selftests for every new gate.

---

### Task 1: Fix Catalog Targeting Operators (Option A) & Strict `meta.semver` Validation

**Depends on:** `none`

**Files:**
- Modify: `core/src/catalog_parser.cpp:155-172,270-272,384-391`
- Modify: `tests/core/catalog_parser_test.cpp`

**Interfaces:**
- Consumes: `mde::compare_versions`, `mde::is_valid_version`, `mde::eval_target_expr`, `mde::parse_catalog_json`
- Produces: Version/numeric `gte`/`gt`/`lte`/`lt`/`semver_gte`/`semver_gt`/`semver_lte`/`semver_lt` with fail-closed `TriBool::Unknown` on invalid inputs; explicit invalid string or non-string/non-null `meta.semver` rejected at entry level; leading-zero stripping preserved.

- [ ] **Step 1: Write failing unit tests in `tests/core/catalog_parser_test.cpp`**
  Add tests proving:
  1. `{"op":"gte","field":"os_version","value":14}` is `False` for `os_version="9"` and `True` for `os_version="14"` / `"15"`.
  2. `{"op":"gte","field":"app_version","value":"10.0.0"}` is `False` for `"9.5.0"` and `True` for `"10.0.0"`.
  3. `{"op":"lte","field":"os_version","value":"9"}` is `False` for `"14"` and `True` for `"9"` / `"8.1"`.
  4. `gt`, `lt`, `semver_gt`, `semver_lte` evaluate accurately for `"9.5.0"` vs `"10.0.0"` and `"1.2.0-beta"` vs `"1.2.0"`.
  5. `{"op":"gte","field":"env","value":"prod"}` evaluates to `TriBool::Unknown` (fail-closed skip, never ASCII `>=`).
  6. Entry with explicit `"semver":"not-a-ver"`, `"semver":2`, or `"semver":true` is skipped (`skipped_entries` incremented), whereas omitted/`null`/`""` `"semver"` still falls back to `entry.version`.

- [ ] **Step 2: Run `catalog_parser_test` to verify failure (RED)**
  Run: `./harness/verify-fast.sh --filter catalog_parser_test`
  Expected: FAIL on `"9" >= "14"`, `"9.5.0" >= "10.0.0"`, missing `gt`/`lt`/`semver_gt`/`semver_lte`, `"prod"` non-numeric `Unknown`, and invalid/non-string `meta.semver`.

- [ ] **Step 3: Implement minimal fixes in `core/src/catalog_parser.cpp`**
  - In `eval_target_expr` (`:387`): accept `"eq"`, `"neq"`, `"gte"`, `"gt"`, `"lte"`, `"lt"`, `"semver_gte"`, `"semver_gt"`, `"semver_lte"`, `"semver_lt"`.
  - In `eval_leaf` (`:155-172`): keep `eq`/`neq` exact string comparisons; route all eight ordering operators through `compare_versions(field, value, &valid)` returning `TriBool::Unknown` when `!valid`, mapping `gte`/`semver_gte` → `cmp >= 0`, `gt`/`semver_gt` → `cmp > 0`, `lte`/`semver_lte` → `cmp <= 0`, `lt`/`semver_lt` → `cmp < 0`.
  - In `parse_entry` (`:270-271`): inspect `const mini_json::Value* semver_val = meta->find("semver");`; if `semver_val != nullptr && !semver_val->is_null() && !semver_val->is_string()` return `false`; extract `declared_semver` and if `!declared_semver.empty() && !is_valid_version(declared_semver)` return `false`; else `out.semver = !declared_semver.empty() ? declared_semver : out.version`. Preserve `split_version` / `strip_zeros` leading-zero normalization unchanged.

- [ ] **Step 4: Run `verify-fast.sh` to verify pass (GREEN)**
  Run: `./harness/verify-fast.sh --filter catalog_parser_test`
  Expected: PASS with all 14 frozen catalog vectors plus all new regression checks green, `live_buffers == 0`.

- [ ] **Step 5: Commit**
  ```bash
  git add core/src/catalog_parser.cpp tests/core/catalog_parser_test.cpp
  git commit -m "fix(catalog): 修复定向比较算子为分段版本语义并严校semver"
  ```

---

### Task 2: Add Runtime-Agnostic Uniform Ability Lexical Scoping & Zero-Fallback Regression Tests

**Depends on:** `none`

**Files:**
- Modify: `core/src/mde_internal.hpp`
- Create: `core/src/js_bundle_envelope.cpp`
- Modify: `core/src/test_js_vm.cpp:117-130`
- Modify: `core/src/engine_actor.cpp:432-466,988-1028`
- Modify: `include/mde/mde_c_api.h:154-156,213-214` *(doc comments only — zero struct/signature changes)*
- Modify: `tests/core/quickjs_runtime_test.cpp`
- Modify: `tests/core/engine_actor_test.cpp`

**Interfaces:**
- Consumes: `mde_js_runtime_port_t` (struct layout unchanged)
- Produces: `mde::is_ability_module_key(const char*)`, `mde::wrap_ability_script(const std::string&)`, `mde::unwrap_ability_script(const char*, size_t, const char**, size_t*)`.

- [ ] **Step 1: Write failing tests in `tests/core/quickjs_runtime_test.cpp` and `tests/core/engine_actor_test.cpp`**
  - In `quickjs_runtime_test.cpp`:
    1. Load two abilities `alpha` and `beta` both defining top-level `var secret = ...; function helper() { return secret; }` via `__mdeRegister`; verify invoking `alpha` and `beta` returns each ability's own `secret` with zero cross-contamination and `globalThis.secret === undefined`.
    2. Ability script starting with `"use strict";` rejects undeclared global assignment (`x = 1;`).
    3. Ability script ending with `// trailing comment` (no trailing newline) evaluates cleanly without syntax error.
    4. Ability script throwing on line 3 reports line `3` in `Error.stack` (1:1 line numbering preserved).
  - In `engine_actor_test.cpp`:
    1. Custom external `mde_js_runtime_port_t` receives wrapped `(function(module,exports){...\n})({exports:{}},{});` for `"ability:demo"` (both via `ensure_modules` and `mde_engine_handle_eval_script`) and receives `"base:..."` unwrapped.
    2. Delegating proxy port wrapping `mde::make_default_test_vm_port()` (same pattern as `counting_port` in `engine_concurrency_test.cpp`) evaluates `"ability:"` JSON-DSL modules cleanly with zero `MALFORMED_JSON`.
    3. Requesting an unknown `"runtime"` in `mde_engine_create_json` returns `nullptr` (never silently substitutes `test_js_vm`), and an injected port failing `reset_context` / `eval_script` / `invoke_ability` surfaces the failure deterministically without switching to `test_js_vm` or QuickJS (Confirmed Invariant #1).

- [ ] **Step 2: Run targeted tests to verify failure (RED)**
  Run: `./harness/verify-fast.sh --filter quickjs_runtime_test && ./harness/verify-fast.sh --filter engine_actor_test`
  Expected: FAIL on colliding top-level `var`/`function` and missing wrapper on custom port.

- [ ] **Step 3: Implement `js_bundle_envelope.cpp`, `test_js_vm.cpp` unwrap, `engine_actor.cpp` uniform wrap, and header comment**
  - Declare `is_ability_module_key`, `wrap_ability_script`, and `unwrap_ability_script` in `core/src/mde_internal.hpp`.
  - Create `core/src/js_bundle_envelope.cpp`:
    - Prefix constant `kPrefix = "(function(module,exports){"`, suffix constant `kSuffix = "\n})({exports:{}},{});"`.
    - `is_ability_module_key(module_key)`: `module_key != nullptr && std::strncmp(module_key, "ability:", 8) == 0`.
    - `wrap_ability_script(script)`: returns `kPrefix + script + kSuffix`.
    - `unwrap_ability_script(script, len, out_inner, out_len)`: if `script != nullptr && len >= kPrefixLen + kSuffixLen` and starts with `kPrefix` and ends with `kSuffix`, sets `*out_inner = script + kPrefixLen`, `*out_len = len - kPrefixLen - kSuffixLen`, returns `true`; else passes through input pointer/len and returns `false`.
  - In `core/src/test_js_vm.cpp` (`vm_eval_script`): call `unwrap_ability_script` before `mini_json::parse(...)`.
  - In `core/src/engine_actor.cpp`: route `js.eval_script` inside both `ensure_modules`'s `eval` lambda (`:442`) and `mde_engine_eval_script`'s Actor task (`:1010`) through a single helper that wraps `script` when `mde::is_ability_module_key(module_key)`. Keep `"base:..."` and non-`"ability:"` scripts unwrapped.
  - Update doc comments on `mde_engine_eval_script` and `mde_engine_handle_eval_script` in `include/mde/mde_c_api.h` documenting `"ability:*"` lexical scoping.

- [ ] **Step 4: Run full `verify-fast.sh` (GREEN)**
  Run: `./harness/verify-fast.sh`
  Expected: `[VERIFY-FAST] PASS | targets=22/22 | skipped=0` (including `engine_concurrency_test` with `counting_port`, all 12 Phase 2B QuickJS golden vectors, and 8-seed fuzz tests).

- [ ] **Step 5: Commit**
  ```bash
  git add core/src/mde_internal.hpp core/src/js_bundle_envelope.cpp core/src/test_js_vm.cpp core/src/engine_actor.cpp include/mde/mde_c_api.h tests/core/quickjs_runtime_test.cpp tests/core/engine_actor_test.cpp
  git commit -m "feat(core): 新增运行时无关的能力脚本词法作用域隔离"
  ```

---

### Task 3: Split `engine_c_api.cpp`, Harden `RawEngineRef` + `guard_c` & Consolidate iOS Handle FFI

**Depends on:** `Task 2` *(shares `core/src/engine_actor.cpp` and `core/src/mde_internal.hpp`)*

**Files:**
- Modify: `core/src/mde_internal.hpp` (`guard_c`, `guard_c_void`)
- Modify: `core/src/engine_internal.hpp` (shared internal engine declarations)
- Create: `core/src/engine_c_api.cpp` (extracted 38 C99 public trampolines + handle table + `RawEngineRef` with `const` overload + `ScopedEngineRef`)
- Modify: `core/src/engine_actor.cpp` (remove extracted C ABI block → ~850 LOC)
- Modify: `core/src/engine_pump.cpp` (wrap 5 C-linkage entries in `guard_c`)
- Modify: `core/src/quickjs_runtime.cpp` (wrap `#if MDE_WITH_BUILTIN_QUICKJS` and `#else` `extern "C"` entries in `guard_c`)
- Modify: `core/src/version_probe.cpp` (wrap `mde_envelope_echo` and `mde_buffer_free` in `guard_c` / `guard_c_void`)
- Modify: `adapters/ios/mde_ios_handle_ffi.h` & `adapters/ios/mde_ios_handle_ffi.mm` (stay `<= 200` LOC)
- Delete: `adapters/ios/mde_ios_engine_ffi.mm`
- Modify: `platforms/ios/src/MdeDynamicEngine.mm` (minimal diff: use `mde_ios_normalize_result` from `mde_ios_handle_ffi.h`, remove lines 17–19 forward declaration, update stale comments)
- Modify: `tests/adapters/ios_engine_test.mm`
- Modify: `tests/facades/ios_swift_test_support.mm`, `tests/shims/phase2a_ffi_replay.hpp`, `tests/adapters/android_engine_test.cpp`, `tests/adapters/harmony_engine_test.cpp` (`:87`), `tests/adapters/harmony_module_test.cpp`
- Modify: `tests/core/engine_concurrency_test.cpp`

**Interfaces:**
- Consumes: `mde::RawEngineRef`, `mde_engine_handle_set_host_port` (`include/mde/mde_c_api.h:227`)
- Produces: `mde::guard_c` / `mde::guard_c_void` noexcept C-boundary wrappers; `core/src/engine_c_api.cpp` with `RawEngineRef` (`const` + mutable overloads) on all raw `mde_engine_*` entries; `mde_ios_normalize_result` and `mde_ios_handle_invoke_sync_dict` on `mde_ios_handle_ffi.{h,mm}`; zero raw-pointer usages across `adapters/**` and `platforms/**`.

- [ ] **Step 1: Write failing concurrency regression tests in `tests/core/engine_concurrency_test.cpp`**
  Add deterministic test racing `mde_engine_destroy(engine)` against raw `mde_engine_is_ready`, `mde_engine_has_ability`, `mde_engine_invoke_sync`, `mde_engine_eval_script`, and `mde_engine_set_host_port` on an unregistered/destroyed `mde_engine_t*` via barrier synchronization, asserting zero ASan UAF and deterministic `0` / `MDE_ERR_ENGINE_STOPPED` / `MDE_ERR_INVALID_ARG` returns.

- [ ] **Step 2: Run `engine_concurrency_test` to verify failure (RED)**
  Run: `./harness/verify-fast.sh --filter engine_concurrency_test`
  Expected: FAIL / ASan UAF or non-guarded dereference on destroyed raw pointer.

- [ ] **Step 3: Add `guard_c` / `guard_c_void`, extract `core/src/engine_c_api.cpp` & wrap all C-linkage entries**
  - In `core/src/mde_internal.hpp`: add `guard_c(Fn&& fn, R fallback) noexcept` and `guard_c_void(Fn&& fn) noexcept`.
  - Extract the 38 C99 public trampolines (`mde_engine_*` and `mde_engine_handle_*`), handle-table globals, `RawEngineRef` (adding `explicit RawEngineRef(const mde_engine* engine) : RawEngineRef(const_cast<mde_engine*>(engine)) {}`), and `ScopedEngineRef` from `core/src/engine_actor.cpp` into `core/src/engine_c_api.cpp` (declaring shared internals in `core/src/engine_internal.hpp`).
  - Acquire `RawEngineRef borrow(engine)` under `g_handle_mu` at the entry of every raw `mde_engine_*` function (`is_ready`, `has_ability`, `is_ability_callable`, `loaded_version`, `last_fallback_code`, `invoke_sync`, `invoke_async`, `cancel_call`, `eval_script`, `set_js_runtime_port`, `set_catalog_port`, `set_host_port`, `apply_catalog_json`, `clear_catalog`; `sync_catalog` already uses `RawEngineRef`), checking `engine == nullptr` and `on_actor_thread(engine)` pointer identity first where applicable; return `0` / `MDE_ERR_INVALID_ARG` / `MDE_ERR_ENGINE_STOPPED` when `!borrow.get()`.
  - Wrap all C-linkage entries in `core/src/engine_c_api.cpp` (38 funcs), `core/src/engine_pump.cpp` (5 C-linkage funcs), `core/src/quickjs_runtime.cpp` (both `#if` and `#else` branches), and `core/src/version_probe.cpp` (`mde_envelope_echo`, `mde_buffer_free`) with `guard_c` / `guard_c_void`.

- [ ] **Step 4: Consolidate iOS adapters onto `mde_ios_handle_ffi.{h,mm}` & remove `mde_ios_engine_ffi.mm`**
  - Add `mde_ios_normalize_result(id obj)` and `mde_ios_handle_invoke_sync_dict(uint64_t handle, NSDictionary* requestDict, uint32_t timeoutMs, int32_t* outStatus)` (using `NSJSONReadingAllowFragments` and `isValidJSONObject:`) to `adapters/ios/mde_ios_handle_ffi.{h,mm}` — verify `wc -l adapters/ios/mde_ios_handle_ffi.mm <= 200`.
  - Update `platforms/ios/src/MdeDynamicEngine.mm` minimally: remove the forward declaration at lines 17–19, call `mde_ios_normalize_result` declared in `mde_ios_handle_ffi.h`, and update stale comments mentioning `mde_ios_engine_ffi.mm`.
  - Delete `adapters/ios/mde_ios_engine_ffi.mm` (`git rm`).
  - Migrate `tests/adapters/ios_engine_test.mm` to `mde_ios_handle_*` (`uint64_t` handles, preserving all 12 `phase2a_engine_vectors.json` checks and zero-leak counters).
  - Replace `mde_engine_handle_get` + raw calls in `tests/facades/ios_swift_test_support.mm`, `tests/shims/phase2a_ffi_replay.hpp`, `tests/adapters/android_engine_test.cpp`, `tests/adapters/harmony_engine_test.cpp` (`:87`), and `tests/adapters/harmony_module_test.cpp` with `mde_engine_handle_set_host_port` / handle APIs.

- [ ] **Step 5: Verify `verify-fast.sh`, LOC budgets & verified `ast-grep` scan (GREEN)**
  Run:
  ```bash
  ./harness/verify-fast.sh && wc -l adapters/ios/mde_ios_handle_ffi.mm core/src/engine_actor.cpp core/src/engine_c_api.cpp core/src/quickjs_runtime.cpp
  ```
  Expected: `[VERIFY-FAST] PASS | targets=22/22 | skipped=0`; `mde_ios_handle_ffi.mm <= 200`; every `core/src/*.{cpp,hpp,h}` comfortably `<= 1600`.
  Also run a quick inline `ast-grep scan` using the exact Task 4 `no-adapter-raw-engine` rule YAML against `adapters/**` and `platforms/**` and confirm **0 hits**.

- [ ] **Step 6: Commit**
  ```bash
  git add core/src/ adapters/ios platforms/ios/src/MdeDynamicEngine.mm tests/
  git commit -m "fix(abi): 拆分C接口并加固裸指针生命周期及收敛iOS句柄层"
  ```

---

### Task 4: Harden Referee Layer 3 Anti-Cheat, `checks_run`, UBSan (`-fno-sanitize=enum`), `core_max_loc`, Tagged-Main Gate & `no-adapter-raw-engine` AST Rule

> **Protected-Zone Gate (HARD STOP)**: This task edits `spec/architecture.json`, `CMakeLists.txt`, and `harness/**`. Execute **only after** human approval and explicit `MDE_ALLOW_PROTECTED_EDIT=1` authorization at Stage ② (`evolve-referee-slot` Human Checkpoint #1). NEVER touch `harness/kernel/**` or `spec/kernel.lock`.

**Depends on:** `Task 3` *(requires `adapters/ios/mde_ios_engine_ffi.mm` already retired so `no-adapter-raw-engine.yml` yields 0 live hits)*

**Files:**
- Modify: `spec/architecture.json`
- Modify: `CMakeLists.txt`
- Modify: `harness/slots/slot_02_header_and_docs.py`
- Modify: `harness/slots/slot_03_cmake_ninja.py`
- Modify: `harness/slots/slot_04_host_facades.py`
- Modify: `harness/verify_gate.py`
- Modify: `harness/doctor.py`
- Create: `harness/rules/no-adapter-raw-engine.yml`
- Create: `harness/rule_tests/no-adapter-raw-engine-test.yml`
- Modify: `harness/selftest/test_verifiers_catch_cheats.py`
- Modify: `harness/selftest/test_slot_header_and_docs.py`
- Modify: `harness/selftest/test_slot_cmake_ninja.py`
- Modify: `harness/selftest/test_slot_host_facades.py` *(update line 291 to `adapters/ios/mde_ios_handle_ffi.mm`)*
- Modify: `harness/selftest/test_slot_ast_grep.py`
- Modify: `harness/selftest/test_skill_hooks_autopsy.py`

**Interfaces:**
- Consumes: `harness.kernel.guard` (unchanged, hash-locked), `spec/architecture.json`
- Produces: Expanded `test_source_suffixes`, `core_max_loc` (`core_loc` violation), `checks_run > 0` hard gate (after vector validation in `slot_04`), UBSan (`-fno-sanitize=enum`) on C++20/ObjC++ targets in both CMake and `slot_04`, tagged-main `mde-*` baseline fallback on `HEAD` in `verify_gate.py`, `git_hooks_active` advisory probe in `doctor.py`, and verified `no-adapter-raw-engine` AST rule with tests.

- [ ] **Step 1: Write failing referee selftests & update line 291 path reference**
  - `test_verifiers_catch_cheats.py`: add tests asserting:
    - (a) deleting a `MDE_CHECK(...)` line in `tests/shims/phase2b_ffi_replay.hpp` fails `verify-gate.sh`;
    - (b) committing a protected-zone edit directly onto `main` after a `mde-test-base` tag (no `--base`) fails `verify-gate.sh`;
    - (c) a clean `HEAD` sitting directly on a `mde-test-base` tag passes (no false positive on tagged releases);
    - (d) an untagged 1-commit repo still resolves cleanly to `HEAD`.
  - `test_slot_header_and_docs.py`: add test asserting a `core/src/*.cpp` file exceeding `core_max_loc` emits `Violation("core_loc", ...)` with non-empty `fix_hint`.
  - `test_slot_cmake_ninja.py`: add test asserting a test binary exiting `0` with `[MDE_TEST_STATS] vectors_run=8 checks_run=0 failures=0` fails with `zero assertions executed` and non-empty `fix_hint`.
  - `test_slot_host_facades.py`: update line 291 from `adapters/ios/mde_ios_engine_ffi.mm` to `adapters/ios/mde_ios_handle_ffi.mm`, add a `checks_run=0` negative test (with valid `VECTOR_FILE` and `vectors_run=12`) for `_ios_target`, and verify existing `test_ios_vector_file_must_be_the_golden_file` still reports `VECTOR_FILE` mismatch first.
  - `test_slot_ast_grep.py`: cover `no-adapter-raw-engine` fixture detection (including `.mm` local `mde_engine_t*` and `mde_engine_handle_*` exclusion).
  - `test_skill_hooks_autopsy.py`: add test confirming `doctor.py` surfaces `git_hooks_active` as `[ADVISORY]` when `core.hooksPath` points outside the repo without failing `doctor.ok` or changing `checks=13/13`.

- [ ] **Step 2: Run targeted referee selftests to verify failure (RED)**
  Run: `python3 -m unittest harness.selftest.test_verifiers_catch_cheats harness.selftest.test_slot_header_and_docs harness.selftest.test_slot_cmake_ninja harness.selftest.test_slot_host_facades harness.selftest.test_slot_ast_grep harness.selftest.test_skill_hooks_autopsy -v`
  Expected: FAIL on the new assertions.

- [ ] **Step 3: Implement Layer 3 referee & build hardening**
  - `spec/architecture.json`: expand `test_source_suffixes` to `[".c",".cc",".cpp",".cxx",".h",".hpp",".mm",".java",".swift",".ets",".py"]`; add `"core_max_loc": 1600`.
  - `CMakeLists.txt`: add `$<$<COMPILE_LANGUAGE:CXX,OBJCXX>:-fsanitize=undefined;-fno-sanitize-recover=undefined;-fno-sanitize=enum>` to compile options and `add_link_options(-fsanitize=undefined)` (keep `mde_quickjs` C99 on `-fsanitize=address` only).
  - `harness/slots/slot_02_header_and_docs.py`: add `_check_core_loc(root, arch)` checking `core/src/*.{cpp,hpp,h}` against `core_max_loc` (default `1600`), emitting `Violation("core_loc", rel, len(lines), ..., fix_hint)`.
  - `harness/slots/slot_03_cmake_ninja.py`: parse `checks_run = int(stats.group(2))` from `STATS_RE`; when `proc.returncode == 0` and `stats` matched with `checks_run <= 0`, set `result.ok = False`, `error_summary = "zero assertions executed (checks_run=0)"`, and actionable `fix_hint`.
  - `harness/slots/slot_04_host_facades.py`: append `"-fsanitize=undefined"`, `"-fno-sanitize-recover=undefined"`, `"-fno-sanitize=enum"` to `cxx_flags` (`:568`); parse `checks_run = int(stats.group(2))` and enforce `checks_run <= 0` strictly **after** `_resolve_vector_file` and `vectors_run != expected` pass.
  - `harness/verify_gate.py`: in `anti_cheat()`, when `base_ref is None` and `merge_base` equals `git rev-parse HEAD`, attempt `git describe --tags --match mde-* --abbrev=0 HEAD`; if successful, resolve its commit SHA via `guard.resolve_merge_base(root, tag)` and use that as `merge_base` (leave `HEAD` untouched when no prior `mde-*` tag exists).
  - `harness/doctor.py`: add `git_hooks_active` to `ADVISORY_PROBES` and append `_check_git_hooks_active(root)` inside `run_doctor` (never failing `doctor.ok` or changing `checks=13/13`, printing `[ADVISORY]` + `fix_cmd` when `core.hooksPath` redirects outside common git dir or lacks the referee hook).
  - Create `harness/rules/no-adapter-raw-engine.yml` (exact verified YAML from Spec §2.1.5 matching both `kind: type_identifier` and `kind: identifier` for `^mde_engine_t$`, `mde_engine_handle_get($$$A)`, and `^mde_engine_` call expressions excluding `^mde_engine_handle_`) + `harness/rule_tests/no-adapter-raw-engine-test.yml`.

- [ ] **Step 4: Run full verification matrix (GREEN)**
  Run:
  ```bash
  ast-grep test --config sgconfig.yml --skip-snapshot-tests
  ./harness/doctor.sh
  ./harness/verify-fast.sh
  ./harness/verify-harness.sh
  MDE_ALLOW_PROTECTED_EDIT=1 ./harness/verify-gate.sh --base main --no-selftest
  ./harness/calibrate.sh slo
  ```
  Expected: All commands exit `0`, `skipped=0`, `ast-grep test` reports `4 passed; 0 failed`, `spec/kernel.lock` untouched.

- [ ] **Step 5: Commit**
  ```bash
  git add spec/architecture.json CMakeLists.txt harness/slots/ harness/verify_gate.py harness/doctor.py harness/rules/no-adapter-raw-engine.yml harness/rule_tests/no-adapter-raw-engine-test.yml harness/selftest/
  git commit -m "chore(harness): 补齐断言扫描后缀、UBSan、体积卡口与裸指针AST门禁"
  ```

---

## Independent Plan Review Record (Stage ①)

- **Reviewer**: `pi-worker heavy` (`glm-5.4`, `thinking: max`, `readOnly: true`, task `d62c28f3-1de2-4709-aae9-5ce8ba1fe3a3`)
- **Cross-Verification**: Key source citations verified directly against disk before revision (`engine_pump.cpp:600`, `engine_pump_test.cpp:422`, `engine_concurrency_test.cpp:106-117,166-180`, `engine_actor.cpp:85-135,1029-1065`, `version_probe.cpp:60-133`, `slot_04_host_facades.py:550-585`, `harmony_engine_test.cpp:87`, `test_slot_host_facades.py:135-145`).
- **Applied / Ruled Findings (2 Critical + 6 Important + 10 Minor — 0 Unresolved)**:
  1. **C1 + M2 (Applied)**: Added `-fno-sanitize=enum` alongside `-fsanitize=undefined -fno-sanitize-recover=undefined` in `CMakeLists.txt` (preventing abort on `engine_pump_test.cpp:422` `static_cast<mde_sync_outcome_t>(77)`), and added the same UBSan flags to `slot_04_host_facades.py:568` `cxx_flags`.
  2. **C2 + M4 (Applied)**: Dropped `eval_script == &vm_eval_script` identity check so delegating proxy ports (`counting_port`) never break; switched to uniform `"ability:"` wrapping in `engine_actor.cpp` + `unwrap_ability_script` in `test_js_vm.cpp` (zero `mde_js_runtime_port_t` struct layout change) and updated doc comments in `include/mde/mde_c_api.h`.
  3. **I1 + I2 + M1 (Applied)**: Added `const mde_engine*` overload to `RawEngineRef`; extracted 38 C99 public trampolines + handle table into new `core/src/engine_c_api.cpp` (shrinking `engine_actor.cpp` from 1,506 to ~850 LOC, well below `core_max_loc: 1600`); noted `mde_engine_sync_catalog` already has `RawEngineRef`, `engine_pump.cpp` has C linkage via header, and added `core/src/version_probe.cpp` (`mde_envelope_echo`, `mde_buffer_free`) to `guard_c` scope.
  4. **I3 (Applied)**: Changed `verify_gate.py` `mde-*` tag fallback from `HEAD^` to `HEAD` so clean tagged releases never trigger false positives while untagged direct commits on `main` are caught.
  5. **I4 (Applied)**: Documented `NULL` / omitted `"runtime"` retaining reference `test_js_vm` for `MDE_WITH_BUILTIN_QUICKJS=ON` compatibility and pinned explicit Task 2 regression tests proving unknown `"runtime"` returns `nullptr` and failing injected runtimes never silently fall back inside `core/src/`.
  6. **I5 + M9 (Applied / Ruled)**: Rejected explicit non-string/non-null `meta.semver` (e.g., `2`, `true`) fail-closed; **ruled to preserve** leading-zero stripping in `split_version`/`strip_zeros` per Phase 2A Spec §4.1; documented `gte`/`gt`/`lte`/`lt` non-version string fail-closed behavior in Spec §2.3.2.
  7. **I6 (Applied)**: Embedded the verified `ast-grep` rule YAML matching both `type_identifier` and `identifier` for `^mde_engine_t$` and excluding `^mde_engine_handle_` via `not` (no Rust-unsupported lookahead).
  8. **M3, M5, M6, M7, M8, M10 (Applied)**: Clarified `test_source_suffixes` coverage intent; minimized `platforms/ios/src/MdeDynamicEngine.mm` diff; ordered `slot_04` `checks_run <= 0` strictly after vector-file checks; added `tests/adapters/harmony_engine_test.cpp:87` to Task 3 cleanup; noted intentional `[ADVISORY]` for external `core.hooksPath` tested in `test_skill_hooks_autopsy.py`; clean-room isolation verified.
