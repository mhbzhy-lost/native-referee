# Legacy Dynamic Engine (`mde`) — Phase 2C-1 Production Runtime Capabilities Specification

**Date:** 2026-12-23  
**Project:** `compat` (`mde`)  
**Phase:** Phase 2C-1 — Production CDN JS Bundle Compatibility Shim, Non-HOL-Blocking `need_download` Lazy Artifact Loader & MD5 Integrity, Throttled Background Catalog Refresh, Pure C99 Observability & Fallback Diagnostics Port, and `MDE_WITH_BUILTIN_QUICKJS=OFF` External Runtime Integration Proof  
**Baseline:** `main` @ `92540d6` (milestone tag `mde-phase2c0`)

---

## 1. Goal & Architectural Invariants

Phase 2C-1 closes the core production runtime gaps required for drop-in replacement of a legacy mobile dynamic engine, built strictly on top of the Phase 2C-0 hardened referee, runtime-agnostic lexical scoping, handle-table ABI, and catalog comparator baseline.

### Non-Negotiable Architectural Invariants

1. **Zero Silent Internal Runtime Fallback**:
   - Every engine instance remains strictly bound to the single `mde_js_runtime_port_t` supplied by the host (or the documented `test_js_vm` default when omitted).
   - Any artifact disk-read failure, remote download failure, timeout, retry exhaustion, MD5 integrity mismatch, bundle syntax/runtime exception, or catalog sync failure MUST fail explicitly with a deterministic `mde_status_t`, record a human-readable fallback reason string (`mde_engine_last_fallback_reason`), and emit a structured observability event (when bound). The core MUST NEVER silently switch runtimes or degrade to stale/unverified code.
2. **Runtime-Agnostic Core Layering**:
   - The production CDN bundle compatibility shim lives strictly in `core/src/` *above* `mde_js_runtime_port_t` so it works identically on QuickJS (offline testing/RL gym) and any host-injected production JS runtime (`MDE_WITH_BUILTIN_QUICKJS=OFF`).
3. **Zero Referee Churn & Scoped Golden Vector Addition**:
   - `harness/**`, `spec/kernel.lock`, `spec/architecture.json`, and all existing frozen golden vectors (`spec/vectors/phase2a_*.json`, `spec/vectors/phase2b_*.json`) remain 100% untouched in Phase 2C-1.
   - Because `spec/**` is protected by `IMMUTABLE_PROTECTED_GLOBS` (`harness/kernel/guard.py:18`) and `slot_03_cmake_ninja.py` requires vector files to live under `spec/vectors/`, adding the new `spec/vectors/phase2c_compat_vectors.json` follows the Phase 2B precedent (`ddff420`): isolated in a single dedicated `chore(spec): ...` commit authorized by explicit user approval under `MDE_ALLOW_PROTECTED_EDIT=1`, with `protected_changed == ["spec/vectors/phase2c_compat_vectors.json"]` and zero `harness/**` or `spec/kernel.lock` diffs.
4. **C99 ABI Backward Compatibility & File Size Budgets**:
   - `include/mde/mde_c_api.h` stays pure C99 (`MDE_ABI_VERSION == 1u`). New optional fields are appended strictly at the end of `mde_engine_config_t` (zero-initialized callers retain 100% existing behavior).
   - Every `core/src/*.{cpp,hpp,h}` file MUST remain `<= 1600` LOC (`spec/architecture.json` `core_max_loc`). `core/src/quickjs_runtime.cpp` (currently 1539 LOC) is NOT expanded with business logic; new modules live in cohesive translation units (`core/src/md5.cpp`, `core/src/artifact_loader.cpp`).
   - Every `adapters/**` file stays `<= 200` LOC with zero locks/threads and zero raw `mde_engine_t*` pointers.
