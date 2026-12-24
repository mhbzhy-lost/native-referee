# Phase 2B Spec: Optional Built-in QuickJS Runtime, Core Duplex Pump & Tri-Platform Async Facades

**Date**: 2026-12-22  
**Branch**: `feat/phase2b-quickjs-async-facades` (from `main` @ `dab0daa` / tag `mde-phase2a-fix`)  
**Status**: Draft (awaiting Stage ① independent plan review)

## 1. Goal & Architectural Positioning

Phase 2B replaces the Phase 2A mock/test VM default with a real, hermetic ES2020 JavaScript runtime (**Fabrice Bellard QuickJS `2026-06-04`**, MIT) while preserving the **zero-overhead host-engine injection** architecture required by production Example host apps, and upgrades all three platform adapters and upper host facades (`iOS` ObjC/Swift 6, `Android` JNI/Java, `HarmonyOS` NAPI/ArkTS) to full async invoke, cancellation, catalog sync, script evaluation, diagnostics, and host/catalog port injection.

### Core Architectural Principles

1. **Optional Built-in QuickJS (`MDE_WITH_BUILTIN_QUICKJS=ON/OFF`)**:
   - **Default `ON`** (offline host verification, CI, RL rollout, standalone builds): compiles 15 minimal core C99 files from upstream QuickJS `2026-06-04` under `vendor/third_party/quickjs/` into a `-fvisibility=hidden` C OBJECT library (`mde_quickjs`), preventing any `JS_*` symbol collisions with host apps.
   - **Host-injected `OFF`**: compiles `mde_core` with **0 QuickJS C files**, **0 KB binary overhead**, and **0 `JS_*` symbols** (verified via `nm`), so host apps (e.g. Example) can inject their existing JS engine through `mde_js_runtime_port_t`.
   - QuickJS is **never** baked into the universal microkernel chassis (`harness/kernel/`).
2. **Core-Managed Duplex Pump (Zero Adapter Threads/Mutexes)**:
   - `spec/architecture.json` and L0 `ast-grep` rules enforce that every file under `adapters/**` is `<= 200` LOC, stateless, and contains **zero** `std::mutex` / `std::thread`, zero `#include "core/..."`, and zero `NewStringUTF` / `GetStringUTFChars`.
   - To support async invoke callbacks, reverse host calls (`syncCall`/`asyncCall`), and catalog fetch/artifact loading across Swift/Java/ArkTS without violating adapter statelessness, all queuing, waiter wakeup, and handle retention live in `core/src/engine_pump.cpp` behind handle-based C99 ABI entries (`mde_engine_handle_pump_*`).
3. **Eliminate Raw-Pointer Concurrent Entry Points**:
   - Complete the `mde_engine_handle_*` family in `include/mde/mde_c_api.h` so all upper facades and adapters operate exclusively on `uint64_t` handles (eliminating raw `mde_engine_t*` ABA hazards identified in Phase 2A-Fix review `F-fa46861d3883`).

## 2. Scope

### In Scope (Phase 2B)

- **Vendor & Build Switch (Task 0)**:
  - Vendor 15 minimal core files from `https://bellard.org/quickjs/quickjs-2026-06-04.tar.xz` (`quickjs.c`, `quickjs.h`, `quickjs-atom.h`, `quickjs-opcode.h`, `dtoa.c`, `dtoa.h`, `cutils.c`, `cutils.h`, `libregexp.c`, `libregexp.h`, `libregexp-opcode.h`, `libunicode.c`, `libunicode.h`, `libunicode-table.h`, `list.h`) plus `LICENSE` and `VERSION` into `vendor/third_party/quickjs/`.
  - Add `option(MDE_WITH_BUILTIN_QUICKJS "Build with built-in QuickJS runtime" ON)` and `mde_quickjs` C OBJECT library (`-fvisibility=hidden`, `-std=gnu11`, `-DCONFIG_VERSION="2026-06-04"`) in `CMakeLists.txt`.
  - Update `harness/slots/slot_04_host_facades.py` (`_ios_target` and `CLOSURE_PATHS`):
    - Add `spec/vectors/phase2b_quickjs_vectors.json` to `CLOSURE_PATHS`.
    - Compile `vendor/third_party/quickjs/*.c` with `clang -x c -std=gnu11 -fvisibility=hidden -DCONFIG_VERSION="2026-06-04" -fsanitize=address` and pass `-DMDE_WITH_BUILTIN_QUICKJS=1 -I vendor/third_party/quickjs` when present.
  - Freeze 12 real-JS ES2020 golden vectors in `spec/vectors/phase2b_quickjs_vectors.json` after pinning the exact JS module registration (`globalThis.__mdeModules[ability][api]`), error (`{"name","message","stack"}`), and serialization fallback contracts below.
