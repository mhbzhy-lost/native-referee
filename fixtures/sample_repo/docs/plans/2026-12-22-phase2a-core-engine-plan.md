# Phase 2A-1: Core Dynamic Engine & Tri-Platform FFI Implementation Plan

> **For agentic workers:** Implement this plan task-by-task in order. Work each step as written (test-first steps: write the test, watch it fail, implement minimally, watch it pass), check off each `- [ ]` step as it completes, and commit where the plan says commit. Do not start a task before the previous task's tests pass.

**Goal:** Build the clean-room Phase 2A-1 dynamic JS capability engine (catalog parser/targeting, deterministic Test VM, single-threaded Actor engine with lock-free read snapshots and bidirectional Host↔JS bridge, pure C99 ABI, and thin stateless iOS/Android/HarmonyOS FFI adapters) verified by golden vectors under `mde-referee-v4`.

**Architecture:** All mutable runtime state lives inside a single serial Actor thread processing a FIFO command queue; lock-free queries read an immutable `CatalogSnapshot` from a leaf `SnapshotCell`; three pure-C99 vtable ports (`mde_js_runtime_port_t`, `mde_catalog_port_t`, `mde_host_capability_port_t`) decouple core from JS runtime and host delivery. Platform adapters under `adapters/` remain strictly stateless transcode-and-forward layers (`<= 200` LOC per file) over `include/mde/mde_c_api.h`.

**Tech Stack:** C++20 (`clang++`, ASan, `-Wall -Wextra -Werror`), pure C99 public ABI, Objective-C++ ARC (`-framework Foundation`), Android JNI & HarmonyOS NAPI host shims (`tests/shims/sysroot/`), `vendor/third_party/mini_json.hpp`, `mde-referee-v4` (`./harness/verify-fast.sh`, `./harness/verify-gate.sh`).

**Spec:** [2026-12-22-phase2a-core-engine-spec.md](docs/specs/2026-12-22-phase2a-core-engine-spec.md)

## Global Constraints

- **Clean-room isolation**: Only `mde` / `mde_` / `compat` naming; zero legacy dependencies or external packages beyond system toolchain and `vendor/third_party/mini_json.hpp`.
- **Protected zones untouched during B-room coding**: Never edit `spec/**`, `harness/**`, `CMakeLists.txt`, `sgconfig.yml`, `AGENTS.md`, or `.agents/**`. *(Prerequisite Truth Freeze commits `spec/vectors/phase2a_catalog_vectors.json` and `spec/vectors/phase2a_engine_vectors.json` before Task 1 begins.)*
- **C99 Public Header (`include/mde/mde_c_api.h`)**: Only `<stddef.h>` and `<stdint.h>`; zero C++/STL/platform headers; zero-arg functions use `(void)`; keep `MDE_ABI_VERSION 1u`; Phase 1 functions (`mde_abi_version`, `mde_envelope_echo`, `mde_buffer_free`) remain unchanged.
- **Internal headers live in `core/src/`**: `CMakeLists.txt` does not add repo root or `core/include` to include paths, so internal headers live beside sources as `core/src/*.hpp`. Core sources include `"mde_internal.hpp"` directly; unit tests under `tests/core/` include `"../../core/src/mde_internal.hpp"` (never include any `.cpp`).
- **Public buffer allocator & numeric handle table**: External port callbacks MUST allocate `mde_buffer_t` outputs via `mde_buffer_copy_bytes()`; JNI and NAPI adapters MUST use core-managed monotonic `uint64_t` handles (`mde_engine_handle_create_json` / `mde_engine_handle_get` / `mde_engine_handle_destroy`, always `<< 2^53`) rather than casting raw pointers.
- **Registry-backed async tickets & heap `SyncCommandState`**: External async callbacks (`on_done`, `on_reply`) receive a `TicketRegistry` `ticket_id` (`weak_ptr`-backed) so late callbacks after timeout/destroy never UAF and cancelled providers never leak; sync commands write only into `std::shared_ptr<SyncCommandState>` (never caller stack `mde_buffer_t*`).
- **Zero C++20 deprecated `atomic_load(shared_ptr*)`**: `SnapshotCell` uses a leaf `std::mutex` guarding only `std::shared_ptr` swap/copy (never held across callbacks or I/O).
- **Adapter hard limits**: Every file in `adapters/` is `<= 200` LOC (target `<= 180` LOC), zero `std::mutex`, zero `std::thread`, zero `#include "core/..."`. Android JNI never calls `NewStringUTF` and always guards `GetArrayLength(out_status) >= 1`. HarmonyOS NAPI closes every `napi_handle_scope` on every return path.
- **Alloc & leak counters**: Every `mde_buffer_t` handed out calls `mde_test_note_buffer_alloc()` under `#ifdef MDE_TEST_ALLOC_COUNTERS`; every test asserts `mde_test_live_buffers() == 0` and `mde_test_live_engines() == 0`, calls `MDE_RECORD_VECTOR()` once per golden vector, and ends with `MDE_PRINT_STATS(); return MDE_TEST_EXIT_CODE();`.
- **No `core/src/*.cpp` includes in tests**: Tests declare prototypes or include `include/mde/mde_c_api.h` (or `"../../core/src/mde_internal.hpp"` only for unit-level core tests, never `.cpp`); `CMakeLists.txt` auto-links all `core/src/*.cpp`.
- **Performance & zero skip**: `./harness/verify-fast.sh` warm run `<= 10.0s`, stdout `<= 50` lines, `skipped=0`; all concurrency/timeout tests use small deterministic waits (`10–50ms`).
- **Commit convention**: `type(scope): 中文祈使句` (no trailing period, no AI signature).

