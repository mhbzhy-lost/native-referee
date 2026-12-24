# Legacy Dynamic Engine (`mde`) — Phase 2C-0 Referee, Runtime Scoping & ABI Hardening Specification

**Date:** 2026-12-23  
**Project:** `compat` (`mde`)  
**Phase:** Phase 2C-0 — Referee Layer 3 Anti-Cheat Closure, Runtime-Agnostic Ability Lexical Scoping, Handle-Only Adapter Consolidation, Raw C ABI Lifetime/Exception Hardening & Catalog Targeting Comparator Fix  
**Baseline:** `main` @ `c736334` (milestone tag `mde-phase2b` @ `b199d19`)

---

## 1. Goal & Architectural Invariants

Phase 2C-0 closes the referee-blindness defects, core runtime scoping gaps, raw-pointer C ABI lifetime/exception risks, and catalog targeting comparator defects identified during the post-Phase-2B architectural audit — *before* Phase 2C-1 builds non-blocking lazy artifact loading, legacy CDN bundle compatibility shims, throttled background catalog refresh, observability ports, and the `MDE_WITH_BUILTIN_QUICKJS=OFF` external runtime integration proof.

### Confirmed Architectural Invariants

1. **Zero Silent Internal Runtime Fallback**:
   - Each `mde` engine instance binds strictly to the single `mde_js_runtime_port_t` supplied by the caller (with `NULL` / omitted `"runtime"` retaining the documented built-in reference `test_js_vm` contract in `include/mde/mde_c_api.h:118` and `tests/core/engine_pump_test.cpp:259`).
   - `MDE_WITH_BUILTIN_QUICKJS=ON` provides the built-in QuickJS runtime strictly for offline testing and RL-gym verification.
   - `MDE_WITH_BUILTIN_QUICKJS=OFF` compiles zero QuickJS source files and emits zero QuickJS symbols for production apps injecting a host-provided primary JS runtime or platform native JS runtime.
   - Requesting an unknown or unavailable `"runtime"` in `mde_engine_create_json` MUST fail (`nullptr`, never silently substituting `test_js_vm`). Any runtime initialization, bundle load, timeout, or execution failure on an injected `mde_js_runtime_port_t` MUST fail deterministically through explicit `mde_status_t` and fallback diagnostics so the upper host layer explicitly perceives and owns every fallback decision. The core MUST NOT silently switch or fall back between JS runtimes internally.
2. **Tier-A Microkernel Freeze**: `harness/kernel/**` and `spec/kernel.lock` remain 100% untouched (`0` bytes changed; never set `MDE_ALLOW_KERNEL_EDIT=1`).
3. **Public C99 ABI Struct Layout & Frozen Golden Vectors Stability**:
   - `include/mde/mde_c_api.h` stays pure C99 with `MDE_ABI_VERSION == 1u` (zero struct layout changes and zero breaking signature changes; Task 2 updates only the doc comment on `mde_engine_eval_script` / `mde_engine_handle_eval_script` to document `"ability:"` lexical scoping).
   - All existing golden vectors under `spec/vectors/*.json` remain 100% unmodified and green.
4. **Deferred Scope (Explicitly Out of Phase 2C-0)**:
   - Real Android NDK / HarmonyOS SDK / iOS device cross-compilation packaging, platform standard pump schedulers, non-blocking `need_download` artifact fetching, throttled background catalog refresh, legacy CDN UMD/CJS compatibility shims, `mde_observability_port_t`, and `MDE_WITH_BUILTIN_QUICKJS=OFF` end-to-end external runtime proof belong to Phase 2C-1 / Phase 2D.

---

## 2. Functional & Invariant Requirements

### 2.1 Referee Layer 3 & Anti-Cheat Hardening (Protected Zone, Zero Kernel Edits)

