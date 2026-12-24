# Legacy Dynamic Engine (`mde`) — Phase 2D Tri-Platform Facade Parity & Real Mobile SDK Packaging Specification

**Date:** 2026-12-23  
**Project:** `compat` (`mde`)  
**Phase:** Phase 2D — Tri-Platform Host Facade Parity for Phase 2C-1 APIs & Real Cross-Compiled SDK Packaging (iOS XCFramework, Android NDK `libmde_android.so`, HarmonyOS Native `libmdenative.so` / HAR Layout)  
**Baseline:** `main` @ `8f3ec33` (milestone tag `mde-phase2c1`)

---

## 1. Goal & Architectural Invariants

Phase 2D bridges the verified Phase 2C-1 C99 engine core to production mobile host apps across all three target platforms (**iOS**, **Android**, **HarmonyOS**):
1. Exposing Phase 2C-1 production runtime capabilities (`lastFallbackReason`, `triggerBackgroundRefresh`, and the 6 engine config options) consistently across the iOS ObjC/Swift, Android JNI/Java, and HarmonyOS NAPI/ArkTS facades.
2. Delivering real, reproducible, cross-compiled native SDK packages (`MDE_WITH_BUILTIN_QUICKJS=OFF` by default with **0 QuickJS symbols**, optional `--with-quickjs` for test builds) verified directly against the real iOS Xcode SDK, Android NDK, and HarmonyOS Native SDK toolchains.

### Non-Negotiable Architectural Invariants

1. **Zero Referee / Protected-Zone Churn**:
   - `harness/**`, `spec/**`, and `spec/vectors/**` remain 100% untouched (`0` bytes changed; `verify-gate.sh --base main --no-selftest` passes WITHOUT `MDE_ALLOW_PROTECTED_EDIT`).
2. **Stateless Adapter Hard Rules (`spec/architecture.json`, `harness/rules/*.yml`)**:
   - Every file under `adapters/**` MUST stay `<= 200` LOC, zero `std::mutex`/`std::thread`, zero `#include "core/..."`, zero raw `mde_engine_t*` pointers or non-handle `mde_engine_*` calls, zero JNI `NewStringUTF`/`GetStringUTFChars`.
3. **Production Default `MDE_WITH_BUILTIN_QUICKJS=OFF` & Zero Silent Fallback**:
   - All three real mobile SDK packaging scripts default to `MDE_WITH_BUILTIN_QUICKJS=OFF` and verify via toolchain `nm`/`llvm-nm` that **0 `JS_*`/`_JS_*` symbols** are linked into the production binary.
   - All facade methods propagate explicit status codes and human-readable `lastFallbackReason` strings to the host layer without silent internal fallback.
4. **Host Facade Gate Contracts (`harness/slots/slot_04_host_facades.py`)**:
   - `platforms/ios/src/MdeDynamicEngine.mm` MUST always use `NSJSONReadingAllowFragments` (never `options:0`).
   - `platforms/harmony/ets/MdeDynamicEngine.ets` MUST retain `native.invokeSync(this.handle, requestJson);`.
   - `tests/facades/ios_swift_facade_main.swift` MUST keep `[MDE_VECTOR_FILE] spec/vectors/phase2a_engine_vectors.json` with `vectors_run == 12` (all Phase 2D assertions added via `checks.check(...)` without incrementing `vectors_run`).
   - `adapters/harmony/mde_harmony_module.cpp` export descriptors MUST match `platforms/harmony/types/libmdenative/Index.d.ts` name-for-name and arity-for-arity.
   - `adapters/android/*.cpp` JNI signatures MUST match `javac -h` output for `platforms/android/java/mde/NativeEngine.java` and compile under `javac -Werror` (JDK 8 compatible).
5. **Clean-Room Firewall**:
   - Zero legacy internal product/engine terms anywhere in code, packaging manifests, scripts, tests, or docs.

---

## 2. Functional & Packaging Requirements

### 2.1 Tri-Platform Facade Parity for Phase 2C-1 Capabilities

All three platforms expose the exact same Phase 2C-1 capability surface over `uint64_t` handles:

