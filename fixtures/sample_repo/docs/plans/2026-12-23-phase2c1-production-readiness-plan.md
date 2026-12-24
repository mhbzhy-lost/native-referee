# Legacy Dynamic Engine (`mde`) — Phase 2C-1 Implementation Plan

**Spec:** `docs/specs/2026-12-23-phase2c1-production-readiness-spec.md`  
**Branch:** `feat/phase2c1-compat-lazy-observability` (from `main` @ `92540d6`, tag `mde-phase2c0`)  
**Goal:** Deliver all 5 Phase 2C-1 production runtime capabilities with zero edits to `harness/**`, `spec/kernel.lock`, `spec/architecture.json`, or frozen Phase 2A/2B golden vectors (new `spec/vectors/phase2c_compat_vectors.json` added in its own authorized `chore(spec)` commit), strict leaf-lock/dual-path-shutdown discipline, and RED→GREEN verification.

---

## Task Breakdown & Parallelism Assessment

- **Parallelism**: Tasks 1–4 all touch shared core headers (`include/mde/mde_c_api.h`, `core/src/mde_internal.hpp`, `core/src/engine_internal.hpp`, `core/src/engine_c_api.cpp`, `core/src/engine_actor.cpp`), so serial execution on `feat/phase2c1-compat-lazy-observability` avoids merge conflicts and keeps each commit atomic and immediately green on `verify-fast.sh`.

---

### Task 1: Pure C99 Observability Port, Fallback Reason Diagnostics & Config Extensions

**Files:**
- Modify: `include/mde/mde_c_api.h`
- Modify: `core/src/engine_internal.hpp`
- Modify: `core/src/engine_c_api.cpp`
- Modify: `core/src/engine_actor.cpp`
- Create: `tests/core/observability_test.cpp`

**Implementation Details:**
1. In `include/mde/mde_c_api.h`:
   - Add `mde_obs_level_t` and `mde_observability_port_t`.
   - Append optional zero-default fields to `mde_engine_config_t`:
     - `const mde_observability_port_t* observability_port;`
     - `int32_t compat_bundle_shim;`
     - `int32_t verify_artifact_md5;`
     - `uint32_t max_concurrent_downloads;`
     - `uint32_t artifact_download_timeout_ms;`
     - `uint32_t artifact_max_retries;`
     - `uint32_t catalog_refresh_min_interval_ms;`
   - Declare raw + handle APIs (observability + fallback reason in Task 1; `trigger_background_refresh` added in Task 4 so every commit is 100% complete with zero stubs):
     - `mde_engine_set_observability_port` / `mde_engine_handle_set_observability_port`
     - `mde_engine_last_fallback_reason` / `mde_engine_handle_last_fallback_reason`
2. In `core/src/engine_internal.hpp`:
   - Add ref-counted `ObservabilityHolder` (`std::shared_ptr`) guarded by leaf lock `std::mutex obs_mu` with helpers `emit_obs_event(level, name, fields_json)` and `emit_obs_metric(name, value, tags_json)` that copy the `shared_ptr` under `obs_mu`, **unlock `obs_mu`**, and then invoke the callback (preventing self-deadlock on re-entrant `set_observability_port` / `trigger_background_refresh`; zero-cost early return when null).
   - Guard BOTH `fallback_code` and `fallback_reason` atomically under leaf lock `std::mutex fallback_mu` via `record_fallback(int32_t code, const std::string& reason)` / `clear_fallback()` / `get_fallback_code()` / `get_fallback_reason()` (eliminating torn `(code, reason)` reads).
   - Store the new config fields on `mde_engine` and parse them in `mde_engine_create_json` (`compat_bundle_shim`, `verify_artifact_md5`, `max_concurrent_downloads`, `artifact_download_timeout_ms`, `artifact_max_retries`, `catalog_refresh_min_interval_ms`).
3. In `core/src/engine_c_api.cpp`:
   - Implement `mde_engine_set_observability_port`, `mde_engine_handle_set_observability_port`, `mde_engine_last_fallback_reason`, `mde_engine_handle_last_fallback_reason` (all using `RawEngineRef` / `ScopedEngineRef` + `MDE_GUARD_BEGIN` + `reset_out`; empty reason writes `data != nullptr, len == 0`; `out_reason == nullptr` returns `MDE_ERR_INVALID_ARG`).
   - Emit `catalog.apply`, `catalog.sync`, `invoke.error`, `fallback.recorded`, and `mde.invoke.duration_ms` at key lifecycle points.