1. **Assertion & Skip Scan Suffix Closure (`spec/architecture.json`)**:
   - Expand `test_source_suffixes` from `[".c", ".cc", ".cpp", ".cxx", ".h", ".mm"]` to:
     `[".c", ".cc", ".cpp", ".cxx", ".h", ".hpp", ".mm", ".java", ".swift", ".ets", ".py"]`.
   - Primary closure target: shared C++ test headers under `tests/` (notably `tests/shims/phase2b_ffi_replay.hpp`, holding 124 `MDE_CHECK` assertions) are brought into `guard.py`'s `_assertion_delta` and `_scan_skip_markers` coverage without modifying Layer 1 `harness/kernel/guard.py`.
   - Scope note: `guard._assertion_delta` inspects only modified tracked files under `tests/` (new files are skipped via `RuntimeError -> continue`); therefore `.java`/`.swift` gain deletion and skip-marker coverage, while `.ets`/`.py` serve as forward-compatible coverage if host-language test files are later placed under `tests/`. (`harness/selftest/*.py` is already protected by `protected_globs`.)
2. **Core File LOC Ceiling (`spec/architecture.json` + `harness/slots/slot_02_header_and_docs.py`)**:
   - Add `"core_max_loc": 1600` to `spec/architecture.json`.
   - In `slot_02_header_and_docs.py`, enforce `len(lines) <= core_max_loc` across `core/src/*.{cpp,hpp,h}` (emitting violation rule `"core_loc"` with non-empty `fix_hint` directing extraction of cohesive logic into a dedicated `core/src/*.cpp` translation unit).
3. **Non-Zero `checks_run` Gate & UBSan Enablement (`CMakeLists.txt`, `harness/slots/slot_03_cmake_ninja.py`, `harness/slots/slot_04_host_facades.py`)**:
   - In `slot_03_cmake_ninja.py` (`_run_test`) and `slot_04_host_facades.py` (`_ios_target`), parse group 2 (`checks_run`) from `STATS_RE`. Whenever `returncode == 0` and `stats` is present with `checks_run <= 0`, fail the target with `error_summary = "zero assertions executed (checks_run=0)"` and a non-empty actionable `fix_hint`.
   - **Ordering invariant in `slot_04_host_facades.py` (`_ios_target`)**: run the `checks_run <= 0` check **strictly after** `_resolve_vector_file` and `vectors_run != expected` pass, so forged-vector-file tests (`test_slot_host_facades.py:142-143,263-287`, which print `checks_run=0`) continue to report the `VECTOR_FILE` mismatch error first.
   - In `CMakeLists.txt`, enable UndefinedBehaviorSanitizer alongside ASan on C++20/ObjC++ compilation and linking:
     `$<$<COMPILE_LANGUAGE:CXX,OBJCXX>:-fsanitize=undefined;-fno-sanitize-recover=undefined;-fno-sanitize=enum>` and `add_link_options(-fsanitize=undefined)`.
     `-fno-sanitize=enum` is mandatory because C99 ABI boundary functions (e.g., `core/src/engine_pump.cpp:600` tested by `tests/core/engine_pump_test.cpp:422` with `static_cast<mde_sync_outcome_t>(77)`) must accept arbitrary integer values in enum parameters and reject them with `MDE_ERR_INVALID_ARG` rather than aborting under UBSan. Upstream C99 `mde_quickjs` stays on `-fsanitize=address` only.
   - In `harness/slots/slot_04_host_facades.py:568`, also append `"-fsanitize=undefined"`, `"-fno-sanitize-recover=undefined"`, `"-fno-sanitize=enum"` to `cxx_flags` so the iOS ObjC++/Swift E2E target runs under the exact same ASan + UBSan matrix (`swiftc -sanitize=address` links `libclang_rt.asan_osx_dynamic.dylib`, which already exports all required `___ubsan_handle_*` symbols).
