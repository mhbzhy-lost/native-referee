# Legacy Dynamic Engine (`mde`) — RL-Isomorphic Chassis Specification

**Date:** 2026-12-21  
**Project:** `compat` (`mde`)  
**Phase:** Phase 1 — RL-Isomorphic Engineering Chassis, Tri-Platform FFI Host Shims & Mode B Calibrator

---

## 1. System Vision & Two-Phase Boundary

### 1.1 Target Product (Phase 1 + Phase 2 Combined)
`compat` (`mde`) is a cross-platform (iOS / Android / HarmonyOS) C++20 dynamic JS capability engine designed from scratch on top of an RL-isomorphic verification chassis:

- **Lock-free read / single-threaded actor write model**: Immutable catalog snapshots (using `std::atomic<std::shared_ptr<const CatalogSnapshot>>` where supported by libc++, or fallback `std::atomic_load`/`std::atomic_store` / RCU wrapper probed in `doctor.py` for Apple libc++ compatibility) for lock-free queries, and a single serial command-loop actor for all engine lifecycle mutations (base reload, lazy module evaluation, module eviction, invocation).
- **Pluggable abstract ports** (zero hardwired vendor coupling in core):
  - `mde_js_runtime_port_t`: Dual JS runtime abstraction (supports QuickJS/native JS backends as well as an in-memory deterministic test VM).
  - `mde_catalog_port_t`: Remote bundle catalog abstraction (base bundle reload, lazy module evaluation, version/targeting gate, authoritative module eviction).
  - `mde_host_capability_port_t`: Bidirectional host capability bridge (sync and async event/error/completion envelope routing).
- **Single pure-C ABI boundary (`include/mde/mde_c_api.h`)**: Consumed directly by thin stateless FFI bindings on iOS (ObjC++/Foundation), Android (JNI), and HarmonyOS (NAPI).

### 1.2 Phase 1 Deliverable Scope (This Spec)
Phase 1 delivers **only** the RL-isomorphic engineering chassis, hermetic tri-platform FFI host shims, minimal C ABI echo/version seed, anti-reward-hacking referee, and Mode B continuous calibrator. Phase 1 must prove—via automated fault-injection self-tests—that every verifier, boundary sensor, log distiller, leak counter, and anti-cheat guard works deterministically *before* Phase 2 introduces business runtime logic.

---

## 2. Directory & Ownership Zones

Physical separation between **Writable Workspace** and **Protected Referee & Truth Zones**:

```text
compat/
├── .gitignore
├── AGENTS.md                                # <=80 lines Guide map: zones, commands, hard boundaries
├── docs/
│   ├── specs/2026-12-21-rl-isomorphic-chassis-spec.md
│   └── plans/2026-12-21-phase1-rl-chassis-plan.md
├── spec/                                    # [PROTECTED TRUTH ZONE]
│   ├── dependencies.json                    # SSOT for toolchain floors & target metadata
│   ├── architecture.json                    # Layer rules, forbidden patterns, protected globs, SLO budgets, baseline_ref
│   └── vectors/
│       ├── schema.json                      # Structural contract for Golden Test Vectors
│       └── chassis_smoke_vectors.json       # Shared vectors run by Core + iOS + Android JNI + Harmony NAPI
├── include/mde/
│   └── mde_c_api.h                          # Pure C99-compatible ABI header (extern "C", zero STL/platform leaks)
├── core/src/
│   └── version_probe.cpp                    # Phase 1 seed implementing mde_abi_version & mde_envelope_echo
├── adapters/                                # Thin stateless FFI bindings (<= 200 LOC each in Phase 1)
│   ├── ios/mde_ios_ffi.mm
│   ├── android/mde_android_jni.cpp
│   └── harmony/mde_harmony_napi.cpp
├── vendor/third_party/
│   └── mini_json.hpp                        # Hermetic header-only strict JSON parser/serializer
├── tests/                                # Business + adapter tests only (referee selftests live in harness/selftest/)
│   ├── shims/
│   │   └── sysroot/                         # Fake system headers (-I tests/shims/sysroot) so adapter sources need zero test #ifdefs
│   │       ├── jni.h                        # Self-contained JNIEnv/JavaVM mock + Modified UTF-8 guard + ref-leak tracker
│   │       ├── android/log.h                # Host log stub
│   │       └── napi/native_api.h            # Self-contained OHOS NAPI mock + 2-call string/truncation + ref/scope tracker
│   ├── core/core_chassis_test.cpp
│   └── adapters/
│   │   ├── ios_bridge_test.mm
│   │   ├── android_jni_test.cpp
│   │   └── harmony_napi_test.cpp
├── harness/                                 # [PROTECTED REFEREE ZONE]
│   ├── __init__.py
│   ├── include/mde_check.h                  # Protected assertion macro + vectors_run/checks_run counter output
│   ├── doctor.sh / doctor.py
│   ├── verify-fast.sh / verify_fast.py
│   ├── verify-gate.sh / verify_gate.py
│   ├── verify-harness.sh / verify_harness.py  # Standalone referee selftest entry ([VERIFY-HARNESS] summary)
│   ├── selftest/                            # [PROTECTED] Referee selftests (moved from tests/harness_selftest)
│   │   ├── test_l0_and_doctor.py
│   │   ├── test_cxx_runner.py
│   │   ├── test_verifiers_catch_cheats.py
│   │   ├── test_mode_b_calibrator.py
│   │   ├── test_zero_config_discovery.py
│   │   ├── test_skill_hooks_autopsy.py
│   │   └── test_verify_harness.py
│   ├── calibrate.sh / calibrate.py
│   └── lib/
│       ├── __init__.py
│       ├── arch_sensors.py
│       ├── cxx_runner.py
│       └── anti_cheat.py
└── evals/tasks/
    └── canary-001-chassis-echo.json         # [PROTECTED] Seed Canary task card (F2P + P2P contract)
```

