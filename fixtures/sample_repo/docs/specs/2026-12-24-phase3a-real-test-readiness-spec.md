# Legacy Dynamic Engine (`mde`) — Phase 3A Specification: Real-Test Readiness & Production Runtime Integration

**Date:** 2026-12-24  
**Baseline:** `main` @ `mde-phase2d` (`d642b83`)  
**Target Branch:** `feat/phase3a-real-test-readiness`  
**Status:** Revised after Stage ① Independent Plan Review (`claude-opus-5-5-high`)

---

## 1. Background & Problem Statement

Phase 2D delivered cross-compiled SDK artifacts (`MdeDynamicEngine.xcframework`, `libmdenative.so` + `mde-android.jar`, HarmonyOS `libmdenative.so` + HAR) with `MDE_WITH_BUILTIN_QUICKJS=0` (`0` `JS_*` symbols). Deep readiness auditing against real host-app and device testing surfaced **4 P0 blockers** that prevent any of the three shipped artifacts from executing a real JS bundle safely on device:

1. **P0-1 Missing Host JS Runtime Injection Loop & Silent Fallback Violation**:
   - None of the tri-platform facades expose `nativeHandle` for host native glue to inject a production `mde_js_runtime_port_t`.
   - HarmonyOS `platforms/harmony/src/main/cpp/CMakeLists.txt` compiles core with `-fvisibility=hidden` and `mde_exports.map` only exports `mde_napi_module_init`, making `mde_engine_handle_set_js_runtime_port` unreachable via `dlsym`.
   - When `js_runtime == NULL` (at creation or via `set_js_runtime_port(NULL)`) under `MDE_WITH_BUILTIN_QUICKJS == 0`, `core/src/engine_c_api.cpp` silently falls back to `test_js_vm`, causing real JS bundles to fail with misleading `MDE_ERR_MALFORMED_JSON ("test-vm: malformed module script")`—violating the locked "Zero Silent Internal Runtime Fallback" invariant.
2. **P0-2 Unbounded `actor.join()` on Destroy Without Mandatory `set_deadline` Guard**:
   - `mde_js_runtime_port_t.set_deadline` is optional (`nullptr` is a silent no-op in `engine_actor.cpp`), while `mde_engine_destroy` performs an unbounded `actor.join()`. A synchronous infinite loop in a downloaded JS bundle on a runtime without public interrupt API (e.g., JSC) wedges `destroy()` permanently, causing Android ANR or iOS watchdog termination.
3. **P0-3 Pull-Only Pump Without Reference Thread Scheduler (Harmony Worker Blocker)**:
   - `mde_engine_handle_pump_poll` is pull-only with no reference scheduler on iOS/Android/Harmony.
   - HarmonyOS `MdeDynamicEngine.ets` only has `constructor(configJson)` with no `attachHandle(handle)` entry, so an ArkTS Worker cannot drive the pump for an engine created on another thread without blocking the UI thread or busy-polling.
4. **P0-4 Observability Unreachable From Host-Language Facades**:
   - `mde_engine_handle_set_observability_port` is C99-only; Java/ArkTS/Swift hosts cannot observe structured engine events (`catalog.refresh.*`, fallback diagnostics) without writing custom C++ glue, leaving device troubleshooting blind.

---

## 2. Scope & Non-Goals

### In-Scope (Phase 3A)
1. **Production Fail-Fast Unbound Runtime Mode**:
   - Maintain an explicit atomic `runtime_bound` state. Under `MDE_WITH_BUILTIN_QUICKJS == 0`, creating an engine without an injected `js_runtime` and without explicit `"runtime": "test_vm"`, OR calling `mde_engine_set_js_runtime_port(engine, NULL)`, leaves the engine in **unbound-runtime** state (`runtime_bound == false`, `is_ready == 0`).
   - Any `eval_script` / `invoke_sync` / `invoke_async` (intercepted *before* artifact download in `actor_invoke` and in `engine_c_api.cpp`) deterministically records `last_fallback_reason = "no_js_runtime_bound"` and returns `MDE_ERR_NOT_READY` until a real runtime port is bound.
   - Under `MDE_WITH_BUILTIN_QUICKJS == 1` or when `"runtime": "test_vm"` is explicitly requested, all existing 27 host tests retain exact backward-compatible behavior.
