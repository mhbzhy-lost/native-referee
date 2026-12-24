# Phase 2A-2: Tri-Platform Host Language Facades & Signature Alignment Implementation Plan

> **For agentic workers:** Tasks 1, 2, and 3 have strictly disjoint file ownership and may run in parallel or in order; Task 4 depends on Tasks 1–3 completing first. Work each step as written (test-first steps: write the test, watch it fail, implement minimally, watch it pass), check off each `- [ ]` step as it completes, and commit where the plan says commit.

**Goal:** Deliver idiomatic upper host-language facades for iOS (ObjC + Swift 6), Android (Java + `javac -h` JNI signature proof), and HarmonyOS (NAPI module table + `Index.d.ts` + `MdeDynamicEngine.ets`), plus a Layer 3 gate-lane referee slot (`slot_04_host_facades.py`) that enforces cross-language parity and execution automatically.

**Architecture:** Upper host-language SDKs live in the writable `platforms/{ios,android,harmony}/` directory and delegate cleanly to Phase 2A-1's stateless FFI glue (`adapters/`) and core-managed `uint64_t` handles (`mde_engine_handle_*`). A new content-hash-cached Layer 3 gate-lane slot (`slot_04_host_facades.py`, `lane="gate"`, `budget_ms=10000`) runs real `javac -h` + bidirectional symbol-set equality + `clang++` JNI type verification, real two-stage `clang++`/`swiftc` 12-vector execution, and HarmonyOS NAPI/d.ts/ArkTS export & `(min_arity, max_arity)` parity checking without touching the frozen Layer 1 microkernel or exceeding the `10000ms` fast-lane budget cap.

**Tech Stack:** Swift 6 (`swiftc`), Objective-C++, Java 8 (`javac -Werror -h`, `java -ea`), ArkTS/TypeScript (`.ets`/`.d.ts`), C++20/ASan, Python 3.11+ stdlib (`harness/slots/`).

**Spec:** [2026-12-22-phase2a2-host-facades-spec.md](docs/specs/2026-12-22-phase2a2-host-facades-spec.md)

## Global Constraints

