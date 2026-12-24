# Legacy Dynamic Engine (`mde`) — Phase 4 Implementation Plan

**Goal:** Implement the 1:1 drop-in `compat` compatibility layer (15 C++ public headers + `LegacyRuntimePort` with legacy JS bundle dual-contract shim + iOS/Android/HarmonyOS drop-in packages), validate via a standalone compatibility compile/test smoke plus all MDE harness gates, push to `origin/<mde-branch>`, switch both Example workspace source clones (`/source` and `/ios/source`) safely onto `origin/<mde-branch>`, and build real Example host packages for Android, HarmonyOS, and iOS.

**Architecture:** `mde_core` (`core/src/*.cpp`, compiled with `-DMDE_WITH_BUILTIN_QUICKJS=0`) owns the Actor loop, catalog targeting, CDN compat shim, artifact loader, background refresh, observability, and C99 handle table (`mde_engine_handle_*`). `compat/` bridges all 15 legacy C++ public headers, `IDeliveryProvider`, `IDynamicEngineDelegator`, and `LegacyRuntimePort` (`mde_js_runtime_port_t` + legacy `AbilityEntry`/`__dynamicAbilityModules`/`__legacy_bridge__` JS shim) onto `mde_engine_handle_*`. All platform glue under `platforms/{ios,android,ohos}/compat/` talks exclusively to `compat/` C++ classes (zero `mde_` tokens in `platforms/*/compat/`).

**Tech Stack:** C++20, C99 Handle ABI, Legacy/QuickJS C API (`TARGET_OS_IPHONE` `HostJS_*` on iOS; `JS_*` on Android/OHOS), ObjC++/Swift (CocoaPods), JNI/Java 8 (self-contained Gradle/AGP/pkgmgr/mavenLocal), NAPI/ArkTS (ohpm/hvigor), Xcode/NDK/DevEco toolchains.

**Spec:** `docs/specs/2026-12-24-phase4-legacy-compat-and-host-builds-spec.md`  
**Branch:** `<mde-branch>` (from `f2563e3`, tracking `origin/<mde-branch>`)  
**Legacy Reference (read-only):** `/home/dev/example-mobile-workspace/source/compat`

---

## Global Constraints (Implicit in Every Task)

- **Protected Zone Untouched:** NEVER edit `harness/**`, `spec/**`, root `CMakeLists.txt`, `sgconfig.yml`, `AGENTS.md`, `CLAUDE.md`, `.agents/**`, `.claude/**`. (Nested `platforms/**/CMakeLists.txt` are outside `protected_globs` and require zero overrides.)
- **Zero `mde_` in Platform Compat Glue (I8):** `rg -n 'mde_' platforms/*/compat` MUST return `0` matches (automatically satisfying `no-adapter-raw-engine`).
- **Existing `slot_04` Facades Untouched:** Never edit `platforms/ios/{include,src,swift}/MdeDynamicEngine.*`, `platforms/android/java/mde/*`, or `platforms/harmony/*` (never copy legacy `platforms/harmony -> ohos` symlink).
- **Versions Intentionally Preserved (M1):** Keep iOS `1.0.2-SNAPSHOT`, Android `1.0.3-SNAPSHOT`, HarmonyOS `0.2.0` verbatim; do NOT unify them.
- **Zero Silent Internal Fallback:** Compile `mde_core` with `-DMDE_WITH_BUILTIN_QUICKJS=0` in all Example package builds; verify bundled QuickJS symbols with `--defined-only` so dynamic `UND` imports are not false-flagged.
- **Commit Hygiene:** Conventional commits `type(scope): 中文祈使句`, zero AI signatures.

---

## Review Focus (5 High-Risk Edge Cases Pinned to Tasks)

