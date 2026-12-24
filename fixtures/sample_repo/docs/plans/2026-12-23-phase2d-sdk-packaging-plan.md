# Legacy Dynamic Engine (`mde`) — Phase 2D Implementation Plan

**Spec:** `docs/specs/2026-12-23-phase2d-sdk-packaging-spec.md`  
**Branch:** `feat/phase2d-sdk-packaging` (from `main` @ `8f3ec33`, tag `mde-phase2c1`)  
**Goal:** Achieve full tri-platform facade parity for Phase 2C-1 APIs and deliver verified, real cross-compiled SDK packages for iOS (`XCFramework`), Android NDK (`libmde_android.so`), and HarmonyOS Native (`libmdenative.so` + HAR layout) with zero edits to `harness/**` or `spec/**`.

---

## Task Breakdown & Parallelism Assessment

- **Parallelism**: Tasks 1–3 (iOS, Android, HarmonyOS facade parity + packaging) touch completely disjoint platform directories (`adapters/ios` + `platforms/ios` vs `adapters/android` + `platforms/android` vs `adapters/harmony` + `platforms/harmony`), while sharing zero core edits (only possible small header/warning fixes if real NDK/OHOS clang flags any `-Werror` issue in `core/src/`). Serial execution via `pi-worker default` is simple, fast, and guarantees each platform's real cross-compile + `verify-gate.sh` stays green at every commit.

---

### Task 0: Portable Floating-Point Fallback in `mini_json.hpp` (Cross-SDK Prerequisite)

**Files:**
- Modify: `vendor/third_party/mini_json.hpp`

**Implementation Details:**
1. Real OpenHarmony libc++ 15004 (`__OHOS__`) and Xcode iOS SDK (`-mios-version-min=15.0`) lack floating-point `std::from_chars`/`std::to_chars`.
2. Add a clean portable fallback guarded by `#if defined(MDE_MINI_JSON_NO_FLOAT_CHARCONV) || defined(__OHOS__) || (defined(__APPLE__) && defined(__ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__) && __ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__ < 260000)`:
   - Parsing: `std::strtod` on NUL-terminated token buffer + `endptr` check + `ERANGE` + `std::isfinite` (rejecting non-JSON hex/inf/nan).
   - Serialization: shortest-round-trip `%.*g` (`p = 1..17` verified by `std::strtod` round-trip equality) matching `std::to_chars(general, 17)` output.
3. Verify on macOS host by compiling and running all golden vectors with `-DMDE_MINI_JSON_NO_FLOAT_CHARCONV=1` (out-of-tree `/tmp` build) + normal `./harness/verify-fast.sh`.
4. Commit: `fix(core): 补齐mini_json浮点解析序列化跨端回退以兼容iOS与鸿蒙SDK`

---

### Task 1: iOS Phase 2C-1 Facade Parity & Real XCFramework Packaging

**Files:**
- Modify: `adapters/ios/mde_ios_handle_ffi.h`, `adapters/ios/mde_ios_handle_ffi.mm` (stay `<= 200` LOC)
- Modify: `platforms/ios/include/MdeDynamicEngine.h`, `platforms/ios/src/MdeDynamicEngine.mm`, `platforms/ios/swift/MdeDynamicEngine.swift` (do NOT add new `.swift`/`.mm` files because `slot_04` hardcodes the source list)
- Modify: `tests/adapters/ios_engine_test.mm`, `tests/facades/ios_swift_facade_main.swift` (keep `vectors_run == 12`!)
- Create: `platforms/ios/MdeDynamicEngine.podspec`, `packaging/build-ios-xcframework.sh`

**Implementation Details:**
1. Expose `mde_ios_handle_last_fallback_reason(uint64_t handle)` (returning `NSString*`) and `mde_ios_handle_trigger_background_refresh(uint64_t handle, BOOL force)` (returning `int32_t`) in `adapters/ios/mde_ios_handle_ffi.{h,mm}` (strictly handle-only, `<= 200` LOC).
2. Expose on `MdeDynamicEngine` (ObjC + Swift):
   - `lastFallbackReason` (`NSString*` / `String`) and `triggerBackgroundRefresh:(BOOL)force error:(NSError**)error` / `triggerBackgroundRefresh(force:) throws`.
   - Verify snake_case Phase 2C-1 config keys (`compat_bundle_shim`, `verify_artifact_md5`, `max_concurrent_downloads`, `artifact_download_timeout_ms`, `artifact_max_retries`, `catalog_refresh_min_interval_ms`) flow cleanly through existing `initWithConfig:(NSDictionary*)` (preserving `NSJSONReadingAllowFragments`).
