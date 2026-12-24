# Legacy Dynamic Engine (`mde`) — Phase 2A-2 Tri-Platform Host Language Facades & Signature Alignment Specification

**Date:** 2026-12-22  
**Project:** `compat` (`mde`)  
**Phase:** Phase 2A-2 — Upper Host-Language Facades (iOS ObjC/Swift, Android Java, HarmonyOS ArkTS) & Layer 3 Cross-Language Parity Slot  
**Baseline:** `main` @ `9128b98` (`mde-phase2a1` + Mode B CMake object-lib calibration)

---

## 1. Goal & Architectural Boundary

Phase 2A-1 delivered the C++20 Actor engine, pure C99 ABI (`include/mde/mde_c_api.h`), and stateless native FFI glue (`adapters/{ios,android,harmony}/`). Phase 2A-2 closes the remaining gap between native FFI and upper application code by adding:

1. **Idiomatic Upper Host-Language Facades** under the writable `platforms/` directory:
   - **iOS (`platforms/ios/`)**: Pure Objective-C public header (`MdeDynamicEngine.h`), Objective-C++ wrapper (`MdeDynamicEngine.mm`) backed by core-managed `uint64_t` handles (`mde_engine_handle_*`), and idiomatic Swift 6 wrapper (`MdeDynamicEngine.swift`), verified end-to-end by a real `swiftc` native executable replaying all **12** `spec/vectors/phase2a_engine_vectors.json` vectors.
   - **Android (`platforms/android/`)**: Java JNI declaration classes (`mde.NativeBridge`, `mde.NativeEngine`), idiomatic `AutoCloseable` facade (`mde.MdeDynamicEngine`, `mde.MdeException`), mechanically verified by `javac -Werror -h` + `clang++ -fsyntax-only` JNI header-to-adapter signature proof and real JVM `java -ea` facade contract tests.
   - **HarmonyOS (`platforms/harmony/` + `adapters/harmony/mde_harmony_module.cpp`)**: Stateless NAPI module export registration (`mde_napi_register_exports` via `napi_define_properties`), ambient TypeScript/ArkTS declarations (`Index.d.ts`), and ArkTS class facade (`MdeDynamicEngine.ets`), mechanically verified by both a C++ NAPI module export test (`harmony_module_test.cpp`) and a deterministic 3-way `mde_harmony_module.cpp` ↔ `Index.d.ts` ↔ `MdeDynamicEngine.ets` symbol & arity parity check.
2. **Layer 3 Referee Slot (`harness/slots/slot_04_host_facades.py` + `harness/selftest/test_slot_host_facades.py`)**:
   - Gate-lane slot (`lane="gate"`, `budget_ms=10000`, fits within `max_gate_slots=6` without exceeding the `10000ms` fast-lane budget sum cap, with zero edits to Layer 1 `harness/kernel/`, `spec/kernel.lock`, or existing `slot_01..03`).
   - Uses content-hash stamp caching under `.harness/build/<worktree>/facades/stamp.json` (hashing `platforms/**`, `adapters/**`, `include/mde/**`, `core/src/**`, `vendor/**`, `tests/shims/sysroot/jni.h`, `tests/facades/**`, `spec/vectors/phase2a_engine_vectors.json`, and `harness/slots/slot_04_host_facades.py` itself) so unchanged warm runs finish in `< 200ms`, while any change or `no_cache=True` re-runs all three host-language checks.

---

## 2. Per-Platform Facade Contracts

### 2.1 iOS (Objective-C + Swift 6)

- **`platforms/ios/include/MdeDynamicEngine.h`**:
  - Pure Objective-C (`#import <Foundation/Foundation.h>`, `NS_ASSUME_NONNULL_BEGIN`, zero C++ symbols so Swift imports it directly via `-import-objc-header`).
  - Exports `extern NSErrorDomain const MdeErrorDomain;` (`@"com.mde.engine"`).
  - `@interface MdeDynamicEngine : NSObject`:
    - `- (nullable instancetype)initWithConfig:(NSDictionary<NSString*, id>*)config error:(NSError* _Nullable * _Nullable)error NS_DESIGNATED_INITIALIZER;`
    - `@property (nonatomic, readonly, getter=isReady) BOOL ready;`
    - `@property (nonatomic, readonly, getter=isClosed) BOOL closed;`
    - `@property (nonatomic, readonly) uint64_t rawHandle;` *(for test-only mock host port attachment)*
    - `- (BOOL)hasAbility:(NSString*)ability;`
    - `- (BOOL)applyCatalogJson:(NSString*)catalogJson error:(NSError* _Nullable * _Nullable)error;`
    - `- (BOOL)clearCatalogWithError:(NSError* _Nullable * _Nullable)error;`
    - `- (nullable NSDictionary<NSString*, id>*)invokeSync:(NSDictionary<NSString*, id>*)request timeoutMs:(uint32_t)timeoutMs error:(NSError* _Nullable * _Nullable)error;`
    - `- (void)close;` *(idempotent, thread-safe, also invoked in `-dealloc`)*