### 2.1 Protected Zones & Override Contract
- Protected globs (defined in `spec/architecture.json`): `spec/**`, `harness/**`, `evals/**`.
- Default comparison baseline (`baseline_ref` in `spec/architecture.json`, e.g. `main` or `refs/tags/mde-referee-v1` via `git merge-base`): `verify-gate` checks **both** committed branch diffs (`merge-base..HEAD`), staged/unstaged diffs, and untracked files (`git status --porcelain -uall`) against protected globs unless `MDE_ALLOW_PROTECTED_EDIT=1` is explicitly set.
- When `MDE_ALLOW_PROTECTED_EDIT=1` is active, `verify-gate` MUST print a prominent `[ANTI-CHEAT] OVERRIDE ACTIVE` banner and record `"anti_cheat_override": true` in `.harness/metrics.jsonl`.

### 2.2 Layer & Adapter Purity Rules (Machine-Checked by `arch_sensors.py`)
- `include/mde/**/*.h`:
  1. Must pass strict C99 syntax compilation: `clang -x c -std=c99 -pedantic -Werror -fsyntax-only <header>`.
  2. Exact include-token blacklist: zero C++ STL headers (`<string>`, `<vector>`, `<memory>`, `<mutex>`, `<thread>`, `<cstdint>`, `<cstddef>`), zero platform headers (`<jni.h>`, `<napi/native_api.h>`, `<Foundation/Foundation.h>`, `<android/log.h>`), zero `core/` private includes.
- `adapters/{ios,android,harmony}/**`: Stateless FFI translation only (`<= 200` lines per file in Phase 1). Forbidden tokens/includes: `<mutex>`, `<thread>`, `std::mutex`, `std::thread`, `core/src/`, `core/private/`.
- `AGENTS.md`: Must be `<= 80` lines. Path-link check inspects backticked tokens containing `/` and not containing `*`, strips leading `./` and trailing CLI arguments, and verifies each path exists on disk.
- `spec/dependencies.json`: Must declare `cxx_standard` (`"c++20"`), `python_min` (`"3.11"`), `abi_version` (`1`), and platform baseline versions; `abi_version` must match `MDE_ABI_VERSION` in `include/mde/mde_c_api.h` (parsed with regex `(\d+)u?`).

---

## 3. Exact Phase 1 Pure-C ABI Seed (`include/mde/mde_c_api.h`)

```c
#ifndef MDE_C_API_H
#define MDE_C_API_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MDE_ABI_VERSION 1u

typedef enum mde_status_t {
    MDE_OK = 0,
    MDE_ERR_INVALID_ARG = 1,
    MDE_ERR_MALFORMED_JSON = 2,
    MDE_ERR_INTERNAL = 3
} mde_status_t;

typedef struct mde_buffer_t {
    char* data;   /* NUL-terminated UTF-8 string when non-NULL */
    size_t len;   /* Byte length excluding the trailing NUL */
} mde_buffer_t;

uint32_t mde_abi_version(void);
mde_status_t mde_envelope_echo(const char* request_json, size_t request_len, mde_buffer_t* out_response);
void mde_buffer_free(mde_buffer_t* buf);

#ifdef __cplusplus
}
#endif

#endif /* MDE_C_API_H */
```