4. **Tagged-Main Anti-Cheat Baseline Fallback & Active Hook Probe (`harness/verify_gate.py`, `harness/doctor.py`)**:
   - In `harness/verify_gate.py` (`anti_cheat`): when `base_ref is None` and the resolved `merge_base` equals current `HEAD` (e.g., direct commits on `main`), run `git describe --tags --match mde-* --abbrev=0 HEAD` (using `HEAD`, **not** `HEAD^`).
     - If `HEAD` itself carries a `mde-*` milestone tag, `merge_base` stays `HEAD` (a clean tagged release passes without override).
     - If `HEAD` has untagged direct commits on `main` after a prior `mde-*` tag, `merge_base` resolves to that tag's commit hash so committed protected-zone edits or assertion drops on `main` are caught automatically.
     - If no reachable `mde-*` tag exists (e.g., 1-commit untagged selftest fixtures), preserve `HEAD` as the baseline without failing.
   - In `harness/doctor.py`: add an advisory probe `git_hooks_active` (registered in `ADVISORY_PROBES` so CI/containers and machines with external global `core.hooksPath` keep `checks=13/13` green) that queries `git rev-parse --git-path hooks/pre-commit` and `git rev-parse --git-common-dir`. Emit `ok=True` when the resolved hook is inside the repo's common git dir, exists, is executable, and matches `PRE_COMMIT_HOOK` (or invokes `verify-fast.sh`); otherwise emit `ok=False` (`[ADVISORY]`) with `fix_cmd: "git config --local core.hooksPath .git/hooks && ./harness/doctor.sh --install-hooks"`. Note: on hosts where global `core.hooksPath` points outside the repo, seeing `[ADVISORY]` is intentional.
5. **AST Ban on Raw Engine Pointers in Adapters & Platforms (`harness/rules/no-adapter-raw-engine.yml` + `harness/rule_tests/no-adapter-raw-engine-test.yml`)**:
   - Declarative `ast-grep` rule (`language: cpp`, `severity: error`, `files: ["adapters/**", "platforms/**"]`, non-empty `note:`) verified against `.mm` / `.cpp` / `.h` tree-sitter ASTs (matching both `type_identifier` and `identifier` for `mde_engine_t`, because Objective-C++ `.mm` local declarations parse `mde_engine_t*` as `identifier`, and using `not` rather than lookahead regex to exclude `mde_engine_handle_*`):
     ```yaml
     id: no-adapter-raw-engine
     language: cpp
     severity: error
     message: Raw mde_engine_t pointer or non-handle engine call in adapter/platform layer
     note: >-
       Adapters and platform facades must use core-managed uint64_t handles (mde_engine_handle_*)
       instead of raw mde_engine_t* pointers or mde_engine_handle_get.
     files:
       - adapters/**
       - platforms/**
     rule:
       any:
         - kind: type_identifier
           regex: "^mde_engine_t$"
         - kind: identifier
           regex: "^mde_engine_t$"
         - pattern: mde_engine_handle_get($$$A)
         - all:
             - kind: call_expression
             - has:
                 field: function
                 kind: identifier
                 regex: "^mde_engine_"
             - not:
                 has:
                   field: function
                   kind: identifier
                   regex: "^mde_engine_handle_"
     ```
   - Paired `harness/rule_tests/no-adapter-raw-engine-test.yml` must hold `>= 1` valid fixture (using `uint64_t` `mde_engine_handle_*`, plus a comment/string mentioning `mde_engine_t`) and `>= 1` invalid fixture (using `mde_engine_t*`, `mde_engine_handle_get(...)`, and raw `mde_engine_invoke_sync(...)`).
   - **Pre-Planning Step 1 Dual-Candidate Live Scan Evidence (`evolve-referee-slot`)**:
     - Initial loose/strict probe flagged `adapters/ios/mde_ios_engine_ffi.mm` (`:29`, `:80`), and Stage ① independent verification of the final YAML above confirmed `15` hits strictly inside `adapters/ios/mde_ios_engine_ffi.mm` and `0` false positives across all other files under `adapters/**` and `platforms/**`.
     - After Task 3 retires `adapters/ios/mde_ios_engine_ffi.mm`, expected live-repo scan hits drop to `0`.

### 2.2 Unified Handle-Only Adapter Surface, `engine_c_api.cpp` Split & Raw C ABI Lifetime / Exception Hardening

