# Phase 2B Implementation Plan: Optional Built-in QuickJS Runtime, Core Duplex Pump & Tri-Platform Async Facades

**Spec**: `docs/specs/2026-12-22-phase2b-quickjs-async-facades-spec.md`  
**Branch**: `feat/phase2b-quickjs-async-facades` (base `main` @ `dab0daa`)  
**Rule**: Never edit `harness/kernel/**` or `spec/kernel.lock`. Task 0 is the **only** commit touching protected build/truth files (`CMakeLists.txt`, `harness/slots/slot_04_host_facades.py`, `spec/vectors/phase2b_quickjs_vectors.json`), frozen and tagged with `<freeze_sha>` before Tasks 1–4 begin.

---

## Task 0: Prerequisite Build Switch, QuickJS Vendoring & Golden Vectors Freeze

**Zone**: Protected (`CMakeLists.txt`, `harness/slots/slot_04_host_facades.py`, `spec/vectors/phase2b_quickjs_vectors.json`) + `vendor/third_party/quickjs/`  
**Authorization**: Requires explicit user approval under `MDE_ALLOW_PROTECTED_EDIT=1`.

### Steps
1. Download `https://bellard.org/quickjs/quickjs-2026-06-04.tar.xz` to a temporary directory, record its SHA256 checksum in `vendor/third_party/quickjs/VERSION`, and extract the 15 minimal core C99 files (`quickjs.c`, `quickjs.h`, `quickjs-atom.h`, `quickjs-opcode.h`, `dtoa.c`, `dtoa.h`, `cutils.c`, `cutils.h`, `libregexp.c`, `libregexp.h`, `libregexp-opcode.h`, `libunicode.c`, `libunicode.h`, `libunicode-table.h`, `list.h`) plus `LICENSE` and `VERSION` into `vendor/third_party/quickjs/`. Verify no extra CLI/REPL/POSIX files (`qjs.c`, `quickjs-libc.*`) are vendored.
2. Update `CMakeLists.txt`:
   - Add `C` to `project(compat LANGUAGES C CXX)`.
   - Add `option(MDE_WITH_BUILTIN_QUICKJS "Build with built-in QuickJS runtime" ON)`.
   - When `MDE_WITH_BUILTIN_QUICKJS` is `ON`:
     - Build `mde_quickjs` C OBJECT library from `vendor/third_party/quickjs/{quickjs,dtoa,cutils,libregexp,libunicode}.c` with `-std=gnu11`, `-fvisibility=hidden`, `-DCONFIG_VERSION="2026-06-04"`, `-Wno-unused-parameter`, `-Wno-sign-compare`, `-Wno-implicit-fallthrough`, `-fsanitize=address` (matching `mde_core`).
     - Pass `MDE_WITH_BUILTIN_QUICKJS=1` and `vendor/third_party/quickjs` include dir to `mde_core`, and link `$<TARGET_OBJECTS:mde_quickjs>` into every `mde_add_test` executable.
   - When `MDE_WITH_BUILTIN_QUICKJS` is `OFF`:
     - Pass `MDE_WITH_BUILTIN_QUICKJS=0` to `mde_core` and compile/link **zero** QuickJS files.
3. Update `harness/slots/slot_04_host_facades.py` (`CLOSURE_PATHS` and `_ios_target`):
   - Add `spec/vectors/phase2b_quickjs_vectors.json` to `CLOSURE_PATHS`.
   - When `vendor/third_party/quickjs` exists, compile the 5 QuickJS `.c` sources with `clang -x c -std=gnu11 -fvisibility=hidden -DCONFIG_VERSION="2026-06-04" -fsanitize=address` (cached under build dir) and pass `-DMDE_WITH_BUILTIN_QUICKJS=1 -I vendor/third_party/quickjs` to the `core/src/*.cpp` compile step.
4. Freeze 12 real-JS ES2020 golden vectors in `spec/vectors/phase2b_quickjs_vectors.json` covering:
   1. Sync ES2020 arrow/destructuring/template-literal return
   2. Async `Promise` resolution & microtask drain
   3. Named events via `events.emit(name, payload)` + `events[name](payload)`
   4. Deferred completion via `events.defer()` + async host callback
   5. Reserved event key rejection (including `toJSON`, `__proto__`, `constructor`)
   6. JS syntax/runtime exception capturing `{name, message, stack}`
   7. Circular reference / `BigInt` JSON serialization fallback
   8. Module eviction (`evict_module`) + `JS_RunGC` + reload
   9. Reverse `syncCall` from JS into host bridge
   10. Reverse `asyncCall` from JS into host bridge with callback release
   11. Bounded `drain_microtasks` (`max_microtasks` runaway Promise loop guard)
   12. Memory / stack limit enforcement without process crash