## Review Focus

1. **Late callback after `fetch_catalog` timeout or `mde_engine_destroy`**: An async catalog provider firing `on_done` *after* timeout or engine destruction must see `abandoned == true` on a shared `FetchTicket` and never dereference the destroyed engine or stack frame (pinned in Task 4 `engine_concurrency_test.cpp`).
2. **Stale generation eviction / reload race**: An eviction or lazy-load result from `generation N` arriving after a base reload advanced to `generation N+1` must be dropped and never evict or overwrite a `generation N+1` loaded module (pinned in Task 4 `engine_concurrency_test.cpp`).
3. **Inline callback deadlock & Actor self-reentrancy**: `fetch_catalog` calling `on_done` synchronously on the caller thread must not deadlock; a JS handler attempting a blocking `mde_engine_invoke_sync` back into the same engine from the Actor thread must immediately return `MDE_ERR_REENTRANT` (pinned in Task 4 `engine_concurrency_test.cpp`).
4. **Reverse async bridge nested `data.status_code == 99` vs top-level `FINISH`**: Business payload containing `{"status_code": 99}` must NOT prematurely release the reverse callback; only top-level envelope `status_code == 99` releases it, and missing/throwing host ports must synthesize error + finish so `live_callbacks() == 0` (pinned in Task 4 `engine_actor_test.cpp`).
5. **Tri-platform hostile inputs (4-byte UTF-8 emoji, non-serializable ObjC objects, 0-length JNI `out_status`, unbalanced NAPI scopes)**: Every adapter must handle 4-byte emoji roundtrips, null/invalid handles, 0-length JNI out arrays, and non-serializable `NSDictionary` without crashing, leaking refs/scopes, or throwing `NSException` (pinned in Task 5 `{ios,android,harmony}_engine_test.{mm,cpp}`).

---

## File Structure

| File | Responsibility |
|---|---|
| `spec/vectors/phase2a_catalog_vectors.json` | *(Truth Freeze prerequisite)* 14 golden vectors for catalog parsing, targeting, semver, gating |
| `spec/vectors/phase2a_engine_vectors.json` | *(Truth Freeze prerequisite)* 12 golden vectors for engine sync/async/events/reverse bridge/reload/eviction (shared by Core + iOS + Android + HarmonyOS) |
| `include/mde/mde_c_api.h` | Pure C99 public ABI (Phase 1 functions + Phase 2A-1 types, ports, engine APIs) |
| `core/src/mde_internal.hpp` | Internal C++20 declarations (buffer helper, `SnapshotCell<T>`, catalog model, test VM factory, engine internals) |
| `core/src/mde_alloc.cpp` | Shared `mde_write_buffer`, `mde_test_note_engine_alloc`/`free`, `mde_test_live_engines` |
| `core/src/catalog_parser.cpp` | Strict catalog JSON parser, 6-segment key/MD5 validator, arbitrary-length semver comparator, 3-valued fail-closed targeting AST evaluator |
| `core/src/test_js_vm.cpp` | Built-in deterministic in-memory `mde_js_runtime_port_t` implementation with microtask queue & live callback counter |
| `core/src/capability_bridge.cpp` | Host→JS call envelope/event sanitization, reserved-key filter, JS→Host sync/async reverse bridge envelope mapping & generation guard |
| `core/src/engine_actor.cpp` | Single-threaded serial Actor loop, `SnapshotCell`, coalesced lazy load, hot reload, generation-guarded eviction, timeout budget & `FetchTicket` cancellation, C ABI implementation |
| `tests/shims/sysroot/jni.h` | Add `jlong` typedef to Android host shim |
| `tests/shims/sysroot/napi/native_api.h` | Add `Int64` kind + `napi_create_int64` / `napi_get_value_int64` to HarmonyOS host shim |
| `adapters/ios/mde_ios_engine_ffi.mm` | Stateless ObjC++ ARC engine FFI (`<= 180` LOC) with `NSDictionary*` normalization |
| `adapters/android/mde_android_utf16.hpp` | Shared stateless UTF-16 ↔ UTF-8 helpers (`<= 90` LOC) reused by both Android JNI adapters |
| `adapters/android/mde_android_engine_jni.cpp` | Stateless Android JNI engine FFI (`<= 180` LOC, UTF-16 safe, `out_status` length guarded) |
| `adapters/harmony/mde_harmony_engine_napi.cpp` | Stateless HarmonyOS NAPI engine FFI (`<= 180` LOC, balanced `napi_handle_scope`) |
| `tests/core/catalog_parser_test.cpp` | Catalog parser & targeting golden vector test (14 vectors) |
| `tests/core/test_js_vm_test.cpp` | Deterministic Test VM unit test (uses default smoke vectors + VM assertions) |
| `tests/core/engine_actor_test.cpp` | Full engine & bidirectional bridge golden vector test (12 vectors) |
| `tests/core/engine_concurrency_test.cpp` | Multi-threaded read/write stress, coalesced lazy load, timeout/late-callback UAF, inline callback, stale generation eviction, reentrancy test |
| `tests/adapters/ios_engine_test.mm` | iOS engine FFI parity over 12 golden vectors + non-serializable & normalization checks |
| `tests/adapters/android_engine_test.cpp` | Android JNI engine FFI parity over 12 golden vectors + emoji UTF-16, 0-length out-array & ref leak checks |
| `tests/adapters/harmony_engine_test.cpp` | HarmonyOS NAPI engine FFI parity over 12 golden vectors + open scope & ref leak checks |

