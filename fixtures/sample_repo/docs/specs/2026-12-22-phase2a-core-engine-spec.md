# Legacy Dynamic Engine (`mde`) — Phase 2A-1 Core Engine & Tri-Platform FFI Specification

**Date:** 2026-12-22  
**Project:** `compat` (`mde`)  
**Phase:** Phase 2A-1 — Lock-Free Read / Single-Threaded Actor Engine, Catalog Protocol, Deterministic Test VM, Bidirectional Capability Bridge & Tri-Platform FFI  
**Chassis Baseline:** `mde-referee-v4` (`spec/kernel.lock` frozen)

---

## 1. Scope & Milestone Split

Phase 2 builds the clean-room cross-platform (iOS / Android / HarmonyOS) C++20 dynamic JS capability engine on top of the Phase 1 RL-isomorphic chassis. To keep each milestone independently verifiable within `<1s` warm `verify-fast.sh` cycles:

- **Phase 2A-1 (This Spec)**:
  1. Pure C99 engine ABI in `include/mde/mde_c_api.h` (additive to Phase 1 `mde_abi_version` / `mde_envelope_echo` / `mde_buffer_free`; `MDE_ABI_VERSION` remains `1u`).
  2. Strict versioned catalog parser, dotted-segment version comparator, and three-valued fail-closed targeting expression evaluator (`core/src/catalog_parser.cpp`).
  3. Built-in deterministic in-memory Test JS VM (`core/src/test_js_vm.cpp`) implementing the pluggable `mde_js_runtime_port_t` contract.
  4. Single-threaded serial Actor engine (`core/src/engine_actor.cpp`) with immutable snapshot cell, generation/epoch isolation, coalesced lazy loading, hot reload, authoritative eviction, bounded blocking timeout budgets, and bidirectional Host↔JS capability bridge (`core/src/capability_bridge.cpp`).
  5. Thin stateless tri-platform FFI bindings (`adapters/ios/mde_ios_engine_ffi.mm`, `adapters/android/mde_android_engine_jni.cpp`, `adapters/harmony/mde_harmony_engine_napi.cpp`, each `<= 200` LOC) + Host sysroot shim extensions + shared Golden Test Vectors (`spec/vectors/phase2a_catalog_vectors.json`, `spec/vectors/phase2a_engine_vectors.json`).
- **Phase 2A-2 (Follow-up Milestone)**: Upper host-language facades (iOS Swift/ObjC, Android Java + `javac`, HarmonyOS ArkTS `.ets`/`.d.ts`) and Layer 3 signature-alignment verification slot via `.agents/skills/evolve-referee-slot/SKILL.md`.
- **Phase 2B (Follow-up Milestone)**: Production JS runtime backend (hermetic QuickJS / external native JS engine adapter) plugged into the unchanged `mde_js_runtime_port_t` interface.

---

## 2. Clean-Room Architectural Invariants

1. **Pure C99 Public ABI (`include/mde/mde_c_api.h`)**:
   - Only `<stddef.h>` and `<stdint.h>` includes; zero C++ or platform headers.
   - Zero-argument functions use `(void)`.
   - All heap buffers returned across the C ABI (including outputs filled by external port callbacks such as `load_artifact`, `eval_script` `out_error`, or `host_port.invoke_sync`) MUST use `mde_buffer_copy_bytes()` so allocation and `mde_test_note_buffer_alloc()` / `mde_buffer_free()` stay balanced and `mde_test_live_buffers() == 0` after every vector.
   - Opaque engine handles (`mde_engine_t*`) and core-managed numeric handles (`uint64_t`, monotonic IDs `1, 2, 3, ...`, always `<< 2^53` for JS/NAPI IEEE-754 safety and safe against arbitrary invalid/forged handle IDs) are tracked via `mde_test_live_engines()` under `-DMDE_TEST_ALLOC_COUNTERS=1` so tests assert zero leaked engines.
   - C++ exceptions MUST NEVER escape any `extern "C"` boundary or FFI boundary.