2. **Bounded Destroy Against Wedged JS Execution & Safe Detach Handshake**:
   - Add an optional `destroy_join_timeout_ms` configuration field (C struct tail + JSON key `"destroy_join_timeout_ms"`, default `0` = legacy unbounded wait for deterministic unit tests; recommended `2000` ms for mobile hosts).
   - Scope note: this timeout specifically guards against a wedged JS runtime during `actor.join()` (C-layer callers with synchronous blocking `catalog_port.load_artifact` remain outside this timeout; mobile facades route catalog/artifact loads through the pump and are unaffected).
   - Synchronized handshake (`exit_mu` + `exit_cv` protecting `{actor_exited, actor_abandoned}`): after arming `MDE_JS_DEADLINE_ABORT_NOW`, caller waits up to `destroy_join_timeout_ms`. If exited, caller calls `actor.join()`. On timeout:
     - Under `port_mu`, clear `host_port` and `catalog_port`;
     - Emit `MDE_OBS_ERROR` `"engine.destroy.actor_wedged"` to any bound C99 observability port, then unbind it (`bind_observability_port(engine, nullptr)`);
     - Set `callbacks_muted = true` so eventual Actor `shutdown()`/`settle()` never invokes caller `on_event(user_data)` after `destroy` returns (zero UAF);
     - Set `actor_abandoned = true`, `retain()` engine on behalf of the Actor, and let the **caller** perform `actor.detach()` (Actor exit never touches the `actor` `std::thread` member and calls `release()` when `actor_abandoned` is true).
     - `mde_engine_handle_try_destroy` returns `MDE_ERR_TIMEOUT` on wedged detach so host-language facades can log/alert even though the pump is already shut down.
     - Document process-exit caveat: a detached wedged Actor still running at process exit may access global statics (`g_handle_mu`).
3. **Core Duplex Pump Observability Forwarding (`MDE_PUMP_OBSERVABILITY = 7`)**:
   - Extend `mde_pump_message_kind_t` with `MDE_PUMP_OBSERVABILITY = 7` and add `mde_engine_handle_pump_enable_observability(uint64_t handle, int32_t enable)` (preserving 100% ABI compatibility of `mde_engine_handle_pump_enable`).
   - Isolated non-blocking path inside `engine_pump.cpp`: guarded under `pump->mu` (never calling emit while holding `pump->mu`), never allocates `req_id` or `pending`, never backpressure-waits; on full event queue, evicts oldest observability event first or drops the incoming observability event (never displacing `MDE_PUMP_CALL_EVENT` records); `disable(host)` preserves queued observability events.
4. **Tri-Platform Host Runtime Injection, Reference Pump Loops & Observability Facades**:
   - **HarmonyOS**: Remove `-fvisibility=hidden` (keep `-fvisibility-inlines-hidden`) in `platforms/harmony/src/main/cpp/CMakeLists.txt` (matching Android); export `mde_napi_module_init` and public `mde_*` (excluding `mde_test_*` and `mde_napi_register_exports`) in `mde_exports.map` with `local: *`; verify dynamic exports via `nm -D --defined-only | grep -c ' T mde_'`; add `pumpEnableObservability` NAPI export; add `nativeHandle()`, `static attachHandle(handle: number)` (`owned = false`, `destroy()` no-op, Worker-exclusive pump ownership contract), and `runPumpStep` / `runPumpLoop` in `MdeDynamicEngine.ets`.
   - **iOS**: Add `mde_ios_handle_pump_enable_observability` in `adapters/ios/mde_ios_pump_ffi.{h,mm}`; expose `nativeHandle`, `enableObservabilityPump:`, `onObservabilityEvent`, and `DispatchQueue`-backed `startPumpLoop` / `stopPumpLoop` (using `weak self`, forbidding manual `pumpPoll` while running) in existing `MdeDynamicEngine.{h,mm,swift}` (zero new `.mm`/`.swift` files).
   - **Android**: Add `pumpEnableObservability(long, boolean)` in `NativeEngine.java` + `adapters/android/mde_android_pump_jni.cpp` (updating internal bridge interface + `AndroidFacadeTest` fake); expose `nativeHandle()`, `enableObservabilityPump(boolean)`, `ObservabilityListener`, and background-thread `startPumpLoop` / `stopPumpLoop` (avoiding self-join on `close()`) in `MdeDynamicEngine.java` (JDK 8 `javac -Werror` clean).
