# Legacy Dynamic Engine (`mde`) — Phase 4 Specification: `compat` Drop-In Replacement & Example Tri-Platform Host Builds

**Date:** 2026-12-24  
**Branch:** `<mde-branch>` (tracking `origin/<mde-branch>` @ `git@gitlab.example-inc.com:example-org/compat.git`, based on `mde-phase3a` `f2563e3`)  
**Target Host Workspace:** `/home/dev/example-mobile-workspace`  
**Status:** Revised after Stage ① Independent Plan Review (`pi-worker heavy`)

---

## 1. Goal & Strategy

Deliver a **1:1 drop-in compatible replacement** for the legacy `compat` inside `/home/dev/compat` (`<mde-branch>`), verify both MDE gates and a standalone compatibility build smoke, push to `origin/<mde-branch>`, switch the Example workspace source clones cleanly onto `origin/<mde-branch>` (preserving legacy branches and untracked files), and build real Example host packages across **Android**, **HarmonyOS**, and **iOS** with zero changes to Example host project build files.

### Core Architectural Principle
- **Keep `mde_core` 100% clean-room & engine-agnostic**: `include/mde/`, `core/src/`, `adapters/`, MDE native facades (`platforms/ios/{include,src,swift}`, `platforms/android/java/mde`, `platforms/harmony/`), `harness/`, `spec/`, and root `CMakeLists.txt` remain completely untouched by Example/Legacy/Mega dependencies.
- **Thin compatibility layer in legacy-matched paths**:
  - `compat/` (15 public C++ headers + implementation backed by `mde_engine_handle_*` + `LegacyRuntimePort` implementing `mde_js_runtime_port_t`)
  - `compat.podspec` + `platforms/ios/compat/`
  - `platforms/android/compat/` (self-contained Gradle root with its own `settings.gradle` + `gradlew` so it does not collide with MDE's `platforms/android/build.gradle`)
  - `platforms/ohos/compat/` (never copy legacy `platforms/harmony -> ohos` symlink; MDE's `platforms/harmony/` is a real directory)
- **Zero Silent Internal Runtime Fallback**: Production builds compile `mde_core` with `-DMDE_WITH_BUILTIN_QUICKJS=0`. Primary JS execution uses host-injected **Legacy** (`LegacyRuntimePort`); fallback is owned explicitly by upper layers, never silently swapped inside `mde_core`.

---

## 2. Critical Semantic Contracts (Pinned Before Implementation)

### 2.1 JS Bundle Dual-Contract Compatibility (C2)
Legacy Example dynamic ability bundles (`dist-ability/base.iife.js`) expect:
- `globalThis.__dynamicAbilityModules` registry
- `AbilityEntry.call({ability, api, params, ...})` / `AbilityEntry.onResult` / `AbilityEntry.onError`
- `window.__legacy_bridge__.syncCall` / `asyncCall`

MDE native JS convention uses `__mdeRegister` / `__mdeModules` / `globalThis.__mdeHost`.
**Decision:** `LegacyRuntimePort` implements the MDE runtime contract AND injects a lightweight legacy JS compatibility shim on context creation bridging `globalThis.__dynamicAbilityModules`, `AbilityEntry.call/onResult/onError`, and `window.__legacy_bridge__` → `__mdeHost` so existing production `base.iife.js` bundles run with zero rebuild.

### 2.2 Threading & Re-Entrancy Mapping (I1)
- `IDynamicEngineImpl::run_on_js_thread(fn)`: MDE exposes no arbitrary closure-on-Actor-thread C API, and calling `mde_engine_handle_*` recursively from the Actor thread returns `MDE_ERR_REENTRANT`. Therefore, `LegacyEngineWrapper` tracks whether the current thread is executing inside a reverse host callback on the Actor thread: external callers dispatch via a dedicated non-Actor serial helper or direct non-reentrant `mde_engine_handle_*` calls; nested calls from inside an Actor reverse callback never re-enter `mde_engine_handle_*` synchronously.
- iOS `MegaLegacyService::callAbilityWithName` delivers events synchronously on the caller's expected thread/queue via the compatibility wrapper rather than leaking Actor-thread delivery assumptions to ObjC callers.

### 2.3 `IDeliveryProvider` → `mde_catalog_port_t` Mapping (I2)
- Legacy `IDeliveryProvider::resolve_page_with_token(page_uuid, need_download, cb)` returns `std::vector<DeliveryResolvedItem>` (`primary_url`, `primary_md5`, `primary_local_path`, `resource_version`, `ext{role, semver, apis}`).
- The compatibility adapter synthesizes a valid MDE catalog JSON document from the resolved items (`artifact.local_path` mapped from `primary_local_path`, `artifact.url` from `primary_url`, `artifact.md5` from `primary_md5`), maps `need_download=false` (`kNotReady`) to `mde_engine_handle_trigger_background_refresh`, and bridges `mde_catalog_port_t::cancel_request(request_id)` ↔ `IDeliveryProvider::cancel_resolve(token)`.

### 2.4 `IDynamicEngineDelegator` → `mde_host_capability_port_t` Mapping (I3)
- Legacy `IDynamicEngineDelegator::sync_call(..., std::function<void(pie::JSON)> callback)` is callback-based; `mde_host_capability_port_t::invoke_sync` requires synchronous filling of `out_envelope_json`.
- The adapter captures the callback result synchronously into a local stack slot; if a delegator fails to invoke the callback before returning, the adapter returns `MDE_ERR_HOST_BRIDGE` with a deterministic error envelope (`make_execute_error_json`) and converts `pie::JSON ↔ mde_buffer_t` safely.

### 2.5 Legacy Header & Symbol Provenance (I4 & I5)
- On iOS, `Legacy/quickjs.h` renames `JS_*` → `HostJS_*` automatically via `TARGET_OS_IPHONE` (`LEGACY_RENAME=1` is preserved only in `podspec` for legacy parity); on Android/OHOS symbols remain `JS_*`.
- All Legacy / Host / `legacy_core` headers and shared libraries MUST come from CocoaPods (`Legacy`/`Host`/`legacy_core`), Android `pkgmgr` (`legacy:quickjs`, `host:legacy_dynamic`, `legacy_core`), or OHOS `pkgmgr` / `oh_modules`—NEVER from untracked `extracted_headers/`.
- Android `CMakeLists.txt` uses `-Wl,--no-undefined` (replacing legacy `--unresolved-symbols=ignore-all`) so missing Legacy symbols (e.g., `JS_SetInterruptHandler`) fail at link time rather than device `dlopen`.
- All "0 bundled QuickJS symbols" checks MUST use `--defined-only` (`nm -D --defined-only` / `nm -gU`) so dynamic `UND` imports from `libquickjs.so` / `Legacy` pod do not false-positive.

---

## 3. Exact Legacy Package Surface (Versions Intentionally Preserved)

- **C++ Public Headers (`compat/public/`, 15 headers):** Exact 1:1 preservation of all 15 headers, namespaces, base classes (`mega::IDynamicAbilityDispatcher`, `::mega::IDynamicAbilityRegistry`, `pie::Singleton`), and free functions.
- **iOS (`compat_ios` `1.0.2-SNAPSHOT`, `ios.deployment_target = '15.0'`):** `compat.podspec` + `MegaLegacyService`, `MegaDynamicAbilityManagerFacade`, `MegaDynamicEngineService`, and `JavaScriptCoreImpl.swift` (compile-compatible placeholder matching legacy empty `injectJSCore()`).
- **Android (`com.example.android:compat:1.0.3-SNAPSHOT`):** Self-contained Gradle root at `platforms/android/compat/` (`namespace 'com.example.compat'`, `libcompat.so`, 15 JNI `native*` methods, `proguard-rules.pro`, packaging excludes for `liblegacy_dynamic/libquickjs/liblegacy_abtest/liblegacy_core.so`).
- **HarmonyOS (`@example/compat` `0.2.0`):** `platforms/ohos/compat/` (`libcompat.so`, `Index.ets` exporting `MegaDynamicManager` 6 static methods, `Index.d.ts`, `CMakeLists.txt` using `REAL_PATH` / explicit `-DENGINE_ROOT` to survive ohpm symlinks).

---

## 4. Global Constraints & Hard Rules

1. **Protected Zone Integrity:** NEVER edit `harness/**`, `spec/**`, root `CMakeLists.txt`, `sgconfig.yml`, `AGENTS.md`, `CLAUDE.md`, `.agents/**`, `.claude/**`. (Nested `platforms/**/CMakeLists.txt` are outside `protected_globs` and need no override.)
2. **Strict Separation of Platform Glue (I8):** `rg -n 'mde_' platforms/*/compat` MUST return `0` matches—all platform glue delegates exclusively through `compat/` C++ compatibility classes, automatically satisfying `no-adapter-raw-engine`.
3. **Existing `slot_04` Facades Untouched:** Do NOT touch `platforms/ios/{include,src,swift}/MdeDynamicEngine.*`, `platforms/android/java/mde/*`, or `platforms/harmony/*`. (Run `./harness/verify-fast.sh --no-cache` once after adding new `platforms/**` subtrees to warm `slot_04` cache.)
4. **Workspace & Host Build Skill Safety (C4 & I6):**
   - Back up any untracked files before switching `/home/dev/example-mobile-workspace/source/compat` (Android & Harmony) AND `/home/dev/example-mobile-workspace/ios/source/compat` (iOS independent clone pointed to by `Podfile.local:33`). Do NOT touch `android/source` or `harmony/source`.
   - Follow `building-example-android-host-package`, `building-example-harmony-host-package`, and `project-setup-ios` + `building-example-ios-host-package` strictly; never mutate host build configs or global JDK/ohpm/gradle settings.

---

## 5. Acceptance Criteria

1. `scripts/smoke-compat-build.sh` compiles `core/src/*.cpp` (`-DMDE_WITH_BUILTIN_QUICKJS=0`) + `compat/src/*.cpp` against mock Legacy/Mega/PIE headers and passes legacy JS dual-contract tests (`__dynamicAbilityModules` / `AbilityEntry` / `__legacy_bridge__`).
2. `compat` (`<mde-branch>`) passes `./harness/verify-fast.sh`, `./harness/verify-gate.sh --base main --no-selftest` (zero overrides), `./scripts/smoke-jsc-e2e.sh`, `./scripts/run-tsan-concurrency.sh`, `./packaging/build-all.sh`, and `rg -n 'mde_' platforms/*/compat` == `0`; pushed to `origin/<mde-branch>`.
3. **Android Host APK**: `publishToMavenLocal` produces `1.0.3-SNAPSHOT` AAR (`nm -D --defined-only` proves `mde_*` present and `0` defined QuickJS symbols, `--no-undefined` clean); `android/host_builder` builds `:example-android:assembleDebug` (`BUILD SUCCESSFUL`) with new `libcompat.so` in APK.
4. **HarmonyOS Host HAP/HSP**: `harmony/Example4ohos` completes `ohpm install --all` → `hvigorw -s` → `hvigorw assembleHsp assembleHap --debug` (`BUILD SUCCESSFUL`) with new `libcompat.so` in HAP/HSP.
5. **iOS Host Simulator Build**: Using an independent `SimulatorWorkspace` per `project-setup-ios/references/simulator.md` (with `ios/source/compat` switched to `origin/<mde-branch>`), completes `mc install --simulator` + `xcodebuild -sdk iphonesimulator` (`BUILD SUCCEEDED`), verified via `Podfile.lock` checksum update and `nm`/linkmap closure showing `mde_engine_handle_*`.
