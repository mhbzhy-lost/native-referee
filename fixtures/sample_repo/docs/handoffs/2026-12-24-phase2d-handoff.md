# Legacy Dynamic Engine (`mde`) — Phase 2D Handoff & Remaining Gaps Roadmap

**Date:** 2026-12-24  
**Baseline:** `main` @ `ac1c9c4` (milestone tag `mde-phase2d`, clean local repo, zero remotes)  
**Status:** Core runtime, production delivery/loading/refresh/observability capabilities, tri-platform host facades, and real cross-compiled iOS / Android NDK / HarmonyOS Native SDK packaging are complete and verified. Ready for **Phase 3 (Host-App Production Integration, Concurrency Gate Hardening & Packaging Polish)**.

---

## 1. Completed Milestones (`main` @ `mde-phase2d`)

| Tag | Scope Delivered |
| --- | --- |
| `mde-referee-v1..v4` | Frozen Layer 1 language-agnostic microkernel (`harness/kernel/`, SHA-256 locked by `spec/kernel.lock`), `ast-grep` + C99/docs + CMake/Ninja/ccache slots, Mode B SLO/autopsy calibrator, and `evolve-referee-slot` / `add-triplatform-api` project skills. |
| `mde-phase2a1`..`2a-fix` | Single-threaded serial Actor engine (`core/src/engine_actor.cpp`), immutable `SnapshotCell`, versioned catalog parser & 3-valued fail-closed targeting (`core/src/catalog_parser.cpp`), deterministic Test VM, bidirectional Host↔JS capability bridge, pure C99 ABI + ref-counted handle table (`include/mde/mde_c_api.h`), stateless tri-platform adapters & facades, and 8-seed deterministic stateful concurrency fuzzer. |
| `mde-phase2b` | Optional built-in QuickJS `2026-06-04` (`MDE_WITH_BUILTIN_QUICKJS=ON/OFF`), Core-Managed Duplex Pump (`core/src/engine_pump.cpp`), full ES2020 `quickjs_runtime.cpp`, tri-platform async facades, 12 real-JS golden vectors (`spec/vectors/phase2b_quickjs_vectors.json`), and 8-seed QuickJS stateful fuzzer. |
| `mde-phase2c0` | Referee Layer 3 hardening (UBSan `-fno-sanitize=enum`, `.hpp`/host-language assertion & skip-marker scan, `core_max_loc: 1600`, non-zero `checks_run` gate, tagged-main anti-cheat baseline, `git_hooks_active` advisory probe, `no-adapter-raw-engine` AST ban), runtime-agnostic `"ability:*"` lexical scoping (`core/src/js_bundle_envelope.cpp`), `engine_c_api.cpp` split with `RawEngineRef` + `guard_c` firewall, iOS legacy raw-pointer FFI retirement, and segmented version comparator fix. |
| `mde-phase2c1` | Opt-in runtime-agnostic CDN JS bundle compat shim (`module.exports` / `exports` / UMD / `__esModule.default`) + `spec/vectors/phase2c_compat_vectors.json`; pure C++ RFC 1321 MD5 (`core/src/md5.cpp`) + non-HOL-blocking `ArtifactLoader` worker pool & watchdog (`core/src/artifact_loader.cpp`) + local disk path vs `need_download`; throttled single-flight background catalog refresh (`core/src/engine_refresh.cpp`) with foreground fallback isolation; pure C99 `mde_observability_port_t` & `last_fallback_reason`; `external_runtime_e2e_test` proving `MDE_WITH_BUILTIN_QUICKJS=OFF` with `0` `JS_*` symbols. |
| `mde-phase2d` | Portable floating-point `mini_json.hpp` fallback for OpenHarmony libc++ 15 & iOS 15.0; tri-platform 2C-1 facade parity (`lastFallbackReason`, `triggerBackgroundRefresh`, snake_case config pass-through, Harmony `napi_module_register` constructor, Android `NativeEngine.loadNativeLibrary()`); real cross-compiled SDK packaging scripts (`packaging/build-{ios-xcframework,android-ndk,harmony-har,all}.sh`), manifests (`MdeDynamicEngine.podspec`, `build.gradle`, `oh-package.json5`, `build-profile.json5`), and [tri-platform-sdk-guide.md](docs/packaging/tri-platform-sdk-guide.md). |