5. Verify `./harness/verify-fast.sh` and `./harness/verify-harness.sh` pass, then commit as `chore(build): 冻结阶段二内置脚本引擎构建开关与黄金向量` and record `<freeze_sha>`.

---

## Task 1: C99 ABI Handle Wrappers, Core Duplex Pump & `toJSON` Reserved Event

**Zone**: Writable (`include/mde/mde_c_api.h`, `core/src/engine_internal.hpp`, `core/src/engine_actor.cpp`, `core/src/engine_pump.cpp`, `core/src/capability_bridge.cpp`, `tests/core/engine_pump_test.cpp`)

### Steps
1. Extend `include/mde/mde_c_api.h` (strict C99, `(void)` zero-arg declarations):
   - `int32_t mde_has_builtin_quickjs(void);`
   - `typedef struct mde_quickjs_options_t { size_t memory_limit_bytes; size_t max_stack_size_bytes; size_t gc_threshold_bytes; uint32_t max_microtasks; } mde_quickjs_options_t;`
   - `mde_status_t mde_make_quickjs_runtime_port(const mde_quickjs_options_t* opts, mde_js_runtime_port_t* out_port);`
   - Complete `mde_engine_handle_*` wrappers (`is_ability_callable`, `loaded_version`, `last_fallback_code`, `invoke_async`, `cancel_call`, `eval_script`, `sync_catalog`, `set_js_runtime_port`, `set_catalog_port`, `set_host_port`).
   - Add Core Duplex Pump handle APIs (`mde_engine_handle_pump_enable`, `mde_engine_handle_pump_poll`, `mde_engine_handle_pump_reply_host`, `mde_engine_handle_pump_reply_catalog`, `mde_engine_handle_pump_reply_artifact`) with `mde_pump_message_kind_t` enum.
2. Implement `core/src/engine_pump.cpp`:
   - Owns mutex + condvar + bounded FIFO queues for outgoing async call events, reverse host requests (sync & async), and catalog fetch/artifact requests.
   - **Pre-join wakeup**: `post_stop()` / `mde_engine_destroy` invokes `pump_shutdown()` *before* `join()` so any Actor thread blocked on a synchronous reverse host or artifact reply wakes immediately with `MDE_ERR_ENGINE_STOPPED` (preventing destroy deadlock).
   - Enforces bounded queue backpressure, timeout/cancel cleanup, late-reply drop, and registers all returned `mde_buffer_t` via `mde_test_note_buffer_alloc()` / `mde_test_note_buffer_free()`.
3. Add `"toJSON"`, `"emit"`, and `"defer"` to `kReservedEvents` in `core/src/capability_bridge.cpp`.
4. Restore ticket's `current_call` in `dispatch_reverse_reply` (`core/src/engine_actor.cpp`) so nested host calls inside Promise `.then` continuations preserve call attribution.
5. Add unit test `tests/core/engine_pump_test.cpp` covering pump enable, event delivery, reverse sync/async host round-trip, catalog/artifact round-trip, timeout/late-reply drop, and concurrent destroy-while-blocked-on-sync-reply wakeup.
6. Run `./harness/verify-fast.sh` and commit (`feat(core): 补全句柄接口与核心双向异步泵`).

---

## Task 2: QuickJS Runtime Core Lifecycle, Limits, Error Capture & Config Integration

**Zone**: Writable (`core/src/quickjs_runtime.cpp`, `core/src/engine_actor.cpp`, `tests/core/quickjs_lifecycle_test.cpp`)