4. **RED→GREEN Verification (`tests/core/observability_test.cpp`)**:
   - Verify zero-cost no-op when `observability_port == NULL`.
   - Verify `on_event` / `on_metric` capture structured JSON on `apply_catalog_json` (ok & malformed), `invoke_sync` (ok & error), and `fallback.recorded`.
   - Verify re-entrant `set_observability_port` inside `on_event` does not deadlock.
   - Verify `mde_engine_last_fallback_reason` / `mde_engine_handle_last_fallback_reason` return human-readable reason on failure and empty string (`data != nullptr, len == 0`) after recovery, plus stale-pointer / forged-handle / `nullptr` safety.
   - Verify thread-safe `set_observability_port` replacement invokes old `destroy(ctx)` exactly once and never races with concurrent invokes.
   - LOC budget: `engine_c_api.cpp` <= 1250 LOC.
   - Commit: `feat(core): 新增可观测端口与降级原因诊断接口`

---

### Task 2: Opt-In Production CDN JS Bundle Compatibility Shim & Golden Vectors

**Files:**
- Modify: `core/src/mde_internal.hpp`
- Modify: `core/src/js_bundle_envelope.cpp`
- Modify: `core/src/engine_actor.cpp`
- Modify: `core/src/engine_c_api.cpp`
- Create: `spec/vectors/phase2c_compat_vectors.json`
- Create: `tests/core/compat_shim_test.cpp`

**Implementation Details:**
1. In `core/src/js_bundle_envelope.cpp`:
   - Add `std::string wrap_ability_script_compat(const std::string& ability_name, const std::string& script)` implementing Spec §2.1:
     - Prefix: `(function(m){(function(module,exports){` (zero newlines, `"use strict"` preserved as directive prologue, `module.exports === exports`),
     - Suffix: `\n})(m,m.exports);(function(e){if(typeof __mdeModules==="object"&&__mdeModules&&!__mdeModules[<escaped_name>]&&e&&typeof e==="object"){var t=(e.__esModule&&e.default&&typeof e.default==="object")?e.default:e;for(var k in t){if(typeof t[k]==="function"){__mdeModules[<escaped_name>]=t;break;}}}})(m.exports);})({exports:{}});`
   - Update `unwrap_ability_script` to recognize and unwrap BOTH the Phase 2C-0 wrapper and the Phase 2C-1 compat wrapper cleanly (JSON-escaping `ability_name` via `mini_json::dump`, matching compat prefix + variable-length compat suffix safely) so QuickJS's `COMPILE_ONLY` `SyntaxError` probe and `test_js_vm` need ZERO changes!
   - Keep `wrap_ability_script(script)` unchanged for `compat_bundle_shim == false`.
2. In `core/src/engine_actor.cpp` & `core/src/engine_c_api.cpp`:
   - When evaluating `"ability:<name>"`, if `engine->compat_bundle_shim` is true, extract `<name>` after `"ability:"` and call `wrap_ability_script_compat(name, script)`; otherwise call `wrap_ability_script(script)`.
3. Create `spec/vectors/phase2c_compat_vectors.json` (in its own isolated `chore(spec): 新增阶段2C-1产物兼容黄金向量` commit authorized by user under `MDE_ALLOW_PROTECTED_EDIT=1`) with clean-room vectors:
   - CommonJS `module.exports = { ... }`
   - CommonJS `exports.fn = ...`
   - UMD factory pattern
   - Transpiled ES module `module.exports = { __esModule: true, default: { ... } }`
   - Leading `"use strict";` enforcement
   - Colliding top-level `var` lexical isolation across two CJS abilities
   - Native `__mdeModules[name]` precedence over `module.exports`
4. **RED→GREEN Verification (`tests/core/compat_shim_test.cpp`)**:
   - Branch at runtime via `mde_has_builtin_quickjs()`: replay `spec/vectors/phase2c_compat_vectors.json` against QuickJS when `ON` and against a mock external runtime when `OFF` (`MDE_SET_VECTOR_FILE`, `MDE_RECORD_VECTOR()` once per entry), plus test `unwrap_ability_script` on compat-wrapped `SyntaxError` (preserving 1-based line numbers, zero probe side effects, and special characters in `ability_name`) and `compat_bundle_shim == false` leaving CJS `module.exports` unregistered.
   - Commit: `chore(spec): 新增阶段2C-1产物兼容黄金向量` (vector file only) + `feat(core): 新增运行时无关的CDN产物兼容垫片与测试`