| Capability | C99 Core API / Config Key | iOS (ObjC / Swift) | Android (JNI / Java) | HarmonyOS (NAPI / ArkTS) |
| --- | --- | --- | --- | --- |
| Fallback reason string | `mde_engine_handle_last_fallback_reason` | `mde_ios_handle_last_fallback_reason` → `-[MdeDynamicEngine lastFallbackReason]` / `engine.lastFallbackReason` | `NativeEngine.lastFallbackReason(long)` → `engine.lastFallbackReason()` | `lastFallbackReason(handle): MdeInvokeResult` → `engine.lastFallbackReason()` |
| Background catalog refresh | `mde_engine_handle_trigger_background_refresh` | `mde_ios_handle_trigger_background_refresh` → `-[MdeDynamicEngine triggerBackgroundRefresh:error:]` / `engine.triggerBackgroundRefresh(force:)` | `NativeEngine.triggerBackgroundRefresh(long, boolean)` → `engine.triggerBackgroundRefresh(boolean)` | `triggerBackgroundRefresh(handle, force: number): number` → `engine.triggerBackgroundRefresh(force?)` |
| Phase 2C-1 config keys | Snake-case JSON keys (`compat_bundle_shim`, `verify_artifact_md5`, `max_concurrent_downloads`, `artifact_download_timeout_ms`, `artifact_max_retries`, `catalog_refresh_min_interval_ms`) | Passed verbatim via `initWithConfig:(NSDictionary*)` (JSON serialized with snake_case keys) | Passed verbatim via `new MdeDynamicEngine(String configJson)` (snake_case JSON keys) | Passed verbatim via `new MdeDynamicEngine(configJson: string)` (snake_case JSON keys) |

- **Adapter LOC & Stub Discipline**:
  - `adapters/ios/mde_ios_handle_ffi.mm` (currently 142 LOC): +~20 LOC (well under 200).
  - `adapters/android/mde_android_handle_jni.cpp` (currently 121 LOC): add `lastFallbackReason` and `triggerBackgroundRefresh` here (not in `mde_android_pump_jni.cpp` 161 LOC); wrap any new helper in an anonymous namespace because `slot_04` concatenates adapter sources into one TU.
  - `adapters/harmony/mde_harmony_handle_napi.cpp` (currently 86 LOC) + `adapters/harmony/mde_harmony_module.cpp`: add `lastFallbackReason` (returning `MdeInvokeResult{status, response?}` matching existing `loadedVersion` convention) and `triggerBackgroundRefresh(handle, force: number)` (using `napi_get_value_int32` matching `pumpEnable`), plus `static napi_module` + `__attribute__((constructor))` calling `napi_module_register`.
  - Update `tests/shims/sysroot/napi/native_api.h` to declare `napi_module`, `napi_addon_register_func`, `NAPI_MODULE_VERSION`, and `napi_module_register` so host `verify-fast.sh` tests compile cleanly alongside real OpenHarmony SDK builds.
- **Portable Floating-Point JSON Fallback (`vendor/third_party/mini_json.hpp`)**:
  - Real OpenHarmony libc++ 15004 and Xcode iOS SDK (`-mios-version-min=15.0`) do not expose floating-point `std::from_chars`/`std::to_chars`.
  - Add a clean portable fallback in `vendor/third_party/mini_json.hpp` (enabled automatically when `MDE_MINI_JSON_NO_FLOAT_CHARCONV=1` or on OHOS / iOS `< 26.0`): parse via `std::strtod` + `endptr` + `ERANGE` + `std::isfinite`, serialize via shortest-round-trip `%.*g` (`p = 1..17` verified by `strtod` round-trip) matching `std::to_chars(general, 17)`. Verify on host with `-DMDE_MINI_JSON_NO_FLOAT_CHARCONV=1` that all golden vectors match byte-for-byte.

### 2.2 iOS Deliverable Package (`MdeDynamicEngine.xcframework` + CocoaPods + SwiftPM)

