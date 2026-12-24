# Legacy Dynamic Engine (`mde`) — Phase 4 Handoff & Next Steps Roadmap

**Date:** 2026-12-24  
**Repo:** `/home/dev/example-engine` (origin: `git@gitlab.example-inc.com:example-org/compat.git`)  
**Workspace Source:** `/home/dev/example-mobile-workspace/source/compat` (synced to same commit; `ios/source` symlinks here)  
**Baseline:** `origin/refactor/cde-v2` @ `264c2e0` (clean working tree; legacy branch `feat/dev/dynamic-ability-10.70.20` preserved untouched)

---

## 1. Completed Baseline Snapshot

1. **Core Engine & Real-Test Readiness (`main` @ `f2563e3`)**:
   - Single-threaded serial Actor (`core/src/engine_actor.cpp`), pure C99 handle ABI (`include/mde/mde_c_api.h`), production unbound-runtime fail-fast (`MDE_ERR_NOT_READY` + `"no_js_runtime_bound"`), safe bounded destroy handshake (`destroy_join_timeout_ms` + callback muting + `MDE_ERR_TIMEOUT`), Core Duplex Pump observability channel (`MDE_PUMP_OBSERVABILITY = 7`), tri-platform reference pump schedulers, real `JavaScriptCore` external runtime E2E smoke (`scripts/smoke-jsc-e2e.sh`), and 8-target TSan sweep (`scripts/run-tsan-concurrency.sh`).
2. **Tri-Platform Drop-In Replacement & Legacy Adapter (`origin/refactor/cde-v2` @ `264c2e0`)**:
   - `compat/` C++ compatibility layer + `LegacyRuntimePort` (`mde_js_runtime_port_t` over host Legacy C API with `JS_SetInterruptHandler`, dual JS bundle contract shim for `__dynamicAbilityModules` / `AbilityEntry` / `__legacy_bridge__`, and standalone ASan smoke `scripts/smoke-compat-build.sh`).
   - Three drop-in platform packages:
     - **iOS**: `compat.podspec` (`compat_ios` `1.0.2-SNAPSHOT`, `ios.deployment_target = '15.0'`, `-DMDE_WITH_BUILTIN_QUICKJS=0`).
     - **Android**: self-contained Gradle root `platforms/android/compat/` (`com.example.android:compat:1.0.3-SNAPSHOT`, default NDK `29.0.14206865`, `-Wl,--no-undefined`).
     - **HarmonyOS**: `platforms/ohos/compat/` (`@example/compat` `0.2.0`, `file(REAL_PATH ... ENGINE_ROOT)`, `-Wl,--no-undefined`).
3. **Full Repo-Wide Naming Cleanup (`264c2e0`)**:
   - All 188 files unified to formal `mde` / `MDE` / `Mde` / `compat` naming; all project-internal version suffixes removed; `spec/kernel.lock` re-locked via `verify_harness.py --relock`.
   - Verified zero residue (`0` legacy temp-name matches, `0` project version-suffix matches, `0` `mde_` leaks in `platforms/*/compat`).

### Verified Health & Host Build Matrix

| Check | Status | Verified Result |
| --- | --- | --- |
| `ast-grep test --config sgconfig.yml --skip-snapshot-tests` | **PASS** | `4 passed, 0 failed` |
| `./harness/doctor.sh` | **PASS** | `13/13`, `skipped=0` |
| `./harness/verify-fast.sh --no-cache` | **PASS** | `27/27`, `skipped=0` |
| `MDE_ALLOW_PROTECTED_EDIT=1 MDE_ALLOW_KERNEL_EDIT=1 ./harness/verify-gate.sh --base main --no-selftest` | **PASS** | `30/30`, `GATE-LANE 3/3`, `skipped=0` |
| `./harness/verify-harness.sh` | **PASS** | `selftest=89`, `skipped=0` (~302s) |
| `./scripts/smoke-jsc-e2e.sh` | **PASS** | `mach-o js_symbols=0`, normal + wedged `MDE_ERR_TIMEOUT` |
| `./scripts/smoke-compat-build.sh` | **PASS** | All 7 dual-contract & delivery cases green (ASan) |
| `./scripts/run-tsan-concurrency.sh` | **PASS** | `8/8 failed=0 warnings=0` |
| `./packaging/build-all.sh --out /tmp/mde-dist` | **PASS** | iOS / Android / Harmony all `mde_exports=57`, `js_symbols=0` |
| **Android AAR (`264c2e0`)** `publishToMavenLocal` | **PASS** | `BUILD SUCCESSFUL in 10s`, `mde_exports=57`, `defined_js_symbols=0` |
| **Android Host APK (`host_builder`, built at `9953851`)** | **PASS** | `example-android-debug.apk` (263MB, `libcompat.so` packaged) |
| **HarmonyOS Host HAP/HSP (`Example4ohos`, built at `2fb0836`)** | **PASS** | `example_main-default-signed.hap` (466KB) + `example_core-default-signed.hsp` (318MB) |
| **iOS Pod (`compat_ios` + `MegaDebugTools_iOS`, built at `07bcced`)** | **PASS** | `compat_ios.framework` (28MB `arm64`, 0 compile errors); host `Ld` blocked only by unrelated `open-ability-ios` `TBSwitcherImpl.hpp:46` |

---

## 2. Locked Invariants & Hard Rules