---

### Task 3: Pure C++ MD5 Verifier & Non-HOL-Blocking `need_download` Lazy Artifact Loader

**Files:**
- Create: `core/src/md5.cpp`
- Create: `core/src/artifact_loader.cpp`
- Modify: `core/src/mde_internal.hpp`
- Modify: `core/src/catalog_parser.cpp`
- Modify: `core/src/engine_internal.hpp`
- Modify: `core/src/engine_actor.cpp`
- Modify: `core/src/engine_c_api.cpp`
- Create: `tests/core/artifact_loader_test.cpp`

**Implementation Details:**
1. Create `core/src/md5.cpp`:
   - Pure C++ RFC 1321 MD5 (`mde::md5_hex(const char* data, size_t len) -> std::string`), lowercase 32-char hex.
2. Extend `core/src/catalog_parser.cpp` & `core/src/mde_internal.hpp`:
   - Add `std::string local_path`, `bool need_download = false`, `bool explicit_delivery_mode = false` to `mde::Artifact`.
   - Validate `local_path` (optional string) and `need_download` (optional bool); reject wrong JSON types at entry level.
3. Create `core/src/artifact_loader.cpp`:
   - `mde::ArtifactLoader` owning a bounded worker thread pool (`max_concurrent_downloads`, default 4, clamped `1..16`), a lightweight deadline watchdog thread (`condvar wait_until` posting `MDE_ERR_TIMEOUT` carrying download `seq` on timeout), work queue, single-flight map keyed by `(actor_applied_epoch, generation, module_key)`, per-artifact timeout & retry budget (`artifact_download_timeout_ms`, `artifact_max_retries` for transient timeout errors only; no negative caching), and clean `stop_and_join()` called in BOTH `destroy_claimed_engine` and `Actor::shutdown()` (after `mbox->post_stop()` and `mde::pump_shutdown(engine)`). Workers NEVER `retain()` `mde_engine`.
   - Supports local disk file reads (`local_path`), MD5 integrity verification (fail-closed `MDE_ERR_MALFORMED_JSON` + `"artifact_md5_mismatch"`), fallback to remote `load_artifact` ONLY when `local_path` fails AND `need_download == true` AND `!url.empty()`, and bounded concurrency for remote downloads (both direct `catalog_port.load_artifact` and pump `pump_load_artifact`).
4. Integrate into `core/src/engine_actor.cpp`:
   - Refactor `actor_invoke` so when `base` or the target `ability` is not yet loaded and requires off-actor disk/remote loading:
     - Store the pending invocation in `pending_loads[(actor_applied_epoch, generation, module_key)]` (recording stage `base`/`ability`, `started_at`, `budget_ms`),
     - Submit single-flight load to `ArtifactLoader`,
     - Return immediately to the Actor event loop (ZERO head-of-line blocking for other abilities!).
   - When `ArtifactLoader` (or watchdog) completes, post completion to Actor mailbox: ignore stale `seq`; if `(actor_applied_epoch, generation)` changed, re-run `ensure_modules` under current snapshot/generation; on success, verify MD5, eval on Actor thread, cache in `loaded_cell`, emit `artifact.load.ok` / `artifact.load.error` + `mde.artifact.load_ms`, chain `base` → `ability` if needed, re-arm `ScopedJsDeadline` with `remaining = budget_ms - elapsed` (`MDE_JS_DEADLINE_ABORT_NOW` if `<= 0`), skip already `settled`/`superseded` calls, and resume or fail all waiting calls.
   - Ensure `actor_cancel`, `actor_cancel_sync`, and `actor_stop` settle waiting calls via `calls` cleanly; `Actor::shutdown()` stops and joins `ArtifactLoader` so `self_destruct` (destroy from inside `on_event`) never terminates or self-joins.