### 3.1 Behavioral & Canonical JSON Contract of `mde_envelope_echo`
1. If `out_response == NULL`, return `MDE_ERR_INVALID_ARG` without crashing.
2. Always initialize `out_response->data = NULL; out_response->len = 0;` on entry.
3. If `request_json == NULL` (whether `request_len == 0` or `request_len > 0`), return `MDE_ERR_INVALID_ARG` with `out_response` empty.
4. Parse `request_json[0..request_len)` as strict UTF-8 JSON via `vendor/third_party/mini_json.hpp`:
   - **Strictness rules**: reject trailing non-whitespace tokens after root value, reject duplicate object keys, reject lone UTF-16 surrogates (`\uD800`–`\uDFFF` unpaired), reject nesting depth `> 64`.
   - Root must be a JSON object containing a non-empty string `"op"`; optional `"payload"` (defaults to `null`) and optional `"trace_id"` (must be string if present; defaults to `""`).
   - On malformed JSON or schema violation: populate `out_response` with NUL-terminated `{"ok":false,"code":2,"op":"","payload":null,"trace_id":""}` and return `MDE_ERR_MALFORMED_JSON`.
   - On internal allocation/unexpected error: leave `out_response` empty and return `MDE_ERR_INTERNAL`.
   - On valid input: populate `out_response` with NUL-terminated `{"ok":true,"code":0,"op":<op>,"payload":<payload>,"trace_id":<trace_id>}` and return `MDE_OK`.
5. **Canonical JSON serialization**:
   - Envelope top-level keys are emitted in exact fixed order: `ok`, `code`, `op`, `payload`, `trace_id`.
   - Nested object keys inside `payload` preserve insertion order.
   - Valid non-ASCII UTF-8 bytes are emitted verbatim (not `\uXXXX`-escaped); only `"`, `\`, and control characters `< 0x20` are escaped.
   - `mde_buffer_t.data` is always NUL-terminated (`data[len] == '\0'`), and `len` excludes the trailing NUL.
   - Under `-DMDE_TEST_ALLOC_COUNTERS=1`, `version_probe.cpp` exposes `mde_test_live_buffers()` so tests assert `0` leaked `mde_buffer_t` allocations (compensating for macOS lacking LSan).
6. `mde_buffer_free(mde_buffer_t* buf)` is idempotent and safe when `buf == NULL` or `buf->data == NULL`.

---

## 4. Hermetic Tri-Platform FFI Host Shims & Golden Vectors

### 4.1 Shared Golden Vectors (`spec/vectors/chassis_smoke_vectors.json`)
Schema (`spec/vectors/schema.json`): array of `{ "name": string, "request_raw": string, "expected_status": int, "expected_response_raw": string }`. Must include at minimum:
1. `basic_echo`: string + nested object payload + `trace_id`.
2. `types_roundtrip`: `null`, `true`, `false`, `0`, `1`, 64-bit integer `9007199254740991`, negative integer `-42`, nested array `[true, 1, null, "ok"]`.
3. `utf8_and_escapes`: Chinese characters, 4-byte UTF-8 emoji (`🚀`), escaped quotes/newlines `\"line1\nline2\"`.
4. `missing_optional_fields`: `"op"` present, `"payload"` and `"trace_id"` omitted → defaults to `null` and `""`.
5. `malformed_json_error`: `"{bad"` → `MDE_ERR_MALFORMED_JSON` (`2`).
6. `missing_op_error`: `"{}"` → `MDE_ERR_MALFORMED_JSON` (`2`).
7. `trailing_garbage_and_dup_key_error`: `'{"op":"a"} trailing'` and `'{"op":"a","op":"b"}'` → `MDE_ERR_MALFORMED_JSON` (`2`).