---

## Prerequisite: Protected Truth Zone Freeze (Main Agent, Human-Approved)

Before Room B starts Task 1, freeze the two golden vector files on the feature branch base:
- Create `spec/vectors/phase2a_catalog_vectors.json` (14 entries conforming to the explicit Phase 2A catalog vector schema in Spec §5.1)
- Create `spec/vectors/phase2a_engine_vectors.json` (12 entries conforming to the explicit multi-step replay schema in Spec §5.2)
- Validate JSON array structure & exact entry counts (`14` and `12`), run `./harness/verify-fast.sh`, and commit on the feature branch with explicit human authorization for `spec/vectors/` only. Room B works strictly from this base commit and never modifies `spec/`.

---

## Tasks

### Task 1: Pure C99 Engine ABI Header & Shared Core Internal Primitives

**Depends on:** `none` (foundation for Tasks 2–5)

**Files:**
- Modify: `include/mde/mde_c_api.h`
- Create: `core/src/mde_internal.hpp`
- Create: `core/src/mde_alloc.cpp`
- Test: `tests/core/core_abi_surface_test.cpp`

**Interfaces:**
- Consumes: Existing `mde_abi_version`, `mde_envelope_echo`, `mde_buffer_free`, `mde_test_note_buffer_alloc`, `mde_test_note_buffer_free`, `mde_test_live_buffers` from `core/src/version_probe.cpp`.
- Produces:
  - Pure C99 declarations in `include/mde/mde_c_api.h`:
    - Extended `mde_status_t` (`0..12`), `mde_sync_outcome_t` (`0..3`), `mde_event_kind_t` (`0..2`).
    - Callback typedefs:
      - `typedef void (*mde_call_emit_fn)(const char* call_id, mde_event_kind_t kind, const char* event_name, const char* payload_json, size_t payload_len, mde_status_t status, void* user_data);`
      - `typedef void (*mde_catalog_done_fn)(mde_sync_outcome_t outcome, int32_t fallback_code, const char* catalog_json, size_t catalog_len, void* user_data);`
      - `typedef void (*mde_host_reply_fn)(const char* envelope_json, size_t envelope_len, void* user_data);`
      - `typedef mde_status_t (*mde_reverse_sync_fn)(void* bridge_user_data, const char* ability, const char* api, const char* params_json, size_t params_len, mde_buffer_t* out_envelope_json);`
      - `typedef mde_status_t (*mde_reverse_async_fn)(void* bridge_user_data, const char* ability, const char* api, const char* params_json, size_t params_len, mde_host_reply_fn on_reply, void* reply_user_data);`
    - Port structs: `mde_js_runtime_port_t`, `mde_catalog_port_t`, `mde_host_capability_port_t`, `mde_engine_config_t`, opaque `typedef struct mde_engine mde_engine_t;`.
    - All engine, buffer-copy (`mde_buffer_copy_bytes`), handle-table (`mde_engine_handle_create_json` / `mde_engine_handle_get` / `mde_engine_handle_destroy`), and cancellation (`mde_engine_cancel_call`) C99 function prototypes listed in Spec §3.3.
  - Internal C++20 helpers in `core/src/mde_internal.hpp` & `core/src/mde_alloc.cpp`:
    - `mde_status_t mde::write_buffer(const std::string& s, mde_buffer_t* out);` and `extern "C" mde_status_t mde_buffer_copy_bytes(const char* data, size_t len, mde_buffer_t* out_buf);`
    - `template <typename T> class mde::SnapshotCell` (leaf `std::mutex` guarding `std::shared_ptr<const T>` `load()` and `store()`).
    - `template <typename T> class mde::TicketRegistry` (monotonic `uint64_t` ID → `std::weak_ptr<T>` registry for UAF-free / leak-free external async callbacks).
    - `extern "C" size_t mde_test_live_engines(void);` + `mde::note_engine_alloc()` / `mde::note_engine_free()`.
    - Internal `mde::CatalogEntry`, `mde::CatalogSnapshot`, `mde::TargetContext`, `mde::CatalogParseResult` structs used by Tasks 2 & 4.
    - Internal `mde_js_runtime_port_t mde::make_default_test_vm_port();` declaration (implemented in Task 3).