5. **RED→GREEN Verification (`tests/core/artifact_loader_test.cpp`)**:
   - RFC 1321 MD5 known-answer test vectors (`""`, `"abc"`, `"message digest"`).
   - Local disk path hit + MD5 match succeeds; local disk path missing or MD5 mismatch fails closed (`MDE_ERR_NOT_READY` / `MDE_ERR_MALFORMED_JSON`) with `"artifact_md5_mismatch"` fallback reason and zero eval.
   - **Non-HOL-blocking proof**: ability `slow` blocks inside `load_artifact` on a gate; while `slow` is downloading, ability `fast` completes multiple `invoke_sync` calls in `< 50ms`!
   - **Single-flight deduplication**: 4 concurrent calls to uncached ability `shared` trigger exactly 1 `load_artifact` call and all 4 succeed.
   - **Concurrency bound**: 6 distinct uncached abilities with `max_concurrent_downloads = 2` never exceed 2 simultaneous in-flight `load_artifact` calls.
   - **Retry budget & watchdog timeout**: transient timeout retries up to `artifact_max_retries` and succeeds; persistent timeout exhausts budget and settles all waiters with `MDE_ERR_TIMEOUT`; MD5 mismatch / `NOT_READY` / `HOST_BRIDGE` never retry; empty result is never negatively cached.
   - **Cancel, self-destruct & destroy during download**: `cancel_call` settles cancelled waiter immediately while sibling waiter still succeeds; `mde_engine_destroy` during in-flight download AND `mde_engine_destroy` from inside `on_event` (self-destruct path) both join cleanly with zero leaks/UAF.
   - LOC budget: `engine_actor.cpp` <= 1100 LOC, `artifact_loader.cpp` <= 500 LOC, `md5.cpp` <= 200 LOC.
   - Commit: `feat(core): 新增非阻塞懒加载器、本地磁盘路径与MD5完整性校验`

---

### Task 4: Throttled Background Catalog Refresh

**Files:**
- Modify: `include/mde/mde_c_api.h`
- Modify: `core/src/engine_internal.hpp`
- Modify: `core/src/engine_c_api.cpp`
- Create: `tests/core/background_refresh_test.cpp`

**Implementation Details:**
1. In `include/mde/mde_c_api.h`:
   - Declare `mde_engine_trigger_background_refresh(mde_engine_t* engine, int32_t force)` and `mde_engine_handle_trigger_background_refresh(uint64_t handle, int32_t force)`.
2. In `core/src/engine_internal.hpp` & `core/src/engine_c_api.cpp`:
   - Add a managed background refresh worker (`refresh_mu`, `refresh_cv`, `refresh_thread`, `refresh_in_flight`, `refresh_requested`, `refresh_stop`, `last_refresh_ok_at`) on `mde_engine`, started lazily on first trigger and joined cleanly in BOTH `destroy_claimed_engine` (after `mbox->post_stop()` + `mde::pump_shutdown(engine)`) and `Actor::shutdown()` (`self_destruct` path); `~mde_engine()` asserts `!refresh_thread.joinable()`. Worker NEVER `retain()`s `mde_engine`.
   - In `trigger_background_refresh`:
     - Validate engine/handle + catalog provider availability (`MDE_ERR_NOT_READY` if no catalog port and pump catalog channel disabled).
     - Under leaf lock `refresh_mu`:
       - If `refresh_in_flight`: unlock, emit `catalog.refresh.coalesced`, return `MDE_OK`.
       - If `force == 0` and `catalog_refresh_min_interval_ms > 0` and `now - last_refresh_ok_at < min_interval`: unlock, emit `catalog.refresh.throttled`, return `MDE_OK`.
       - Mark `refresh_in_flight = true`, notify worker, return `MDE_OK` immediately (zero caller blocking!).
   - Worker calls `sync_catalog_impl(..., timeout_ms = engine->default_timeout_ms, record_fallback = false)` (commits on Actor via `run_sync_until`; never clobbers foreground `fallback` / `fallback_reason`), updates `last_refresh_ok_at` on `MDE_SYNC_OK`, and resets `refresh_in_flight = false` in RAII guard.
