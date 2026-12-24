# Legacy Dynamic Engine (`mde`) — Phase 2C Handoff & Implementation Roadmap

**Date:** 2026-12-23  
**Baseline:** `main` @ `mde-phase2b` (`b199d19`, clean local repo, zero remotes)  
**Next Milestone:** Phase 2C — Production Legacy CDN JS Bundle Compatibility, Lazy Disk Artifact Budgets, Throttled Background Refresh & Observability Ports

---

## 1. Current Baseline (`main` @ `mde-phase2b`, `b199d19`)

### 1.1 Completed Milestones

| Tag | HEAD | Scope Delivered |
|---|---|---|
| `mde-referee-v1`..`v4` | — | Frozen Layer 1 language-agnostic microkernel (`harness/kernel/`, `<= 350` LOC, SHA-256 locked by `spec/kernel.lock`), `ast-grep` + C99/docs + CMake/Ninja/ccache slots, Mode B SLO/autopsy calibrator, and `evolve-referee-slot` / `add-triplatform-api` project skills. |
| `mde-phase2a1` | — | Single-threaded serial Actor engine (`core/src/engine_actor.cpp`), leaf immutable `SnapshotCell`, versioned catalog parser & 3-valued fail-closed targeting (`core/src/catalog_parser.cpp`), deterministic Test VM (`core/src/test_js_vm.cpp`), bidirectional Host↔JS capability bridge (`core/src/capability_bridge.cpp`), pure C99 ABI + ref-counted handle table (`include/mde/mde_c_api.h`), and stateless iOS/Android/HarmonyOS FFI glue (`adapters/`). |
| `mde-phase2a` | `45b9fd5` | Mode B CMake `mde_core` `OBJECT` library calibration + upper host-language facades (`platforms/ios/` ObjC + Swift 6, `platforms/android/` Java + `javac -h` JNI parity, `platforms/harmony/` NAPI export table + `Index.d.ts` + `MdeDynamicEngine.ets`) + Layer 3 `gate`-lane `slot_04_host_facades.py` wired into `verify-gate.sh`. |
| `mde-phase2a-fix` | `dab0daa` | Resolved all 10 verified audit defects from `r-mxymn72t-e64816` (Harmony empty-file facade check, gate duplicate-build elimination, catalog version gating, reverse negative status codes, timeout wraparound, raw-pointer destroy & catalog epoch races), added 8-seed deterministic stateful concurrency fuzzer (`tests/core/engine_stateful_fuzz_test.cpp`), and cut `verify-harness.sh` runtime from ~598s to ~206s. |
| `mde-phase2b` | `b199d19` | **Optional built-in QuickJS `2026-06-04` (MIT, 15 minimal core C99 files)** behind `MDE_WITH_BUILTIN_QUICKJS=ON/OFF` (`-fvisibility=hidden`; `OFF` produces 0 `JS_*`/`_JS_*` symbols for host-injected JS engines); complete `mde_engine_handle_*` C99 ABI + **Core-Managed Duplex Pump** (`core/src/engine_pump.cpp` with pre-join shutdown wakeup, round-robin fairness, terminal event protection, atomic one-shot claim); full ES2020 `core/src/quickjs_runtime.cpp` (Darwin/Linux stack headroom clamping, `JS_SetInterruptHandler` + `MDE_JS_DEADLINE_ABORT_NOW`, `events` null-proto + reserved keys, Promise `.then` + bounded `drain_microtasks` + safe job discard, reverse `syncCall`/`asyncCall` pinning with zero GC leak); stateless tri-platform pump FFI adapters (`<= 200` LOC each, zero `std::mutex`/`std::thread`) + upgraded iOS/Android/HarmonyOS async facades (`invokeAsync`, `cancelCall`, `syncCatalog`, `evalScript`, diagnostics, `HostBridge`/`CatalogProvider` injection); 12 real-JS golden vectors (`spec/vectors/phase2b_quickjs_vectors.json`) replayed across Core, iOS Swift 6, Android JNI, and HarmonyOS NAPI + 8-seed `quickjs_stateful_fuzz_test.cpp`. Hardened through two `swarm carbon` 3-lens `code-review` passes (`r-mxzig547-8a399f` 24 findings + `r-mxzn625j-2c8b95` 13 residual findings, all fixed). |

### 1.2 Verified Health Snapshot (`main` @ `b199d19`)

- `./harness/doctor.sh`: `PASS | checks=13/13 | skipped=0`
- `./harness/verify-fast.sh`: `PASS | skipped=0` (all Core + iOS/Android/HarmonyOS Phase 2A & Phase 2B QuickJS 12-vector tests + 8-seed QuickJS stateful fuzzer)
- `./harness/verify-gate.sh --base ddff420 --no-selftest`: `PASS | targets=3/3 | skipped=0`
- `MDE_ALLOW_PROTECTED_EDIT=1 ./harness/verify-gate.sh --base main --no-selftest`: `PASS | targets=3/3 | skipped=0`
- `./harness/verify-harness.sh`: `PASS (248.8s) | selftest=79 | skipped=0`
- `./harness/calibrate.sh slo`: `PASS | checked_runs=58 | breaches=0 | corrupt=0 | skipped=0`
- Out-of-tree `-DMDE_WITH_BUILTIN_QUICKJS=OFF` build + `nm`: `OFF_BUILD_JS_SYMS=0` (0 QuickJS files compiled, 0 KB overhead, 0 `JS_*`/`_JS_*` symbols)
- Clean-room isolation & Layer 1 freeze: 100% verified (zero legacy paths/symbols; zero edits to `harness/kernel/**` or `spec/kernel.lock`).