- [ ] **Step 1: Write failing test `tests/core/core_abi_surface_test.cpp`**

Include `"mde/mde_c_api.h"` and `"../../core/src/mde_internal.hpp"`. Verify C99 ABI constants (`MDE_OK == 0`, `MDE_ERR_REENTRANT == 7`, `MDE_ERR_ENGINE_STOPPED == 11`, `MDE_ERR_HOST_BRIDGE == 12`, `MDE_SYNC_NO_DELIVERY == 1`), `mde_test_live_engines() == 0`, `mde_buffer_copy_bytes` + `mde_buffer_free` roundtrip with `mde_test_live_buffers() == 0`, and `mde::TicketRegistry` lookup/expiry behavior while iterating `argv[1]` (`chassis_smoke_vectors.json`) with `MDE_RECORD_VECTOR()`.

- [ ] **Step 2: Run fast verification to confirm RED**

Run: `./harness/verify-fast.sh --filter core_abi_surface_test`
Expected: FAIL (compile error: missing new enum values / `mde_internal.hpp`).

- [ ] **Step 3: Extend `include/mde/mde_c_api.h` and implement `core/src/mde_internal.hpp` + `core/src/mde_alloc.cpp`**

Keep `include/mde/mde_c_api.h` strictly pure C99 (`<stddef.h>`, `<stdint.h>` only, `(void)` for zero-arg functions). Implement `mde::write_buffer` using `std::malloc` + `mde_test_note_buffer_alloc()` and `mde_test_live_engines()` using `std::atomic<size_t>`.

- [ ] **Step 4: Run fast verification to confirm GREEN (including C99 header L0 check)**

Run: `./harness/verify-fast.sh`
Expected: `[VERIFY-FAST] PASS` with `skipped=0`, all 6 targets passing, C99 strict check green.

- [ ] **Step 5: Commit**

```bash
git add include/mde/mde_c_api.h core/src/mde_internal.hpp core/src/mde_alloc.cpp tests/core/core_abi_surface_test.cpp
git commit -m "feat(core): 扩展纯 C99 引擎接口与内部快照分配原语"
```

---

### Task 2: Catalog Protocol Parser, Strict Semver Comparator & 3-Valued Targeting Evaluator

**Depends on:** `Task 1` *(Parallelizable with Task 3 — strictly disjoint files)*

**Files:**
- Create: `core/src/catalog_parser.cpp`
- Test: `tests/core/catalog_parser_test.cpp`

**Interfaces:**
- Consumes: `mde::CatalogEntry`, `mde::CatalogSnapshot`, `mde::TargetContext`, `mde::CatalogParseResult` from `core/src/mde_internal.hpp`; `mini_json.hpp`.
- Produces (declared in `core/src/mde_internal.hpp`, defined in `core/src/catalog_parser.cpp`):
  - `int mde::compare_versions(const std::string& a, const std::string& b, bool* out_valid);`
  - `bool mde::is_valid_md5_lower32(const std::string& s);`
  - `enum class mde::TriBool { False, True, Unknown };`
  - `mde::TriBool mde::eval_target_expr(const mini_json::Value& expr, const mde::TargetContext& ctx);`
  - `mde::CatalogParseResult mde::parse_catalog_json(const char* json, size_t len, const mde::TargetContext& ctx);`

- [ ] **Step 1: Write failing test `tests/core/catalog_parser_test.cpp`**

Declare `MDE_SET_VECTOR_FILE("spec/vectors/phase2a_catalog_vectors.json")`. Load the 14 golden vectors, call `MDE_RECORD_VECTOR()` once per vector, invoke `mde::parse_catalog_json` with each vector's `context` and `catalog`, and assert:
- `accepted` (whole-doc accept/reject), `has_base`, `base_version`, sorted `ability_names`, expected `callable_apis`, `skipped_entries` count, and normalized empty optional fields.
- Also directly test `mde::compare_versions` (huge 25-digit numeric segment comparison, `1.2.0-beta < 1.2.0`, invalid version returns `*out_valid == false`) and `mde::eval_target_expr` (`Unknown` & `not(Unknown) == Unknown`, `and(False, Unknown) == False`, `or(True, Unknown) == True`).

- [ ] **Step 2: Run test to verify RED**