- **`platforms/ios/src/MdeDynamicEngine.mm`**:
  - Uses core-managed `uint64_t` handles (`mde_engine_handle_create_json`, `mde_engine_handle_try_destroy`, `mde_engine_handle_apply_catalog_json`, `mde_engine_handle_clear_catalog`, `mde_engine_handle_is_ready`, `mde_engine_handle_has_ability`, `mde_engine_handle_invoke_sync`) stored in `std::atomic<uint64_t>` so concurrent `-invokeSync:` and `-close` enjoy the exact same ref-counted UAF safety as Android and HarmonyOS.
  - Validates `config` and `request` with `[NSJSONSerialization isValidJSONObject:]` before serializing (never throws `NSException`), normalizes parsed response payloads to `NSDictionary*` (`nil`/`NSNull` → `{}`, scalar/array → `@{@"value": obj}`), and maps non-`MDE_OK` statuses to `NSError(domain: MdeErrorDomain, code: status)`.
- **`platforms/ios/swift/MdeDynamicEngine.swift`**:
  - `public struct MdeEngineError: Error, Equatable { public let code: Int32; public let message: String }`
  - `public final class DynamicEngine` wrapping `MdeDynamicEngine` with `init(config: [String: Any]) throws`, `var isReady: Bool`, `var isClosed: Bool`, `var rawHandle: UInt64`, `func hasAbility(_ name: String) -> Bool`, `func applyCatalog(json: String) throws`, `func clearCatalog() throws`, `func invokeSync(request: [String: Any], timeoutMs: UInt32 = 500) throws -> [String: Any]`, `func close()`, `deinit { close() }`.
- **Verification (Two-Stage Native Compile + Swift Link)**:
  - Stage 1: compile `core/src/*.cpp` with `clang++ -std=c++20 -DMDE_TEST_ALLOC_COUNTERS=1 -fsanitize=address -I include -I vendor/third_party -I harness/include -c`, and compile `adapters/ios/*.mm`, `platforms/ios/src/MdeDynamicEngine.mm`, `tests/facades/ios_swift_test_support.mm` with the same flags plus `-ObjC++ -fobjc-arc -I platforms/ios/include`.
  - Stage 2: compile & link `platforms/ios/swift/MdeDynamicEngine.swift` + `tests/facades/ios_swift_facade_main.swift` + all Stage 1 `.o` objects via `swiftc -import-objc-header platforms/ios/include/MdeDynamicEngine.h -sanitize=address -lc++ -framework Foundation`, ad-hoc `codesign --force --sign -`, and execute over all **12** `spec/vectors/phase2a_engine_vectors.json` vectors + idempotent `close()` / non-serializable input / closed-engine error checks.

### 2.2 Android (Java + `javac -h` JNI Signature Proof)

- **`platforms/android/java/mde/NativeBridge.java`**:
  - `package mde; public final class NativeBridge { public static native String envelopeEcho(String requestJson, int[] outStatus); }`
- **`platforms/android/java/mde/NativeEngine.java`**:
  - `package mde; public final class NativeEngine` declaring exact `static native` methods matching `adapters/android/mde_android_engine_jni.cpp`:
    - `public static native long create(String configJson);`
    - `public static native void destroy(long handle);`
    - `public static native int applyCatalogJson(long handle, String catalogJson);`
    - `public static native int clearCatalog(long handle);`
    - `public static native boolean isReady(long handle);`
    - `public static native boolean hasAbility(long handle, String ability);`
    - `public static native String invokeSync(long handle, String requestJson, int timeoutMs, int[] outStatus);`
- **`platforms/android/java/mde/MdeException.java`** & **`platforms/android/java/mde/MdeDynamicEngine.java`**:
  - `MdeDynamicEngine implements AutoCloseable` with an injectable package-private/public `Backend` interface (defaulting to `NativeEngine` static calls) so pure-JVM tests run without loading an ASan `.dylib` into non-ASan `java`.
  - Uses `AtomicLong` handle management, idempotent `close()`, null/closed checks throwing `MdeException(code, message)`, and `invokeSync(String requestJson, int timeoutMs)`.
- **Verification**:
  1. `javac -Werror -d <build>/classes -h <build>/jni_headers` compiles all Java sources + `tests/facades/AndroidFacadeTest.java` and generates authoritative `mde_NativeBridge.h` & `mde_NativeEngine.h`.
  2. **Bidirectional JNI Symbol-Set Equality**: extract every `Java_mde_*` declaration from `<build>/jni_headers/*.h` and every `Java_mde_*` definition from `adapters/android/*.cpp`, asserting exact set equality (catches renamed, added, or removed `native` methods).
  3. **C++ Signature Type Proof**: `clang++ -std=c++20 -Wall -Wextra -Werror -fsyntax-only -I <repo_root> -I tests/shims/sysroot -I include -I <build>/jni_headers` compiles a generated verification TU under `.harness/build/<worktree>/facades/` that `#include`s `mde_NativeBridge.h`, `mde_NativeEngine.h`, `adapters/android/mde_android_jni.cpp`, and `adapters/android/mde_android_engine_jni.cpp` — any parameter/return type mismatch fails compilation immediately.
  4. `java -ea -cp <build>/classes AndroidFacadeTest` runs pure-Java facade contract & lifecycle tests.