### Verified Health Snapshot (`main` @ `ac1c9c4`)

- `./harness/doctor.sh`: `PASS | checks=13/13 | skipped=0`
- `./harness/verify-fast.sh`: `PASS | targets=27/27 | skipped=0` (ASan + UBSan)
- `./harness/verify-gate.sh --base main --no-selftest` (zero overrides): `PASS | targets=30/30 | GATE-LANE 3/3 | skipped=0`
- `./harness/verify-harness.sh`: `PASS | selftest=89 | skipped=0` (~300s)
- `./packaging/build-all.sh --out /tmp/mde-dist` (all 3 real mobile toolchains verified on host):
  - **iOS** (Xcode 27.2, deployment target `15.0`): `ios-arm64` (14816KB) + `ios-arm64-simulator` (14824KB), `mde_exports=56`, `js_symbols=0`
  - **Android** (NDK 29.0.14206865, API 24, `arm64-v8a`): `libmdenative.so` AArch64 ELF (14384KB), `jni_exports=28`, `mde_exports=56`, `js_symbols=0`, `cxx_leaks=0`, `mde-android.jar` 11 classes (`javac -Werror`)
  - **HarmonyOS** (DevEco OpenHarmony SDK, `arm64-v8a`): `libmdenative.so` AArch64 ELF (4604KB), `napi_exports=29`, `napi_module_register_refs=1`, `js_symbols=0`, `cxx_leaks=0`, staged HAR layout (`compatibleSdkVersion: 12`)
- Clean-room isolation & Layer 1 freeze: 100% verified; all `core/src/* <= 1600` LOC (`quickjs_runtime.cpp` 1539); all `adapters/** <= 200` LOC (max `mde_harmony_engine_napi.cpp` 168).

---

## 2. Locked Architectural Invariants (Preserve in Phase 3+)

1. **Zero Silent Internal Runtime Fallback**:
   - Built-in QuickJS (`MDE_WITH_BUILTIN_QUICKJS=ON`) is strictly for offline testing / RL-gym verification.
   - Production SDKs default to `MDE_WITH_BUILTIN_QUICKJS=OFF` (`0` `JS_*`/`_JS_*` symbols) with host-injected primary JS runtime + host-owned native JS engine fallback.
   - The core MUST NEVER silently switch runtimes or degrade internally; every failure surfaces deterministically via `mde_status_t`, `mde_engine_last_fallback_reason`, and `mde_observability_port_t`.
2. **Tier-A Microkernel Freeze**: NEVER edit `harness/kernel/**` or `spec/kernel.lock`; NEVER set `MDE_ALLOW_KERNEL_EDIT=1`.
3. **Stateless Adapters**: Every file under `adapters/**` MUST stay `<= 200` LOC, zero `std::mutex`/`std::thread`, zero `#include "core/..."`, zero raw `mde_engine_t*` or non-handle `mde_engine_*` calls, zero JNI `NewStringUTF`/`GetStringUTFChars`.
4. **Dual-Path Worker Shutdown**: `destroy_claimed_engine` routes `on_actor_thread`, `on_loader`, and `on_refresh` through `self_destruct` so Actor's `shutdown()` joins all workers cleanly with zero deadlock, zero detach-UAF, and zero engine leak.
5. **Host Facade Gate Contracts (`slot_04_host_facades.py`)**:
   - `platforms/ios/src/MdeDynamicEngine.mm` MUST keep `NSJSONReadingAllowFragments` (never `options:0`); do not add new `.mm`/`.swift` files without updating `slot_04` (requires protected-zone approval).
   - `tests/facades/ios_swift_facade_main.swift` MUST keep `vectors_run == 12` against `phase2a_engine_vectors.json`.
   - `platforms/harmony/ets/MdeDynamicEngine.ets` MUST retain `native.invokeSync(this.handle, requestJson);`.
   - `adapters/harmony/mde_harmony_module.cpp` exports MUST match `platforms/harmony/types/libmdenative/Index.d.ts` name + arity.
   - `platforms/android/java/mde/*.java` MUST remain JDK 8 `javac -Werror` compatible (no `--release`).