Run: `./harness/verify-fast.sh --filter catalog_parser_test`
Expected: FAIL (undefined symbols `parse_catalog_json`, `compare_versions`, `eval_target_expr`).

- [ ] **Step 3: Implement `core/src/catalog_parser.cpp`**

Implement:
- Exact digit-string comparison per dotted segment (leading zeros trimmed, length compare then lexicographical compare) plus pre-release suffix ordering (`-alpha < release`).
- Strict 32-char lowercase hex `[0-9a-f]` MD5 validation and 6-segment non-empty `entry_key` check.
- Recursive 3-valued targeting AST evaluator supporting `eq`, `neq`, `in`, `gte`, `lte`, `semver_gte`, `semver_lt`, `and`, `or`, `not` (missing field or type mismatch → `Unknown`; top-level entry match requires `TriBool::True`).
- Scope filter (`schema_version == 2`, exact match on `env`, `platform`, `app_id`; mismatch rejects entire document), base-unique selection (highest version/priority), ability gating (`has_base`, `min_base_version <= base.semver`), and graceful `apis` degradation to empty set.

- [ ] **Step 4: Run verification to confirm GREEN**

Run: `./harness/verify-fast.sh`
Expected: `[VERIFY-FAST] PASS`, `catalog_parser_test` reports `vectors=14`, `skipped=0`.

- [ ] **Step 5: Commit**

```bash
git add core/src/catalog_parser.cpp tests/core/catalog_parser_test.cpp
git commit -m "feat(core): 实现目录协议解析、版本比较与三值目标表达式求值"
```

---

### Task 3: Built-In Deterministic In-Memory Test JS VM (`mde_js_runtime_port_t`)

**Depends on:** `Task 1` *(Parallelizable with Task 2 — strictly disjoint files)*

**Files:**
- Create: `core/src/test_js_vm.cpp`
- Test: `tests/core/test_js_vm_test.cpp`

**Interfaces:**
- Consumes: `mde_js_runtime_port_t`, `mde::write_buffer` from `include/mde/mde_c_api.h` & `core/src/mde_internal.hpp`; `mini_json.hpp`.
- Produces:
  - `mde_js_runtime_port_t mde::make_default_test_vm_port();` (declared in `core/src/mde_internal.hpp`, defined in `core/src/test_js_vm.cpp`).
  - Optional test hook `void mde::test_vm_set_reenter_callback(mde_js_runtime_port_t* port, void (*fn)(void*), void* user_data);` so Task 4 can deterministically trigger Actor reentrancy from inside JS execution.

- [ ] **Step 1: Write failing test `tests/core/test_js_vm_test.cpp`**

Consume `argv[1]` (`chassis_smoke_vectors.json`, 8 vectors with `MDE_RECORD_VECTOR()`), plus unit tests exercising `mde::make_default_test_vm_port()`:
- Base load success & simulated base load failure (`{"kind":"base","fail":true}`) leaving context clean and retryable.
- Ability eval (`sync_result`, `async_stream`, `throw`, `non_serializable`, `reverse_sync`, `reverse_async`), `evict_module` removing the ability (and safely handling special/injection names like `"a';drop();"` and eviction before base load).
- Microtask queue draining and `live_callbacks(ctx) == 0` after `reset_context` and `destroy`, plus `mde_test_live_buffers() == 0`.

- [ ] **Step 2: Run test to verify RED**

Run: `./harness/verify-fast.sh --filter test_js_vm_test`
Expected: FAIL (undefined symbol `make_default_test_vm_port`).

- [ ] **Step 3: Implement `core/src/test_js_vm.cpp`**

Implement all `mde_js_runtime_port_t` callbacks over a self-contained C++ state object:
- Parses JSON-declarative base/ability scripts per Spec §4.5; supports `"$params"` substitution in `sync_result`.
- Executes `async_stream` events (including duplicate terminal result tests so the bridge can prove exactly-once filtering), `throw` structured errors, `non_serializable` sentinel, `reverse_sync` & `reverse_async` calls through the registered host bridge hooks, and `reenter_hook`.
- Tracks active async/reverse callbacks in a `live_callback_count` counter; `reset_context` and `destroy` drop all modules/pending microtasks and reset live callbacks to `0`.

- [ ] **Step 4: Run verification to confirm GREEN**

Run: `./harness/verify-fast.sh`
Expected: `[VERIFY-FAST] PASS`, `test_js_vm_test` green, `skipped=0`.

- [ ] **Step 5: Commit**

```bash
git add core/src/test_js_vm.cpp tests/core/test_js_vm_test.cpp
git commit -m "feat(core): 实现确定性内存测试 JS 运行时端口"
```

---

### Task 4: Single-Threaded Actor Engine, Snapshot Cell, Timeout Budget & Bidirectional Capability Bridge

**Depends on:** `Task 1`, `Task 2`, `Task 3`

**Files:**
- Create: `core/src/capability_bridge.cpp`
- Create: `core/src/engine_actor.cpp`
- Test: `tests/core/engine_actor_test.cpp`
- Test: `tests/core/engine_concurrency_test.cpp`

