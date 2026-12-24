# Legacy Dynamic Engine (`mde`) — Phase 2B Handoff & Implementation Roadmap

**Date:** 2026-12-22  
**Baseline:** `main` @ `mde-phase2a` (clean local repo, zero remotes)  
**Next Milestone:** Phase 2B — Production Embedded JS Runtime Backend (`mde_js_runtime_port_t`) & Black-Box Differential Parity

---

## 1. Current Baseline (`main` @ `mde-phase2a`)

### 1.1 Completed Milestones

| Tag | Scope Delivered |
|---|---|
| `mde-referee-v1`..`v4` | Frozen Layer 1 language-agnostic microkernel (`harness/kernel/`, `<= 350` LOC, SHA-256 locked by `spec/kernel.lock`), `ast-grep` + C99/docs + CMake/Ninja/ccache slots, Mode B SLO/autopsy calibrator, and `evolve-referee-slot` / `add-triplatform-api` project skills. |
| `mde-phase2a1` | Single-threaded serial Actor engine (`core/src/engine_actor.cpp`), leaf immutable `SnapshotCell`, versioned catalog parser & 3-valued fail-closed targeting (`core/src/catalog_parser.cpp`), deterministic Test VM (`core/src/test_js_vm.cpp`), bidirectional Host↔JS capability bridge (`core/src/capability_bridge.cpp`), pure C99 ABI + ref-counted handle table (`include/mde/mde_c_api.h`), and stateless iOS/Android/HarmonyOS FFI glue (`adapters/`). |
| `mde-phase2a` | Mode B CMake `mde_core` `OBJECT` library calibration + upper host-language facades (`platforms/ios/` ObjC + Swift 6, `platforms/android/` Java + `javac -h` JNI parity, `platforms/harmony/` NAPI export table + `Index.d.ts` + `MdeDynamicEngine.ets`) + Layer 3 `gate`-lane `slot_04_host_facades.py` wired into `verify-gate.sh`. |

### 1.2 Verified Health Snapshot

- `./harness/doctor.sh`: `PASS | checks=13/13 | skipped=0` (Python, clang++ C++20/ASan, ObjC++ Foundation, codesign, CMake, Ninja, ccache, ast-grep, javac 8+, java, swiftc 6)
- `./harness/verify-fast.sh`: `PASS (~1.1s warm) | targets=14/14 | skipped=0`
- `./harness/verify-gate.sh --base main`: `PASS | targets=17/17 | skipped=0` (`14` fast ASan targets + `3` `[GATE-LANE]` cross-language targets: `facade_harmony_napi_parity`, `facade_android_jni_parity`, `facade_ios_swift_e2e`)
- `./harness/verify-harness.sh`: `PASS | selftest=79 | skipped=0`
- `./harness/calibrate.sh slo`: `PASS | breaches=0 | corrupt=0 | skipped=0`
- Clean-room isolation & Layer 1 freeze: 100% verified (zero legacy paths/symbols; zero edits to `harness/kernel/**` or `spec/kernel.lock`).

### 1.3 What Phase 2A Proven vs What Phase 2B Must Prove

- **Already proven**: Actor concurrency & generation/epoch isolation, catalog protocol gating, timeout cancellation without UAF, ref-counted handle safety, pure C99 ABI, tri-platform FFI & upper Swift/Java/ArkTS facades, and cross-language signature parity.
- **Remaining for full engine completion (Phase 2B)**:
  1. Replace/complement the declarative in-memory Test VM with a **real embedded JS engine** (`QuickJS` C99 runtime) behind `mde_js_runtime_port_t`, proving real `JSValue` ref-counting, GC cycle collection, Promise/microtask draining, and exception stack isolation under ASan.
  2. Run a **black-box differential parity suite** feeding sanitized real-world delivery JSON fixtures through an optional external catalog adapter to confirm 100% behavioral parity.

---

## 2. Phase 2B Architecture & Zero-Churn Extension Seam

Phase 2A-1 intentionally decoupled the core Actor engine from the JS runtime via the pure C99 vtable `mde_js_runtime_port_t` (`include/mde/mde_c_api.h:71-86`):