1. **Manifests**:
   - `platforms/ios/MdeDynamicEngine.podspec` (clean-room podspec pointing to `include/mde/mde_c_api.h`, `core/src/*.cpp`, `adapters/ios/*.{h,mm}`, `platforms/ios/{include,src,swift}/*`, iOS deployment target `15.0` matching `spec/dependencies.json`, C++20, ARC, `MDE_WITH_BUILTIN_QUICKJS=0` default).
2. **Cross-Compile Packaging Script (`packaging/build-ios-xcframework.sh`)**:
   - Compiles `core/src/*.cpp` + `adapters/ios/*.mm` + `platforms/ios/src/MdeDynamicEngine.mm` (with `-Iplatforms/ios/include`) into two real static libraries using `xcrun --sdk iphoneos` (`arm64`, `-mios-version-min=15.0`) and `xcrun --sdk iphonesimulator` (`arm64`, `-mios-simulator-version-min=15.0`), with `-DMDE_WITH_BUILTIN_QUICKJS=0` by default (optional `--with-quickjs` flag).
   - Packs `MdeDynamicEngine.xcframework` via `xcodebuild -create-xcframework` with public headers (`mde_c_api.h`, `MdeDynamicEngine.h`) and `module.modulemap`.
   - Verifies:
     - Both slices present (`ios-arm64`, `ios-arm64-simulator`), `lipo -info` confirms `arm64`,
     - `nm -gU` on the static libraries (`.a`) confirms `0` `JS_*`/`_JS_*` symbols when `QUICKJS=OFF` and confirms required C99 ABI symbols (`_mde_abi_version`, `_mde_engine_handle_create_json`, `_mde_engine_handle_last_fallback_reason`, `_mde_engine_handle_trigger_background_refresh`) are present,
     - Clean output under `--out <dir>` (default `/tmp/mde-dist/ios`, never dirtying repo working tree).

### 2.3 Android NDK Deliverable Package (`libmde_android.so` + Gradle/CMake Layout)

1. **Build & Packaging Files**:
   - `platforms/android/CMakeLists.txt`: standalone Android NDK CMake project building `SHARED` library `mde_android` (`libmde_android.so`) from `core/src/*.cpp` + `adapters/android/*.cpp`, with `option(MDE_WITH_BUILTIN_QUICKJS "..." OFF)`, C++20, `-fvisibility=hidden`, `-Wl,--exclude-libs,ALL` (preventing `c++_static` `_Z*` symbol leakage into host apps), JNI exports preserved via `JNIEXPORT`, linked with `log`.
   - `platforms/android/build.gradle` (with `sourceSets.main.java.srcDirs = ['java']`, AGP 8 `namespace 'mde'`) & `platforms/android/src/main/AndroidManifest.xml` (no deprecated `package=` attribute).
2. **Cross-Compile Packaging Script (`packaging/build-android-ndk.sh`)**:
   - Auto-discovers a **valid** Android NDK (`$ANDROID_NDK_HOME` → newest `$ANDROID_HOME/ndk/*` → `~/Library/Android/sdk/ndk/*` that contains BOTH `source.properties` and `build/cmake/android.toolchain.cmake`, skipping broken/empty directories).
   - Runs real CMake + Ninja cross-compilation using `android.toolchain.cmake` for `arm64-v8a` (default; optional `--abis "arm64-v8a;armeabi-v7a"`), `ANDROID_PLATFORM=android-24`, `-DMDE_WITH_BUILTIN_QUICKJS=OFF`.
   - Verifies via NDK `llvm-readelf` / `llvm-nm`:
     - Output `libmde_android.so` is valid `AArch64` ELF shared object,
     - Dynamic symbol table exports `Java_mde_NativeEngine_createEngineHandle`, `Java_mde_NativeEngine_lastFallbackReason`, `Java_mde_NativeEngine_triggerBackgroundRefresh`,
     - `0` `JS_*`/`_JS_*` symbols when `QUICKJS=OFF` AND `0` leaked `_Z*` C++ stdlib symbols (`-Wl,--exclude-libs,ALL`),
     - Also compiles `platforms/android/java/mde/*.java` into `mde-android-classes.jar` cleanly with `javac -Werror` (no `--release` flag for JDK 8 compatibility).