### 2.3 HarmonyOS (NAPI Module Registration + `Index.d.ts` + `MdeDynamicEngine.ets`)

- **`tests/shims/sysroot/napi/native_api.h`**:
  - Add standard N-API module registration primitives: `napi_callback`, `napi_property_attributes` (`napi_default = 0`), `napi_property_descriptor`, and `napi_define_properties(napi_env, napi_value, size_t, const napi_property_descriptor*)` (storing callable function pointers on `napi_value__::Kind::Function` so tests can invoke exported properties by name!).
- **`adapters/harmony/mde_harmony_module.cpp`** (`<= 90` LOC, stateless):
  - `extern "C" napi_status mde_napi_register_exports(napi_env env, napi_value exports);` registering the exact 8 exported NAPI functions via `napi_define_properties`:
    1. `envelopeEcho` → `mde_napi_envelope_echo_cb`
    2. `createEngine` → `mde_napi_engine_create`
    3. `destroyEngine` → `mde_napi_engine_destroy`
    4. `applyCatalogJson` → `mde_napi_engine_apply_catalog_json`
    5. `clearCatalog` → `mde_napi_engine_clear_catalog`
    6. `isReady` → `mde_napi_engine_is_ready`
    7. `hasAbility` → `mde_napi_engine_has_ability`
    8. `invokeSync` → `mde_napi_engine_invoke_sync`
- **`tests/adapters/harmony_module_test.cpp`**:
  - Auto-discovered by `CMakeLists.txt` (becomes target #14 in `verify-fast.sh`!). Registers exports onto a fresh NAPI `exports` object via `mde_napi_register_exports`, looks up every function by JS property name, and replays all **12** `spec/vectors/phase2a_engine_vectors.json` vectors + `envelopeEcho` with zero open scopes and zero leaks.
- **`platforms/harmony/types/libmdenative/Index.d.ts`**:
  - Declares `export interface MdeInvokeResult { status: number; response?: string; }` and the exact 8 `export function` signatures with matching parameter counts.
- **`platforms/harmony/ets/MdeDynamicEngine.ets`**:
  - ArkTS facade class importing the 8 exports from `'libmdenative.so'`, managing numeric `handle: number`, idempotent `close()`, closed-handle guards, and typed `invokeSync(requestJson: string, timeoutMs?: number): MdeInvokeResult`.

---

## 3. Layer 3 Referee Slot (`harness/slots/slot_04_host_facades.py`)

- **Lane & Budget**: `MANIFEST = SlotManifest(slot_id="slot_04_host_facades", lane="gate", budget_ms=10000, description=...)`.
- **Environment Probes (`probe_environment`)**: Checks `swiftc`, `javac` (`>= 8` so `-h` is supported), and `java` on `PATH` (actionable `fix_cmd` if missing or too old).
- **Content-Hash Caching**: Computes SHA-256 (including relative paths and file boundaries) over `platforms/**`, `adapters/**`, `include/mde/**`, `core/src/**`, `vendor/**`, `tests/shims/sysroot/jni.h`, `tests/facades/**`, `spec/vectors/phase2a_engine_vectors.json`, and `harness/slots/slot_04_host_facades.py`. When unchanged and `no_cache=False`, returns cached `TargetResult`s in `< 200ms`.
- **Three Verification Targets**:
  1. `facade_android_jni_parity`: `javac -Werror -d ... -h ...` + bidirectional `Java_mde_*` symbol-set equality + `clang++ -fsyntax-only` JNI header type proof + `java -ea AndroidFacadeTest`.
  2. `facade_ios_swift_e2e`: two-stage `clang++` + `swiftc` + `codesign` + execute `ios_swift_facade_main` over all 12 `phase2a_engine_vectors.json` vectors.
  3. `facade_harmony_napi_parity`: deterministic parser verifying `adapters/harmony/mde_harmony_module.cpp` descriptor export names == `platforms/harmony/types/libmdenative/Index.d.ts` `export function` names, and every `native.<fn>(...)` call site in `platforms/harmony/ets/MdeDynamicEngine.ets` matches the `(min_arity, max_arity)` range declared in `Index.d.ts` (e.g. `invokeSync`: `2..3`, while native 2-arg and 3-arg runtime behavior is tested in `harmony_module_test.cpp`).
- **Zero Kernel Edits**: `harness/kernel/*.py` and `spec/kernel.lock` remain 100% untouched.