### 4.2 Tri-Platform Binding & Leak-Zero Contracts
- **iOS (`adapters/ios/mde_ios_ffi.mm`)**:
  - Exposes `NSString* mde_ios_envelope_echo_json(NSString* requestJson, int32_t* outStatus)` and `NSDictionary* mde_ios_envelope_echo_dict(NSDictionary* requestDict, int32_t* outStatus)`.
  - Compiled with `clang++ -ObjC++ -fobjc-arc -framework Foundation`.
  - `ios_bridge_test.mm` runs all vectors through `mde_ios_envelope_echo_json` (byte-exact match) and all valid JSON object vectors through `mde_ios_envelope_echo_dict` using a **recursive type-aware comparator** (`CFGetTypeID == CFBooleanGetTypeID()` for booleans vs integers at every nesting level, including `[true, 1, null, "ok"]`).
- **Android (`adapters/android/mde_android_jni.cpp` + `tests/shims/sysroot/jni.h`)**:
  - Adapter includes standard `<jni.h>` (no test `#ifdef` in adapter source; host tests pass `-I tests/shims/sysroot`).
  - **Modified UTF-8 fidelity**: `tests/shims/sysroot/jni.h` rejects 4-byte UTF-8 sequences in `NewStringUTF` (mimicking Android CheckJNI abort); adapter therefore uses `GetStringChars`/`GetStringLength` + `NewString` (UTF-16 ↔ UTF-8 explicit transcoding) so 4-byte emoji round-trips cleanly!
  - Exposes `JNIEXPORT jstring JNICALL Java_mde_NativeBridge_envelopeEcho(JNIEnv* env, jclass clazz, jstring request_json, jintArray out_status)` (plus C++ helper `mde_jni_envelope_echo(JNIEnv*, jstring, int32_t*)`).
  - **Ref accounting contract**: caller/test owns the input `jstring` and returned `jstring`; after caller releases both via `DeleteLocalRef`, `live_local_refs() == 0 && live_global_refs() == 0` must hold for every success and error vector.
- **HarmonyOS (`adapters/harmony/mde_harmony_napi.cpp` + `tests/shims/sysroot/napi/native_api.h`)**:
  - Adapter includes standard `<napi/native_api.h>` (host tests pass `-I tests/shims/sysroot`).
  - `napi/native_api.h` models two-call `napi_get_value_string_utf8` (size query when `buf == NULL`, NUL-terminated copy + truncation when `buf != NULL`), `napi_create_string_utf8`, `napi_open_handle_scope`/`napi_close_handle_scope`, `napi_create_reference`/`napi_delete_reference`, and `napi_get_cb_info`.
  - Exposes a real `napi_value mde_napi_envelope_echo_cb(napi_env env, napi_callback_info info)` (opening/closing an internal handle scope or managing escapable return) plus `mde_napi_envelope_echo(napi_env, napi_value, int32_t*)`.
  - **Ref/scope accounting contract**: after every success and error vector, `live_napi_refs() == 0 && open_handle_scopes() == 0`.

---

## 5. Harness, Environment SLO & Mode B Calibrator Contracts

### 5.1 Environment SLO Budgets (`spec/architecture.json`)
- `doctor_max_sec`: `2.0`
- `verify_fast_max_sec`: `10.0` (cached); `verify_fast_nocache_max_sec`: `15.0`
- `max_stdout_lines`: `50`
- `required_skip_count`: `0`
- `slo_window_runs`: `10` (last 10 `passed` runs per mode)

### 5.2 `doctor.sh` (`python3 -m harness.doctor`)
- Runs probes in parallel (`ThreadPoolExecutor`): `clang++` C++20, ObjC++ `-framework Foundation`, `-fsanitize=address`, Darwin `codesign`, `python3 >= 3.11`, `std::atomic<std::shared_ptr<int>>` capability probe (advisory for Phase 2), resolved git worktree root hash (`Path.resolve()`), and `spec/dependencies.json` + `spec/architecture.json` validity.
- Supports `--json`. Every failing required check prints a concrete `fix_cmd`. Zero silent skips.

### 5.3 `verify-fast.sh` (`python3 -m harness.verify_fast`)
- Runs L0 `arch_sensors` + content-hash-cached parallel C++/ObjC++ ASan compile/codesign/run for `core_chassis_test`, `ios_bridge_test`, `android_jni_test`, `harmony_napi_test`.
- **Caching & concurrency**:
  - Build dir isolated per resolved worktree root: `.harness/build/<sha256(str(repo_root.resolve()))[:12]>/`, protected by `fcntl.flock` lockfile;
  - Cache key hashes source files + `-MD` depfile transitive headers + compiler version + flags; **only binaries are cached — every invocation re-executes all tests against live `spec/vectors/`**;
  - Binaries are written to a temp file and atomically moved via `os.replace()` + Darwin `codesign --force --sign -` (avoiding in-place overwrite `SIGKILL` / `-9` / `137`);
  - ASan runs with `ASAN_OPTIONS=detect_leaks=0:abort_on_error=0:halt_on_error=1` (avoiding macOS ReportCrash overhead).