---

## 3. Remaining Gaps & Recommended Phase 3 Work

Everything below is ordered by engineering impact (from production drop-in blockers down to polish).

### P0 — Production Host Integration (Required Before Real App Rollout)

1. **Host-Side Production `mde_js_runtime_port_t` Adapter & Explicit Fallback Orchestrator**
   - `mde` provides the pure C99 `mde_js_runtime_port_t` contract and `external_runtime_e2e_test` proof, but does not yet include a real production host JS engine adapter (binding the host app's primary JS engine) or a platform native JS engine fallback adapter (iOS `JavaScriptCore` / Android V8 / HarmonyOS ArkTS JSVM).
   - Deliverable: Implement the host-side runtime adapter(s) and an upper-layer explicit fallback orchestrator that observes `mde_status_t` + `lastFallbackReason` + `mde_observability_port_t` and owns runtime-switching policy outside `mde_core`.
2. **Real Platform Pump Schedulers & Device/Simulator E2E Smoke**
   - Current tests drive `mde_engine_handle_pump_poll` / `reply_*` with mock providers on macOS host.
   - Deliverable: Reference host-side pump driver loops wired to real platform networking, local disk artifact cache, and host capability dispatchers (iOS `URLSession`/GCD, Android `OkHttp`/Executor, HarmonyOS `rcp`/`http`/TaskPool), plus real iOS Simulator / Android Emulator / HarmonyOS Emulator smoke verification.
3. **Host-Language Observability Forwarding (Optional)**
   - `mde_engine_handle_set_observability_port` is currently C99-only (directly usable from C/C++/ObjC++).
   - If Java / ArkTS / Swift host callers need structured `on_event` / `on_metric` callbacks without writing C++ glue, route them via a new Core Duplex Pump message kind (e.g. `MDE_PUMP_OBSERVABILITY`) rather than adding locks/threads to `adapters/**`.

### P1 — Referee & Verification Blind Spots

4. **ThreadSanitizer (TSan) Concurrency Gate Lane**
   - Current build runs **ASan + UBSan only** (no TSan). Both Phase 2C-0 (`ConstRawEngineRef` unlocked read) and Phase 2C-1 (`refresh_thread` × `Actor` self-destruct AB-BA deadlock) demonstrated that data races and subtle lock-order hazards pass ASan-only runs.
   - Deliverable: Add an explicit TSan build/test target (or Layer 3 slow gate lane via `evolve-referee-slot`) executing `engine_concurrency_test`, `artifact_loader_test`, `background_refresh_test`, `observability_test`, and `engine_stateful_fuzz_test`.
5. **Gate-Enforced `MDE_WITH_BUILTIN_QUICKJS=OFF` & `mini_json` Fallback Coverage**
   - Currently `-DMDE_WITH_BUILTIN_QUICKJS=OFF` (`0` `JS_*` symbols) and `-DMDE_MINI_JSON_NO_FLOAT_CHARCONV=1` (`vendor/third_party/mini_json.hpp` strtod/`%.17g` fallback, flagged as `F-aabb1f80022c` in `r-my0ygaxl-8cf1f4`) are verified manually / via packaging scripts, not automatically on every `verify-gate.sh` run.
   - Deliverable: Add a lightweight CMake/gate check compiling `mde_core` with `-DMDE_WITH_BUILTIN_QUICKJS=OFF -DMDE_MINI_JSON_NO_FLOAT_CHARCONV=1`, running `external_runtime_e2e_test` + `compat_shim_test` + a `mini_json` double round-trip parity test, and asserting `0` `JS_*` symbols.
6. **SLO Telemetry Hygiene (`./harness/calibrate.sh slo`)**
   - `.harness/metrics.jsonl` still retains one historical `verify-fast(no_cache=False)` entry (`31.129s > 10.0s`) from when UBSan was first enabled and triggered a cold rebuild of all 22 targets (subsequent warm runs are ~1.7s–7s). Rolling 10 clean warm `verify-fast` passes (or rotating metrics) restores `calibrate.sh slo` to `PASS | breaches=0`.

### P2 — Packaging Polish & Deferred Stage ③ Low Findings

7. **Multi-ABI Packaging Matrix (`F-36af5f89d189`)**
   - `packaging/build-android-ndk.sh` and `packaging/build-harmony-har.sh` currently verify `AArch64` unconditionally, so `--abi x86_64` or `--abi armeabi-v7a` fails the ELF machine assertion.
   - Deliverable: Map `$ABI` → expected ELF machine (`arm64-v8a` → `AArch64`, `armeabi-v7a` → `ARM`, `x86_64` → `X86-64`) and add multi-ABI `--abis` support in `build-android-ndk.sh`.
8. **iOS Swift Module Packaging & Symbol Visibility Check (`F-89f2c1333891`, `F-7d431c1a989e`)**
   - `platforms/ios/swift/MdeDynamicEngine.swift` is currently validated by `slot_04` (`ios_swift_facade_main.swift`) but not yet compiled into a `.swiftmodule` inside `MdeDynamicEngine.xcframework` or listed in `MdeDynamicEngine.podspec` `source_files`.
   - Also tighten `build-ios-xcframework.sh` symbol checks to distinguish private-external (`nm -m`) from public exported symbols when `-fvisibility=hidden` is used on static archives.
9. **Deferred Core Low Refinements (from Phase 2C-1 `r-my07mfk1-8e4cec`)**
   - `F-1918c97f76b2`: Enforce per-call timeout while parked in `pending_loads` (so an expired async/pump call settles at its own budget instead of waiting for `artifact_download_timeout_ms`).
   - `F-1c42bbe1ecda`: Fail coalesced waiters together if staged bytes fail `eval_module` instead of re-submitting sequential downloads per waiter.
   - `F-668acdaa0b76`: Propagate `artifact_download_timeout_ms` into pump-mode artifact waits and avoid re-issuing duplicate `MDE_PUMP_ARTIFACT_LOAD` requests on pump timeout.
10. **Deferred Minor Test & Spec Polish (from Phase 2D `r-my0ygaxl-8cf1f4`)**
    - `F-4a2455782816`: Guard `vectors.is_array() && !vectors.as_array().empty()` before `vectors.as_array()[0]` in `tests/adapters/android_engine_test.cpp:165`.
    - `F-50a19ca1dc9c`: Add behavioral assertions for the 6 snake_case Phase 2C-1 config keys in `tests/adapters/ios_engine_test.mm` / `AndroidFacadeTest.java` rather than asserting only handle non-zero.
    - `F-19980f430853`: Sync `docs/specs/2026-12-23-phase2d-sdk-packaging-spec.md` artifact filenames (`libmdenative.so`, `mde-android.jar`) with the shipped scripts.

---

## 4. Next-Session Startup Checklist

1. Confirm clean baseline on `main` @ `mde-phase2d` (`ac1c9c4`):
   ```bash
   cd /home/dev/compat
   git status --short --branch
   ./harness/verify-fast.sh
   ./packaging/build-all.sh --out /tmp/mde-dist && rm -rf /tmp/mde-dist
   ```
2. Pick the Phase 3 focus (P0 host JS runtime & pump integration, P1 TSan/`OFF` gate hardening, or P2 packaging/refinement polish) and cut a feature branch from `main`.
3. Follow the `writing-plans` 3-stage workflow (`Stage ① Plan Review` → `Stage ② Execution` → `Stage ③ code-review Plugin 3-Lens Acceptance`). Note that any P1 edit under `harness/**` or `spec/**` requires explicit user authorization via `evolve-referee-slot` (`MDE_ALLOW_PROTECTED_EDIT=1`), never touching `harness/kernel/**` or `spec/kernel.lock`.
