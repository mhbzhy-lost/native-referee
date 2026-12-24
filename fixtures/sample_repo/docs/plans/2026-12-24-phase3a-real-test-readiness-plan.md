# Legacy Dynamic Engine (`mde`) — Phase 3A Implementation Plan

**Goal:** Resolve all 4 P0 real-test blockers (production unbound-runtime fail-fast + safe bounded destroy handshake, Core Duplex Pump observability forwarding, tri-platform host runtime injection & reference pump schedulers, and Harmony dynamic C99 export unblocking), then prove real non-mock JS execution under `MDE_WITH_BUILTIN_QUICKJS=0` using `JavaScriptCore` and clear concurrency races with a two-stage TSan sweep—with zero edits to `harness/**`, `spec/**`, or root `CMakeLists.txt`.

**Architecture:** Preserve the single-threaded serial Actor (`core/src/engine_actor.cpp`), pure C99 handle ABI (`include/mde/mde_c_api.h`), stateless thin adapters (`<= 200` LOC), and Core Duplex Pump (`core/src/engine_pump.cpp`). Route host-language observability through a dedicated non-blocking pump event branch (`MDE_PUMP_OBSERVABILITY = 7`) instead of adding threads/locks to adapters. Keep real JSC smoke and TSan verification in standalone out-of-tree `scripts/` so protected files remain untouched.

**Tech Stack:** C++20, C99 ABI, ObjC++/Swift (iOS + macOS JavaScriptCore), JNI/Java 8 (Android), NAPI/ArkTS (HarmonyOS), CMake/Ninja, Xcode/NDK/DevEco toolchains, Clang ThreadSanitizer.

**Spec:** `docs/specs/2026-12-24-phase3a-real-test-readiness-spec.md`  
**Branch:** `feat/phase3a-real-test-readiness` (from `main` @ `d642b83`, tag `mde-phase2d`)

---

## Global Constraints (Implicit in Every Task)

- **Protected Zone Untouched:** NEVER edit `harness/**`, `spec/**`, root `CMakeLists.txt`, `sgconfig.yml`, `AGENTS.md`, `CLAUDE.md`, `.agents/**`, `.claude/**`. (`platforms/harmony/src/main/cpp/CMakeLists.txt` is writable and outside `protected_globs`.)
- **File Size Limits:** Every file under `adapters/**` MUST stay `<= 200` LOC; every file under `core/src/**` MUST stay `<= 1600` LOC.
- **Adapter & Facade Purity:** Zero `std::mutex`, `std::thread`, `#include "core/..."`, raw `mde_engine_t*` (also forbidden in `platforms/**` `.mm`/`.h` by `no-adapter-raw-engine`), or JNI `NewStringUTF`/`GetStringUTFChars` in `adapters/**`.
- **Slot 04 Facade Invariants:** Zero new `.mm`/`.swift` files under `platforms/ios/`; keep `NSJSONReadingAllowFragments` in `MdeDynamicEngine.mm`; keep `vectors_run == 12` in `ios_swift_facade_main.swift`; keep `native.invokeSync(this.handle, requestJson);` in `MdeDynamicEngine.ets`; keep JDK 8 `javac -Werror` compatibility in `platforms/android/java/mde/*.java`.
- **Commit Hygiene:** Conventional commit format `type(scope): 中文祈使句`, zero AI signatures, `skipped=0` on every verification run.

---

## Review Focus (5 High-Risk Edge Cases Pinned to Tasks)