1. **Clean-Room Discipline**: All future engine/feature work MUST strictly observe clean-room rules—do NOT read legacy implementation code; work strictly from explicit specifications and contracts. Keep `include/mde/`, `core/src/`, and `adapters/` free of host/business dependencies.
2. **Zero Silent Internal Fallback**: Production builds ALWAYS compile with `-DMDE_WITH_BUILTIN_QUICKJS=0` (`defined_js_symbols=0`). Primary Legacy execution and any platform native JS fallback switching MUST be explicitly orchestrated above `mde_core`.
3. **Formal Naming Only**: Use `mde` / `MDE` / `compat` consistently; do NOT re-introduce temporary prototype abbreviations or version suffixes in code, docs, or comments.
4. **Referee Guardrails**: `harness/kernel/**` and `spec/kernel.lock` stay frozen (`<= 350` effective LOC); `adapters/** <= 200` LOC (stateless, zero locks/threads); `AGENTS.md <= 75` lines; `grep -rn 'mde_' platforms/*/compat` stays `0`.
5. **Untracked Backup Location**: Legacy `extracted_headers` from workspace before switching were backed up at `/home/dev/.gemini/antigravity/brain/b4f51805-6ede-40b9-9909-35c4867036fd/scratch/mde-untracked-backup/`. (OHOS Legacy headers were restored into `source/compat/platforms/ohos/extracted_headers/legacy/include` because `@example/legacy` HAR ships only `libquickjs.so` without C headers.)

---

## 3. Remaining Work Roadmap (Prioritized)

### P0 — Tri-Platform Real Host Packages & Device E2E Verification

1. **Rebuild Final Android APK & HarmonyOS HAP/HSP on `264c2e0` (`mde_*` cleaned baseline)**:
   - Android (`android/host_builder`): `publishToMavenLocal` on `264c2e0` is already done (`mde_exports=57`); re-run `JAVA_HOME=/home/dev/Library/Java/JavaVirtualMachines/corretto-11.0.24/Contents/Home ./gradlew :example-android:assembleDebug --stacktrace -PdisableWebpConverter` (with proxy unset) so the final APK packages the `264c2e0` `.so`.
   - HarmonyOS (`harmony/Example4ohos`): run `hvigorw assembleHsp assembleHap --debug -p cloudCacheAcceleration=false` (with `DEVECO_SDK_HOME=/Applications/DevEco-Studio.app/Contents/sdk`, DevEco `ohpm`/`node` in `PATH`, proxy unset) so the final HSP packages the `264c2e0` `.so`.
2. **Unblock iOS `Example4iPhone` Final Link & Build Simulator/Device App**:
   - Resolve the unrelated mismatch between `/home/dev/example-mobile-workspace/source/open-ability-ios/OpenAbility/Sources/inject/TBSwitcherImpl.hpp:46` (`bool enableDynamicAbility() const override;`) and local `legacy_core` branch, then re-run `xcodebuild -workspace Example4iPhone.xcworkspace -scheme Example4iPhone -sdk iphoneos -configuration Debug -destination 'generic/platform=iOS' CODE_SIGNING_ALLOWED=NO build` on `264c2e0` and verify `_mde_*` symbol closure in the linked executable.
   - For iOS Simulator launch testing, follow `project-setup-ios` to prepare an independent `SimulatorWorkspace` (never run `mc install --simulator` inside the device workspace).
3. **Physical Device / Simulator Runtime E2E Smoke (Not Yet Executed)**:
   - Install and launch the built Android APK, HarmonyOS HAP+HSP, and iOS App on real devices/simulators.
   - Verify end-to-end: engine initialization, Legacy JS runtime injection, real dynamic ability bundle loading (`__dynamicAbilityModules` / `AbilityEntry` / `__legacy_bridge__`), bidirectional Host↔JS capability calls, observability event flow, and explicit fallback behavior on runtime failure.

### P1 — Integration Cleanup & Merge Hygiene

4. **OHOS Legacy Header Provenance**: Push `@example/legacy` HAR to publish C headers officially (or document the exact extraction step) so HarmonyOS builds no longer rely on untracked `platforms/ohos/extracted_headers/legacy/include`.
5. **Merge & Branch Cleanup**: Once device E2E passes, decide target merge branch on `origin`, optionally rename the remote branch to remove legacy branch-name text, and remove the scratch backup directory once no longer needed.

### P2 — Harness Speedup & Project-Agnostic Template Extraction

6. **Cut `verify-fast.sh` Warm Latency (~6.5s → ≤ 2s)**:
   - Switch `mde_core` test linking to a shared library (eliminating 27x relink + 27x macOS `codesign` on every core edit).
   - Wire `ChangeContext` into `verify_fast.py` + `slot_03_cmake_ninja.py` for `git diff`-based `affected-only` target filtering and input-hash test result caching.
7. **Cut `verify-harness.sh` Routine Latency (~302s → ≤ 5s)**:
   - Split the 89 referee selftests into fast unit tests (pure logic/mocks, `< 5s`) and slow integration tests (real builds, gated to build-slot edits or CI).
8. **Extract Project-Agnostic AI-Ready Harness Template**:
   - Inject paths/env prefixes into Layer 1 via a `KernelConfig` dataclass from `spec/architecture.json`; move domain checks (`_scan_skip_markers`, `_assertion_delta`, `render_lock`) to Layer 2.
   - Add build configuration matrix support (`TSan`, `QUICKJS=OFF`, `CMAKE_BUILD_TYPE`) to slot manifests, migrate `slot_04` private compilation into CMake, and add DevContainer/CI support (removing macOS/brew-only assumptions).

---

## 4. Next-Session Startup Checklist

```bash
# 1. Verify clean repo & workspace sync
cd /home/dev/example-engine && git status --short --branch && git log --oneline -3
git -C /home/dev/example-mobile-workspace/source/compat rev-parse --short HEAD

# 2. Quick repo health check
./harness/verify-fast.sh
./scripts/smoke-compat-build.sh
```