1. **Standalone compatibility compile & legacy JS dual-contract verification (C1 & C2)** — verify `scripts/smoke-compat-build.sh` compiles `core/src/*.cpp` (`QUICKJS=0`) + `compat/src/*.cpp` and passes a vector test executing legacy `__dynamicAbilityModules` / `AbilityEntry.call` / `window.__legacy_bridge__` (pinned to **Task 1**).
2. **Thread/re-entrancy, `IDeliveryProvider`, and `IDynamicEngineDelegator` semantic bridging (I1–I3)** — verify `run_on_js_thread` avoids `MDE_ERR_REENTRANT`, `resolve_page_with_token` maps `local_path`/`need_download`/`cancel_resolve` cleanly to `mde_catalog_port_t`, and callback-based `sync_call` fills `out_envelope_json` deterministically (pinned to **Task 1**).
3. **Android self-contained Gradle root & `--no-undefined` link safety (C3, I4, I5)** — verify `platforms/android/compat/` has its own `settings.gradle` + `gradlew` with `ENGINE_ROOT=../../..` (leaving MDE's `platforms/android/build.gradle` untouched), links with `-Wl,--no-undefined`, and verifies `JS_SetInterruptHandler` exists in `libquickjs.so` (pinned to **Task 3**).
4. **HarmonyOS `REAL_PATH` / `-DENGINE_ROOT` symlink safety & zero `mde_` in NAPI glue (M4, M5, I8)** — verify OHOS `CMakeLists.txt` resolves repo root safely under both `add_sub_project` and `oh_modules` symlinks, without touching `platforms/harmony/` (pinned to **Task 4**).
5. **Dual workspace source switch (`/source` + `/ios/source`) & independent iOS `SimulatorWorkspace` (C4, I6)** — verify untracked files backed up before switching BOTH `/source/compat` and `/ios/source/compat`, zero host config edits, and real closure proof (`Podfile.lock` checksum + `nm` / `unzip -l`) on all 3 ends (pinned to **Task 6**).

---

## File Structure Plan

| Area | Files | Responsibility |
|---|---|---|
| C++ Compat + Legacy Port + Smoke | `compat/public/**` (15 headers), `compat/src/{legacy_runtime_port.{hpp,cpp},mde_engine_bridge.{hpp,cpp},dynamic_ability_manager.cpp,delivery_json_provider.cpp,dynamic_ability_hub_adapter.cpp,platform_injection.cpp}`, `compat/tests/compat_smoke_test.cpp`, `scripts/smoke-compat-build.sh` | 1:1 legacy C++ API + `LegacyRuntimePort` (with legacy JS shim) + real compile/test smoke under `QUICKJS=0` |
| iOS Compat | `compat.podspec`, `platforms/ios/compat/public/{LegacyService.h,DynamicAbilityManager.h,MegaDynamicEngineService.h}`, `platforms/ios/compat/{LegacyService.mm,DynamicAbilityManager.mm,MegaDynamicEngineService.mm,JavaScriptCoreImpl.swift}` | Drop-in `compat_ios` `1.0.2-SNAPSHOT` pod (zero `mde_` tokens in `platforms/ios/compat/`) |
| Android Compat | `platforms/android/compat/{settings.gradle,build.gradle,gradle.properties,gradlew,gradlew.bat,gradle/wrapper/**,proguard-rules.pro,src/main/AndroidManifest.xml,src/main/cpp/CMakeLists.txt,src/main/cpp/{compat_jni.cpp,android_delivery_provider.cpp,platform_engine_delegator.cpp},src/main/java/com/example/compat/*.java}` | Self-contained Gradle root (`1.0.3-SNAPSHOT`, `ENGINE_ROOT=../../..`, `--no-undefined`, 15 JNI methods, zero `mde_` tokens) |
| HarmonyOS Compat | `platforms/ohos/compat/{oh-package.json5,build-profile.json5,hvigorfile.ts,Index.ets,src/main/ets/MegaDynamicManager.ets,src/main/cpp/CMakeLists.txt,src/main/cpp/{compat_napi.cpp,platform_engine_delegator.cpp},src/main/cpp/types/libcompat/Index.d.ts}` | Drop-in `@example/compat` `0.2.0` HAR (`REAL_PATH` / `-DENGINE_ROOT`, 6 static ArkTS methods, zero `mde_` tokens) |

---

## Task Breakdown & Execution Order

- **Task 1** must run first (establishes shared C++ compat headers, `LegacyRuntimePort` + legacy JS shim, and `scripts/smoke-compat-build.sh`).
- **Tasks 2, 3, 4** (iOS, Android, HarmonyOS compat packages) have disjoint platform directories and can run serially (recommended for clean per-platform gate/syntax verification) or in parallel worktrees.
- **Task 5** runs the full MDE + compat regression suite (with `--no-cache` warm-up for `slot_04`) and pushes `origin/<mde-branch>`.
- **Task 6** switches `/source/compat` and `/ios/source/compat` safely onto `origin/<mde-branch>` and runs the three real Example host builds (Android APK → HarmonyOS HAP/HSP → iOS SimulatorWorkspace).

---

### Task 1: C++ Public Compatibility Layer, Legacy Runtime Port (Dual JS Contract) & Standalone Compat Smoke

**Files:**
- Reference (read-only): `/home/dev/example-mobile-workspace/source/compat/compat/**`
- Create: `compat/public/**` (all 15 legacy public headers)
- Create: `compat/src/{legacy_runtime_port.{hpp,cpp},mde_engine_bridge.{hpp,cpp},dynamic_ability_manager.cpp,delivery_json_provider.cpp,dynamic_ability_hub_adapter.cpp,platform_injection.cpp}`
- Create: `compat/tests/compat_smoke_test.cpp`, `scripts/smoke-compat-build.sh` (executable)

**Steps:**
1. Inspect exact declarations in legacy `compat/public/` (15 headers) and `legacy_engine_wrapper.cpp` (`AbilityEntry.call/onResult/onError`, `globalThis.__dynamicAbilityModules`, `window.__legacy_bridge__`, `IDeliveryProvider`, `IDynamicEngineDelegator`, `run_on_js_thread`).
2. Port all 15 public headers verbatim into `compat/public/` preserving exact namespaces, base classes, and free functions.
3. Implement `LegacyRuntimePort` (`compat/src/legacy_runtime_port.cpp`) implementing `mde_js_runtime_port_t` over host Legacy/QuickJS C API (`JS_NewRuntime`, `JS_NewContext`, `JS_SetInterruptHandler` for `set_deadline`, `JS_Eval`, microtask drain, Promise `.then` settlement, `live_callbacks`, host reverse bridge) AND injecting the legacy JS compatibility shim on context init (`__dynamicAbilityModules`, `AbilityEntry.call/onResult/onError`, `window.__legacy_bridge__ → __mdeHost`). Never include `JS_GetModuleNamespace` (absent in Legacy headers).
4. Implement `LegacyEngineWrapper` (`IDynamicEngineImpl`) and `DynamicAbilityManager` backed by `mde_engine_handle_*` (`destroy_join_timeout_ms = 2000` default):
   - Thread/re-entrancy safe `run_on_js_thread` (tracks Actor reverse-callback thread-local guard so nested calls never trigger `MDE_ERR_REENTRANT`).
   - `IDeliveryProvider` → `mde_catalog_port_t` (`resolve_page_with_token` → catalog JSON with `local_path`, `need_download=false` → `trigger_background_refresh`, `cancel_request` ↔ `cancel_resolve`).
   - `IDynamicEngineDelegator` → `mde_host_capability_port_t` (synchronous capture of `sync_call` callback into `out_envelope_json`, deterministic `MDE_ERR_HOST_BRIDGE` error if not invoked synchronously).
5. Create `compat/tests/compat_smoke_test.cpp` and `scripts/smoke-compat-build.sh` (compiles `core/src/*.cpp` with `-DMDE_WITH_BUILTIN_QUICKJS=0` + `compat/src/*.cpp` against minimal mock Mega/PIE headers + real vendored QuickJS C API for host smoke, proving legacy `AbilityEntry`/`__dynamicAbilityModules`/`__legacy_bridge__` execution end-to-end).
6. Run `./scripts/smoke-compat-build.sh` and `./harness/verify-fast.sh` (both PASS).
7. Commit: `feat(compat): 新增legacy跨端C++兼容层、Legacy适配器与双契约冒烟`

---

### Task 2: iOS Drop-In Compatibility Package (`compat_ios` `1.0.2-SNAPSHOT`)

**Files:**
- Reference (read-only): `/home/dev/example-mobile-workspace/source/compat/compat.podspec` & `platforms/ios/compat/**`
- Create: `compat.podspec`
- Create: `platforms/ios/compat/public/{LegacyService.h,DynamicAbilityManager.h,MegaDynamicEngineService.h}`
- Create: `platforms/ios/compat/{LegacyService.mm,DynamicAbilityManager.mm,MegaDynamicEngineService.mm,JavaScriptCoreImpl.swift}`

**Steps:**
1. Author `compat.podspec` (`compat_ios`, `1.0.2-SNAPSHOT`, **`s.ios.deployment_target = '15.0'`**, deps `legacy_core`, `Legacy`, `PIE`), adding `include/mde/*.h`, `vendor/third_party/*.hpp`, `core/src/*.cpp`, `compat/public/**/*.{h,hpp}`, `compat/src/**/*.{h,hpp,cpp}`, and `platforms/ios/compat/**` to `source_files`; set `-DMDE_WITH_BUILTIN_QUICKJS=0 -DHOST_OS_IOS=1 -DLEGACY_RENAME=1` and `HEADER_SEARCH_PATHS` (`include`, `vendor/third_party`, `compat/public`).
2. Port `MegaLegacyService` (preserving caller-thread event delivery semantics per I1), `MegaDynamicAbilityManagerFacade`, `MegaDynamicEngineService`, and `JavaScriptCoreImpl.swift` (compile-compatible placeholder matching legacy empty `injectJSCore()` per I7). Ensure `rg -n 'mde_' platforms/ios/compat` == `0`.
3. Run ObjC++ syntax check on public headers, `./harness/verify-fast.sh --no-cache`, and `./harness/verify-gate.sh --base main --no-selftest` (`ast-grep` + `facade_ios_swift_e2e` PASS).
4. Commit: `feat(ios-compat): 新增compat_ios同名兼容Pod与门面`

---

### Task 3: Android Drop-In Compatibility Package (`com.example.android:compat:1.0.3-SNAPSHOT`)

**Files:**
- Reference (read-only): `/home/dev/example-mobile-workspace/source/compat/platforms/android/**`
- Create: `platforms/android/compat/{settings.gradle,build.gradle,gradle.properties,gradlew,gradlew.bat,gradle/wrapper/**,proguard-rules.pro,src/main/AndroidManifest.xml,src/main/cpp/CMakeLists.txt,src/main/cpp/{compat_jni.cpp,android_delivery_provider.cpp,platform_engine_delegator.cpp},src/main/java/com/example/compat/*.java}`

**Steps:**
1. Make `platforms/android/compat/` a **self-contained Gradle root** (own `settings.gradle` + `gradle.properties` + `gradlew` wrapper copied from legacy Android root, keeping MDE's `platforms/android/build.gradle` completely untouched) with `ENGINE_ROOT = file("${rootProject.projectDir}/../../..").canonicalPath`.
2. Port `build.gradle` (`com.example.android:compat:1.0.3-SNAPSHOT`, `namespace 'com.example.compat'`, packaging plugins, `packagingOptions` excluding `liblegacy_dynamic/libquickjs/liblegacy_abtest/liblegacy_core.so`), `proguard-rules.pro`, and `AndroidManifest.xml`.
3. Author `src/main/cpp/CMakeLists.txt` building `libcompat.so` from `${ENGINE_ROOT}/core/src/*.cpp` (`-DMDE_WITH_BUILTIN_QUICKJS=0`), `${ENGINE_ROOT}/compat/src/*.cpp`, and JNI sources; link `pkgmgr` `host:legacy_dynamic`, `legacy:quickjs`, and `legacy_core` with **`-Wl,--no-undefined`** (zero fallback to untracked `extracted_headers/`).
4. Port all Java public classes (`MegaDynamicManager` with 15 `native*` methods, `DeliveryProviderBridge`, `ElasticDeliveryProvider`, `NativeDeliveryCallback`, `DynamicAbilityAutoInit`, `CompatDynamicEngine`) and wire JNI glue through `compat/` C++ classes (zero `NewStringUTF`, zero `mde_` tokens in `platforms/android/compat/`).
5. Run `rg -n 'mde_' platforms/android/compat` (`0` matches), `./harness/verify-fast.sh`, and `./harness/verify-gate.sh --base main --no-selftest` PASS.
6. Commit: `feat(android-compat): 新增Android自包含同名兼容AAR与JNI桥接层`

---

### Task 4: HarmonyOS Drop-In Compatibility Package (`@example/compat` `0.2.0`)

**Files:**
- Reference (read-only): `/home/dev/example-mobile-workspace/source/compat/platforms/ohos/compat/**`
- Create: `platforms/ohos/compat/{oh-package.json5,build-profile.json5,hvigorfile.ts,Index.ets,src/main/ets/MegaDynamicManager.ets,src/main/cpp/CMakeLists.txt,src/main/cpp/{compat_napi.cpp,platform_engine_delegator.cpp},src/main/cpp/types/libcompat/Index.d.ts}`

**Steps:**
1. Port `oh-package.json5` (`@example/compat` `0.2.0`), `build-profile.json5` (`arm64-v8a`, `-std=c++20 -DHOST_OS_OHOS=1 -DMDE_WITH_BUILTIN_QUICKJS=0`, `napiLibFilterOption.excludes`), `hvigorfile.ts`, `Index.ets`, `MegaDynamicManager.ets` (6 static methods), and `Index.d.ts`. Never create any `platforms/harmony -> ohos` symlink.
2. Author `src/main/cpp/CMakeLists.txt` using `file(REAL_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../.." ENGINE_ROOT)` (with optional `-DENGINE_ROOT=...` override) so `oh_modules` symlinks never misresolve; compile `${ENGINE_ROOT}/core/src/*.cpp` (`-DMDE_WITH_BUILTIN_QUICKJS=0`) + `${ENGINE_ROOT}/compat/src/*.cpp` + OHOS NAPI glue; link `libace_napi.z.so`, `libhilog_ndk.z.so`, and `pkgmgr::legacy/host` / `oh_modules` (zero untracked `extracted_headers/`), keeping `-Wl,--no-undefined`.
3. Wire `compat_napi.cpp` & `platform_engine_delegator.cpp` exclusively through `compat/` C++ compat classes (`rg -n 'mde_' platforms/ohos/compat` == `0`).
4. Run `./harness/verify-fast.sh` and `./harness/verify-gate.sh --base main --no-selftest` PASS.
5. Commit: `feat(harmony-compat): 新增HarmonyOS同名兼容HAR与NAPI桥接层`

---

### Task 5: Full MDE + Compat Gate Verification & Push `origin/<mde-branch>`

**Steps:**
1. Run full regression matrix on `/home/dev/compat` (`<mde-branch>`):
   - `./scripts/smoke-compat-build.sh` (`PASS`)
   - `./harness/doctor.sh` (`PASS`, `skipped=0`)
   - `./harness/verify-fast.sh --no-cache` (`PASS`, `skipped=0`, warms `slot_04`)
   - `./harness/verify-gate.sh --base main --no-selftest` (`PASS`, zero overrides)
   - `./scripts/smoke-jsc-e2e.sh` (`PASS`, `mach-o js_symbols=0`)
   - `./scripts/run-tsan-concurrency.sh` (`PASS`, `8/8 failed=0 warnings=0`)
   - `./packaging/build-all.sh --out /tmp/mde-dist-verify && rm -rf /tmp/mde-dist-verify` (`PASS`)
   - `rg -n 'mde_' platforms/*/compat` (empty)
   - `git diff --name-only main -- harness spec CMakeLists.txt sgconfig.yml AGENTS.md CLAUDE.md` (empty)
2. Push updated `<mde-branch>` to `origin` (`git push origin <mde-branch>`).

---

### Task 6: Dual Workspace Switch & Real Example Tri-Platform Host Builds

**Steps:**
1. **Safe Dual Source Switch (C4):**
   - Back up untracked `extracted_headers` in `/home/dev/example-mobile-workspace/source/compat` and check `/home/dev/example-mobile-workspace/ios/source/compat` for any dirty/untracked files (back up if present). Never touch `android/source` or `harmony/source` or delete legacy branch `feat/dev/dynamic-ability-10.70.20`.
   - Fetch and switch BOTH `/source/compat` and `/ios/source/compat` cleanly to `origin/<mde-branch>`.
2. **Android Real Host Build (`building-example-android-host-package`):**
   - In `/home/dev/example-mobile-workspace/source/compat/platforms/android/compat`, run `JAVA_HOME=<corretto-11> ./gradlew publishToMavenLocal` to publish `com.example.android:compat:1.0.3-SNAPSHOT`; verify `nm -D --defined-only` on `libcompat.so` confirms `mde_*` symbols present, `0` defined QuickJS symbols, and verify `JS_SetInterruptHandler` in `libquickjs.so`.
   - In `/home/dev/example-mobile-workspace/android/host_builder`, build `JAVA_HOME=<corretto-11> ./gradlew :example-android:assembleDebug --stacktrace -PdisableWebpConverter` (zero host config edits). Record APK path, size, SHA-256, and `unzip -l` proof of `libcompat.so`.
3. **HarmonyOS Real Host Build (`building-example-harmony-host-package`):**
   - In `/home/dev/example-mobile-workspace/harmony/Example4ohos`, verify `DEVECO_SDK_HOME` and execute recipe steps 2 → 3 → 4 (`ohpm install --all --registry=http://ohpm.example-inc.com/repos/ohpm/,https://repo.harmonyos.com/ohpm/ --strict_ssl false` → `<node> <hvigorw.js> -s` → `<node> <hvigorw.js> assembleHsp assembleHap --debug`). Record HAP/HSP paths, sizes, SHA-256, and packaged `libcompat.so` proof.
4. **iOS Real Host Build (`project-setup-ios` + `building-example-ios-host-package`):**
   - Read `project-setup-ios/references/simulator.md` and `building-example-ios-host-package/references/build-and-troubleshoot.md`.
   - Prepare independent `SimulatorWorkspace` (since `ios/` currently lacks one), bind `compat_ios` to `ios/source/compat`, run `mc install --simulator --verbose` and `xcodebuild -sdk iphonesimulator` on the designated workspace/scheme, and verify `Podfile.lock` checksum change + `lipo`/`vtool`/linkmap symbol closure of `mde_engine_handle_*`.
5. **Fix Loop:** If any real host build exposes a compat-layer compile/link/symbol issue, fix in `compat` (`<mde-branch>`), re-run Task 5, push, pull in workspace source, and re-run that platform's build until all three host packages succeed cleanly.

---

## Stage ① Plan Review Record

- **Self-Review Completed:** 2026-12-24.
- **Independent Reviewer (Stage ①):** `pi-worker heavy` (`9415548c-717d-4555-a025-55f082ec207c`), 2026-12-24.
- **Findings Applied (All Resolved Before Stage ②):**
  - **Critical (4/4 resolved):** C1 standalone `scripts/smoke-compat-build.sh` compiling `core/src/*.cpp` + `compat/src/*.cpp` under `QUICKJS=0`; C2 explicit JS dual-contract shim (`__dynamicAbilityModules` / `AbilityEntry` / `__legacy_bridge__` → `__mdeHost`); C3 self-contained Android Gradle root at `platforms/android/compat/` with `ENGINE_ROOT=../../..`; C4 dual source switch (`/source` + `/ios/source`).
  - **Important (8/8 resolved):** I1 `run_on_js_thread` re-entrancy guard & iOS caller-thread event delivery; I2 `IDeliveryProvider` → `mde_catalog_port_t` mapping; I3 callback-based `sync_call` → `invoke_sync`; I4 `TARGET_OS_IPHONE` Legacy rename fact correction & zero `extracted_headers` dependency; I5 Android `--no-undefined` + `--defined-only` symbol checks; I6 explicit independent iOS `SimulatorWorkspace` setup step; I7 `JavaScriptCoreImpl.swift` kept as compile-compatible placeholder; I8 `rg -n 'mde_' platforms/*/compat` == `0`.
  - **Minor (5/5 resolved):** M1 preserve distinct tri-platform versions; M2 `--no-cache` warm-up for `slot_04`; M3 document nested `CMakeLists.txt` outside `protected_globs`; M4 never copy legacy `harmony -> ohos` symlink; M5 OHOS `REAL_PATH` / `-DENGINE_ROOT` symlink safety.