1. **Unbound runtime in `QUICKJS=OFF` (creation & `set_js_runtime_port(NULL)`) vs explicit `test_vm` compatibility** — verify `is_ready == 0` even after applying a catalog when `runtime_bound == false`, verify rejection *before* artifact download with `MDE_ERR_NOT_READY` + `"no_js_runtime_bound"`, while explicit `"runtime": "test_vm"` and `QUICKJS=ON` keep all 27 existing tests green (pinned to **Task 1**).
2. **Wedged Actor teardown race-freedom & zero UAF** — verify synchronized `{actor_exited, actor_abandoned}` handshake under `exit_mu` (caller-only `detach()`, Actor-only `release()`, never racing `std::thread`), callback muting before destroy returns (`host_port`/`catalog_port`/`observability_port` unbound + `callbacks_muted`), `mde_engine_handle_try_destroy` returning `MDE_ERR_TIMEOUT`, and `mde_test_live_engines() == 0` after unblocking mock loop (pinned to **Task 1** + **Task 2 TSan Gate**).
3. **Observability pump isolation & backpressure** — verify `MDE_PUMP_OBSERVABILITY = 7` uses a dedicated non-blocking branch (never allocating `req_id`/`pending`, never waiting 3s), drops only observability events when full (never displacing `MDE_PUMP_CALL_EVENT`), and survives `pump_enable(0, ...)` host-channel toggles (pinned to **Task 2**).
4. **HarmonyOS dynamic `mde_*` visibility & Worker exclusive pump ownership** — verify `libmdenative.so` dynamically exports `mde_engine_handle_set_js_runtime_port` + `mde_napi_module_init` via `nm -D --defined-only | grep -c ' T mde_'` (`>= 56`), excludes `mde_test_*`/`mde_napi_register_exports`, keeps `cxx_leaks == 0` and `js_symbols == 0`, and `attachHandle(handle)` is non-owning (`owned = false`) (pinned to **Task 3**).
5. **Real JSC external runtime lifecycle & TSan clean concurrency** — verify `JavaScriptCore` (`set_deadline = nullptr`, CJS/UMD modules, Promise `.then` settlement, `live_callbacks`, serialized on Actor thread) under `QUICKJS=0` passes normal E2E + infinite-loop `destroy_join_timeout_ms` with ASan `0` leaks and `0` Mach-O `_(JS_|_JS_)` symbols, and all 8 concurrency/core targets pass TSan (pinned to **Task 2** & **Task 5**).

---

## File Structure Plan

| Area | Files | Responsibility |
|---|---|---|
| C99 ABI | `include/mde/mde_c_api.h` | Add `destroy_join_timeout_ms` config tail, `MDE_PUMP_OBSERVABILITY = 7`, `mde_engine_handle_pump_enable_observability`, update `js_runtime == NULL` / thread-safety / deadline / `try_destroy` timeout contract docs |
| Core Engine | `core/src/engine_internal.hpp`, `core/src/engine_c_api.cpp`, `core/src/engine_actor.cpp`, `core/src/engine_pump.cpp` | Explicit `runtime_bound` fail-fast, `{actor_exited, actor_abandoned}` bounded-destroy handshake + callback muting, dedicated non-blocking `MDE_PUMP_OBSERVABILITY` path |
| Core Tests | `tests/core/external_runtime_e2e_test.cpp`, `tests/core/observability_test.cpp`, `tests/core/engine_pump_test.cpp` | Unit + integration proof for unbound fail-fast, bounded destroy (waiting `mde_test_live_engines() == 0`), and `MDE_PUMP_OBSERVABILITY` |
| Early TSan | `scripts/run-tsan-concurrency.sh` | Out-of-tree TSan runner for 8 core/concurrency test targets (run immediately after Task 2 and again in Task 5) |
| HarmonyOS | `platforms/harmony/src/main/cpp/CMakeLists.txt`, `platforms/harmony/src/main/cpp/mde_exports.map`, `adapters/harmony/mde_harmony_pump_napi.cpp`, `adapters/harmony/mde_harmony_module.cpp`, `platforms/harmony/types/libmdenative/Index.d.ts`, `platforms/harmony/ets/MdeDynamicEngine.ets`, `tests/adapters/harmony_module_test.cpp`, `tests/adapters/harmony_engine_test.cpp`, `packaging/build-harmony-har.sh` | Remove `-fvisibility=hidden`, dynamically export public `mde_*` (`nm -D`), add `pumpEnableObservability`, add `nativeHandle()` + non-owning `attachHandle()` + Worker-exclusive `runPumpStep`/`runPumpLoop` |
| iOS | `adapters/ios/mde_ios_pump_ffi.{h,mm}`, `platforms/ios/include/MdeDynamicEngine.h`, `platforms/ios/src/MdeDynamicEngine.mm`, `platforms/ios/swift/MdeDynamicEngine.swift`, `tests/adapters/ios_engine_test.mm`, `tests/facades/ios_swift_facade_main.swift` | Expose `nativeHandle`, `enableObservabilityPump`, `onObservabilityEvent`, `DispatchQueue` reference pump loop (`weak self`) |
| Android | `adapters/android/mde_android_pump_jni.cpp`, `platforms/android/java/mde/NativeEngine.java`, `platforms/android/java/mde/MdeDynamicEngine.java`, `tests/adapters/android_engine_test.cpp`, `tests/facades/AndroidFacadeTest.java` | Expose `nativeHandle()`, `enableObservabilityPump(boolean)`, `ObservabilityListener`, background-thread reference pump loop (update internal bridge + fake) |
| Real JSC Smoke & Docs | `examples/ios_jsc_runtime/mde_jsc_runtime.{h,mm}`, `examples/ios_jsc_runtime/mde_jsc_smoke_main.mm`, `scripts/smoke-jsc-e2e.sh`, `docs/packaging/tri-platform-sdk-guide.md` | Real `JavaScriptCore` external runtime adapter + `QUICKJS=0` ASan E2E smoke (incl. infinite-loop bounded destroy) + updated host integration guide |