1. **Retire `adapters/ios/mde_ios_engine_ffi.mm` & Consolidate on `adapters/ios/mde_ios_handle_ffi.{h,mm}`**:
   - Export `NSDictionary* mde_ios_normalize_result(id obj);` and `NSDictionary* mde_ios_handle_invoke_sync_dict(uint64_t handle, NSDictionary* requestDict, uint32_t timeoutMs, int32_t* outStatus);` (parsing JSON replies with `NSJSONReadingAllowFragments` and returning `nil` with `MDE_ERR_MALFORMED_JSON` on non-JSON-serializable `requestDict` without throwing `NSException`) from `adapters/ios/mde_ios_handle_ffi.{h,mm}`.
   - Keep `adapters/ios/mde_ios_handle_ffi.mm` strictly `<= 200` LOC (currently 99 lines; adding both helpers lands around ~150 lines), stateless, zero `std::mutex`/`std::thread`.
   - Update `platforms/ios/src/MdeDynamicEngine.mm` minimally: remove the ad-hoc forward declaration at lines 17–19, call `mde_ios_normalize_result` declared in `mde_ios_handle_ffi.h`, and update stale comments referencing `adapters/ios/mde_ios_engine_ffi.mm` (`invokeSync:` stays on its existing path).
   - Delete `adapters/ios/mde_ios_engine_ffi.mm` and migrate `tests/adapters/ios_engine_test.mm` to `uint64_t` handles via `mde_ios_handle_*` (including `mde_ios_handle_invoke_sync_dict`, matching `android_engine_test.cpp` and `harmony_engine_test.cpp`).
   - Replace `mde_engine_handle_get` + raw calls in `tests/facades/ios_swift_test_support.mm`, `tests/shims/phase2a_ffi_replay.hpp`, `tests/adapters/android_engine_test.cpp`, `tests/adapters/harmony_engine_test.cpp` (`:87`), and `tests/adapters/harmony_module_test.cpp` with `mde_engine_handle_set_host_port` / `mde_engine_handle_*`.
   - Update `harness/selftest/test_slot_host_facades.py:291` to inspect `adapters/ios/mde_ios_handle_ffi.mm` instead of the deleted `adapters/ios/mde_ios_engine_ffi.mm` (in Task 4 alongside the other protected `harness/` edits).
2. **Extract `core/src/engine_c_api.cpp` & Harden Raw `mde_engine_*` Entry `RawEngineRef` Retention**:
   - Extract the 38 C99 public trampolines (`mde_engine_*` and `mde_engine_handle_*`), handle-table state, `RawEngineRef`, and `ScopedEngineRef` from `core/src/engine_actor.cpp` (currently 1,506 LOC) into a new auto-discovered translation unit `core/src/engine_c_api.cpp` (sharing internal declarations via `core/src/engine_internal.hpp`). This brings `engine_actor.cpp` down to ~850 LOC and keeps every file under `core/src/` comfortably below `core_max_loc = 1600`.
   - Add a const-pointer overload to `RawEngineRef`:
     `explicit RawEngineRef(const mde_engine* engine) : RawEngineRef(const_cast<mde_engine*>(engine)) {}`
     so the 5 `const mde_engine_t*` query entries (`is_ready`, `has_ability`, `is_ability_callable`, `loaded_version`, `last_fallback_code`) compile cleanly under `-Werror`.
   - Every raw `mde_engine_*` C ABI function (`is_ready`, `has_ability`, `is_ability_callable`, `loaded_version`, `last_fallback_code`, `invoke_sync`, `invoke_async`, `cancel_call`, `eval_script`, `set_js_runtime_port`, `set_catalog_port`, `set_host_port`, `apply_catalog_json`, `clear_catalog`, plus already-guarded `sync_catalog`) checks `engine == nullptr` (and `on_actor_thread(engine)` pointer identity where applicable without dereferencing `engine`) and acquires `RawEngineRef borrow(engine)` under `g_handle_mu` before reading or touching any member of `engine`.
   - When `borrow.get() == nullptr` (unregistered or already destroyed pointer): query functions return `0` (or `MDE_ERR_INVALID_ARG` for `loaded_version`); command/port/sync functions return `MDE_ERR_ENGINE_STOPPED` (after clearing any `out_*` buffer parameter).
   - `mde_engine_handle_get` remains in `include/mde/mde_c_api.h` for C99 ABI stability (`MDE_ABI_VERSION == 1u`), and `no-adapter-raw-engine.yml` bans its use in `adapters/**` and `platforms/**`.