5. **No Detached Threads / Deterministic Dual-Path Shutdown**:
   - Every background worker thread (`ArtifactLoader` worker pool + watchdog thread, and the `background_refresh` worker thread) is owned by `mde_engine` and NEVER retains `mde_engine` (holding only `std::shared_ptr<Mailbox>` + loader/refresh state; raw `mde_engine*` stays valid strictly until joined).
   - Shutdown MUST cover BOTH `destroy_claimed_engine` (external thread) and `Actor::shutdown()` (`self_destruct` when `mde_engine_destroy` is called from the Actor thread, e.g. inside `on_event`):
     - Order: `mbox->post_stop()` → `arm_js_deadline(MDE_JS_DEADLINE_ABORT_NOW)` → `mde::pump_shutdown(engine)` → stop & join `refresh_thread` → `ArtifactLoader::stop_and_join()` → `actor.join()` (external path) / `actor.detach()` (self-destruct path) → `release()`.
     - `~mde_engine()` asserts `!refresh_thread.joinable()` and zero live loader threads (preventing `std::terminate` or self-join).
   - **Leaf-Lock Discipline**: `obs_mu`, `fallback_mu`, `refresh_mu`, and `loader_mu` are strictly leaf locks — NEVER held across host callbacks (`on_event`, `on_metric`, `load_artifact`, `fetch_catalog`), `mbox->post`, or `pump` operations (preserving existing `pump->mu → PumpRequest::mu` lock order).

---

## 2. Functional & Technical Requirements

### 2.1 Opt-In Production CDN JS Bundle Compatibility Shim (`core/src/js_bundle_envelope.cpp`, `core/src/engine_actor.cpp`)

1. **Activation**:
   - Controlled by `mde_engine_config_t.compat_bundle_shim` (`int32_t`, default `0` = off) and JSON config key `"compat_bundle_shim"` (boolean, default `false`).
   - When disabled (`0` / `false`), `"ability:*"` wrapping remains byte-for-byte identical to Phase 2C-0 (`(function(module,exports){...})`).