---

## Task Breakdown & Parallelism Assessment

- **Task 1** & **Task 2** both touch `include/mde/mde_c_api.h` and `core/src/` → MUST run serially first; run the initial **TSan sweep** right at the end of Task 2 so any core concurrency bug is caught before platform work starts.
- **Task 3 (Harmony)** and **Task 4 (iOS + Android)** have disjoint platform directories once Tasks 1–2 land, so they can run either serially (recommended: keeps every commit gate-verified with zero merge overhead) or in parallel worktrees.
- **Task 5 (Real JSC E2E + Final TSan & Packaging Sign-Off)** runs last on the integrated branch.

---

### Task 1: Production Unbound-Runtime Fail-Fast & Safe Bounded Destroy Handshake (Core P0-1 & P0-2)

**Files:**
- Modify: `include/mde/mde_c_api.h`
- Modify: `core/src/engine_internal.hpp`, `core/src/engine_c_api.cpp`, `core/src/engine_actor.cpp`
- Modify: `tests/core/external_runtime_e2e_test.cpp`

**Steps:**
1. **RED (Failing Tests):** Add two test cases to `tests/core/external_runtime_e2e_test.cpp`:
   - `test_unbound_runtime_fails_fast`: create engine with `"runtime": "external"` (and verify `MDE_WITH_BUILTIN_QUICKJS == 0` default + `set_js_runtime_port(NULL)` both enter unbound state); apply a valid catalog with a mock artifact provider; assert `mde_engine_is_ready == 0`; assert `mde_engine_invoke_sync`, `mde_engine_invoke_async`, and `mde_engine_eval_script` fail *before* downloading artifacts with `MDE_ERR_NOT_READY` and `mde_engine_last_fallback_reason == "no_js_runtime_bound"`; then bind a runtime port via `mde_engine_handle_set_js_runtime_port` and assert `is_ready == 1` and `invoke_sync` succeeds.
   - `test_bounded_destroy_on_wedged_runtime`: inject a mock runtime (`set_deadline == nullptr`) whose `invoke_ability` blocks on a condition variable until released; configure `destroy_join_timeout_ms = 100`; call `mde_engine_handle_try_destroy` and assert it returns `MDE_ERR_TIMEOUT` in `< 500ms`, emits `engine.destroy.actor_wedged` to the C99 observability port before returning, and triggers zero callbacks after returning; then release the mock loop and poll until `mde_test_live_engines() == 0` (confirming zero ASan leak / UAF).
   - Run `./harness/verify-fast.sh --filter external_runtime_e2e_test` and confirm RED.
2. **ABI & Contract Update (`include/mde/mde_c_api.h`):**
   - Append `uint32_t destroy_join_timeout_ms;` to `mde_engine_config_t` (`0` = unbounded wait; `> 0` = bounded wait for Actor exit before safe detach; mobile hosts recommended `2000`).
   - Update comments on `mde_engine_config_t.js_runtime` (`NULL` under `MDE_WITH_BUILTIN_QUICKJS=0` starts unbound and fails fast with `MDE_ERR_NOT_READY`), `mde_observability_port_t` (callbacks MUST be thread-safe across Actor/loader/refresh threads), `mde_js_runtime_port_t.set_deadline` (strongly required for production runtimes), and `mde_engine_handle_try_destroy` (returns `MDE_ERR_TIMEOUT` if `destroy_join_timeout_ms` expires and Actor is detached).