2. **Single-Threaded Serial Actor + Leaf Snapshot Cell + Registry-Backed Async Tickets (Zero Nested Locks, Zero UAF)**:
   - All mutable runtime state (JS context, loaded base identity, loaded ability set, active generation, catalog source epoch, in-flight call table, reverse host callback table) is owned exclusively by a single serial Actor thread processing a FIFO command queue.
   - Read-only status queries (`is_ready`, `has_ability`, `is_ability_callable`, `loaded_version`, `last_fallback_code`) read an immutable `std::shared_ptr<const CatalogSnapshot>` from a leaf `SnapshotCell` (guarded solely by a tiny leaf `std::mutex` held only for a `shared_ptr` copy/swap — never held across callbacks, I/O, or JS execution, avoiding C++20 deprecated `std::atomic_load(shared_ptr*)` under `-Werror`).
   - Synchronous commands (`invoke_sync`, `eval_script`) share a heap `std::shared_ptr<SyncCommandState>` between caller and Actor: the Actor writes ONLY into `SyncCommandState` (never into caller's `mde_buffer_t*` stack pointer); if the caller times out, it marks `abandoned = true` and returns `MDE_ERR_TIMEOUT` cleanly without UAF or buffer leaks.
   - External async callbacks (`fetch_catalog` `on_done` and `host_port.invoke_async` `on_reply`) receive a monotonic `uint64_t ticket_id` (passed as `void*`) backed by a thread-safe `TicketRegistry` storing `std::weak_ptr<Ticket>`. On timeout, cancellation, or `mde_engine_destroy`, the engine marks `abandoned = true`, removes `ticket_id` from the registry, and drops its `std::shared_ptr` — guaranteeing **zero UAF** even if a late external thread fires after `mde_engine_destroy`, and **zero ASan leaks** even if a cancelled provider never fires.
   - **Reentrancy & Self-Join Guard**: A `thread_local` marker identifies the Actor thread (and active JS call stack). Any synchronous blocking call into the same engine from inside its own Actor/JS thread fails immediately with `MDE_ERR_REENTRANT`. Callbacks MUST NOT call `mde_engine_destroy`; defensively, `mde_engine_destroy` checks `std::this_thread::get_id() == actor_thread_.get_id()` so it never throws `std::system_error` via self-join across `extern "C"`.
3. **Zero Core Coupling in Adapters**:
   - Every file under `adapters/` stays `<= 200` LOC (target `<= 180` LOC), stateless, with zero `std::mutex`, zero `std::thread`, and zero `#include "core/..."`.
   - Android JNI uses UTF-16 (`GetStringChars` / `ReleaseStringChars` / `NewString`), NEVER `NewStringUTF`; guards `out_status` with `GetArrayLength(out_status) >= 1`.
   - HarmonyOS NAPI opens and closes a `napi_handle_scope` on every return path and uses two-call `napi_get_value_string_utf8`.
   - iOS ObjC++ uses ARC, normalizes callback result payloads into `NSDictionary*` (`nil`/`NSNull` → `{}`, scalar/array → `@{"value": x}`), and returns `nil` (with `MDE_ERR_MALFORMED_JSON`) for non-JSON-serializable `NSDictionary*` inputs without throwing `NSException`.
4. **Toolchain & Performance Budgets**:
   - C++20, `-Wall -Wextra -Werror`, ASan enabled on all targets, zero external packages beyond `vendor/third_party/mini_json.hpp` and system C++/ObjC++ toolchains.
   - `verify-fast.sh` warm run `<= 10.0s`, stdout `<= 50` lines, `skipped=0`; all timeouts in tests must be tiny deterministic values (`10–50ms`) so full ASan test execution completes in `< 1s`.

---

## 3. Pure C99 Public API Surface (`include/mde/mde_c_api.h`)

### 3.1 Status & Fallback Codes

```c
typedef enum mde_status_t {
    MDE_OK = 0,
    MDE_ERR_INVALID_ARG = 1,
    MDE_ERR_MALFORMED_JSON = 2,
    MDE_ERR_INTERNAL = 3,
    MDE_ERR_NOT_READY = 4,
    MDE_ERR_NOT_FOUND = 5,
    MDE_ERR_TIMEOUT = 6,
    MDE_ERR_REENTRANT = 7,
    MDE_ERR_CANCELLED = 8,
    MDE_ERR_SUPERSEDED = 9,
    MDE_ERR_JS_EXCEPTION = 10,
    MDE_ERR_ENGINE_STOPPED = 11,
    MDE_ERR_HOST_BRIDGE = 12
} mde_status_t;

typedef enum mde_sync_outcome_t {
    MDE_SYNC_OK = 0,
    MDE_SYNC_NO_DELIVERY = 1,
    MDE_SYNC_NOT_READY = 2,
    MDE_SYNC_DOWNLOAD_FAILED = 3
} mde_sync_outcome_t;

typedef enum mde_event_kind_t {
    MDE_EVENT_NAMED = 0,
    MDE_EVENT_RESULT = 1,
    MDE_EVENT_ERROR = 2
} mde_event_kind_t;
```

### 3.2 Callback Typedefs & Three Pluggable Abstract Ports (Pure C99 Vtables)

```c
typedef void (*mde_call_emit_fn)(
    const char* call_id,
    mde_event_kind_t kind,
    const char* event_name,
    const char* payload_json,
    size_t payload_len,
    mde_status_t status,
    void* user_data);

typedef void (*mde_catalog_done_fn)(
    mde_sync_outcome_t outcome,
    int32_t fallback_code,
    const char* catalog_json,
    size_t catalog_len,
    void* user_data);

typedef void (*mde_host_reply_fn)(
    const char* envelope_json,
    size_t envelope_len,
    void* user_data);

typedef mde_status_t (*mde_reverse_sync_fn)(
    void* bridge_user_data,
    const char* ability,
    const char* api,
    const char* params_json,
    size_t params_len,
    mde_buffer_t* out_envelope_json);

typedef mde_status_t (*mde_reverse_async_fn)(
    void* bridge_user_data,
    const char* ability,
    const char* api,
    const char* params_json,
    size_t params_len,
    mde_host_reply_fn on_reply,
    void* reply_user_data);
```

1. **`mde_js_runtime_port_t`** (JS execution backend — default built-in Test VM if NULL):
   - `void* ctx;`
   - `mde_status_t (*reset_context)(void* ctx);`
   - `mde_status_t (*eval_script)(void* ctx, const char* module_key, const char* script, size_t script_len, mde_buffer_t* out_error);`
   - `mde_status_t (*evict_module)(void* ctx, const char* ability_name);`
   - `mde_status_t (*invoke_ability)(void* ctx, const char* call_id, const char* ability, const char* api, const char* params_json, size_t params_len, const char* const* explicit_events, size_t explicit_event_count, mde_call_emit_fn emit, void* emit_user_data);`
   - `void (*set_host_bridge)(void* ctx, mde_reverse_sync_fn sync_fn, mde_reverse_async_fn async_fn, void* bridge_user_data);`
   - `void (*drain_microtasks)(void* ctx);`
   - `size_t (*live_callbacks)(void* ctx);` (optional telemetry hook for zero-leak tests)
   - `void (*destroy)(void* ctx);`

2. **`mde_catalog_port_t`** (Remote bundle catalog & script artifact source — optional):
   - `void* ctx;`
   - `uint64_t (*fetch_catalog)(void* ctx, mde_catalog_done_fn on_done, void* user_data);` (returns opaque `request_id > 0` for cancellation; `on_done` may fire inline on caller thread OR asynchronously on another thread, at most once effective)
   - `void (*cancel_request)(void* ctx, uint64_t request_id);`
   - `mde_status_t (*load_artifact)(void* ctx, const char* url, const char* expected_md5, mde_buffer_t* out_script);` (optional; if NULL, inline `script` field in catalog entry is used)

3. **`mde_host_capability_port_t`** (Reverse JS → Host native capability dispatcher — optional):
   - `void* ctx;`
   - `mde_status_t (*invoke_sync)(void* ctx, const char* ability, const char* api, const char* params_json, size_t params_len, mde_buffer_t* out_envelope_json);`
   - `mde_status_t (*invoke_async)(void* ctx, const char* ability, const char* api, const char* params_json, size_t params_len, mde_host_reply_fn on_reply, void* reply_user_data);`

### 3.3 Engine Configuration & Lifecycle Functions

- `typedef struct mde_engine mde_engine_t;`
- `typedef struct mde_engine_config_t`:
  - `const char* env;` (e.g. `"prod"`, `"prepub"`, `"daily"`)
  - `const char* app_id;`
  - `const char* platform;` (`"ios"`, `"android"`, `"harmony"`)
  - `const char* app_version;`
  - `const char* os_version;`
  - `uint32_t default_timeout_ms;` (default `3000` if `0`)
  - `const mde_js_runtime_port_t* js_runtime;` (if NULL, uses built-in deterministic Test VM)
  - `const mde_catalog_port_t* catalog_port;` (optional)
  - `const mde_host_capability_port_t* host_port;` (optional)
- Buffer & Handle Lifecycle APIs:
  - `mde_status_t mde_buffer_copy_bytes(const char* data, size_t len, mde_buffer_t* out_buf);` (public allocator for external port callbacks so `mde_buffer_free` and leak counters stay 100% consistent)
  - `uint64_t mde_engine_handle_create_json(const char* config_json, size_t config_len);` (returns monotonic handle `>= 1`, always `<< 2^53`, or `0` on failure; core-managed handle table keeps JNI/NAPI adapters stateless and safe against arbitrary forged/stale handles)
  - `mde_engine_t* mde_engine_handle_get(uint64_t handle);` (returns `NULL` safely for `0`, destroyed, or arbitrary invalid handles)
  - `void mde_engine_handle_destroy(uint64_t handle);` (atomically unregisters handle and destroys engine; idempotent on invalid/destroyed handles)
- Lifecycle & Catalog APIs:
  - `mde_engine_t* mde_engine_create(const mde_engine_config_t* config);`
  - `mde_engine_t* mde_engine_create_json(const char* config_json, size_t config_len);` (JSON convenience constructor for thin FFI adapters; accepts `{"env","app_id","platform","app_version","os_version","default_timeout_ms"}` and uses built-in Test VM)
  - `void mde_engine_destroy(mde_engine_t* engine);` (idempotent on NULL; settles all in-flight calls with `MDE_ERR_ENGINE_STOPPED`, releases all JS & reverse callbacks, joins Actor thread before returning so caller `user_data` is safe to free immediately after return; callers must not invoke from inside an Actor callback)
  - `mde_status_t mde_engine_set_catalog_port(mde_engine_t* engine, const mde_catalog_port_t* port);` (replaces source, increments `catalog_source_epoch`, discards stale in-flight fetches; passing NULL clears provider, resets context, clears catalog/loaded/ready state)
  - `mde_status_t mde_engine_set_host_port(mde_engine_t* engine, const mde_host_capability_port_t* port);` (attaches/replaces/clears the reverse JS→Host capability dispatcher on the Actor thread)
  - `mde_status_t mde_engine_clear_catalog(mde_engine_t* engine);` (increments `catalog_source_epoch`, clears catalog, evicts loaded modules, resets JS context, sets `is_ready = 0`)
  - `mde_status_t mde_engine_apply_catalog_json(mde_engine_t* engine, const char* catalog_json, size_t catalog_len);` (increments `catalog_source_epoch` on commit so stale in-flight fetches cannot overwrite direct apply)
  - `mde_status_t mde_engine_sync_catalog(mde_engine_t* engine, uint32_t timeout_ms, mde_sync_outcome_t* out_outcome);` (runs `fetch_catalog` on the caller thread without blocking the Actor thread, guarded by `FetchTicket` + `TicketRegistry`; cancels pending request on timeout)
- Execution & Invocation APIs:
  - `mde_status_t mde_engine_eval_script(mde_engine_t* engine, const char* module_key, const char* script, size_t script_len, uint32_t timeout_ms, mde_buffer_t* out_error);`
  - `mde_status_t mde_engine_invoke_sync(mde_engine_t* engine, const char* request_json, size_t request_len, uint32_t timeout_ms, mde_buffer_t* out_response);`
  - `mde_status_t mde_engine_invoke_async(mde_engine_t* engine, const char* request_json, size_t request_len, mde_call_emit_fn on_event, void* user_data, mde_buffer_t* out_call_id);` (guarantees `on_event` is never called again after a terminal `MDE_EVENT_RESULT`/`MDE_EVENT_ERROR` returns or after `mde_engine_destroy` returns)
  - `mde_status_t mde_engine_cancel_call(mde_engine_t* engine, const char* call_id);` (settles an active async call with `MDE_ERR_CANCELLED` on the Actor thread and removes it so `user_data` can be released safely)

- Lock-Free Read Queries (never block on Actor queue; return `0` / empty if `engine == NULL`):
  - `int32_t mde_engine_is_ready(const mde_engine_t* engine);`
  - `int32_t mde_engine_has_ability(const mde_engine_t* engine, const char* ability_name);`
  - `int32_t mde_engine_is_ability_callable(const mde_engine_t* engine, const char* ability_name, const char* api_name);`
  - `mde_status_t mde_engine_loaded_version(const mde_engine_t* engine, const char* ability_name, mde_buffer_t* out_version);` (empty `ability_name` or NULL returns base version)
  - `int32_t mde_engine_last_fallback_code(const mde_engine_t* engine);`

---

## 4. Behavioral Specifications

### 4.1 Versioned Catalog Document Protocol (`core/src/catalog_parser.cpp`)

A catalog JSON document has top-level fields:
- `schema_version` (integer, must equal `2`)
- `scope`: object with required non-empty strings `env`, `app_id`, `platform`, and optional `channel`
- `bundle_version`: non-empty string
- `pages`: array of page objects `{ "page_id": "...", "biz_id": "...", "resources": [...] }`
  - Each resource slot has `delivery_key` (non-empty), `file_type` (must be `"js"`), `resource_id`, `priority` (int), `min_runtime_version` (optional string), `entries` (array).
  - Each entry has:
    - `entry_key`: 6 colon-separated non-empty segments `page:slot:kind:res_id:res_ver:platform`
    - `version`: **JSON string** (or non-negative 64-bit integer converted to string; arbitrary-length numeric versions MUST be JSON strings so `mini_json` never falls back to `double`). Comparison compares dotted numeric segments by exact stripped-digit length + lexicographical order (no `int64` overflow), and pre-release suffix `-...` sorts lower than release without suffix (and lexicographically between two pre-release suffixes).
    - `target` (optional): targeting expression AST object evaluated over context `{env, app_id, platform, app_version, os_version}` using **three-valued logic (`True` / `False` / `Unknown`)**:
      - Leaf comparison: `{"op":"eq"|"neq"|"gte"|"lte"|"semver_gte"|"semver_lt", "field":"...", "value": <string|int>}`
      - Set membership: `{"op":"in", "field":"...", "values": [<string|int>, ...]}`
      - Logical combinators: `{"op":"and"|"or", "args": [<expr>, ...]}` (empty `and` → `True`, empty `or` → `False`); `{"op":"not", "arg": <expr>}`
      - Missing context field, invalid `op`, or type mismatch evaluates to `Unknown`; `not(Unknown) == Unknown`, `and(False, Unknown) == False`, `or(True, Unknown) == True`; final entry acceptance is **fail-closed (`val == True`)**.
    - `artifact`: `{ "url": "...", "md5": "<32 lowercase hex>", "size": <int>=0, "script": "<optional inline js>" }`
    - `meta`: `{ "role": "base" | "ability", "ability_name": "...", "semver": "<string>", "min_base_version": "<string>", "apis": ["..."] }`

**Validation, Deterministic Tie-Break & Degradation Rules**:
1. **Whole-document rejection (preserves prior valid snapshot)**: malformed JSON, `schema_version != 2`, missing/mismatched `scope.env`, `scope.platform`, or `scope.app_id`, or `pages` not an array.
2. **Entry-level skip (does not poison sibling valid entries)**: malformed 6-segment `entry_key`, invalid/weak MD5 (must be exact 32 lowercase hex `[0-9a-f]`), unknown `role` or `file_type != "js"`, failed targeting expression, negative or unparseable version, or missing `artifact.url`.
3. **Base & Ability Gating + Deterministic Winner Selection**:
   - When multiple valid entries compete for `base` or the same `ability_name`, the winner is selected deterministically by: (1) highest parsed `semver` (fallback to `version`), (2) highest resource `priority`, (3) lexicographically greatest `entry_key`.
   - If no valid `base` exists, no ability entry is accepted (abilities are skipped).
   - Every `ability` entry requires `min_base_version` to be a valid version string with `min_base_version <= base.semver`. Invalid or higher `min_base_version` skips that ability.
   - If `meta.apis` is missing or malformed (e.g. non-array or non-string items), degrade cleanly to an empty API list (ability exists, `is_ability_callable(ability, api)` returns `0`).
   - Missing or `null` optional metadata string fields normalize to `""`.

### 4.2 Actor State Machine, Hot Reload, Lazy Load & Eviction (`core/src/engine_actor.cpp`)

1. **Snapshot Update & Fallback Diagnostics**:
   - Applying a valid catalog swaps the immutable `CatalogSnapshot` and resets `last_fallback_code` to `0`.
   - Transient download failure (`MDE_SYNC_DOWNLOAD_FAILED`) or `MDE_SYNC_NOT_READY` updates `last_fallback_code` and **preserves the existing valid snapshot** (no eviction).
   - Authoritative `MDE_SYNC_NO_DELIVERY` or `mde_engine_clear_catalog` clears the snapshot, increments `context_generation`, evicts all loaded modules, resets the JS context, and sets `is_ready = 0`.
2. **Base Reload & Module Hot Reload / Eviction**:
   - Changing the winning `base` (different `md5` or `semver`) triggers `reset_context()` + `eval_script()` on next use or sync, clears `loaded_modules`, increments `context_generation`, and settles all previous-generation in-flight calls with `MDE_ERR_CANCELLED`.
   - Failed base evaluation is **never cached** — context stays clean (`reset_context()`) and subsequent calls can retry.
   - Ability modules load **lazily on first call** and **idempotently**: concurrent callers for the same ability coalesce into one evaluation; failed evaluation is not recorded in `loaded_modules` so later calls can retry.
   - If an ability's `md5` or `semver` changes in a new catalog snapshot, its `loaded_modules` entry is invalidated so the next invocation re-evaluates and replaces it.
   - If an ability disappears from a new catalog snapshot, the Actor evicts it via `evict_module(ability_name)` (guarded by `context_generation` so a stale generation eviction can NEVER remove a module loaded under a newer generation).
   - Special characters or injection-like characters in `ability_name` are passed safely as raw strings (never interpolated into executable code).
   - Evicting when base is not yet loaded is a safe no-op.
3. **Timeout Budget, FetchTicket State Machine & Safe Cancellation**:
   - `mde_engine_sync_catalog` runs `fetch_catalog` on the **caller thread** (never blocking the Actor thread) using a shared `FetchTicket` registered in `TicketRegistry` (`std::mutex mu; std::condition_variable cv; bool settled; bool abandoned; uint64_t request_id`).
   - If `fetch_catalog` invokes `on_done` **inline on the calling thread**, `on_done` marks `settled = true` under `ticket->mu` before `fetch_catalog` returns; `sync_catalog` sees `settled == true` immediately without waiting, deadlocking, or calling `cancel_request`.
   - If `fetch_catalog` returns `request_id > 0` without settling inline, `sync_catalog` stores `request_id` and waits on `cv.wait_for` for the remaining `timeout_ms` budget. On timeout, `sync_catalog` sets `abandoned = true`, unregisters `ticket_id` from `TicketRegistry`, and calls `catalog_port.cancel_request(request_id)`. Any late `on_done` finds no active ticket and returns immediately (zero UAF, zero leak).
   - `mde_engine_set_catalog_port`, `mde_engine_clear_catalog`, and `mde_engine_apply_catalog_json` all increment `catalog_source_epoch`; any fetch result whose captured `epoch != current catalog_source_epoch` is unconditionally discarded on commit.

### 4.3 Host → JS Invocation & Event Lifecycle (`core/src/capability_bridge.cpp`)

- Request JSON envelope:
  ```json
  {"call_id":"optional-id","ability":"math","api":"add","params":{},"events":["progress"]}
  ```
- **Call ID**: if `call_id` is absent or empty, the engine generates a monotonic unique ID (`mde-call-<N>`). If `call_id` collides with an active in-flight call, the old call settles immediately with `MDE_ERR_SUPERSEDED` and is removed before registering the new call.
- **Event Routing & Reserved Keys**:
  - `events` always materializes as a plain map (even when omitted/empty).
  - Reserved keys (`"then"`, `"catch"`, `"finally"`, `"__proto__"`, `"constructor"`, `"prototype"`) are stripped/never forwarded as named event channels (prevents Promise thenable hijacking).
  - Events explicitly listed in `events` emit with their explicit `event_name`; unmapped named events forward through the generic `"onEvent"` channel with payload `{"event": "<name>", "data": <payload>}`.
  - Missing/null event payload normalizes to `{}`.
- **Exactly-Once Terminal Settlement**:
  - Named events (`MDE_EVENT_NAMED`) may fire 0..N times while active.
  - `MDE_EVENT_RESULT` or `MDE_EVENT_ERROR` is the **sole terminal settlement**: immediately removes the call from the active registry; any subsequent late events or duplicate result/error emissions are silently ignored.
  - Non-serializable JS callback values (e.g. cyclic objects signaled by runtime) degrade to `null` (or `{}` for event payloads) instead of failing settlement.
  - Nested error envelopes (`{"code": ..., "message": ..., "detail": {...}}`) preserve their nested structure without double-unwrapping.
  - Exceptions thrown by native event listeners (if any) are caught and isolated from the JS runtime stack.
- **Sync Envelope Format** (`mde_engine_invoke_sync` output JSON):
  ```json
  {"ok":true,"code":0,"call_id":"...","data":{...},"events":[...]}
  ```
  Error output JSON:
  ```json
  {"ok":false,"code":<mde_status_t>,"call_id":"...","error":{"code":<int>,"message":"...","detail":...}}
  ```

### 4.4 JS → Host Reverse Capability Bridge (`core/src/capability_bridge.cpp`)

1. **Input Sanitization**:
   - `ability` and `api` must be non-empty strings; otherwise returns standard error envelope (`MDE_ERR_INVALID_ARG`).
   - `params` must be a JSON object; `undefined`, `null`, primitive, array, or non-serializable value coerces to `{}` (raw JSON string is NEVER passed through as a string parameter).
2. **Sync Reverse Call (`invoke_sync`)**:
   - Supports both direct envelope return and callback-style invocation (returning `undefined`/`null` to JS after invoking callback).
   - Inspects host envelope `{"status_code": <int>, "type": "...", "data": ..., "error_code": ..., "message": "..."}`:
     - If host returns `status_code == 0` (`NONE`) or `status_code == 99` (`FINISH`) **without business `data`**, maps it to a failure error envelope (`ok: false`, preserving `original_status_code`) so callers never mistake an empty completion for business success.
     - If `status_code >= 100`, returns error envelope preserving `error_code` and `message`.
     - Missing host port, invalid host JSON, or C++ exception synthesizes a standard error envelope (`MDE_ERR_HOST_BRIDGE`).
3. **Async Reverse Call (`invoke_async`)**:
   - Registers callback keyed by `(reverse_call_id, context_generation)` and passes a `TicketRegistry` `ticket_id` (as `void*`) to `host_port.invoke_async`.
   - Top-level envelope rules (ONLY top-level `status_code` governs lifecycle; `data.status_code` inside business payload is NEVER interpreted as a lifecycle signal!):
     - `status_code == 0` (`NONE`): no event dispatched; callback remains registered until top-level `FINISH` (`99`).
     - `1 <= status_code < 99`: dispatches event/result payload (`type`, `data`) — e.g. `type == "result"` delivers normal async result payload while keeping callback open for trailing `FINISH` (`99`).
     - `status_code == 99` (`FINISH`): **sole terminal release signal** — if `type` is non-empty or `data` is non-null, dispatches final payload first, then marks completed, unregisters from `TicketRegistry`, and releases the reverse callback **exactly once**; any subsequent reply for that `reverse_call_id` is ignored.
     - `status_code >= 100`: dispatches error payload (`error_code`, `message`, `data`); if host port is missing, returns synchronous error, or throws a C++ exception, the engine synthesizes `error` + `FINISH` (`99`) immediately so the callback is guaranteed to be released once with zero leaks and no exception crossing into JS.
   - On JS context reset or engine destruction, all pending reverse callbacks for older generations are unregistered and released (zero leak), and any late host reply carrying a stale ticket/generation is dropped cleanly.

### 4.5 Deterministic In-Memory Test JS VM (`core/src/test_js_vm.cpp`)

To run `<1s` deterministic ASan tests in Phase 2A-1 without external JS engine dependencies, the default built-in `mde_js_runtime_port_t` interprets compact JSON-declarative module scripts:
- Base script format: `{"kind":"base","version":"1.0.0","runtime":"mde-test-vm"}` (or `"fail":true` to simulate base load failure).
- Ability script format:
  ```json
  {
    "kind": "ability",
    "ability": "demo",
    "handlers": {
      "echo": {"mode": "sync_result", "result": {"echo": "$params"}},
      "stream": {"mode": "async_stream", "events": [{"name":"progress","data":{"pct":50}},{"name":"unmapped","data":{"k":1}},{"name":"then","data":{"bad":1}}], "result": {"done": true}, "duplicate_result": true},
      "throw_err": {"mode": "throw", "code": 500, "message": "boom", "detail": {"nested": {"reason": "x"}}},
      "cyclic": {"mode": "non_serializable"},
      "call_host_sync": {"mode": "reverse_sync", "target_ability": "storage", "target_api": "get"},
      "call_host_async": {"mode": "reverse_async", "target_ability": "net", "target_api": "watch"},
      "reenter": {"mode": "reenter_hook"}
    }
  }
  ```
- Tracks `live_callbacks` accurately (increments on async/reverse callback registration, decrements on settlement/FINISH/reset/destroy) and drains queued microtasks cleanly after every callback dispatch.

### 4.6 Tri-Platform FFI Surface (`adapters/{ios,android,harmony}/`)

All three platforms expose the exact same thin stateless FFI operations over `mde_engine_t*` (each file `<= 180` LOC, zero `std::mutex`/`std::thread`):
- **iOS (`adapters/ios/mde_ios_engine_ffi.mm`)**:
  - `mde_ios_engine_create(NSDictionary* configDict)` → `mde_engine_t*`
  - `mde_ios_engine_destroy(mde_engine_t* engine)`
  - `mde_ios_engine_apply_catalog_json(mde_engine_t* engine, NSString* catalogJson)` → `int32_t`
  - `mde_ios_engine_clear_catalog(mde_engine_t* engine)` → `int32_t`
  - `mde_ios_engine_is_ready(mde_engine_t* engine)` / `mde_ios_engine_has_ability(mde_engine_t* engine, NSString* ability)`
  - `mde_ios_engine_invoke_sync_json(mde_engine_t* engine, NSString* requestJson, uint32_t timeoutMs, int32_t* outStatus)` → `NSString*`
  - `mde_ios_engine_invoke_sync_dict(mde_engine_t* engine, NSDictionary* requestDict, uint32_t timeoutMs, int32_t* outStatus)` → `NSDictionary*` (normalizes scalar/array/nil results to `NSDictionary*`, returns `nil` + `MDE_ERR_MALFORMED_JSON` on non-serializable input without throwing `NSException`)
- **Android JNI (`adapters/android/mde_android_engine_jni.cpp`)**:
  - Uses core-managed `uint64_t` handles (`mde_engine_handle_create_json` / `mde_engine_handle_get` / `mde_engine_handle_destroy`) cast to/from `jlong` so adapters stay 100% stateless and arbitrary invalid/forged `jlong` handles safely return `MDE_ERR_INVALID_ARG` / `JNI_FALSE` instead of dereferencing raw pointers:
  - `Java_mde_NativeEngine_create(JNIEnv*, jclass, jstring config_json)` → `jlong`
  - `Java_mde_NativeEngine_destroy(JNIEnv*, jclass, jlong handle)`
  - `Java_mde_NativeEngine_applyCatalogJson(JNIEnv*, jclass, jlong handle, jstring catalog_json)` → `jint`
  - `Java_mde_NativeEngine_clearCatalog(JNIEnv*, jclass, jlong handle)` → `jint`
  - `Java_mde_NativeEngine_isReady(JNIEnv*, jclass, jlong handle)` → `jboolean`
  - `Java_mde_NativeEngine_hasAbility(JNIEnv*, jclass, jlong handle, jstring ability)` → `jboolean`
  - `Java_mde_NativeEngine_invokeSync(JNIEnv*, jclass, jlong handle, jstring request_json, jint timeout_ms, jintArray out_status)` → `jstring` (UTF-16 safe via `GetStringChars`/`NewString`, never `NewStringUTF`, guards `GetArrayLength(out_status) >= 1`)
- **HarmonyOS NAPI (`adapters/harmony/mde_harmony_engine_napi.cpp`)**:
  - Uses the same core-managed monotonic `uint64_t` handle IDs (`1, 2, 3, ...`, always `<< 2^53`, zero JS Number precision loss, safe against arbitrary invalid/forged handles):
  - `mde_napi_engine_create(napi_env, napi_callback_info)` → `napi_value` (int64 handle)
  - `mde_napi_engine_destroy(napi_env, napi_callback_info)`
  - `mde_napi_engine_apply_catalog_json(napi_env, napi_callback_info)` → `napi_value` (int32 status)
  - `mde_napi_engine_clear_catalog(napi_env, napi_callback_info)` → `napi_value` (int32 status)
  - `mde_napi_engine_is_ready(napi_env, napi_callback_info)` / `mde_napi_engine_has_ability(napi_env, napi_callback_info)` → `napi_value` (int32 0/1)
  - `mde_napi_engine_invoke_sync(napi_env, napi_callback_info)` → `napi_value` (`{status, response}`)
  - Every function opens and closes a `napi_handle_scope` cleanly on all paths (`open_scopes == 0`).

---

## 5. Golden Vector Oracles (Protected Truth Zone)

Before Room B begins, two JSON-array golden vector files are frozen under `spec/vectors/` (note: `spec/vectors/schema.json` applies to Phase 1 `chassis_smoke_vectors.json`; `slot_03_cmake_ninja.py` validates every custom `MDE_SET_VECTOR_FILE` as a top-level JSON array whose length equals `vectors_run`, and Phase 2A defines explicit per-entry schemas below):

1. **`spec/vectors/phase2a_catalog_vectors.json`** (14 entries; each entry has `{ "name", "context": {"env","app_id","platform","app_version","os_version"}, "catalog_raw": "<json string>", "expected": {"accepted": bool, "has_base": bool, "base_version": string, "abilities": [string], "callable_checks": [{"ability","api","callable": bool}], "skipped_entries": int} }`):
   - Full valid catalog (base + multi-version abilities + tie-break + API list + target match), env mismatch whole-doc rejection, platform mismatch whole-doc rejection, malformed JSON rejection, missing base skips abilities, `min_base_version` higher than base skips ability, invalid `min_base_version` skips ability, weak/uppercase MD5 entry skipped, malformed `apis` degrades to empty API list, 3-valued targeting `Unknown` fail-closed & `not(Unknown)` fail-closed, huge multi-segment numeric string version comparison (`"1.999999999999999999999" > "1.999999999999999999998"`), pre-release suffix ordering (`"1.2.0-beta" < "1.2.0"`), null/missing optional extension fields normalized to empty string, malformed 6-segment key skipped while sibling entry survives.
2. **`spec/vectors/phase2a_engine_vectors.json`** (12 entries; multi-step replay schema where each entry has `{ "name", "config": {...}, "setup_catalogs": ["<json string>", ...], "mock_host": {"sync_reply"?: "<json>", "async_replies"?: ["<json>", ...], "throw_exc"?: bool, "detach_port"?: bool}, "request": {...}, "expected_status": int, "expected_ok": bool, "expected_code": int, "expected_data"?: <json>, "expected_events"?: [...], "expected_error_detail"?: <json>, "post_catalog"?: "<json string>", "post_request"?: {...}, "post_expected_status"?: int }`):
   - Basic sync echo with UTF-8/emoji roundtrip, auto-generated `call_id` when omitted, streaming named event + unmapped event generic forwarding + reserved `then`/`__proto__` filtering, duplicate terminal settlement ignored (exactly-once), JS throw preserves nested error structure, non-serializable cyclic payload degrades to `null`, unknown ability returns `MDE_ERR_NOT_FOUND`, unknown API returns `MDE_ERR_NOT_FOUND`, reverse JS→Host sync success, reverse JS→Host sync empty `NONE`/`FINISH` mapped to error preserving original status code, reverse JS→Host async streaming (`type: "result"` + nested `data.status_code: 99` does NOT prematurely release until top-level `FINISH`), hot-reload version update re-evaluates module and authoritative removal (`post_catalog`) evicts module.

All 4 platforms (Core, iOS ObjC++, Android JNI, HarmonyOS NAPI) replay all 12 entries in `phase2a_engine_vectors.json` with `MDE_SET_VECTOR_FILE` (attaching mock `mde_host_capability_port_t` via `mde_engine_set_host_port` on the handle returned by platform `create` when `mock_host` is present) and assert identical outcomes and zero live buffers/engines/refs/scopes.