3. **`extern "C"` / C-Linkage Exception Firewall**:
   - Add a template helper `mde::guard_c(Fn&& fn, R fallback) noexcept` (and `void` overload `guard_c_void(Fn&& fn) noexcept`) in `core/src/mde_internal.hpp`.
   - Wrap every C-linkage entry point across:
     - `core/src/engine_c_api.cpp` (38 `mde_engine_*` / `mde_engine_handle_*` functions),
     - `core/src/engine_pump.cpp` (5 C-linkage `mde_engine_handle_pump_*` functions),
     - `core/src/quickjs_runtime.cpp` (both `#if MDE_WITH_BUILTIN_QUICKJS` and `#else` branches),
     - `core/src/version_probe.cpp` (`mde_envelope_echo` and `mde_buffer_free`; `mde_abi_version` is pure constant return),
     so C++ exceptions (`std::bad_alloc`, `std::system_error`, etc.) can never unwind across the C99 boundary.

### 2.3 Runtime-Agnostic Ability Lexical Scoping & Catalog Targeting Comparator Fix (`core/src/`)

1. **Core-Level Uniform Per-Ability Lexical Isolation (`core/src/js_bundle_envelope.cpp`, `core/src/mde_internal.hpp`, `core/src/test_js_vm.cpp`, `core/src/engine_actor.cpp`, `include/mde/mde_c_api.h`)**:
   - Keep `mde_js_runtime_port_t` struct layout 100% unchanged (no `eval_script` function-pointer identity check — delegating wrapper ports such as `counting_port` in `tests/core/engine_concurrency_test.cpp:106-117,166-180` must work seamlessly without special cases).
   - Extract a dedicated translation unit `core/src/js_bundle_envelope.cpp` providing:
     - `bool is_ability_module_key(const char* module_key);` (`module_key != nullptr && std::strncmp(module_key, "ability:", 8) == 0`)
     - `std::string wrap_ability_script(const std::string& script);` returning:
       ```text
       (function(module,exports){<script>
       })({exports:{}},{});
       ```
     - `bool unwrap_ability_script(const char* script, size_t len, const char** out_inner, size_t* out_len);` (strips the exact prefix `"(function(module,exports){"` and suffix `"\n})({exports:{}},{});"` when both match, returning `true`; otherwise outputs the input unchanged and returns `false`).
   - Route `js.eval_script` in `core/src/engine_actor.cpp` (both `ensure_modules`'s `eval` lambda at `:442` and `mde_engine_eval_script`'s Actor task at `:1010`) through a single helper that calls `wrap_ability_script(script)` whenever `is_ability_module_key(module_key)`. `"base:..."` and non-`"ability:"` scripts pass through unwrapped so base bundles continue to initialize shared runtime globals cleanly.
   - In `core/src/test_js_vm.cpp` (`vm_eval_script`), call `unwrap_ability_script` before `mini_json::parse(...)` so the built-in JSON-DSL Test VM (and any proxy/counting wrapper around it) transparently evaluates wrapped `"ability:"` JSON-DSL modules.
   - Update only the doc comment on `mde_engine_eval_script` / `mde_engine_handle_eval_script` in `include/mde/mde_c_api.h` noting that `"ability:*"` `module_key`s execute inside a `(function(module,exports){...})` lexical wrapper (top-level `var`/`function` remain module-local, strict-mode top-level `this` is `undefined`, and top-level `return` is legal inside the wrapper body).
   - Wrapper guarantees three invariants simultaneously:
     1. **1:1 line numbers**: `<script>` starts on line 1, preserving original line numbers in `Error.stack`.
     2. **Directive Prologue intact**: a leading `"use strict";` remains the first statement inside the function body.
     3. **Trailing comment safety**: the mandatory `\n` before `})` prevents a trailing `// comment` or `//# sourceMappingURL=...` without a trailing newline from swallowing the closing wrapper.
   - Because wrapping lives in `core/src/` *above* `mde_js_runtime_port_t`, QuickJS in offline tests and any host-injected production JS runtime (`MDE_WITH_BUILTIN_QUICKJS=OFF`) receive 100% identical per-ability lexical isolation.