3. **Minimal Implementation (`engine_internal.hpp`, `engine_c_api.cpp`, `engine_actor.cpp`):**
   - Add explicit `std::atomic<bool> runtime_bound{false}` on engine state. Accept `"runtime": "external"` in `config_runtime` (`engine_c_api.cpp:118-129`). Under `MDE_WITH_BUILTIN_QUICKJS == 0`, omitted `"runtime"`, `js_runtime == nullptr` in `mde_engine_create`, and `mde_engine_set_js_runtime_port(engine, nullptr)` all set `runtime_bound = false` instead of silently installing `test_js_vm`. Keep explicit `"runtime": "test_vm"` and `QUICKJS == 1` backward-compatible.
   - Update `mde_engine_is_ready` (`engine_c_api.cpp:334-344`) to require `runtime_bound.load(acquire)` in addition to catalog readiness.
   - Intercept unbound runtime *before* artifact download in `actor_invoke` and in `engine_c_api.cpp` (`eval_script` / `invoke_sync` / `invoke_async`), recording `last_fallback_reason = "no_js_runtime_bound"` and returning `MDE_ERR_NOT_READY`.
   - Implement synchronized bounded-destroy handshake on engine state:
     - `std::mutex exit_mu; std::condition_variable exit_cv; bool actor_exited = false; bool actor_abandoned = false; std::atomic<bool> callbacks_muted{false};`
     - In `destroy_claimed_engine`: after `arm_js_deadline(ABORT_NOW)`, if `destroy_join_timeout_ms > 0`, wait on `exit_cv` under `exit_mu` for `destroy_join_timeout_ms`. If `actor_exited`, release lock and `actor.join()`. If timed out:
       1. Under `port_mu`, clear `host_port` and `catalog_port`;
       2. Emit `MDE_OBS_ERROR` `"engine.destroy.actor_wedged"` to bound C99 observability port, then call `bind_observability_port(engine, nullptr)`;
       3. Set `callbacks_muted = true` (so `shutdown()`'s `settle()` skips `on_event` callbacks);
       4. Under `exit_mu`, re-check `actor_exited`: if still false, set `actor_abandoned = true`, call `engine->retain()` on behalf of the Actor, unlock, and call `actor.detach()` from the caller thread; return `MDE_ERR_TIMEOUT`.
     - In `actor_loop` exit epilogue: never touch `engine->actor` directly; under `exit_mu` set `actor_exited = true`, capture `bool abandoned = actor_abandoned`, `exit_cv.notify_all()`, unlock, and if `abandoned` call `engine->release()`.
4. **GREEN & Verify:**
   - Run `./harness/verify-fast.sh` (all 27 targets PASS, `skipped=0`).
   - Run an out-of-tree `/tmp` compile of `external_runtime_e2e_test` with `-DMDE_WITH_BUILTIN_QUICKJS=0` to verify default production fail-fast.
   - Commit: `feat(core): 补齐生产未绑定运行时快速失败与安全销毁超时握手`

---

### Task 2: Core Duplex Pump Observability Forwarding (`MDE_PUMP_OBSERVABILITY = 7`) + Early TSan Sweep (Core P0-4)

**Files:**
- Modify: `include/mde/mde_c_api.h`
- Modify: `core/src/engine_internal.hpp`, `core/src/engine_pump.cpp`, `core/src/engine_c_api.cpp`
- Modify: `tests/core/observability_test.cpp`, `tests/core/engine_pump_test.cpp`
- Create: `scripts/run-tsan-concurrency.sh` (executable)

**Steps:**
1. **RED (Failing Tests):**
   - Add tests in `tests/core/observability_test.cpp` and `tests/core/engine_pump_test.cpp`:
     - Enable observability pump via `mde_engine_handle_pump_enable_observability(handle, 1)`, trigger a background refresh / fallback event, poll `mde_engine_handle_pump_poll`, assert `kind == MDE_PUMP_OBSERVABILITY`, `req_id == 0`, and valid JSON (`{"kind":"event",...}`).
     - Queue a `MDE_PUMP_CALL_EVENT` and flood > 256 observability events without polling; assert producers never block, the call event is NOT evicted, and disabling host channel (`pump_enable(0, 0)`) preserves queued observability events; confirm `mde_test_live_buffers() == 0` after drain/destroy.
   - Run `./harness/verify-fast.sh --filter observability_test` and confirm RED.
2. **ABI & Dedicated Pump Branch Implementation:**
   - Add `MDE_PUMP_OBSERVABILITY = 7` to `mde_pump_message_kind_t` and declare `mde_status_t mde_engine_handle_pump_enable_observability(uint64_t handle, int32_t enable);` in `include/mde/mde_c_api.h`.
   - In `core/src/engine_pump.cpp` & `core/src/engine_c_api.cpp`:
     - Store `bool observability_enabled` under `pump->mu` (alongside an atomic mirror only for fast-path skip in `emit_obs_event` / `emit_obs_metric` so `!obs_bound` early return accounts for pump observability).
     - Add a dedicated non-blocking enqueue path for `MDE_PUMP_OBSERVABILITY` (never goes through request `publish()`, never allocates `req_id` or `pending`, never waits on backpressure, never emits while holding `pump->mu`).
     - When `events.size() >= 256`, evict the oldest `MDE_PUMP_OBSERVABILITY` entry; if none exist, drop the incoming observability event (never displacing `MDE_PUMP_CALL_EVENT`).
     - In `pump_enable` when disabling host channel, remove only `MDE_PUMP_CALL_EVENT` entries and preserve `MDE_PUMP_OBSERVABILITY` entries.
3. **Early TSan Concurrency Sweep (`scripts/run-tsan-concurrency.sh`):**
   - Create `scripts/run-tsan-concurrency.sh` compiling and running all 8 core/concurrency tests (`engine_concurrency_test`, `artifact_loader_test`, `background_refresh_test`, `observability_test`, `engine_stateful_fuzz_test`, `external_runtime_e2e_test`, `engine_pump_test`, `engine_actor_test`) out-of-tree under `/tmp/mde-tsan` with `clang++ -std=c++20 -fsanitize=thread -g -O1 -DMDE_WITH_BUILTIN_QUICKJS=0 -DMDE_TEST_ALLOC_COUNTERS=1 -I include -I vendor/third_party -I harness/include`.
   - Run `./scripts/run-tsan-concurrency.sh`; fix any TSan data race or lock-order issue immediately before moving to platform facades.
4. **GREEN & Verify:**
   - Run `./harness/verify-fast.sh` (all 27 targets PASS, `skipped=0`) and `./scripts/run-tsan-concurrency.sh` (`0` TSan warnings).
   - Commit: `feat(core): 新增双工泵可观测性转发通道并补齐TSan并发校验脚本`

---

### Task 3: HarmonyOS Dynamic C99 Export, Non-Owning Handle Attachment & Worker Pump Loop (Harmony P0-1, P0-3, P0-4)

**Files:**
- Modify: `platforms/harmony/src/main/cpp/CMakeLists.txt` (outside `protected_globs`)
- Modify: `platforms/harmony/src/main/cpp/mde_exports.map`
- Modify: `adapters/harmony/mde_harmony_pump_napi.cpp` (currently 131 LOC; stay `<= 200` LOC), `adapters/harmony/mde_harmony_module.cpp`
- Modify: `platforms/harmony/types/libmdenative/Index.d.ts`, `platforms/harmony/ets/MdeDynamicEngine.ets` (MUST keep `native.invokeSync(this.handle, requestJson);`)
- Modify: `tests/adapters/harmony_module_test.cpp`, `tests/adapters/harmony_engine_test.cpp`
- Modify: `packaging/build-harmony-har.sh`

**Steps:**
1. **RED (Failing Tests):**
   - Update `tests/adapters/harmony_module_test.cpp` to expect `30` NAPI exports including `pumpEnableObservability`.
   - Add test assertions in `tests/adapters/harmony_engine_test.cpp` verifying `pumpEnableObservability` returns `MDE_OK` on live handle and `MDE_ERR_INVALID_ARG` on stale handle.
   - Run `./harness/verify-fast.sh --filter harmony_` and confirm RED.
2. **Dynamic Export Unblocking & NAPI/ArkTS Implementation:**
   - In `platforms/harmony/src/main/cpp/CMakeLists.txt`: remove `-fvisibility=hidden` while keeping `-fvisibility-inlines-hidden` (matching `platforms/android/CMakeLists.txt:13`), relying on `mde_exports.map` + `-Wl,--exclude-libs,ALL` for `cxx_leaks == 0`.
   - In `platforms/harmony/src/main/cpp/mde_exports.map`: export `mde_napi_module_init;` and `mde_*;` under `global:`, while explicitly hiding `mde_test_*;` and `mde_napi_register_exports;` under `local:` along with `*;`.
   - Add 2-arg `pumpEnableObservability(handle: number, enable: number): number` in `adapters/harmony/mde_harmony_pump_napi.cpp` (`<= 200` LOC), register in `mde_harmony_module.cpp`, and declare in `platforms/harmony/types/libmdenative/Index.d.ts`.
   - In `platforms/harmony/ets/MdeDynamicEngine.ets`:
     - Add `nativeHandle(): number`.
     - Add `static attachHandle(handle: number): MdeDynamicEngine` creating a non-owning wrapper (`owned = false`; `destroy()` is a no-op so Worker teardown never destroys the parent engine). Document the Worker-exclusive pump contract: when a Worker drives `pumpEnable`/`pumpPoll`, the main thread MUST NOT call `pumpEnable`/`pumpPoll` concurrently.
     - Add `enableObservabilityPump(enable: boolean): void`, `runPumpStep(timeoutMs: number, handlers)`, and `runPumpLoop(timeoutMs: number, handlers, shouldStop)` handling `MDE_PUMP_OBSERVABILITY = 7` and logging if `destroy()` observes `MDE_ERR_TIMEOUT`.
   - Update `packaging/build-harmony-har.sh` to verify dynamic C99 exports via `nm -D --defined-only | grep -c ' T mde_'` (`>= 56`, explicitly verifying `mde_engine_handle_set_js_runtime_port`), `cxx_leaks == 0`, and `js_symbols == 0`.
3. **GREEN & Verify:**
   - Run `./harness/verify-fast.sh` + `./harness/verify-gate.sh --base main --no-selftest` (`facade_harmony_napi_parity` PASS).
   - Run `./packaging/build-harmony-har.sh --out /tmp/mde-dist/harmony` (verify dynamic `mde_exports >= 56`, `cxx_leaks=0`, `js_symbols=0`), then clean `/tmp/mde-dist/harmony`.
   - Commit: `feat(harmony): 开放动态C99符号并补齐Worker句柄附着与观测泵门面`

---

### Task 4: iOS & Android Native Handle Exposure, Reference Pump Loops & Observability Facades (P0-1, P0-3, P0-4)

**Files:**
- Modify (iOS — zero new `.mm`/`.swift` files): `adapters/ios/mde_ios_pump_ffi.h`, `adapters/ios/mde_ios_pump_ffi.mm` (currently 69 LOC; stay `<= 200` LOC), `platforms/ios/include/MdeDynamicEngine.h`, `platforms/ios/src/MdeDynamicEngine.mm` (keep `NSJSONReadingAllowFragments`, handle-only calls), `platforms/ios/swift/MdeDynamicEngine.swift`, `tests/adapters/ios_engine_test.mm`, `tests/facades/ios_swift_facade_main.swift` (keep `vectors_run == 12`)
- Modify (Android — JDK 8 `javac -Werror` clean): `adapters/android/mde_android_pump_jni.cpp` (currently 161 LOC; stay `<= 200` LOC), `platforms/android/java/mde/NativeEngine.java`, `platforms/android/java/mde/MdeDynamicEngine.java` (update internal bridge interface), `tests/adapters/android_engine_test.cpp`, `tests/facades/AndroidFacadeTest.java` (update fake bridge)

**Steps:**
1. **RED (Failing Tests):**
   - Add iOS assertions in `tests/adapters/ios_engine_test.mm` and `tests/facades/ios_swift_facade_main.swift` (via `checks.check`, keeping `vectors_run == 12`) for `nativeHandle != 0`, `enableObservabilityPump(true)`, and `startPumpLoop` / `stopPumpLoop` delivering an observability event on a background queue.
   - Add Android assertions in `tests/adapters/android_engine_test.cpp` and `tests/facades/AndroidFacadeTest.java` (updating fake bridge) for `nativeHandle()`, `enableObservabilityPump(true)`, `ObservabilityListener`, and `startPumpLoop` / `stopPumpLoop`.
   - Run `./harness/verify-fast.sh --filter _engine_test` and confirm RED.
2. **iOS Implementation:**
   - Add `mde_ios_handle_pump_enable_observability(uint64_t handle, BOOL enable)` in `adapters/ios/mde_ios_pump_ffi.{h,mm}` (`<= 200` LOC).
   - Expose `readonly uint64_t nativeHandle`, `- (BOOL)enableObservabilityPump:(BOOL)enable error:(NSError**)error`, `onObservabilityEvent` handler, and `- (void)startPumpLoopWithPollTimeoutMs:(uint32_t)timeoutMs` / `- (void)stopPumpLoop` (backed by a dedicated serial `DispatchQueue`, capturing `__weak typeof(self) weakSelf = self` to avoid retain cycles, forbidding manual `pumpPoll` while running) in `MdeDynamicEngine.{h,mm,swift}`.
3. **Android Implementation:**
   - Add `pumpEnableObservability(long handle, boolean enable)` to `NativeEngine.java`, `MdeDynamicEngine.java` internal bridge interface, `AndroidFacadeTest.java` fake, and `adapters/android/mde_android_pump_jni.cpp` (`<= 200` LOC, zero `NewStringUTF`).
   - Expose `nativeHandle()`, `enableObservabilityPump(boolean enable)`, `setObservabilityListener(ObservabilityListener)`, and `startPumpLoop(int pollTimeoutMs)` / `stopPumpLoop()` (backed by a named daemon thread; `close()` skips `join()` when called from the pump thread itself; forbids manual `pumpPoll` while running) in `MdeDynamicEngine.java`.
4. **GREEN & Verify:**
   - Run `./harness/verify-fast.sh` + `./harness/verify-gate.sh --base main --no-selftest` (`facade_ios_swift_e2e` and `facade_android_jni_parity` PASS).
   - Run `./packaging/build-ios-xcframework.sh --out /tmp/mde-dist/ios` and `./packaging/build-android-ndk.sh --out /tmp/mde-dist/android` (verify `js_symbols=0`, `cxx_leaks=0`), then clean `/tmp/mde-dist`.
   - Commit: `feat(facades): 补齐iOS与Android原生句柄暴露、观测泵与参考调度线程`

---

### Task 5: Real External JS Engine (`JavaScriptCore`) E2E Smoke, Final TSan Sweep & Integration Guide

**Files:**
- Create: `examples/ios_jsc_runtime/mde_jsc_runtime.h`, `examples/ios_jsc_runtime/mde_jsc_runtime.mm`
- Create: `examples/ios_jsc_runtime/mde_jsc_smoke_main.mm`
- Create: `scripts/smoke-jsc-e2e.sh` (executable)
- Modify: `docs/packaging/tri-platform-sdk-guide.md`

**Steps:**
1. **Real `JavaScriptCore` External Runtime Adapter (`examples/ios_jsc_runtime/mde_jsc_runtime.{h,mm}`):**
   - Implement a real `mde_js_runtime_port_t` backed by Apple `JavaScriptCore.framework`:
     - All `JSGlobalContextRef` creation, `JSEvaluateScript`, `JSObjectCallAsFunction`, and `JSGlobalContextRelease` calls execute serially on the Actor thread.
     - Set `set_deadline = nullptr` (JSC has no public execution-interrupt API).
     - Implement `live_callbacks` accurately; `drain_microtasks` as documented no-op (JSC drains microtasks on outermost API return, settling Promises via `.then` callbacks bridged to `mde_call_emit_fn`).
     - Wire `__mde_host_sync` and `__mde_host_async` callbacks, exception extraction, and explicit `destroy` cleanup.
2. **Real `QUICKJS=0` ASan E2E Smoke (`examples/ios_jsc_runtime/mde_jsc_smoke_main.mm` + `scripts/smoke-jsc-e2e.sh`):**
   - `scripts/smoke-jsc-e2e.sh` compiles **all** `core/src/*.cpp` (including `quickjs_runtime.cpp` whose `#else` branch supplies `mde_has_builtin_quickjs`/`mde_make_quickjs_runtime_port` stubs; excluding `vendor/` QuickJS sources) + `examples/ios_jsc_runtime/*.mm` into `/tmp/mde-jsc-smoke` with `-DMDE_WITH_BUILTIN_QUICKJS=0 -DMDE_TEST_ALLOC_COUNTERS=1 -fsanitize=address -I include -I vendor/third_party -framework JavaScriptCore -framework Foundation`.
   - Assert `0` QuickJS symbols via Mach-O `nm -gU /tmp/mde-jsc-smoke/smoke | grep -E ' [TDS] _(JS_|_JS_)'`.
   - Execute 4 scenarios:
     1. Unbound engine fail-fast (`is_ready == 0`, `MDE_ERR_NOT_READY`, `last_fallback_reason == "no_js_runtime_bound"`);
     2. Bind real JSC runtime via `mde_engine_handle_set_js_runtime_port`, load a real CJS/UMD module (`compat_bundle_shim=1`), invoke sync & async (Promise `.then`) abilities, execute a reverse JS→Host call through the pump, and verify `MDE_PUMP_OBSERVABILITY` events;
     3. Verify `0` live buffers (`mde_test_live_buffers() == 0`) and `0` ASan leaks on clean destroy;
     4. Run a dedicated sub-scenario in a child process (or isolated engine with `destroy_join_timeout_ms = 200`) executing a JSC synchronous infinite loop to prove `mde_engine_handle_try_destroy` returns `MDE_ERR_TIMEOUT` within budget without hanging.
3. **Update Integration Guide & Final Full Verification Matrix:**
   - Update `docs/packaging/tri-platform-sdk-guide.md` with runtime injection glue, recommended mobile `destroy_join_timeout_ms = 2000`, process-exit detached-Actor caveat, Harmony Worker-exclusive pump contract, observability pump setup, and `scripts/smoke-jsc-e2e.sh` / `scripts/run-tsan-concurrency.sh` commands.
   - Run full verification matrix:
     - `./harness/doctor.sh` (`PASS`, `skipped=0`)
     - `./harness/verify-fast.sh` (`PASS`, `skipped=0`)
     - `./harness/verify-gate.sh --base main --no-selftest` (`PASS`, zero overrides)
     - `./packaging/build-all.sh --out /tmp/mde-dist-verify && rm -rf /tmp/mde-dist-verify` (all 3 platforms PASS; Harmony dynamic `mde_exports >= 56` via `nm -D`)
     - `./scripts/smoke-jsc-e2e.sh` (`PASS`, `0` Mach-O `_(JS_|_JS_)` symbols, ASan clean)
     - `./scripts/run-tsan-concurrency.sh` (`PASS`, all 8 targets `0` TSan warnings)
     - `git diff --name-only main -- harness spec CMakeLists.txt sgconfig.yml AGENTS.md CLAUDE.md` (empty)
   - Commit: `feat(smoke): 新增JavaScriptCore真实外部引擎冒烟与接入指南`

---

## Stage ① Plan Review Record

- **Self-Review Completed:** 2026-12-24.
- **Independent Reviewer (Stage ①):** `plan-reviewer` (`claude-opus-5-5-high` via Swarm), 2026-12-24.
- **Findings Applied (All Resolved Before Stage ②):**
  - **Critical (3/3 resolved):** C1 Harmony `-fvisibility=hidden` removal + `nm -D` check; C2 synchronized `{actor_exited, actor_abandoned}` caller-detach handshake + pre-return callback muting (`zero UAF`) + `mde_test_live_engines() == 0`; C3 compile all `core/src/*.cpp` with `-DMDE_WITH_BUILTIN_QUICKJS=0` + Mach-O `nm -gU` regex.
  - **Important (7/7 resolved):** I1 dedicated non-blocking `MDE_PUMP_OBSERVABILITY` path; I2 explicit `runtime_bound` + `set_js_runtime_port(NULL)` + pre-download intercept; I3 narrowed `destroy_join_timeout_ms` scope note; I4 `mde_engine_handle_try_destroy` returns `MDE_ERR_TIMEOUT` on wedged detach; I5 Harmony Worker-exclusive non-owning `attachHandle` contract; I6 expanded 8-target TSan sweep run both after Task 2 and at sign-off; I7 JSC `set_deadline = nullptr`, CJS/UMD, `.then` Promise settlement, `live_callbacks`, infinite-loop smoke.
  - **Minor (6/6 resolved):** M1 iOS FFI placed in `mde_ios_pump_ffi.{h,mm}`; M2 Android bridge/fake + `no-adapter-raw-engine` notes; M3 exclude `mde_test_*`/`mde_napi_register_exports` in `mde_exports.map`; M4 unified `nativeHandle()`/`runPumpStep`/`runPumpLoop` naming; M5 iOS `weak self`, Android no self-join, mobile default `destroy_join_timeout_ms = 2000`; M6 process-exit detached-Actor caveat documented.