---

## 2. Key Architectural Invariants to Preserve

1. **Optional Built-in QuickJS (`MDE_WITH_BUILTIN_QUICKJS=ON/OFF`)**:
   - `ON` (default for offline host verification, CI, RL rollout): compiles `mde_quickjs` C OBJECT library with `-fvisibility=hidden`.
   - `OFF` (production host apps injecting their own JS runtime via `mde_js_runtime_port_t`): compiles `mde_core` with 0 QuickJS files and 0 `JS_*`/`_JS_*` symbols.
   - `mde_engine_create_json` keeps `"runtime"` defaulting to `"test_vm"` when omitted (preserving 100% Phase 2A JSON-DSL compatibility); QuickJS callers pass `"runtime": "quickjs"` explicitly.
2. **Stateless Adapter Hard Rules (`spec/architecture.json`, `slot_02`, `harness/rules/*.yml`)**:
   - Every file under `adapters/**` MUST remain `<= 200` LOC, zero `std::mutex`/`std::thread`, zero `#include "core/..."`, zero `NewStringUTF`/`GetStringUTFChars`.
   - All queuing, waiter wakeup, and handle retention live in `core/src/engine_pump.cpp` behind `mde_engine_handle_pump_*`.
3. **Host Facade Selftest Contracts (`harness/selftest/test_slot_host_facades.py`)**:
   - `platforms/ios/src/MdeDynamicEngine.mm` MUST NOT use `JSONObjectWithData:... options:0` (always use `NSJSONReadingAllowFragments`).
   - `platforms/harmony/ets/MdeDynamicEngine.ets` MUST retain `native.invokeSync(this.handle, requestJson);`.
   - `tests/facades/ios_swift_facade_main.swift` MUST keep `[MDE_VECTOR_FILE] spec/vectors/phase2a_engine_vectors.json` with `vectors_run == 12` (add Phase 2B/2C checks via `checks.check(...)` without incrementing `vectors_run`).
4. **Tier-A Lock**: NEVER edit `harness/kernel/**` or `spec/kernel.lock`.

---

## 3. Phase 2C Roadmap: Production Drop-In Readiness

Phase 2B delivered the real ES2020 QuickJS runtime, Core Duplex Pump, and tri-platform async facades. **Phase 2C** closes the remaining production gaps needed for seamless replacement of `compat`:

### Scope & Planned Tasks

1. **Legacy Production CDN JS Bundle Compatibility Shim**:
   - Support production-shaped JS bundle entry formats (e.g., UMD / CommonJS / global module registration shims and legacy event/callback envelopes) via a clean-room, opt-in compatibility adapter layer without polluting the core `mde_js_runtime_port_t` contract.
   - Add sanitized production-shaped golden vectors (`spec/vectors/phase2c_compat_vectors.json`) proving black-box behavioral parity.
2. **Local Disk-Path `need_download` Lazy Resolution & Budgets**:
   - Extend catalog/artifact resolution to distinguish already-cached local disk paths vs `need_download` remote artifacts, enforcing bounded download concurrency, per-artifact timeout/retry budgets, MD5 integrity verification, and fail-closed fallback without blocking unrelated abilities.
3. **Throttled Background Catalog Refresh**:
   - Add configurable min-interval throttling, single-flight coalescing, and non-blocking background refresh triggers so hot-path `invokeSync`/`invokeAsync` calls never stall on network sync while keeping catalog epoch transitions atomic and leak-free.
4. **Observability & Fallback-String Diagnostic Ports**:
   - Add an optional pure C99 `mde_observability_port_t` (structured trace/metric/error hooks + human-readable fallback reason strings) wired through `mde_engine_config_t` and handle wrappers, with zero-cost no-op when unset.
5. **Host-Injected External JS Runtime Integration Proof**:
   - Add an end-to-end test target built with `-DMDE_WITH_BUILTIN_QUICKJS=OFF` injecting a custom `mde_js_runtime_port_t` implementation, proving full Phase 2B/2C facade & pump functionality with zero built-in QuickJS linkage.

---

## 4. Recommended Next-Session Startup Checklist

1. Confirm clean baseline: `git status --short --branch` (`main` @ `b199d19`, tag `mde-phase2b`) and `./harness/verify-fast.sh`.
2. Cut branch `feat/phase2c-compat-lazy-observability` from `main`.
3. Follow the `writing-plans` 3-stage workflow (`harness-config.md` §3):
   - Author `docs/specs/<date>-phase2c-spec.md` & `docs/plans/<date>-phase2c-plan.md` → **Stage ① `ask_question`** (plan review) → **Stage ② `ask_question`** (Task 0 truth freeze authorization + executor selection) → Tasks 1–N in writable zones → **Stage ③ `ask_question`** (`code-review` plugin whole-branch acceptance).