5. **First Real External JS Engine E2E Smoke (JavaScriptCore) + Two-Stage TSan Concurrency Sweep**:
   - Provide a real (non-mock) `JavaScriptCore` `mde_js_runtime_port_t` adapter (`set_deadline = nullptr`, `live_callbacks` implemented, all JSC operations serialized on Actor thread, CJS/UMD modules, Promise settlement via `.then` callback) and `scripts/smoke-jsc-e2e.sh` compiling **all** `core/src/*.cpp` with `-DMDE_WITH_BUILTIN_QUICKJS=0` (without vendor QuickJS sources), verifying `0` `JS_*` symbols via Mach-O `nm -gU | grep -E ' [TDS] _(JS_|_JS_)'`, ASan + alloc counters `0` leaks, and covering both normal CJS/UMD execution and a JSC infinite-loop `destroy_join_timeout_ms` scenario.
   - Provide `scripts/run-tsan-concurrency.sh` covering `engine_concurrency_test`, `artifact_loader_test`, `background_refresh_test`, `observability_test`, `engine_stateful_fuzz_test`, `external_runtime_e2e_test`, `engine_pump_test`, and `engine_actor_test` (run first after Task 2 and again at final sign-off).

### Out-of-Scope (Deferred to Phase 3B / Template Extraction)
- Extracting `harness/` into a project-independent template (`KernelConfig`, `affected-only`, CI/DevContainer, `slot_04` CMake migration).
- Editing any file under `harness/**`, `spec/**`, root `CMakeLists.txt`, `sgconfig.yml`, `AGENTS.md`, or `CLAUDE.md`.
- Multi-ABI packaging matrix (`armeabi-v7a`, `x86_64`) and iOS `.swiftmodule` packaging inside XCFramework.

---

## 3. Global Constraints & Architectural Invariants

1. **Zero Protected-Zone Edits**: `git diff --name-only main -- harness spec CMakeLists.txt sgconfig.yml AGENTS.md CLAUDE.md` MUST be empty (`platforms/harmony/src/main/cpp/CMakeLists.txt` is NOT in `protected_globs`); `./harness/verify-gate.sh --base main --no-selftest` MUST pass with zero overrides.
2. **Clean-Room Isolation**: Only `mde` / `mde_` / `compat` naming; zero legacy external dependencies.
3. **Pure C99 Public Header**: `include/mde/mde_c_api.h` MUST remain valid C99 (`(void)` zero-arg prototypes, no C++/platform headers).
4. **Stateless Adapters (`<= 200` LOC)**: Every file under `adapters/**` MUST stay `<= 200` LOC, zero `std::mutex`/`std::thread`, zero `#include "core/..."`, zero raw `mde_engine_t*` (including in `platforms/**` `.mm`/`.h` per `no-adapter-raw-engine`), zero JNI `NewStringUTF`/`GetStringUTFChars`.
5. **Host Facade Gate Contracts (`slot_04`)**:
   - `platforms/ios/src/MdeDynamicEngine.mm` keeps `NSJSONReadingAllowFragments`; zero new `.mm`/`.swift` files under `platforms/ios/`.
   - `tests/facades/ios_swift_facade_main.swift` keeps `vectors_run == 12`.
   - `platforms/harmony/ets/MdeDynamicEngine.ets` keeps `native.invokeSync(this.handle, requestJson);`.
   - `adapters/harmony/mde_harmony_module.cpp` exports match `platforms/harmony/types/libmdenative/Index.d.ts` (30 exports including 2-arg `pumpEnableObservability`).
   - `platforms/android/java/mde/*.java` stays JDK 8 `javac -Werror` clean.

---

## 4. Acceptance Criteria

| Gate | Requirement |
|---|---|
| `./harness/doctor.sh` | `PASS`, `skipped=0` |
| `./harness/verify-fast.sh` | `PASS`, all targets green, `skipped=0` |
| `./harness/verify-gate.sh --base main --no-selftest` | `PASS` with zero `MDE_ALLOW_*` overrides |
| `./packaging/build-all.sh --out /tmp/mde-dist` | All 3 platforms PASS; `js_symbols=0`, `cxx_leaks=0`; Harmony dynamic `mde_exports >= 56` via `nm -D` |
| `./scripts/smoke-jsc-e2e.sh` | PASS under `-DMDE_WITH_BUILTIN_QUICKJS=0` (`0` Mach-O `_(JS_|_JS_)` symbols, ASan `0` leaks, includes infinite-loop bounded destroy) |
| `./scripts/run-tsan-concurrency.sh` | PASS across all 8 concurrency/core targets with `0` ThreadSanitizer warnings |