- **C99 ABI & Core Duplex Pump (Task 1)**:
  - Pure C99 additions to `include/mde/mde_c_api.h`:
    - `int32_t mde_has_builtin_quickjs(void);`
    - `mde_quickjs_options_t` (`memory_limit_bytes`, `max_stack_size_bytes`, `gc_threshold_bytes`, `max_microtasks`)
    - `mde_status_t mde_make_quickjs_runtime_port(const mde_quickjs_options_t* opts, mde_js_runtime_port_t* out_port);`
    - Full `mde_engine_handle_*` wrappers: `is_ability_callable`, `loaded_version`, `last_fallback_code`, `invoke_async`, `cancel_call`, `eval_script`, `sync_catalog`, `set_js_runtime_port`, `set_catalog_port`, `set_host_port`.
    - Core Duplex Pump handle APIs (`mde_engine_handle_pump_enable`, `mde_engine_handle_pump_poll`, `mde_engine_handle_pump_reply_host`, `mde_engine_handle_pump_reply_catalog`, `mde_engine_handle_pump_reply_artifact`).
  - `core/src/engine_pump.cpp`: thread-safe pump queues & condition variables owned by `mde_engine`; **pre-join wakeup**: `mde_engine_destroy` / `post_stop()` wakes all pump, host-reply, and artifact-reply waiters *before* `join()` so an Actor thread blocked on a synchronous reverse host or artifact reply never deadlocks. Defines exact JSON message schema, caller-owned `mde_buffer_t` (`mde_buffer_free`), bounded queue backpressure, timeout/cancel, and late-reply drop semantics.
  - Add `"toJSON"`, `"emit"`, and `"defer"` to `kReservedEvents` in `core/src/capability_bridge.cpp`.
  - Restore ticket's `current_call` in `dispatch_reverse_reply` (`core/src/engine_actor.cpp`) so nested host calls inside Promise `.then` continuations retain call ownership.
- **QuickJS Runtime Implementation (Tasks 2–3)**:
  - `core/src/quickjs_runtime.cpp`:
    - Guarded by `#if defined(MDE_WITH_BUILTIN_QUICKJS) && MDE_WITH_BUILTIN_QUICKJS`; when `0`, `mde_has_builtin_quickjs()` returns `0` and `mde_make_quickjs_runtime_port()` returns `MDE_ERR_NOT_READY`.
    - **Cross-thread safety**: `JS_UpdateStackTop(rt)` called at the top of **every** Actor-thread QuickJS entry point (`reset_context`, `eval_script`, `evict_module`, `invoke_ability`, `set_host_bridge`, `drain_microtasks`, `destroy`, and reverse-reply callback continuations).
    - **JS Registration & Invocation Contract**: Scripts register abilities on `globalThis.__mdeModules[ability][api]` (or via `globalThis.__mdeRegister(ability, handlers)`). `eval_script` evaluates ES2020 script and captures `{name, message, stack}` JSON on exception.
    - `evict_module`: atom-based property deletion on `globalThis.__mdeModules` + `JS_RunGC(rt)`.
    - `invoke_ability`: constructs `events` via `Object.create(null)`, blocks reserved keys (`toJSON`, `emit`, `defer`, `__proto__`, `constructor`, `prototype`, `result`, `error`), supports `events.emit(name, payload)`, `events[name](payload)`, `events.defer()`, tracks returned Promises via `.then`, bounds `drain_microtasks` to `max_microtasks` (default `4096`), handles circular/`BigInt` JSON serialization fallback without crashing.
    - Reverse host bridge (`syncCall` / `asyncCall`): pins JS callback closures while in-flight (verified under forced `JS_RunGC` while pending), releases on terminal reply or `reset_context` / `destroy`, passing `JS_FreeRuntime` GC zero-leak assertion (`live_callbacks() == 0`).
    - `mde_engine_create_json`: supports `"runtime": "quickjs" | "test_vm"`, **defaulting to `"test_vm"` when omitted** (preserving 100% backward compatibility with all Phase 2A JSON-DSL tests/facades); Phase 2B QuickJS callers pass `"runtime": "quickjs"` explicitly. Supports bounds-checked JS limit options (`memory_limit_bytes`, `max_stack_size_bytes`, `gc_threshold_bytes`, `max_microtasks`).
  - Tests: `tests/core/quickjs_runtime_test.cpp` (12 golden vectors from `spec/vectors/phase2b_quickjs_vectors.json`) and `tests/core/quickjs_stateful_fuzz_test.cpp` (8 deterministic seeds asserting zero false cancels, zero stale resurrections, zero leaks).