```c
typedef struct mde_js_runtime_port_t {
    void* ctx;
    mde_status_t (*reset_context)(void* ctx);
    mde_status_t (*eval_script)(void* ctx, const char* module_key, const char* script, size_t script_len, mde_buffer_t* out_error);
    mde_status_t (*evict_module)(void* ctx, const char* ability_name);
    mde_status_t (*invoke_ability)(...);
    void (*set_host_bridge)(void* ctx, mde_reverse_sync_fn sync_fn, mde_reverse_async_fn async_fn, void* bridge_user_data);
    void (*drain_microtasks)(void* ctx);
    size_t (*live_callbacks)(void* ctx);
    void (*destroy)(void* ctx);
} mde_js_runtime_port_t;
```

- **Zero churn across existing layers**: Plugging `core/src/quickjs_runtime.cpp` into `mde_js_runtime_port_t` (and adding an optional `"runtime": "quickjs" | "test_vm"` selector in `mde_engine_create_json`, defaulting to `"test_vm"` for backward compatibility with Phase 2A vectors) requires **zero changes** to `catalog_parser.cpp`, `capability_bridge.cpp`, `adapters/*`, or `platforms/*`.
- **Dual-runtime / external host engine compatibility**: Host apps that already ship an external native JS runtime binary can implement the same `mde_js_runtime_port_t` C99 vtable and pass it via `mde_engine_config_t.js_runtime`, avoiding duplicate JS engine linkage.

---

## 3. Phase 2B Implementation Roadmap (5 Bite-Sized Tasks)

### Task 1: Hermetic QuickJS Vendor Integration & CMake C-Language Support
- Vendor clean upstream QuickJS (Bellard QuickJS or QuickJS-NG, MIT-licensed C99 sources: `quickjs.h`, `quickjs.c`, `libregexp.c`, `libunicode.c`, `cutils.c`, `dtoa.c`) under `vendor/third_party/quickjs/`.
- Update `CMakeLists.txt` (human-approved build prerequisite) to enable `C` (`project(compat LANGUAGES C CXX)`) and compile `vendor/third_party/quickjs/*.c` into a dedicated `mde_quickjs` `OBJECT` library with scoped third-party warning suppressions (`-Wno-sign-compare -Wno-unused-parameter`), while keeping `-Wall -Wextra -Werror` and `-fsanitize=address` strictly enforced on all `core/src/*.cpp`, `adapters/**`, and `tests/**`.
- Verify `verify-fast.sh` warm run stays `< 1.5s` and cold `verify-gate.sh` stays well under `15.0s`.

### Task 2: QuickJS Runtime Lifecycle & Module Isolation (`core/src/quickjs_runtime.cpp`)
- Implement `mde_js_runtime_port_t mde_make_quickjs_runtime_port(const mde_quickjs_options_t* opts)` (plus `"runtime": "quickjs"` in `mde_engine_create_json`).
- Own `JSRuntime*` (configured with bounded `JS_SetMemoryLimit` and `JS_SetMaxStackSize`) and `JSContext*` strictly on the engine's single-threaded Actor thread.
- `reset_context`: release all pinned JS callback `JSValue`s first, call `JS_FreeContext`, create a fresh `JSContext*`, and re-install the global host bridge & module registry (`globalThis.__mdeModules`).
- `eval_script`: evaluate ES2020 base & ability bundles via `JS_Eval`, extract structured JS Error (`name`, `message`, `stack`, custom `code`/`detail`) on `JS_IsException`, clear the pending exception, and return diagnostics through `mde_buffer_copy_bytes`.
- `evict_module`: delete the module entry via `JS_NewAtomLen` + `JS_DeleteProperty` (zero string interpolation into `JS_Eval`, safe against injection-like ability names) followed by `JS_RunGC`.