3. Add assertions in `tests/adapters/ios_engine_test.mm` and `tests/facades/ios_swift_facade_main.swift` (via `checks.check(...)` without changing `vectors_run == 12`).
4. Author `platforms/ios/MdeDynamicEngine.podspec` (deployment target `15.0` matching `spec/dependencies.json`) and executable `packaging/build-ios-xcframework.sh`:
   - Compiles `iphoneos` (`arm64`, `-mios-version-min=15.0`) and `iphonesimulator` (`arm64`, `-mios-simulator-version-min=15.0`) static libs with `-Iplatforms/ios/include`, `-DMDE_WITH_BUILTIN_QUICKJS=0` default (`--with-quickjs` optional), packs `MdeDynamicEngine.xcframework` via `xcodebuild -create-xcframework` with headers + `module.modulemap`, verifies `lipo -info`, exported C99 `_mde_*` symbols on the `.a` slices, and `0` `JS_*`/`_JS_*` symbols via `nm -gU`.
5. **Verification**:
   - `./harness/verify-fast.sh` + `./harness/verify-gate.sh --base main --no-selftest` (`facade_ios_swift_e2e` PASS)
   - `./packaging/build-ios-xcframework.sh --out /tmp/mde-dist/ios` PASS (then clean `/tmp/mde-dist/ios`)
   - Commit: `feat(ios): 补齐2C-1门面能力并新增XCFramework交叉编译打包`

---

### Task 2: Android Phase 2C-1 Facade Parity & Real NDK Cross-Compile Packaging

**Files:**
- Modify: `adapters/android/mde_android_handle_jni.cpp` (currently 121 LOC; stay `<= 200` LOC, zero `NewStringUTF`/`GetStringUTFChars`, anonymous namespace for any new helper)
- Modify: `platforms/android/java/mde/NativeEngine.java`, `platforms/android/java/mde/MdeDynamicEngine.java`
- Modify: `tests/adapters/android_engine_test.cpp`, `tests/facades/AndroidFacadeTest.java`
- Create: `platforms/android/CMakeLists.txt`, `platforms/android/build.gradle`, `platforms/android/src/main/AndroidManifest.xml`, `packaging/build-android-ndk.sh`

**Implementation Details:**
1. Add native methods `lastFallbackReason(long handle)` (`String`) and `triggerBackgroundRefresh(long handle, boolean force)` (`int`) to `NativeEngine.java` (no underscores/overloads per `JNI_DECLARED_RE`) and matching JNI implementations in `adapters/android/mde_android_handle_jni.cpp` (using UTF-16 `NewString` helper, staying `<= 200` LOC).
2. Add `lastFallbackReason()` and `triggerBackgroundRefresh(boolean force)` on `MdeDynamicEngine`, and test snake_case Phase 2C-1 config keys passing through `new MdeDynamicEngine(String configJson)` in `AndroidFacadeTest.java`.
3. Update `tests/adapters/android_engine_test.cpp` and `tests/facades/AndroidFacadeTest.java` (verified by `javac -h` + `javac -Werror` in `slot_04`).
4. Author `platforms/android/CMakeLists.txt` (with `-Wl,--exclude-libs,ALL`), `platforms/android/build.gradle` (`sourceSets.main.java.srcDirs = ['java']`, AGP 8 `namespace 'mde'`), `platforms/android/src/main/AndroidManifest.xml` (no `package=` attribute), and executable `packaging/build-android-ndk.sh`:
   - Auto-discovers a valid Android NDK verifying BOTH `source.properties` and `build/cmake/android.toolchain.cmake` (skipping broken/empty NDK directories).
   - Cross-compiles real `libmde_android.so` for `arm64-v8a` (`ANDROID_PLATFORM=android-24`, `-DMDE_WITH_BUILTIN_QUICKJS=OFF`, C++20, `-fvisibility=hidden`, `-Wall -Wextra -Werror`, `-Wl,--exclude-libs,ALL`).
   - Verifies `AArch64` ELF header, exported `Java_mde_NativeEngine_createEngineHandle`, `Java_mde_NativeEngine_lastFallbackReason`, `Java_mde_NativeEngine_triggerBackgroundRefresh`, `0` `JS_*` symbols, `0` leaked `_Z*` symbols via NDK `llvm-readelf`/`llvm-nm`, and `javac -Werror` jar packaging (no `--release` flag for JDK 8).