### Steps
1. Implement `core/src/quickjs_runtime.cpp`:
   - Under `#if defined(MDE_WITH_BUILTIN_QUICKJS) && MDE_WITH_BUILTIN_QUICKJS`:
     - `mde_has_builtin_quickjs()` returns `1`.
     - `mde_make_quickjs_runtime_port(opts, out_port)` allocates runtime/context state with defaults (`memory_limit_bytes = 32 MiB`, `max_stack_size_bytes = 512 KiB`, `gc_threshold_bytes = 4 MiB`, `max_microtasks = 4096`) and bounds-checked overrides.
     - **Every** Actor-thread QuickJS entry point (`reset_context`, `eval_script`, `evict_module`, `invoke_ability`, `set_host_bridge`, `drain_microtasks`, `destroy`, and reverse-reply callback continuations) calls `JS_UpdateStackTop(rt)` at entry.
     - `eval_script`: evaluates script with `module_key` as filename, formats uncaught exception as `{"name":...,"message":...,"stack":...}` JSON into `out_error`.
     - `evict_module`: deletes ability property via `JS_NewAtom` + `JS_DeleteProperty` + `JS_FreeAtom` and calls `JS_RunGC(rt)`.
   - Under `#else`:
     - `mde_has_builtin_quickjs()` returns `0`.
     - `mde_make_quickjs_runtime_port()` returns `MDE_ERR_NOT_READY`.
2. Update `mde_engine_create_json` in `core/src/engine_actor.cpp`:
   - Parse optional `"runtime": "quickjs" | "test_vm"`, **defaulting to `"test_vm"` when omitted** so all existing Phase 2A JSON-DSL tests and facades remain 100% backward compatible; Phase 2B QuickJS callers pass `"runtime": "quickjs"` explicitly.
   - Parse optional bounds-checked `memory_limit_bytes`, `max_stack_size_bytes`, `gc_threshold_bytes`, `max_microtasks`.
3. Add `tests/core/quickjs_lifecycle_test.cpp` verifying lifecycle, limits, `{name, message, stack}` error capture, and `evict_module` GC cleanup.
4. Run `./harness/verify-fast.sh` and commit (`feat(quickjs): 实现内置脚本引擎生命周期与限额控制`).

---

## Task 3: QuickJS `invoke_ability`, `events`, Promise Drain, Reverse Bridge & Stateful Fuzzing

**Zone**: Writable (`core/src/quickjs_runtime.cpp`, `tests/core/quickjs_runtime_test.cpp`, `tests/core/quickjs_stateful_fuzz_test.cpp`)

### Steps
1. Complete `core/src/quickjs_runtime.cpp`:
   - `invoke_ability`:
     - Builds `events` object via `Object.create(null)` with `events.emit(name, payload)`, `events[name](payload)` for explicit events, and `events.defer()`.
     - Rejects reserved event names (including `toJSON`, `__proto__`, `constructor`, `prototype`, `result`, `error`).
     - Handles sync return values, returned Promises (attaching `.then(onFulfilled, onRejected)`), and `events.defer()` terminal settlement.
     - Safe JSON serialization helper with fallback for circular references and `BigInt`.
   - `drain_microtasks`: loops `JS_ExecutePendingJob` up to `max_microtasks` (default `4096`), emitting `MDE_ERR_JS_EXCEPTION` / runaway guard if exceeded.
   - Reverse host bridge (`globalThis.__mdeHost.syncCall` / `asyncCall`):
     - Pins JS callback values in an in-flight table while async host call is pending (verified under forced `JS_RunGC(rt)` while pending); releases on terminal reply, `reset_context`, or `destroy` so `live_callbacks() == 0` and `JS_FreeRuntime` triggers zero GC leak assertions.
2. Add `tests/core/quickjs_runtime_test.cpp` (`MDE_SET_VECTOR_FILE("spec/vectors/phase2b_quickjs_vectors.json")`) covering all 12 golden vectors.
3. Add `tests/core/quickjs_stateful_fuzz_test.cpp` (8 deterministic seeds) exercising concurrent `invoke_async`, `cancel_call`, `eval_script`, `sync_catalog`, reverse `syncCall`/`asyncCall`, and `destroy`, explicitly asserting **zero false cancels**, **zero stale resurrections**, and **zero live buffers/callbacks**.
4. Run `./harness/verify-fast.sh` and commit (`feat(quickjs): 完成能力调用事件桥接与状态机模糊测试`).

---

## Task 4: Stateless Tri-Platform Pump Adapters, Upper Host Facades & Cross-Platform Replay

**Zone**: Writable (`adapters/{ios,android,harmony}/*pump*`, `platforms/{ios,android,harmony}/**`, `tests/adapters/{ios,android,harmony}_quickjs_test.{mm,cpp}`)