- **Tri-Platform Stateless Pump Adapters & Upper Facades (Task 4)**:
  - New stateless adapter files (`<= 200` LOC each, zero `std::mutex`/`std::thread`):
    - `adapters/ios/mde_ios_pump_ffi.mm`
    - `adapters/android/mde_android_pump_jni.cpp`
    - `adapters/harmony/mde_harmony_pump_napi.cpp`
  - Upgraded upper host facades:
    - `platforms/ios/` (ObjC + Swift 6): `invokeAsync`, `cancelCall`, `syncCatalog`, `evalScript`, `isAbilityCallable`, `loadedVersion`, `lastFallbackCode`, `HostBridge` / `CatalogProvider` injection. Keeps `[MDE_VECTOR_FILE] spec/vectors/phase2a_engine_vectors.json` (`vectors_run == 12`) in `ios_swift_facade_main.swift` and runs Phase 2B QuickJS assertions via `checks.check(...)` without altering `vectors_run`.
    - `platforms/android/` (`NativeEngine.java`, `MdeDynamicEngine.java`): matching async, cancel, sync, eval, diagnostics, and host/catalog injection APIs.
    - `platforms/harmony/` (`Index.d.ts`, `MdeDynamicEngine.ets` with boolean `isReady` / `hasAbility`) backed by `adapters/harmony/mde_harmony_module.cpp` and `adapters/harmony/mde_harmony_pump_napi.cpp`.
  - Adapter tests (`tests/adapters/ios_quickjs_test.mm`, `tests/adapters/android_quickjs_test.cpp`, `tests/adapters/harmony_quickjs_test.cpp`) replaying all 12 `spec/vectors/phase2b_quickjs_vectors.json` vectors.

### Out of Scope (Deferred to Phase 2C)

- Legacy production CDN JS bundle compatibility shim.
- Local disk-path `need_download` lazy resolution budgets.
- Throttled background refresh & observability/fallback-string ports.

## 3. Verification & Acceptance Criteria

1. `./harness/doctor.sh` → `PASS | skipped=0`.
2. `./harness/verify-fast.sh` → `PASS | skipped=0`, including all new core & adapter QuickJS tests.
3. `./harness/verify-gate.sh --base <freeze_sha> --no-selftest` → `PASS | skipped=0` (proving Tasks 1–4 touch only writable zones).
4. `MDE_ALLOW_PROTECTED_EDIT=1 ./harness/verify-gate.sh --base main --no-selftest` → `PASS | skipped=0`.
5. `./harness/verify-harness.sh` → `PASS | skipped=0`.
6. `./harness/calibrate.sh slo` → `PASS | breaches=0 | corrupt=0`.
7. Out-of-tree `-DMDE_WITH_BUILTIN_QUICKJS=OFF` build succeeds and `nm` across all `mde_core` object files confirms **0 `JS_*` / `_JS_*` symbols**.
8. Independent Stage ③ whole-branch `code-review` (`base: dab0daa`, `head: HEAD`) completes with zero unresolved Critical/High findings.