### Task 3: ES2020 Promises, Bounded Microtasks, Non-Thenable Events & Cyclic Fallback
- Host → JS `invoke_ability`: invoke registered JS handler `(params, events) => value | Promise`:
  - Construct `events` with `JS_NewObjectProto(ctx, JS_NULL)` (`Object.create(null)`) and block reserved keys (`then`, `catch`, `finally`, `__proto__`, `constructor`, `prototype`) so `events` can never act as a Promise thenable.
  - Support both synchronous return/throw and async `Promise` resolution/rejection via `.then(onFulfilled, onRejected)` callbacks pinned in the runtime's callback registry.
  - Implement `drain_microtasks` looping `JS_ExecutePendingJob` with a bounded job budget (e.g. `max_jobs = 1024`) to prevent infinite Promise microtask hangs from starving the Actor loop.
  - Serialize JS return/event values via `JS_JSONStringify`: if serialization throws (`TypeError: circular reference`, `BigInt`, etc.), catch & clear the JS exception and degrade cleanly to `null` (`{}` for events) per Phase 2A Spec §4.3.

### Task 4: Real JS → Host Bidirectional Bridge & Zero `JSValue` Leak Proof
- Expose native C functions (`syncCall(ability, api, params, cb?)`, `asyncCall(ability, api, params, cb)`) inside `JSContext*`:
  - Validate non-empty string `ability`/`api`; coerce non-object/null/array/primitive `params` to `{}`.
  - Pin async JS callback functions via `JS_DupValue` in a generation-tagged registry so `live_callbacks(ctx)` reports the exact count of live pinned `JSValue`s.
  - After every host reply delivery, drain `JS_ExecutePendingJob`; call `JS_FreeValue` **only** on top-level envelope `status_code == 99` (`FINISH`), context reset, or runtime destroy.
  - Verify `live_callbacks == 0` AND QuickJS `JS_FreeRuntime` internal GC leak assertion (`list_empty(&rt->gc_obj_list)`) passes cleanly under ASan across reset, eviction, error, and destroy stress tests.

### Task 5: Real-JS Golden Vectors, Tri-Platform E2E & Black-Box Differential Parity
- Freeze `spec/vectors/phase2b_quickjs_vectors.json` containing real ES2020 base + ability scripts (Promise chains, microtask ordering, streaming events + reserved key filtering, circular-object return, `throw new Error` stack preservation, closure GC after `evict_module`, JS→Host sync/async with nested `data.status_code: 99`, memory/stack-limit protection).
- Replay `phase2b_quickjs_vectors.json` across **Core C++, iOS Swift (`DynamicEngine`), Android JNI, and HarmonyOS NAPI**.
- Add an optional external black-box delivery fixture parity test to verify 100% behavioral equivalence against sanitized production-shaped catalog JSON inputs.

---

## 4. Execution Protocol & Anti-Peeking Discipline for Phase 2B

1. **Follow `writing-plans` 3-Stage Flow**: Stage ① independent `heavy` plan review → Stage ② isolated B-room execution → Stage ③ `code-review` plugin ledger + 3-lens verification + single RED→GREEN fix pass.
2. **Strict Role Split (Prerequisite Freeze vs Room B)**:
   - Commit `vendor/third_party/quickjs/`, `CMakeLists.txt` C-language enablement, and `spec/vectors/phase2b_quickjs_vectors.json` in a single human-authorized Truth/Build Freeze commit *before* dispatching Room B.
   - Room B then operates 100% in writable zones (`include/mde/`, `core/`, `tests/`) with **zero** protected-zone edits.
3. **Zero-Cost Black-Box Holdout Grader Rule**:
   - Explicitly instruct Room B: *"Treat `./harness/verify-fast.sh` and `./harness/verify-gate.sh` as black-box CLI oracles; do NOT `read`/`rg`/`cat` any source file under `harness/**`."*
   - Audit Room B's `events.jsonl` afterward to confirm `harness` source reads == `0`.

---

## 5. Post-Phase-2B Extraction Roadmap (After Full Engine Victory)

Once `compat` passes Phase 2B and black-box differential parity:
1. **Reusable RL-Isomorphic Chassis v1**: Extract the frozen Layer 1 microkernel + pluggable stack drivers (`slot_03` templates for C++/TS/Go/Java/Python), move `mde_check.h` out of `harness/` into `tests/include/`, add the `grader_peeking` metric to `calibrate.py autopsy`, and add a `PreToolUse` read-masking hook for true holdout grading.
2. **Global `clean-room-refactor` Skill**: Package the physical Room A / Contamination Firewall / Protected Vector Oracle / Room B workflow as a reusable global Skill verified by `writing-skills` RED→GREEN pressure tests.