5. **Verification**:
   - `./harness/verify-fast.sh` + `./harness/verify-gate.sh --base main --no-selftest` (`facade_android_jni_parity` PASS)
   - `./packaging/build-android-ndk.sh --out /tmp/mde-dist/android` PASS (then clean `/tmp/mde-dist/android`)
   - Commit: `feat(android): 补齐2C-1门面能力并新增NDK交叉编译打包`

---

### Task 3: HarmonyOS Phase 2C-1 Facade Parity & Real Native SDK HAR Packaging

**Files:**
- Modify: `adapters/harmony/mde_harmony_handle_napi.cpp`, `adapters/harmony/mde_harmony_module.cpp`, `adapters/harmony/mde_harmony_args.hpp` (only if needed; currently 157 LOC, stay `<= 200` LOC each)
- Modify: `tests/shims/sysroot/napi/native_api.h` (add `napi_module`, `napi_addon_register_func`, `NAPI_MODULE_VERSION`, `napi_module_register`)
- Modify: `platforms/harmony/types/libmdenative/Index.d.ts`, `platforms/harmony/ets/MdeDynamicEngine.ets` (MUST retain `native.invokeSync(this.handle, requestJson);`)
- Modify: `tests/adapters/harmony_engine_test.cpp`, `tests/adapters/harmony_module_test.cpp` (update expected export count from 27 to 29)
- Create: `platforms/harmony/oh-package.json5`, `platforms/harmony/build-profile.json5`, `platforms/harmony/hvigorfile.ts`, `platforms/harmony/Index.ets`, `platforms/harmony/src/main/cpp/CMakeLists.txt`, `packaging/build-harmony-har.sh`

**Implementation Details:**
1. Add NAPI exports `lastFallbackReason(handle: number): MdeInvokeResult` (matching existing `loadedVersion` convention so stale handle returns `INVALID_ARG`) and `triggerBackgroundRefresh(handle: number, force: number): number` (using `napi_get_value_int32` matching `pumpEnable`) in `adapters/harmony/mde_harmony_handle_napi.cpp`.
2. Register both in `adapters/harmony/mde_harmony_module.cpp` AND add `static napi_module` (`nm_modname = "mdenative"`, `nm_register_func = Init`) + `extern "C" __attribute__((constructor))` calling `napi_module_register(&g_module)`. Update `tests/shims/sysroot/napi/native_api.h` and `tests/adapters/harmony_module_test.cpp` (`props.size() == 29`).
3. Declare matching signatures in `platforms/harmony/types/libmdenative/Index.d.ts` (avoid nested parentheses per `DTS_FUNCTION_RE`) and expose `lastFallbackReason(): string` + `triggerBackgroundRefresh(force?: boolean): void` in `platforms/harmony/ets/MdeDynamicEngine.ets` (avoiding any raw `mde_engine_` identifier per `no-adapter-raw-engine`).
4. Author `platforms/harmony/oh-package.json5`, `platforms/harmony/build-profile.json5` (`compatibleSdkVersion: 12`), `platforms/harmony/hvigorfile.ts`, `platforms/harmony/Index.ets`, `platforms/harmony/src/main/cpp/CMakeLists.txt` (with `-Wl,--exclude-libs,ALL`), and executable `packaging/build-harmony-har.sh`:
   - Cross-compiles real `libmdenative.so` for `arm64-v8a` via OpenHarmony/HarmonyOS Native SDK `ohos.toolchain.cmake` (`-DMDE_WITH_BUILTIN_QUICKJS=OFF`, C++20, `-fvisibility=hidden`, `-Wall -Wextra -Werror`, linking `ace_napi.z`).
   - Verifies `AArch64` ELF header, `napi_module_register` dynamic reference, `0` `JS_*` symbols via HarmonyOS `llvm-readelf`/`llvm-nm`, and stages the complete HAR directory layout (`libs/arm64-v8a/libmdenative.so`, `oh-package.json5`, `build-profile.json5`, `Index.ets`, `ets/MdeDynamicEngine.ets`, `types/libmdenative/Index.d.ts`).