2. **Catalog Targeting Version/Numeric Comparator Option A (`core/src/catalog_parser.cpp`)**:
   - Expand `eval_target_expr` and `eval_leaf` to support symmetric operators: `eq`, `neq`, `in`, `gte`, `gt`, `lte`, `lt`, `semver_gte`, `semver_gt`, `semver_lte`, `semver_lt`.
   - Route all eight ordering operators (`gte`, `gt`, `lte`, `lt`, `semver_gte`, `semver_gt`, `semver_lte`, `semver_lt`) through `compare_versions(field, value, &valid)`.
     - **Behavioral change note**: Non-version strings (e.g., `"prod"`, channel names, dates containing letters) under `gte`/`gt`/`lte`/`lt` previously used ASCII string ordering; they now return `TriBool::Unknown` (fail-closed skip).
     - `gte` / `semver_gte` → `cmp >= 0`
     - `gt` / `semver_gt` → `cmp > 0`
     - `lte` / `semver_lte` → `cmp <= 0`
     - `lt` / `semver_lt` → `cmp < 0`
   - **Strict `meta.semver` consistency** (`catalog_parser.cpp:270-271`):
     - If `meta` contains `"semver"` and its value is neither `null` nor a JSON string (e.g., integer `2` or boolean `true`), fail-closed skip the entry (`return false;`).
     - If `"semver"` is a non-empty string (`!declared_semver.empty()`) and `!is_valid_version(declared_semver)`, fail-closed skip the entry (`return false;`).
     - Missing, `null`, or `""` continues to fall back to `out.version` so all 14 frozen vectors in `spec/vectors/phase2a_catalog_vectors.json` remain 100% green.
   - **Leading-zero stripping preserved**: `split_version` / `strip_zeros` (`catalog_parser.cpp:15-82`) continues to normalize leading zeros (e.g., `"007"` / `"2026.06.04"`) per the Phase 2A Spec §4.1 version comparison contract.

---

## 3. Acceptance Criteria

- `./harness/doctor.sh` → `PASS | checks=13/13 | skipped=0` (plus `[OK]` or intentional `[ADVISORY]` for `git_hooks_active` when global `core.hooksPath` redirects outside the repo).
- `ast-grep test --config sgconfig.yml --skip-snapshot-tests` → `4 passed; 0 failed` (including `no-adapter-raw-engine`).
- `./harness/verify-fast.sh` → `PASS | targets=22/22 | skipped=0` with ASan + UBSan (`-fno-sanitize=enum`) active on C++20/ObjC++ targets.
- `MDE_ALLOW_PROTECTED_EDIT=1 ./harness/verify-gate.sh --base main --no-selftest` → `PASS | targets=25/25 | skipped=0` (22 fast + 3 gate-lane facade targets, UBSan active in both CMake and `slot_04`, zero `core_loc` violations, zero `no-adapter-raw-engine` hits).
- `./harness/verify-harness.sh` → `PASS | selftest=<all> | skipped=0` (including new selftests for `.hpp` assertion drop, `checks_run=0`, `core_loc`, tagged-main gate fallback on `HEAD`, `git_hooks_active`, and `no-adapter-raw-engine`).
- Zero changes to `harness/kernel/**`, `spec/kernel.lock`, `mde_js_runtime_port_t` struct layout, or `spec/vectors/*.json`.
- Zero legacy identifiers or external paths anywhere in repository files.