3. **RED→GREEN Verification (`tests/core/background_refresh_test.cpp`)**:
   - Non-blocking trigger returns immediately while fetch is blocked; hot-path `invoke_sync` continues running without stalling; once fetch completes, new catalog epoch activates atomically and foreground `fallback_reason` is not clobbered by background failures/successes.
   - Single-flight coalescing: 5 rapid triggers while fetch is in flight result in exactly 1 `fetch_catalog` call + `catalog.refresh.coalesced` events.
   - Min-interval throttling: trigger immediately after success with `force=0` is throttled (`catalog.refresh.throttled`, 0 fetches); `force=1` bypasses throttle; after interval elapses, `force=0` refreshes again.
   - Engine destroy (both external and `self_destruct` inside `on_event`) while background refresh is in flight cancels/joins cleanly with zero leaks/UAF.
   - Commit: `feat(core): 新增节流单飞后台目录刷新能力`

---

### Task 5: `MDE_WITH_BUILTIN_QUICKJS=OFF` External JS Runtime Integration Proof & Full Gate Verification

**Files:**
- Create: `tests/core/external_runtime_e2e_test.cpp`

**Implementation Details:**
1. Create `tests/core/external_runtime_e2e_test.cpp`:
   - Implement a self-contained mock external `mde_js_runtime_port_t` (independent of both `test_js_vm` and QuickJS) that parses compat-wrapped module scripts, supports reverse host sync/async calls, and supports injected error/timeout simulation.
   - Drive the entire lifecycle strictly through `mde_engine_handle_*` + Core Duplex Pump (`MDE_PUMP_CALL_EVENT`, `MDE_PUMP_HOST_SYNC`, `MDE_PUMP_HOST_ASYNC`, `MDE_PUMP_CATALOG_FETCH`, `MDE_PUMP_ARTIFACT_LOAD`), exercising:
     - `compat_bundle_shim = true`,
     - `need_download` non-HOL-blocking lazy artifact load + MD5 verification,
     - `mde_engine_handle_trigger_background_refresh`,
     - `mde_observability_port_t` + `mde_engine_handle_last_fallback_reason`,
     - Explicit runtime failure propagation (injected JS exception / timeout → caller gets exact error + fallback reason, zero silent fallback).
   - Branch at **runtime** via `mde_has_builtin_quickjs()`: when `mde_has_builtin_quickjs() == 0`, assert `mde_make_quickjs_runtime_port(nullptr, &port) == MDE_ERR_NOT_READY`.
2. Verification Matrix:
   - `./harness/doctor.sh`
   - `./harness/verify-fast.sh`
   - `MDE_ALLOW_PROTECTED_EDIT=1 ./harness/verify-gate.sh --base main --no-selftest` (verifying `git diff --name-only main -- harness spec` is strictly `["spec/vectors/phase2c_compat_vectors.json"]`)
   - Out-of-tree `-DMDE_WITH_BUILTIN_QUICKJS=OFF` build + run `external_runtime_e2e_test` + `nm` verifying `0` `JS_*`/`_JS_*` symbols in `mde_core`
   - `./harness/verify-harness.sh`
   - Commit: `test(core): 新增关闭内置QuickJS的外部运行时端到端集成证明`

---

## Review Focus Checklist (Resolved from Stage ① Plan Review)

1. Compat wrapper `(function(m){(function(module,exports){...\n})(m,m.exports);...})({exports:{}});` preserves 1-based line numbers, `"use strict"` directive prologue, `module.exports === exports`, JSON-escaped `ability_name`, and `unwrap_ability_script` symmetry without touching `quickjs_runtime.cpp`.
2. `ArtifactLoader` worker pool + deadline watchdog + `pending_loads[(actor_applied_epoch, generation, module_key)]` has leaf-lock discipline, zero `retain()` from workers, re-arms `ScopedJsDeadline` with remaining budget, and stops/joins in both `destroy_claimed_engine` and `Actor::shutdown()` (`self_destruct`).
3. `mde_engine_config_t` appended fields preserve C99 zero-init backward compatibility; `MDE_ABI_VERSION` remains `1u`.
4. `background_refresh` worker thread uses `record_fallback = false` (isolating foreground fallback diagnostics), joins after `mbox->post_stop()` + `mde::pump_shutdown(engine)` in both destroy paths, and asserts `!refresh_thread.joinable()` in `~mde_engine()`.
5. Protected-zone scope is strictly `spec/vectors/phase2c_compat_vectors.json` only (zero edits to `harness/**`, `spec/kernel.lock`, `spec/architecture.json`, or frozen Phase 2A/2B vectors), and zero legacy internal names.