5. **Verification**:
   - `./harness/verify-fast.sh` + `./harness/verify-gate.sh --base main --no-selftest` (`facade_harmony_napi_parity` PASS)
   - `./packaging/build-harmony-har.sh --out /tmp/mde-dist/harmony` PASS (then clean `/tmp/mde-dist/harmony`)
   - Commit: `feat(harmony): 补齐2C-1门面能力并新增鸿蒙原生SDK交叉编译打包`

---

### Task 4: Unified Tri-Platform Packaging Runner & Release Verification

**Files:**
- Create: `packaging/build-all.sh`
- Create: `docs/packaging/tri-platform-sdk-guide.md`

**Implementation Details:**
1. Create `packaging/build-all.sh` invoking all three packaging scripts (`build-ios-xcframework.sh`, `build-android-ndk.sh`, `build-harmony-har.sh`) into a unified `--out` directory (default `/tmp/mde-dist`) and printing a compact verification summary (artifact sizes, target architectures, `JS_*` symbol counts = 0).
2. Create concise clean-room integration guide `docs/packaging/tri-platform-sdk-guide.md` documenting how iOS, Android, and HarmonyOS host apps build, link, and inject their production JS runtime into `mde`.
3. **Final Verification Matrix**:
   - `./harness/doctor.sh` (PASS 13/13)
   - `./harness/verify-fast.sh` (PASS all targets, skipped=0)
   - `./harness/verify-gate.sh --base main --no-selftest` (PASS all targets **WITHOUT `MDE_ALLOW_PROTECTED_EDIT`**)
   - `./packaging/build-all.sh --out /tmp/mde-dist-verify` (all 3 platforms PASS, `0` `JS_*` symbols, then remove `/tmp/mde-dist-verify`)
   - `./harness/verify-harness.sh` (PASS 89/89, skipped=0)
   - Clean-room firewall check (`DIFF_FIREWALL_OK`) + `git diff --name-only main -- harness spec` empty
   - Commit: `docs(packaging): 新增三端统一打包脚本与接入指南`

---

## Review Focus Checklist (For Stage ① Plan Reviewer)

1. Verify every `adapters/**` file stays `<= 200` LOC and satisfies `no-adapter-raw-engine`, `no-adapter-concurrency`, `no-jni-modified-utf8`, and `slot_04_host_facades.py` parity checks.
2. Verify real Android NDK `<jni.h>` (`jint`, `jlong`, `jboolean`, `JNIEXPORT`, `JNICALL`) and real OpenHarmony `<napi/native_api.h>` (`napi_module_register`, `napi_property_descriptor`, `NAPI_AUTO_LENGTH`) compatibility with existing `adapters/android/*.cpp` and `adapters/harmony/*.cpp` (check if any stub-only types/macros exist!).
3. Verify `platforms/ios/src/MdeDynamicEngine.mm` compiles cleanly against real `iphoneos` / `iphonesimulator` SDKs (e.g., Foundation-only vs macOS AppKit headers, ARC, ObjC++ `-std=c++20`, `MDE_WITH_BUILTIN_QUICKJS=0`).
4. Verify zero edits to `harness/**`, `spec/**`, `spec/vectors/**`, and zero conflicts between new `platforms/android/CMakeLists.txt` / `platforms/harmony/src/main/cpp/CMakeLists.txt` and root `CMakeLists.txt` / `slot_02` / `slot_03` / `slot_04`.