- **Clean-room isolation**: Only `mde` / `mde_` / `Mde` / `compat` naming; zero legacy dependencies.
- **Layer 1 microkernel frozen**: Never edit `harness/kernel/**` or `spec/kernel.lock`.
- **Protected-zone discipline**: Tasks 1–3 touch ONLY writable zones (`adapters/`, `platforms/`, `tests/`). Only Task 4 touches `harness/slots/slot_04_host_facades.py` and `harness/selftest/test_slot_host_facades.py` (strictly after human approval at `evolve-referee-slot` Checkpoint #1 granting `MDE_ALLOW_PROTECTED_EDIT=1`).
- **Adapter hard limits**: Every file in `adapters/` remains `<= 200` LOC (target `<= 180` LOC), zero `std::mutex`, zero `std::thread`, zero `#include "core/..."`.
- **Performance & zero skip**: Warm `./harness/verify-fast.sh` stays `<= 2.0s` (`skipped=0`), cold `verify-fast.sh --no-cache` stays `<= 15.0s`, stdout `<= 50` lines.
- **Commit convention**: `type(scope): 中文祈使句` (no trailing period, no AI signature).

## Review Focus

1. **iOS concurrent `-close` vs `-invokeSync:`**: `MdeDynamicEngine.mm` must store a core-managed `uint64_t` handle in `std::atomic<uint64_t>` and call `mde_engine_handle_*` (never raw `mde_engine_t*` without ref-counting), so concurrent `-close` + `-invokeSync:` cannot UAF (pinned in Task 3 `ios_swift_facade_main.swift`).
2. **Java ↔ C++ JNI signature drift**: A renamed, added, removed, or wrong-typed method in `NativeEngine.java` or `mde_android_engine_jni.cpp` must be caught by bidirectional `Java_mde_*` symbol-set equality + `javac -h`/`clang++ -fsyntax-only` (pinned in Task 4 `test_slot_host_facades.py` negative fault-injection tests).
3. **HarmonyOS NAPI ↔ `Index.d.ts` ↔ `.ets` drift**: Adding/removing an export in `mde_harmony_module.cpp` or `Index.d.ts`, or calling a function outside its `(min_arity, max_arity)` range in `MdeDynamicEngine.ets`, must fail `slot_04_host_facades` with a concrete `fix_hint` (pinned in Task 4 `test_slot_host_facades.py` negative fault-injection test).
4. **Swift / ObjC non-serializable input, nil/null safety & bridging drift**: Passing a non-JSON-serializable object into `DynamicEngine.invokeSync` or `init(config:)` must throw `MdeEngineError` without raising an uncaught `NSException` (pinned in Task 3 `ios_swift_facade_main.swift`), and breaking an ObjC/Swift signature must fail `facade_ios_swift_e2e` with `fix_hint` (pinned in Task 4 `test_slot_host_facades.py`).
5. **Warm cache invalidation in `slot_04_host_facades.py`**: Editing any file in the full dependency closure (`platforms/**`, `adapters/**`, `include/mde/**`, `core/src/**`, `vendor/**`, `tests/shims/sysroot/jni.h`, `tests/facades/**`, `slot_04_host_facades.py`) must invalidate the stamp cache and re-run verification, while unchanged warm runs stay `< 200ms` (pinned in Task 4 `test_slot_host_facades.py`).

---

## File Structure

| File | Responsibility |
|---|---|
| `tests/shims/sysroot/napi/native_api.h` | Add `napi_callback`, `napi_property_descriptor`, `napi_define_properties` & `Function` call support |
| `adapters/harmony/mde_harmony_module.cpp` | Stateless NAPI module export table registering all 8 exports (`<= 90` LOC) |
| `tests/adapters/harmony_module_test.cpp` | Auto-discovered C++ test invoking all 8 exports from `exports` object over 12 golden vectors |
| `platforms/harmony/types/libmdenative/Index.d.ts` | Ambient TypeScript/ArkTS declarations for all 8 NAPI exports |
| `platforms/harmony/ets/MdeDynamicEngine.ets` | Idiomatic ArkTS facade wrapping `libmdenative.so` with idempotent `close()` |
| `platforms/android/java/mde/NativeBridge.java` | Phase 1 `envelopeEcho` Java `native` declaration |
| `platforms/android/java/mde/NativeEngine.java` | Phase 2A `create`/`destroy`/`applyCatalogJson`/`clearCatalog`/`isReady`/`hasAbility`/`invokeSync` Java `native` declarations |
| `platforms/android/java/mde/MdeException.java` | Typed checked/unchecked exception carrying `mde_status_t` code |
| `platforms/android/java/mde/MdeDynamicEngine.java` | Idiomatic `AutoCloseable` Java facade with injectable `Backend` & `AtomicLong` handle |
| `tests/facades/AndroidFacadeTest.java` | Pure-JVM `java -ea` facade contract & lifecycle test |
| `platforms/ios/include/MdeDynamicEngine.h` | Pure Objective-C public header (Swift-bridging compatible, zero C++ types) |
| `platforms/ios/src/MdeDynamicEngine.mm` | Objective-C++ implementation over `mde_engine_handle_*` (`std::atomic<uint64_t>`) |
| `platforms/ios/swift/MdeDynamicEngine.swift` | Idiomatic Swift 6 `DynamicEngine` + `MdeEngineError` facade |
| `tests/facades/ios_swift_test_support.mm` | Test-only C helper attaching mock `mde_host_capability_port_t` for Swift 12-vector replay |
| `tests/facades/ios_swift_facade_main.swift` | Swift executable replaying all 12 `phase2a_engine_vectors.json` vectors + hostile input/close checks |
| `harness/slots/slot_04_host_facades.py` | Layer 3 fast-lane slot (content-hash cached) running Android JNI parity, iOS Swift E2E, HarmonyOS 3-way parity |
| `harness/selftest/test_slot_host_facades.py` | Paired referee selftest (positive pass + warm cache + negative drift fault-injection for all 3 platforms) |

---

## Tasks

### Task 1: HarmonyOS NAPI Module Export Table, `Index.d.ts` & `MdeDynamicEngine.ets`

**Depends on:** `none` *(Parallelizable with Tasks 2 & 3 — strictly disjoint files)*

**Files:**
- Modify: `tests/shims/sysroot/napi/native_api.h`
- Create: `adapters/harmony/mde_harmony_module.cpp`
- Create: `platforms/harmony/types/libmdenative/Index.d.ts`
- Create: `platforms/harmony/ets/MdeDynamicEngine.ets`
- Test: `tests/adapters/harmony_module_test.cpp`

**Interfaces:**
- Consumes: `mde_napi_envelope_echo_cb`, `mde_napi_engine_{create,destroy,apply_catalog_json,clear_catalog,is_ready,has_ability,invoke_sync}` from `adapters/harmony/`.
- Produces: `extern "C" napi_status mde_napi_register_exports(napi_env env, napi_value exports);`, 8-export `Index.d.ts`, and `MdeDynamicEngine.ets`.

- [ ] **Step 1: Extend `tests/shims/sysroot/napi/native_api.h` and write failing `tests/adapters/harmony_module_test.cpp`**

Add `napi_callback`, `napi_property_attributes`, `napi_property_descriptor`, `napi_define_properties`, and `mde_napi_test_call_property(...)` to `native_api.h`. Write `harmony_module_test.cpp` (`MDE_SET_VECTOR_FILE("spec/vectors/phase2a_engine_vectors.json")`) calling `mde_napi_register_exports`, invoking all 8 registered exports by property name over all 12 golden vectors + `envelopeEcho`, asserting `open_scopes == 0`, `live_refs == 0`, `mde_test_live_buffers() == 0`, `mde_test_live_engines() == 0`.

- [ ] **Step 2: Run `./harness/verify-fast.sh --filter harmony_module_test` to confirm RED**

Expected: FAIL (undefined symbol `mde_napi_register_exports`).

- [ ] **Step 3: Implement `adapters/harmony/mde_harmony_module.cpp`, `platforms/harmony/types/libmdenative/Index.d.ts`, and `platforms/harmony/ets/MdeDynamicEngine.ets`**

Keep `mde_harmony_module.cpp` `<= 90` LOC and stateless; ensure all 8 export names and parameter counts match identically across `mde_harmony_module.cpp`, `Index.d.ts`, and `MdeDynamicEngine.ets`.

- [ ] **Step 4: Run `./harness/verify-fast.sh` to confirm GREEN (14/14 targets, `skipped=0`)**

- [ ] **Step 5: Commit**

```bash
git add tests/shims/sysroot/napi/native_api.h adapters/harmony/mde_harmony_module.cpp platforms/harmony/types/libmdenative/Index.d.ts platforms/harmony/ets/MdeDynamicEngine.ets tests/adapters/harmony_module_test.cpp
git commit -m "feat(harmony): 补齐 NAPI 模块导出表与 ArkTS 宿主门面"
```

---

### Task 2: Android Java Facade (`NativeEngine`, `MdeDynamicEngine`) & `javac -h` JNI Signature Proof

**Depends on:** `none` *(Parallelizable with Tasks 1 & 3 — strictly disjoint files)*

**Files:**
- Create: `platforms/android/java/mde/NativeBridge.java`
- Create: `platforms/android/java/mde/NativeEngine.java`
- Create: `platforms/android/java/mde/MdeException.java`
- Create: `platforms/android/java/mde/MdeDynamicEngine.java`
- Test: `tests/facades/AndroidFacadeTest.java`

**Interfaces:**
- Consumes: `Java_mde_NativeBridge_envelopeEcho` and `Java_mde_NativeEngine_*` JNI exports in `adapters/android/`.
- Produces: `mde.NativeBridge`, `mde.NativeEngine`, `mde.MdeException`, `mde.MdeDynamicEngine`, and `AndroidFacadeTest`.

- [ ] **Step 1: Write `tests/facades/AndroidFacadeTest.java` testing `MdeDynamicEngine` lifecycle, idempotent `close()`, closed-handle rejection, error code propagation, and UTF-8/emoji pass-through via mock `Backend`**

- [ ] **Step 2: Run `javac -Werror` to confirm RED (missing `mde.MdeDynamicEngine` / `mde.NativeEngine`)**

- [ ] **Step 3: Implement `NativeBridge.java`, `NativeEngine.java`, `MdeException.java`, and `MdeDynamicEngine.java`**

- [ ] **Step 4: Verify with `javac -Werror -h` + `clang++ -std=c++20 -Werror -fsyntax-only` JNI header parity check + `java -ea AndroidFacadeTest`**

Expected: zero compiler warnings/errors, JNI header parity PASS, `AndroidFacadeTest` PASS.

- [ ] **Step 5: Commit**

```bash
git add platforms/android/java/mde/ tests/facades/AndroidFacadeTest.java
git commit -m "feat(android): 补齐 Java 宿主门面与 JNI 头文件签名校验测试"
```

---

### Task 3: iOS Objective-C & Swift 6 Facade + 12-Vector Swift E2E Executable

**Depends on:** `none` *(Parallelizable with Tasks 1 & 2 — strictly disjoint files)*

**Files:**
- Create: `platforms/ios/include/MdeDynamicEngine.h`
- Create: `platforms/ios/src/MdeDynamicEngine.mm`
- Create: `platforms/ios/swift/MdeDynamicEngine.swift`
- Create: `tests/facades/ios_swift_test_support.mm`
- Test: `tests/facades/ios_swift_facade_main.swift`

**Interfaces:**
- Consumes: `mde_engine_handle_*` from `include/mde/mde_c_api.h` and `mde_ios_engine_normalize_result` from `adapters/ios/mde_ios_engine_ffi.mm`.
- Produces: Pure ObjC `MdeDynamicEngine.h`, ObjC++ `MdeDynamicEngine.mm`, Swift 6 `DynamicEngine` + `MdeEngineError`.

- [ ] **Step 1: Write `tests/facades/ios_swift_facade_main.swift` & `tests/facades/ios_swift_test_support.mm`**

Replay all 12 vectors from `spec/vectors/phase2a_engine_vectors.json` through Swift `DynamicEngine`, plus idempotent `close()`, closed-engine error, non-serializable `NSDictionary` error without `NSException`, and concurrent `close()`/`invokeSync` safety.

- [ ] **Step 2: Run `swiftc` build to confirm RED (missing `MdeDynamicEngine.h` / `MdeDynamicEngine.swift`)**

- [ ] **Step 3: Implement `MdeDynamicEngine.h`, `MdeDynamicEngine.mm` (using `std::atomic<uint64_t>` + `mde_engine_handle_*`), and `MdeDynamicEngine.swift`**

- [ ] **Step 4: Compile & `codesign` Swift test binary with `swiftc` + `clang++`, execute it over all 12 golden vectors, and verify `./harness/verify-fast.sh` stays green**

Expected: Swift E2E binary exits `0` with `vectors_run=12`, zero leaks, zero `NSException`.

- [ ] **Step 5: Commit**

```bash
git add platforms/ios/ tests/facades/ios_swift_test_support.mm tests/facades/ios_swift_facade_main.swift
git commit -m "feat(ios): 补齐 ObjC 与 Swift 宿主门面及端到端黄金向量测试"
```

---

### Task 4: Layer 3 Host-Facade Referee Slot (`slot_04_host_facades.py`) & Paired Selftest

**Depends on:** `Task 1`, `Task 2`, `Task 3` *(Requires Human Checkpoint #1 approval granting `MDE_ALLOW_PROTECTED_EDIT=1`)*

**Files:**
- Create: `harness/slots/slot_04_host_facades.py`
- Create: `harness/selftest/test_slot_host_facades.py`

**Interfaces:**
- Consumes: Layer 1 `harness/kernel/contracts.py` (`ChangeContext`, `ProbeResult`, `SlotManifest`, `TargetResult`), `platforms/**`, `adapters/**`, `tests/facades/**`.
- Produces: Auto-discovered fast-lane `slot_04_host_facades` + paired referee selftest `test_slot_host_facades.py`.

- [ ] **Step 1: Write `harness/selftest/test_slot_host_facades.py`**

Test: (a) manifest (`slot_04_host_facades`, `lane="gate"`, `budget_ms=10000`) & `probe_environment()` (`swiftc`, `javac >= 8`, `java`); (b) clean repo passes all 3 facade targets (`facade_android_jni_parity`, `facade_ios_swift_e2e`, `facade_harmony_napi_parity`) and warm cached run `< 200ms`; (c) negative fault-injection in temp repo copy for all 3 platforms: renaming/adding/wrong-typing a Java `native` method fails `facade_android_jni_parity` with `fix_hint`, breaking an ObjC/Swift signature fails `facade_ios_swift_e2e` with `fix_hint`, and breaking an `Index.d.ts` export or `.ets` call arity fails `facade_harmony_napi_parity` with `fix_hint`.

- [ ] **Step 2: Run `python3 -m unittest harness.selftest.test_slot_host_facades` to confirm RED**

- [ ] **Step 3: Implement `harness/slots/slot_04_host_facades.py` (zero edits to `harness/kernel/` or `spec/kernel.lock`)**

- [ ] **Step 4: Run full verification loop**

Run:
```bash
./harness/doctor.sh
./harness/verify-fast.sh
./harness/verify-harness.sh
MDE_ALLOW_PROTECTED_EDIT=1 ./harness/verify-gate.sh --base main
./harness/calibrate.sh slo
```
Expected: `doctor` PASS (now includes `swiftc`/`javac`/`java`), `verify-fast` warm `<= 2.0s` (`skipped=0`), `verify-harness` PASS (`skipped=0`), `verify-gate` PASS (`skipped=0`), `calibrate slo` PASS (`breaches=0`).

- [ ] **Step 5: Commit**

```bash
git add harness/slots/slot_04_host_facades.py harness/selftest/test_slot_host_facades.py
git commit -m "feat(harness): 新增三端宿主门面签名对齐与执行验证插槽"
```

---

## Independent Plan Review Record (Stage ①)

- **Reviewer**: `pi-worker heavy` (`Kimi-K3.1-Pro`, `readOnly: true`, task `a632cc4a-a19e-4a00-9cd0-1cdae06e169a`)
- **Findings Applied (3 Critical + 4 Suggestion + 3 Minor — 0 Unresolved)**:
  1. Moved `slot_04_host_facades.py` from `lane="fast"` (`budget_ms=6000`) to `lane="gate"` (`budget_ms=10000`), avoiding `fast lane budget_ms sum 16000 > 10000` (`harness/verify_harness.py:53,220-221`) with zero edits to existing fast slots.
  2. Added bidirectional `Java_mde_*` symbol-set equality check alongside `javac -h` + `clang++ -fsyntax-only` so renamed/added/removed Java `native` methods are always caught.
  3. Clarified HarmonyOS parity: C++ checks export name/callback binding (`mde_harmony_module.cpp` ↔ `Index.d.ts`), while `Index.d.ts` ↔ `MdeDynamicEngine.ets` checks `(min_arity, max_arity)` (e.g. `invokeSync`: `2..3`) and `harmony_module_test.cpp` tests native 2-arg/3-arg behavior.
  4. Pinned `-d <build>/classes`, `-I <repo_root>`, two-stage `clang++` (`-DMDE_TEST_ALLOC_COUNTERS=1 -fsanitize=address`) + `swiftc` (`-lc++ -framework Foundation`) build flags, full stamp hash closure (`tests/shims/sysroot/jni.h`, `vendor/**`, `slot_04_host_facades.py`), iOS negative fault-injection test, unified `< 200ms` warm budget, `javac >= 8` probe, and parallel Task 1–3 wording.