**Interfaces:**
- Consumes: `mde::parse_catalog_json` (Task 2), `mde::make_default_test_vm_port` (Task 3), `mde::SnapshotCell` & `mde::write_buffer` (Task 1).
- Produces: Complete implementation of every `mde_engine_*` function declared in `include/mde/mde_c_api.h` (Spec §3.3).

- [ ] **Step 1: Write failing golden-vector test `tests/core/engine_actor_test.cpp` and concurrency/Review-Focus test `tests/core/engine_concurrency_test.cpp`**

- `engine_actor_test.cpp`: Declares `MDE_SET_VECTOR_FILE("spec/vectors/phase2a_engine_vectors.json")`. Drives all 12 golden vectors (sync echo + UTF-8/emoji, auto `call_id`, streaming named + unmapped generic event + reserved `then`/`__proto__` filtering, duplicate terminal settlement ignored, nested JS error preservation, cyclic non-serializable degradation to `null`, unknown ability/API `MDE_ERR_NOT_FOUND`, reverse JS→Host sync success & empty `NONE`/`FINISH` mapped to error preserving original status code, reverse JS→Host async with nested `data.status_code == 99` NOT releasing early until top-level `FINISH`, missing/throwing host port synthesizing error + finish, hot-reload version replacement & authoritative removal eviction). Asserts `mde_test_live_buffers() == 0`, `mde_test_live_engines() == 0`, and `live_callbacks == 0`.
- `engine_concurrency_test.cpp`: Consumes `argv[1]` (8 vectors with `MDE_RECORD_VECTOR()`) and pins Review Focus items #1–#4:
  1. **Late callback after timeout / destroy (Review Focus #1)**: Mock `mde_catalog_port_t` delays `on_done` by `30ms` while `mde_engine_sync_catalog` uses `10ms` timeout → returns `MDE_ERR_TIMEOUT`, verifies `cancel_request` called with exact `request_id`, destroys engine, lets delayed thread fire `on_done` → zero crash/UAF/leak under ASan. Also verifies `mde_engine_invoke_sync` timeout returns `MDE_ERR_TIMEOUT` cleanly while a slow command finishes later into heap `SyncCommandState` without stack UAF or buffer leak.
  2. **Inline callback deadlock prevention & epoch discard (Review Focus #3)**: Mock `mde_catalog_port_t` calls `on_done` synchronously inside `fetch_catalog` → returns `MDE_OK` without deadlocking and settles once; replacing/clearing catalog port OR calling `mde_engine_apply_catalog_json` mid-sync increments `catalog_source_epoch` and discards the stale fetch result.
  3. **Stale generation eviction / reload race & coalesced lazy load (Review Focus #2)**: 8 reader threads concurrently call `is_ready` / `has_ability` while 4 caller threads concurrently invoke the same unloaded ability (asserts `eval_script` called **exactly once** for base and **exactly once** for the ability); simulates stale-generation eviction after base reload and asserts newer-generation module survives.
  4. **Actor self-reentrancy rejection (Review Focus #3)**: Uses `test_vm_set_reenter_callback` to invoke `mde_engine_invoke_sync` from inside the Actor thread → returns `MDE_ERR_REENTRANT` immediately; also verifies `mde_engine_cancel_call` settles an active async call cleanly with `MDE_ERR_CANCELLED` and no further `on_event` fires.
  5. **Duplicate `call_id` supersede & destroy-while-inflight**: Active async call with same `call_id` settles old call with `MDE_ERR_SUPERSEDED`; destroying engine while async call is pending settles it once with `MDE_ERR_ENGINE_STOPPED`.

- [ ] **Step 2: Run tests to verify RED**

Run: `./harness/verify-fast.sh --filter engine_actor_test`
Expected: FAIL (undefined `mde_engine_*` symbols).

- [ ] **Step 3: Implement `core/src/capability_bridge.cpp` and `core/src/engine_actor.cpp`**

- `capability_bridge.cpp`:
  - Request JSON parser, auto `call_id` generator, reserved key set (`then`, `catch`, `finally`, `__proto__`, `constructor`, `prototype`), explicit vs generic `"onEvent"` routing, exactly-once `ActiveCallRegistry` (duplicate `call_id` supersedes prior call), non-serializable fallback to `null`, exception isolation around callbacks.
  - Reverse JS→Host sync & async bridge: input validation + non-object coercion to `{}`, sync `NONE`/`FINISH` empty-payload error mapping, async top-level-only `FINISH` (`99`) release, generation-tagged `ReverseCallbackRegistry`, missing/throwing host port error+finish synthesis.
- `engine_actor.cpp`:
  - `mde_engine` struct owning `SnapshotCell<CatalogSnapshot>`, `std::atomic<int32_t> last_fallback_code`, `std::atomic<uint64_t> catalog_source_epoch`, Actor FIFO queue (`std::mutex` + `std::condition_variable` + dedicated `std::thread`), `thread_local const mde_engine* g_current_actor_engine` for `MDE_ERR_REENTRANT`, `uint64_t context_generation`, `loaded_base_key`/`md5`, `loaded_modules`, and `std::shared_ptr<FetchTicket>` for timeout cancellation & inline/async once-only settlement.
  - All C ABI functions wrapped in `try { ... } catch (...) { return MDE_ERR_INTERNAL; }` and tracking engine allocation via `mde::note_engine_alloc()` / `mde::note_engine_free()`.

- [ ] **Step 4: Run full fast verification to confirm GREEN under ASan**

Run: `./harness/verify-fast.sh`
Expected: `[VERIFY-FAST] PASS` with `engine_actor_test` (`vectors=12`), `engine_concurrency_test`, and all prior tests green (`skipped=0`, `< 2s`).

- [ ] **Step 5: Commit**

```bash
git add core/src/capability_bridge.cpp core/src/engine_actor.cpp tests/core/engine_actor_test.cpp tests/core/engine_concurrency_test.cpp
git commit -m "feat(core): 实现单线程状态机引擎、快照隔离与双向能力桥"
```

---

### Task 5: Thin Stateless Tri-Platform FFI Bindings & Host Shim Parity Tests

**Depends on:** `Task 4` *(iOS, Android, and HarmonyOS adapter/test pairs are internally disjoint)*

**Files:**
- Modify: `tests/shims/sysroot/jni.h`
- Modify: `tests/shims/sysroot/napi/native_api.h`
- Create: `adapters/android/mde_android_utf16.hpp`
- Modify: `adapters/android/mde_android_jni.cpp` (reuse `mde_android_utf16.hpp`)
- Create: `adapters/ios/mde_ios_engine_ffi.mm`
- Create: `adapters/android/mde_android_engine_jni.cpp`
- Create: `adapters/harmony/mde_harmony_engine_napi.cpp`
- Test: `tests/adapters/ios_engine_test.mm`
- Test: `tests/adapters/android_engine_test.cpp`
- Test: `tests/adapters/harmony_engine_test.cpp`

**Interfaces:**
- Consumes: Pure C99 engine APIs from `include/mde/mde_c_api.h` (Task 1 & 4).
- Produces:
  - `tests/shims/sysroot/jni.h`: `typedef int64_t jlong;`
  - `tests/shims/sysroot/napi/native_api.h`: `Int64` value kind + `napi_create_int64` / `napi_get_value_int64`.
  - iOS exports in `adapters/ios/mde_ios_engine_ffi.mm` (`<= 180` LOC, Spec §4.6).
  - Android JNI exports in `adapters/android/mde_android_engine_jni.cpp` (`<= 180` LOC, Spec §4.6).
  - HarmonyOS NAPI exports in `adapters/harmony/mde_harmony_engine_napi.cpp` (`<= 180` LOC, Spec §4.6).

- [ ] **Step 1: Extend host shims (`jni.h`, `napi/native_api.h`) and write failing tri-platform adapter tests**

- Add `typedef int64_t jlong;` to `tests/shims/sysroot/jni.h` and `Int64` + `napi_create_int64`/`napi_get_value_int64` to `tests/shims/sysroot/napi/native_api.h`.
- Create `tests/adapters/ios_engine_test.mm`, `tests/adapters/android_engine_test.cpp`, and `tests/adapters/harmony_engine_test.cpp`:
  - All three declare `MDE_SET_VECTOR_FILE("spec/vectors/phase2a_engine_vectors.json")` and run all 12 golden vectors through their respective FFI bindings, asserting identical status codes, parsed JSON payloads, `mde_test_live_buffers() == 0`, and `mde_test_live_engines() == 0`.
  - Pin Review Focus #5:
    - iOS: non-serializable `NSDictionary` (`@{@"bad": [NSObject new]}`) returns `nil` with `MDE_ERR_MALFORMED_JSON` and zero `NSException`; scalar/array/nil payloads normalize to `NSDictionary*`.
    - Android: 4-byte UTF-8 emoji roundtrip via UTF-16 (`NewString`), arbitrary invalid/destroyed `jlong` handle (`0`, `999999`) returns `MDE_ERR_INVALID_ARG` / `JNI_FALSE` without crashing, 0-length `out_status` `jintArray` produces no JNI pending exception, `mde_jni_test_live_local_refs(env) == 0` and `live_global_refs == 0`.
    - HarmonyOS: 4-byte UTF-8 emoji roundtrip, arbitrary invalid/destroyed `int64` handle (`0`, `999999`) returns `MDE_ERR_INVALID_ARG` / `0` without crashing, invalid arg paths keep `mde_napi_test_open_scopes(env) == 0` and `mde_napi_test_live_refs(env) == 0`.

- [ ] **Step 2: Run fast verification to verify RED**

Run: `./harness/verify-fast.sh --filter ios_engine_test`
Expected: FAIL (undefined iOS/Android/Harmony engine FFI symbols).

- [ ] **Step 3: Implement `adapters/ios/mde_ios_engine_ffi.mm`, `adapters/android/mde_android_utf16.hpp` + `adapters/android/mde_android_engine_jni.cpp`, and `adapters/harmony/mde_harmony_engine_napi.cpp`**

Keep every file `<= 180` LOC, strictly stateless (no `std::mutex`, no `std::thread`, no `#include "core/..."`), using `mde_engine_handle_create_json` / `mde_engine_handle_get` / `mde_engine_handle_destroy` on Android & HarmonyOS (so adapters remain stateless, safe against arbitrary forged handles, and JS-Number 53-bit safe) and `mde_engine_create_json` on iOS; use UTF-16 transcoding on Android (`mde_android_utf16.hpp`), balanced `napi_handle_scope` on HarmonyOS, and safe `[NSJSONSerialization isValidJSONObject:]` guard + `NSDictionary*` normalization on iOS. Reverse-bridge golden vectors attach a mock `mde_host_capability_port_t` via `mde_engine_set_host_port`.

- [ ] **Step 4: Run full fast verification + full business merge gate**

Run: `./harness/verify-fast.sh && ./harness/verify-gate.sh --base <truth-freeze-sha>`
Expected:
- `[VERIFY-FAST] PASS` (all 13 targets passing: 5 existing + 8 new, `skipped=0`, warm run `<= 10s`, stdout `<= 50` lines, all L0 ast-grep & LOC checks green).
- `[VERIFY-GATE] PASS` (`skipped=0`, zero protected-zone violations relative to `<truth-freeze-sha>`).

- [ ] **Step 5: Commit**

```bash
git add tests/shims/sysroot/jni.h tests/shims/sysroot/napi/native_api.h adapters/android/mde_android_utf16.hpp adapters/android/mde_android_jni.cpp adapters/ios/mde_ios_engine_ffi.mm adapters/android/mde_android_engine_jni.cpp adapters/harmony/mde_harmony_engine_napi.cpp tests/adapters/ios_engine_test.mm tests/adapters/android_engine_test.cpp tests/adapters/harmony_engine_test.cpp
git commit -m "feat(adapters): 补齐三端无状态引擎 FFI 胶水与黄金向量一致性测试"
```

---

## Independent Plan Review Record (Stage ①)

- **Reviewer**: `pi-worker heavy` (`Kimi-K3.1-Pro`, `readOnly: true`, task `a297594b-28cd-4e77-8e92-1518ef46e10f`)
- **Findings Applied (11 Critical + 2 Minor — 0 Unresolved)**:
  1. Explicit Phase 2A catalog & multi-step engine golden vector schemas documented in Spec §5 (decoupled from Phase 1 echo `schema.json`).
  2. Added public `mde_buffer_copy_bytes()` in `include/mde/mde_c_api.h` so external port callbacks share the exact allocator & `mde_test_note_buffer_alloc()` counter.
  3. Added `mde::TicketRegistry` (`uint64_t` → `weak_ptr`) for external async callbacks (`on_done` / `on_reply`) and explicit `mde_engine_cancel_call()` + destroy-joins-actor guarantee for caller `user_data` lifetime.
  4. Pinned `FetchTicket` mutex/cv state machine running `fetch_catalog` on the caller thread (never blocking Actor thread), closing inline `on_done` / `request_id` races.
  5. Pinned heap `std::shared_ptr<SyncCommandState>` for `invoke_sync` / `eval_script` so timed-out calls never write into caller stack pointers or leak buffers.
  6. Documented no-destroy-from-callback contract plus defensive self-thread check in `mde_engine_destroy` preventing `std::system_error` self-join across `extern "C"`.
  7. Clarified reverse async `1..98` (`type: "result"` / named events) vs sole terminal release `status_code == 99` (`FINISH`).
  8. Pinned complete Target AST JSON node shapes (`field`/`value`/`values`/`args`/`arg`) and deterministic 3-level winner tie-break (`semver` → `priority` → `entry_key`).
  9. Pinned version/semver fields as JSON strings (optional `int64` coerced to string) to avoid `mini_json` `double` precision loss on huge numbers.
  10. Pinned `catalog_source_epoch` increment on `mde_engine_apply_catalog_json` & `mde_engine_clear_catalog` so stale fetches cannot overwrite direct apply.
  11. Replaced raw pointer casting in JNI/NAPI with core-managed monotonic `uint64_t` handle table (`mde_engine_handle_create_json` / `mde_engine_handle_get` / `mde_engine_handle_destroy`), eliminating arbitrary invalid-handle segfaults and JS 53-bit precision loss while keeping adapters stateless.
  12. Minor: Pinned `#include "../../core/src/mde_internal.hpp"` relative path for `tests/core/*_test.cpp` and corrected final expected target count (`5 + 8 = 13`).