### 2.4 HarmonyOS Native Deliverable Package (`libmdenative.so` + HAR Layout)

1. **Build & Packaging Files**:
   - `platforms/harmony/oh-package.json5`, `platforms/harmony/build-profile.json5` (`compatibleSdkVersion: 12` matching `spec/dependencies.json`), `platforms/harmony/hvigorfile.ts`, `platforms/harmony/Index.ets`: clean HarmonyOS HAR library descriptor (`@mde/dynamic-engine`, exposing `ets/MdeDynamicEngine.ets` and `types/libmdenative/Index.d.ts`).
   - `platforms/harmony/src/main/cpp/CMakeLists.txt`: standalone HarmonyOS Native CMake project building `SHARED` library `mdenative` (`libmdenative.so`) from `core/src/*.cpp` + `adapters/harmony/*.cpp`, with `option(MDE_WITH_BUILTIN_QUICKJS "..." OFF)`, C++20, `-fvisibility=hidden`, `-Wl,--exclude-libs,ALL`, linked with `ace_napi.z`.
2. **Cross-Compile Packaging Script (`packaging/build-harmony-har.sh`)**:
   - Auto-discovers OpenHarmony/HarmonyOS Native SDK (`$OHOS_NATIVE_HOME` → `$DEVECO_SDK_HOME/sdk/default/openharmony/native` → `/Applications/DevEco-Studio.app/Contents/sdk/default/openharmony/native`).
   - Runs real CMake + Ninja cross-compilation using `ohos.toolchain.cmake` (`OHOS_ARCH=arm64-v8a`, `-DMDE_WITH_BUILTIN_QUICKJS=OFF`).
   - Verifies via HarmonyOS SDK `llvm-readelf` / `llvm-nm`:
     - Output `libmdenative.so` is valid `AArch64` ELF shared object,
     - Dynamic symbol table references `napi_module_register` and exports module init constructor,
     - `0` `JS_*`/`_JS_*` symbols when `QUICKJS=OFF`,
     - Stages a complete HAR directory layout (`oh-package.json5`, `build-profile.json5`, `Index.ets`, `ets/MdeDynamicEngine.ets`, `types/libmdenative/Index.d.ts`, `libs/arm64-v8a/libmdenative.so`) under `--out <dir>` (default `/tmp/mde-dist/harmony`).

---

## 3. Acceptance Criteria

1. `./harness/doctor.sh`: PASS `13/13`.
2. `./harness/verify-fast.sh`: PASS all targets (including updated `ios_engine_test`, `android_engine_test`, `harmony_engine_test`, `harmony_module_test`), `skipped=0`.
3. `./harness/verify-gate.sh --base main --no-selftest`: PASS all targets **WITHOUT `MDE_ALLOW_PROTECTED_EDIT`** (confirming `git diff --name-only main -- harness spec` is empty!), including all 3 facade gate targets (`facade_harmony_napi_parity`, `facade_android_jni_parity`, `facade_ios_swift_e2e`).
4. `./harness/verify-harness.sh`: PASS `89/89`, `skipped=0`.
5. All 3 real mobile SDK packaging scripts succeed end-to-end on this host (`--out /tmp/mde-dist/<platform>`, cleaned up after verification):
   - `./packaging/build-ios-xcframework.sh` → valid `MdeDynamicEngine.xcframework` (`ios-arm64` + `ios-arm64-simulator`, `0` `JS_*` symbols).
   - `./packaging/build-android-ndk.sh` → valid `arm64-v8a/libmde_android.so` + `mde-android-classes.jar` (`AArch64` ELF, JNI exports verified, `0` `JS_*` symbols).
   - `./packaging/build-harmony-har.sh` → valid `arm64-v8a/libmdenative.so` + staged HAR layout (`AArch64` ELF, NAPI register verified, `0` `JS_*` symbols).
6. Clean-room firewall: `DIFF_FIREWALL_OK`; all `adapters/** <= 200` LOC; all `core/src/** <= 1600` LOC.