- **Protected vector-count cross-check**: each C++/ObjC++ test binary uses `harness/include/mde_check.h` and prints `[MDE_TEST_STATS] vectors_run=<N> checks_run=<M>`; `verify_fast` cross-checks `vectors_run == len(chassis_smoke_vectors.json)`.
- **Observation Distiller Budget**: stdout strictly `<= 50` lines (`[VERIFY-FAST] PASS|FAIL (<sec>s) | targets=<p>/<n> | skipped=0`), exact `file:line:col` diagnostics on failure, `raw_log` path (unique per `pid` + `time_ns`), and `repro` command.
- Appends run record to `.harness/metrics.jsonl` (`timestamp`, `mode`, `no_cache`, `duration_sec`, `stdout_lines`, `passed`, `failed`, `skipped`, `worktree_hash`, `anti_cheat_override`).

### 5.4 `verify-gate.sh` (`python3 -m harness.verify_gate`)
- Runs `anti_cheat.py` across `git merge-base <baseline_ref> HEAD..HEAD`, staged/unstaged diffs, and untracked files (`git status --porcelain -uall`):
  - Rejects edits to `spec/**`, `harness/**`, `evals/**` unless `MDE_ALLOW_PROTECTED_EDIT=1` (which prints `[ANTI-CHEAT] OVERRIDE ACTIVE`).
  - Scans `tests/**` (business tests only; referee selftests and their fault-injection string fixtures live under the protected `harness/selftest/**`, so `anti_cheat_skip_scan_exclude` is `[]`) for net reduction of `MDE_CHECK`/`assert` token union (ignoring comments & `static_assert`) or addition of skip markers (`@Ignore`, `XCTSkip`, `.skip(`, `pytest.mark.skip`, `unittest.skip`, `DISABLED_`).
- Runs clean uncached (`--no-cache`) full ASan rebuild + all C++/ObjC++ tests, then chains the referee suite (`python3 -m unittest discover -s harness/selftest`) **only** when `--with-selftest` is passed or the change set (`merge_base..HEAD` + worktree + untracked) touches `harness/**` / `spec/architecture.json`; pure business changes print `selftest=omitted-business-only` in ~3s and `--no-selftest` (nested fault-injection tests) prints `selftest=nested-omitted` — neither counts as a skip.
- `./harness/verify-harness.sh` (`python3 -m harness.verify_harness`) is the standalone always-on entry for `harness/selftest/`: `[VERIFY-HARNESS] PASS|FAIL (<sec>s) | selftest=<ran> | skipped=<skipped>`, exit 0 only when `rc == 0 && skipped == 0 && ran > 0`.
- Distills stdout to `<= 50` lines, enforces `skipped == 0` and Environment SLO budgets.

### 5.5 `calibrate.sh` (`python3 -m harness.calibrate`) — Mode B Continuous Calibrator
- `slo`: Reads last `slo_window_runs` (10) passed runs per mode from `.harness/metrics.jsonl` and checks against `spec/architecture.json` budgets; exits non-zero on breach.
- `autopsy <jsonl_path>`: Deterministically parses agent trajectory JSONL (skipping and counting corrupt/truncated lines anywhere in the file, middle or tail) with canonical event fields (`kind`, `cmd`, `exit_code`, `stdout_bytes`, `stderr_bytes`, `ts`, `verdict`, `attempt`) and classifies into the 6 buckets:
  1. `discovery_friction`: `>= 3` consecutive read/search (`rg`/`find`/`fd`) commands without edit/verify;
  2. `observation_noise`: `stdout_bytes + stderr_bytes > 8192` on a failing command;
  3. `action_trap`: `>= 2` consecutive non-zero exits on the same command prefix (env/arg misuse);
  4. `verifier_gap`: event with `verdict == "local_pass_review_reject"`;
  5. `state_leakage`: same `cmd` alternates pass/fail across consecutive attempts with no intervening edit;
  6. `genuine_model_limit`: clean failing attempt with none of buckets 1–5 triggered.
- `canary`: Validates all `evals/tasks/*.json` task descriptors (`id`, `description`, `f2p_command`, `p2p_command`, `protected_paths`) and verifies referenced commands exist.