2. **Compat Envelope Contract (When Enabled)**:
   - Wraps `"ability:<ability_name>"` scripts using an outer IIFE that preserves:
     - **1-based line numbers** (prefix contains zero newlines),
     - **Leading `"use strict";` directive prologue** (inner function body begins immediately with the script's first token),
     - **`module.exports === exports` identity** (shared object `m = {exports:{}}` passed as `(m, m.exports)`),
     - **Trailing line comment safety** (suffix begins with `\n`).
   - Exact compat wrapper shape:
     - Prefix: `(function(m){(function(module,exports){`
     - Suffix (for JSON-escaped `<ability_name>`):
       `\n})(m,m.exports);(function(e){if(typeof __mdeModules==="object"&&__mdeModules&&!__mdeModules[<escaped_name>]&&e&&typeof e==="object"){var t=(e.__esModule&&e.default&&typeof e.default==="object")?e.default:e;for(var k in t){if(typeof t[k]==="function"){__mdeModules[<escaped_name>]=t;break;}}}})(m.exports);})({exports:{}});`
   - Supported production bundle patterns (without modifying `mde_js_runtime_port_t`):
     - Native `__mdeModules[name] = { ... }` (takes precedence if already registered by the script),
     - CommonJS `module.exports = { api1, api2 }` and `exports.api1 = fn`,
     - UMD factory `(function(root, factory){ if (typeof module === 'object' && module.exports) module.exports = factory(); ... })`,
     - Transpiled ES module default export `module.exports = { __esModule: true, default: { api1, ... } }`.
   - `unwrap_ability_script` in `core/src/js_bundle_envelope.cpp` MUST recognize and unwrap BOTH the Phase 2C-0 standard wrapper and the Phase 2C-1 compat wrapper cleanly (using `mini_json::dump(ability_name)` for JSON-escaping `<escaped_name>`, and matching the compat prefix + variable-length compat suffix safely) so QuickJS's `JS_EVAL_FLAG_COMPILE_ONLY` `SyntaxError` diagnostic probe and `test_js_vm` continue to recover the exact inner source without modifying `quickjs_runtime.cpp`.
3. **Golden Vectors**:
   - Add `spec/vectors/phase2c_compat_vectors.json` with clean-room production-shaped vectors covering CJS `module.exports`, `exports.fn`, UMD, `__esModule.default`, `"use strict"`, colliding top-level `var` isolation, and native `__mdeModules` precedence.

### 2.2 Non-HOL-Blocking `need_download` Lazy Artifact Loader, Local Disk Cache & MD5 Integrity (`core/src/md5.cpp`, `core/src/artifact_loader.cpp`, `core/src/catalog_parser.cpp`, `core/src/engine_actor.cpp`)

1. **Catalog Artifact Schema Extensions (`core/src/catalog_parser.cpp`)**:
   - Extend `mde::Artifact` with two optional fields:
     - `std::string local_path`: optional pre-cached local disk file path (`artifact.local_path` in catalog JSON; non-string fails entry validation).
     - `bool need_download`: optional boolean (`artifact.need_download` in catalog JSON; non-bool fails entry validation).
     - `bool explicit_delivery_mode`: internal flag set `true` when either `local_path` or `need_download` is explicitly present in the catalog entry.
   - Backward compatibility: existing Phase 2A/2B catalogs omitting `local_path` and `need_download` keep `explicit_delivery_mode = false` and behave identically to Phase 2B.
2. **Pure C++ RFC 1321 MD5 Verifier (`core/src/md5.cpp`)**:
   - Self-contained RFC 1321 MD5 implementation (`mde::md5_hex(const char* data, size_t len) -> std::string` lowercase 32-char hex) with zero external dependencies.
   - Verification rule: MD5 integrity is verified against `artifact.md5` whenever `artifact.md5` is non-empty AND (`engine->verify_artifact_md5` is enabled OR `artifact.explicit_delivery_mode` is `true`).
   - On MD5 mismatch: fail closed with `MDE_ERR_MALFORMED_JSON`, record fallback reason `"artifact_md5_mismatch"`, emit `artifact.load.error` observability event, and NEVER cache or evaluate the corrupted bytes.
3. **Local Disk Resolution vs Remote `need_download`**:
   - Resolution order for an uncached module (`base` or `ability`):
     1. Inline `artifact.script` (non-empty) → verify MD5 if enabled, eval directly.
     2. `artifact.local_path` (non-empty) → read file bytes from disk. If readable and MD5 matches, eval. If unreadable or MD5 fails:
        - If `artifact.need_download` is `true` and `artifact.url` is non-empty → proceed to remote download (and emit `artifact.local_miss` trace/warn event).
        - Otherwise → fail closed (`MDE_ERR_NOT_READY` on missing/unreadable file, `MDE_ERR_MALFORMED_JSON` on MD5 mismatch), record fallback reason, never proceed.
     3. Remote download (`need_download == true` or `script.empty() && local_path.empty() && !url.empty()`).
4. **Non-HOL-Blocking Async Download Worker Pool (`core/src/artifact_loader.cpp`)**:
   - Owned by `mde_engine`, configurable via `mde_engine_config_t` / JSON config:
     - `max_concurrent_downloads` (`uint32_t`, `0` → default `4`, clamped to `1..16`),
     - `artifact_download_timeout_ms` (`uint32_t`, `0` → default `5000`),
     - `artifact_max_retries` (`uint32_t`, default `0` when omitted in struct; `<= 5` clamped; retry budget is per download sequence, NOT cumulative per key, and applies ONLY to transient timeout errors `{MDE_ERR_TIMEOUT, pump timeout}`; `MDE_ERR_NOT_READY`, `MDE_ERR_HOST_BRIDGE`, `MDE_ERR_NOT_FOUND`, MD5 mismatch, and `MDE_ERR_ENGINE_STOPPED` are terminal and never retried; no negative caching so a later retry after empty/failed load succeeds).
   - **Per-Artifact Timeout Watchdog**:
     - `ArtifactLoader` includes a lightweight deadline watchdog (condvar `wait_until` over active download deadlines) that posts a `MDE_ERR_TIMEOUT` completion carrying the download `seq` when `artifact_download_timeout_ms` expires (and cancels/fails the pump request when in pump mode). Late real completions carrying a stale `seq` are ignored cleanly on the Actor thread.
     - Host contract note: as with existing synchronous `catalog_port.load_artifact`, `stop_and_join()` waits for any in-flight synchronous host callback to return.
   - **Non-blocking Actor execution & Two-Stage (`base` → `ability`) Chaining**:
     - When `invoke_sync` or `invoke_async` targets an ability whose `base` or target `ability` module is not yet loaded and requires off-actor disk/remote loading:
       - The Actor thread does **NOT** block waiting on `load_artifact`. Instead, it records the pending invocation in `pending_loads` keyed by `(actor_applied_epoch, generation, module_key)` (tracking whether the waiter is at `base` stage or `ability` stage, plus its `started_at` timestamp and `budget_ms`), and submits a single-flight download job to `ArtifactLoader` (deduplicating concurrent callers for the same `(actor_applied_epoch, generation, module_key)`).
       - While the download is in flight on a worker thread, the Actor thread continues processing unrelated abilities (`invoke_sync`, `invoke_async`, `cancel_call`, `is_ready`, `apply_catalog_json`) with zero head-of-line blocking!
       - When the worker (or watchdog) finishes, it posts a completion message back to the Actor mailbox:
         - If the mailbox is stopped (`stop`), settle waiters with `MDE_ERR_ENGINE_STOPPED`.
         - If `(actor_applied_epoch, generation)` moved on (catalog apply or `set_js_runtime_port`), discard the stale bytes and re-run `ensure_modules` for still-active waiters under the current snapshot/generation (re-key + resubmit if needed).
         - On success: verify MD5, eval on Actor thread, cache in `loaded_cell`. If the waiter was at `base` stage and the target `ability` still needs loading, chain to the `ability` stage; otherwise re-arm `ScopedJsDeadline` with `remaining = budget_ms - elapsed` (`MDE_JS_DEADLINE_ABORT_NOW` if `<= 0`), skip already `settled` or `superseded` calls, and dispatch!
         - On failure/timeout/MD5 mismatch: settle all still-active waiting calls for that key with explicit error status (`MDE_ERR_TIMEOUT` / `MDE_ERR_MALFORMED_JSON` / provider error) and record fallback reason. Base failure is never cached.
     - Note on pump artifact channel (`pump_catalog_enabled`): `ArtifactLoader` workers call the existing `pump_load_artifact` / `catalog_port.load_artifact` off the Actor thread, so pump-mode artifact loading is also non-HOL-blocking!
   - **Cancellation & Timeout**:
     - If an async call is cancelled (`mde_engine_cancel_call`) or a sync call times out while waiting on an in-flight download, its waiter is settled immediately (`MDE_ERR_CANCELLED` / `MDE_ERR_TIMEOUT`) without cancelling unrelated callers sharing the single-flight download.

### 2.3 Throttled Background Catalog Refresh (`include/mde/mde_c_api.h`, `core/src/engine_c_api.cpp`, `core/src/engine_internal.hpp`)

1. **Config & C99 ABI**:
   - `mde_engine_config_t.catalog_refresh_min_interval_ms` (`uint32_t`, `0` = no throttling; also JSON key `"catalog_refresh_min_interval_ms"`).
   - New C99 entry points (both raw with `RawEngineRef` + `MDE_GUARD_BEGIN` and handle with `ScopedEngineRef`):
     - `mde_status_t mde_engine_trigger_background_refresh(mde_engine_t* engine, int32_t force);`
     - `mde_status_t mde_engine_handle_trigger_background_refresh(uint64_t handle, int32_t force);`
2. **Semantics**:
   - Non-blocking: validates engine/handle and returns immediately (`MDE_ERR_INVALID_ARG` / `MDE_ERR_ENGINE_STOPPED` / `MDE_ERR_NOT_READY` if no catalog port and pump catalog channel disabled; `MDE_OK` otherwise).
   - **Single-flight coalescing**: if a background refresh is already in flight, returns `MDE_OK` without starting a second fetch and emits `catalog.refresh.coalesced`.
   - **Min-interval throttling**: if `force == 0` and `catalog_refresh_min_interval_ms > 0` and `now - last_refresh_ok_at < catalog_refresh_min_interval_ms`, returns `MDE_OK` without starting a fetch and emits `catalog.refresh.throttled`.
   - **Managed worker thread & Foreground Fallback Isolation**: runs `sync_catalog_impl(..., timeout_ms = default_timeout_ms, record_fallback = false)` (which fetches off-actor and commits on the Actor via `run_sync_until`) on a dedicated managed worker owned by `mde_engine` (joined cleanly in `destroy_claimed_engine` and `Actor::shutdown()`; zero detached threads; never retains `mde_engine`). Because `record_fallback = false`, background refresh timeouts or successes NEVER clobber the foreground `fallback` code / `fallback_reason` (diagnostics are emitted via `catalog.sync` observability events instead).
   - Hot-path `invoke_sync`/`invoke_async` calls never stall on background refresh; on `MDE_SYNC_OK`, `last_refresh_ok_at` is updated and catalog epoch transitions atomically.

### 2.4 Pure C99 Observability & Fallback Reason Diagnostics Port (`include/mde/mde_c_api.h`, `core/src/engine_c_api.cpp`, `core/src/engine_internal.hpp`)

1. **Pure C99 Types & APIs**:
   ```c
   typedef enum mde_obs_level_t {
       MDE_OBS_TRACE = 0,
       MDE_OBS_INFO = 1,
       MDE_OBS_WARN = 2,
       MDE_OBS_ERROR = 3
   } mde_obs_level_t;

   typedef struct mde_observability_port_t {
       void* ctx;
       void (*on_event)(void* ctx, mde_obs_level_t level, const char* name,
                        const char* fields_json, size_t fields_len);
       void (*on_metric)(void* ctx, const char* name, double value,
                         const char* tags_json, size_t tags_len);
       void (*destroy)(void* ctx);
   } mde_observability_port_t;
   ```
   - Optional field `const mde_observability_port_t* observability_port;` appended to `mde_engine_config_t` (zero-cost no-op when `NULL`).
   - Runtime setters & diagnostic getters (raw + handle pairs):
     - `mde_status_t mde_engine_set_observability_port(mde_engine_t* engine, const mde_observability_port_t* port);`
     - `mde_status_t mde_engine_handle_set_observability_port(uint64_t handle, const mde_observability_port_t* port);`
     - `mde_status_t mde_engine_last_fallback_reason(const mde_engine_t* engine, mde_buffer_t* out_reason);`
     - `mde_status_t mde_engine_handle_last_fallback_reason(uint64_t handle, mde_buffer_t* out_reason);`
2. **Thread-Safety & Lifecycle**:
   - Port ownership wrapped in a ref-counted `std::shared_ptr<ObservabilityHolder>` stored under leaf lock `obs_mu`. Every `emit_obs_event` / `emit_obs_metric` copies the `shared_ptr` under `obs_mu`, **unlocks `obs_mu`**, and then invokes `on_event` / `on_metric` so host callbacks can safely call `set_observability_port` or `trigger_background_refresh` without self-deadlock. `port.destroy(port.ctx)` runs exactly once when the last holder drops (may run on any thread).
   - Both `fallback` (int32) and `fallback_reason` (string) are stored and updated atomically together under leaf lock `fallback_mu` via `record_fallback(code, reason)` / `clear_fallback()` so callers never observe a torn `(code, reason)` pair.
   - `mde_engine_last_fallback_reason` / `mde_engine_handle_last_fallback_reason`: returns `MDE_ERR_INVALID_ARG` when `out_reason == nullptr`, `engine == nullptr`, or stale/forged pointer/handle (after `reset_out(out_reason)` when non-null); on `MDE_OK` with no recorded fallback, writes an empty NUL-terminated buffer (`data != nullptr, len == 0`).
3. **Structured Events & Metrics**:
   - Events: `catalog.apply`, `catalog.sync`, `catalog.refresh.throttled`, `catalog.refresh.coalesced`, `artifact.load.start`, `artifact.load.ok`, `artifact.load.error`, `invoke.error`, `fallback.recorded`.
   - Metrics: `mde.invoke.duration_ms`, `mde.artifact.load_ms`.

### 2.5 `MDE_WITH_BUILTIN_QUICKJS=OFF` Host-Injected External JS Runtime Integration Proof (`tests/core/external_runtime_e2e_test.cpp`)

- Dedicated C++ test target `external_runtime_e2e_test` (auto-discovered by `CMakeLists.txt` under `tests/core/`):
  - Implements an independent custom `mde_js_runtime_port_t` (using neither QuickJS nor `test_js_vm`), injected through `mde_engine_handle_set_js_runtime_port`.
  - Exercises full handle-API + Core Duplex Pump (`MDE_PUMP_CALL_EVENT`, `MDE_PUMP_HOST_SYNC`, `MDE_PUMP_HOST_ASYNC`, `MDE_PUMP_CATALOG_FETCH`, `MDE_PUMP_ARTIFACT_LOAD`), compat bundle shim wrapping, non-HOL-blocking `need_download` with MD5 check, throttled background refresh, `mde_observability_port_t`, and explicit error/fallback-reason propagation (zero silent fallback).
  - Branches at **runtime** via `mde_has_builtin_quickjs()` (matching `quickjs_lifecycle_test.cpp` and `engine_pump_test.cpp`, since `MDE_WITH_BUILTIN_QUICKJS` is `PRIVATE` to `mde_core`): when `mde_has_builtin_quickjs() == 0`, asserts `mde_make_quickjs_runtime_port(nullptr, &port) == MDE_ERR_NOT_READY`.
  - Similarly, `compat_shim_test.cpp` checks `mde_has_builtin_quickjs()` at runtime and replays `spec/vectors/phase2c_compat_vectors.json` against QuickJS when `ON` and against a mock external runtime when `OFF` (always calling `MDE_RECORD_VECTOR()` once per entry so `slot_03` vector count matches in both modes).
- Verified via out-of-tree `-DMDE_WITH_BUILTIN_QUICKJS=OFF` CMake build + running `external_runtime_e2e_test` + `nm` confirming `0` `JS_*`/`_JS_*` symbols in `mde_core`.

---

## 3. Acceptance Criteria

1. `./harness/doctor.sh`: PASS `13/13`.
2. `./harness/verify-fast.sh`: PASS all targets (including new Phase 2C-1 tests: `observability_test`, `compat_shim_test`, `artifact_loader_test`, `background_refresh_test`, `external_runtime_e2e_test`), `skipped=0`, ASan + UBSan clean.
3. `MDE_ALLOW_PROTECTED_EDIT=1 ./harness/verify-gate.sh --base main --no-selftest`: PASS all targets, with `git diff --name-only main -- harness spec` strictly containing ONLY `spec/vectors/phase2c_compat_vectors.json` (zero `harness/**`, `spec/kernel.lock`, `spec/architecture.json`, or existing vector diffs).
4. `./harness/verify-harness.sh`: PASS `89/89`, `skipped=0`.
5. Out-of-tree `-DMDE_WITH_BUILTIN_QUICKJS=OFF` build: `external_runtime_e2e_test` PASS, `nm` reports `0` `JS_*`/`_JS_*` symbols in `mde_core`.
6. Clean-room firewall: zero legacy internal terms in `git diff main..HEAD`.
7. `core/src/*.{cpp,hpp,h}` all `<= 1600` LOC (`quickjs_runtime.cpp` untouched at 1539 LOC); `adapters/**` untouched and `<= 200` LOC.