### Steps
1. Add stateless pump FFI adapters (every file `<= 200` LOC, zero `std::mutex`/`std::thread`, zero `#include "core/..."`, zero `NewStringUTF`/`GetStringUTFChars`):
   - `adapters/ios/mde_ios_pump_ffi.mm`
   - `adapters/android/mde_android_pump_jni.cpp`
   - `adapters/harmony/mde_harmony_pump_napi.cpp`
2. Upgrade upper host facades to expose `invokeAsync`, `cancelCall`, `syncCatalog`, `evalScript`, `isAbilityCallable`, `loadedVersion`, `lastFallbackCode`, and `HostBridge` / `CatalogProvider` injection:
   - `platforms/ios/` (ObjC + Swift 6): preserve `[MDE_VECTOR_FILE] spec/vectors/phase2a_engine_vectors.json` (`vectors_run == 12`) in `ios_swift_facade_main.swift` and run Phase 2B QuickJS assertions via `checks.check(...)` without incrementing `vectors_run`.
   - `platforms/android/` (`NativeEngine.java`, `MdeDynamicEngine.java`).
   - `platforms/harmony/` (`Index.d.ts`, `MdeDynamicEngine.ets` with boolean `isReady` / `hasAbility`), backed by `adapters/harmony/mde_harmony_module.cpp` and `adapters/harmony/mde_harmony_pump_napi.cpp`.
3. Add adapter tests replaying all 12 `spec/vectors/phase2b_quickjs_vectors.json` vectors:
   - `tests/adapters/ios_quickjs_test.mm`
   - `tests/adapters/android_quickjs_test.cpp`
   - `tests/adapters/harmony_quickjs_test.cpp`
4. Verify all gates & out-of-tree `-DMDE_WITH_BUILTIN_QUICKJS=OFF` zero-`JS_*` symbol proof:
   - `./harness/doctor.sh`
   - `./harness/verify-fast.sh`
   - `./harness/verify-gate.sh --base <freeze_sha> --no-selftest`
   - `MDE_ALLOW_PROTECTED_EDIT=1 ./harness/verify-gate.sh --base main --no-selftest`
   - `./harness/verify-harness.sh`
   - `./harness/calibrate.sh slo`
   - Out-of-tree `cmake -DMDE_WITH_BUILTIN_QUICKJS=OFF` build + `nm` check across all `mde_core` object files confirming 0 `JS_*` / `_JS_*` symbols.
5. Commit (`feat(platforms): 升级三端无状态泵适配层与异步宿主门面`).

---

## Independent Plan Review Record (Stage ①)

- **Reviewer**: `pi-worker heavy` (`Kimi-K3.1-Pro`, `readOnly: true`, task `2265c026-a591-4e6b-be5c-2a58cef1f18e`)
- **Initial Verdict**: `REVISE` (5 blocking design gaps caught before coding; baseline `./harness/verify-fast.sh` verified `PASS 15/15, skipped=0`)
- **All 5 Findings Resolved in Spec & Plan**:
  1. Kept `mde_engine_create_json` default `"runtime"` as `"test_vm"` when omitted (Phase 2B explicitly requests `"runtime": "quickjs"`), preserving 100% Phase 2A JSON-DSL compatibility.
  2. Defined pre-join `pump_shutdown()` wakeup in `post_stop()` / `mde_engine_destroy` plus message schema, ownership, backpressure, timeout/cancel, and late-reply drop semantics to eliminate Actor-vs-destroy deadlock.
  3. Added `current_call` restoration in `dispatch_reverse_reply` and expanded `JS_UpdateStackTop(rt)` coverage to `set_host_bridge` and reverse-reply continuations.
  4. Added `spec/vectors/phase2b_quickjs_vectors.json` to `slot_04_host_facades.py` `CLOSURE_PATHS` and clarified `ios_swift_facade_main.swift` keeps `vectors_run == 12` for Phase 2A while running Phase 2B checks via `checks.check(...)`.
  5. Pinned JS registration ABI (`globalThis.__mdeModules[ability][api]` / `__mdeRegister`), added `"emit"` & `"defer"` to `kReservedEvents`, fixed Harmony module path to `adapters/harmony/mde_harmony_module.cpp`, and added forced-GC rooting test, SHA256 checksum, and Mach-O `_JS_*` `nm` check.
