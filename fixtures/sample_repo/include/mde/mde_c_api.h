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

typedef struct mde_buffer_t {
    char* data;   /* NUL-terminated UTF-8 string when non-NULL */
    size_t len;   /* Byte length excluding the trailing NUL */
} mde_buffer_t;

typedef struct mde_engine mde_engine_t;

/*
 * Async call event sink. event_name is "" for MDE_EVENT_RESULT / MDE_EVENT_ERROR; payload_json is the
 * result data, the named-event payload, or the error object ({"code","message","detail"}).
 */
typedef void (*mde_call_emit_fn)(const char* call_id, mde_event_kind_t kind, const char* event_name,
                                 const char* payload_json, size_t payload_len, mde_status_t status,
                                 void* user_data);

/* Reverse (JS -> host) reply envelope: {"status_code":1,"type":"result","data":...}. */
typedef void (*mde_host_reply_fn)(const char* envelope_json, size_t envelope_len, void* user_data);

typedef void (*mde_catalog_done_fn)(mde_sync_outcome_t outcome, int32_t fallback_code,
                                    const char* catalog_json, size_t catalog_len, void* user_data);

typedef mde_status_t (*mde_reverse_sync_fn)(void* bridge_user_data, const char* ability, const char* api,
                                            const char* params_json, size_t params_len,
                                            mde_buffer_t* out_envelope_json);

typedef mde_status_t (*mde_reverse_async_fn)(void* bridge_user_data, const char* ability, const char* api,
                                             const char* params_json, size_t params_len,
                                             mde_host_reply_fn on_reply, void* reply_user_data);

/* mde_js_runtime_port_t.set_deadline sentinel: the bound is already expired. The runtime aborts its next
 * JS entry (and the running one at its next interrupt poll) immediately and never re-arms it as a fresh
 * "now + n" budget. Call budgets stay strictly below this value. */
#define MDE_JS_DEADLINE_ABORT_NOW 0xFFFFFFFFu

typedef struct mde_js_runtime_port_t {
    void* ctx;
    mde_status_t (*reset_context)(void* ctx);
    mde_status_t (*eval_script)(void* ctx, const char* module_key, const char* script, size_t script_len,
                                mde_buffer_t* out_error);
    mde_status_t (*evict_module)(void* ctx, const char* ability_name);
    mde_status_t (*invoke_ability)(void* ctx, const char* call_id, const char* ability, const char* api,
                                   const char* params_json, size_t params_len,
                                   const char* const* explicit_events, size_t explicit_event_count,
                                   mde_call_emit_fn emit, void* emit_user_data);
    void (*set_host_bridge)(void* ctx, mde_reverse_sync_fn sync_fn, mde_reverse_async_fn async_fn,
                            void* bridge_user_data);
    void (*drain_microtasks)(void* ctx);
    size_t (*live_callbacks)(void* ctx);
    void (*destroy)(void* ctx);
    /* Strongly required for production runtimes (any thread): bounds every JS entry that starts within
     * within_ms of this call: the runtime must abort such an entry with a JS exception once the deadline has
     * passed (0 lifts the bound). The engine arms it with the call budget before each entry and with
     * MDE_JS_DEADLINE_ABORT_NOW while the engine is being destroyed or the enclosing bound has already expired,
     * so a synchronous infinite loop cannot wedge the Actor thread and a nested scope can never extend the
     * enclosing deadline. Runtimes without an interrupt hook should configure destroy_join_timeout_ms > 0. */
    void (*set_deadline)(void* ctx, uint32_t within_ms);
} mde_js_runtime_port_t;

typedef struct mde_catalog_port_t {
    void* ctx;
    uint64_t (*fetch_catalog)(void* ctx, mde_catalog_done_fn on_done, void* user_data);
    void (*cancel_request)(void* ctx, uint64_t request_id);
    mde_status_t (*load_artifact)(void* ctx, const char* url, const char* expected_md5,
                                  mde_buffer_t* out_script);
} mde_catalog_port_t;

typedef struct mde_host_capability_port_t {
    void* ctx;
    mde_status_t (*invoke_sync)(void* ctx, const char* ability, const char* api, const char* params_json,
                                size_t params_len, mde_buffer_t* out_envelope_json);
    mde_status_t (*invoke_async)(void* ctx, const char* ability, const char* api, const char* params_json,
                                 size_t params_len, mde_host_reply_fn on_reply, void* reply_user_data);
} mde_host_capability_port_t;

/* ---- Phase 2C-1: observability & fallback diagnostics ---- */

typedef enum mde_obs_level_t {
    MDE_OBS_TRACE = 0,
    MDE_OBS_INFO = 1,
    MDE_OBS_WARN = 2,
    MDE_OBS_ERROR = 3
} mde_obs_level_t;

/*
 * Optional diagnostics port (copied). fields_json / tags_json are JSON objects. on_event / on_metric MUST be
 * thread-safe (they may be invoked on the Actor, loader, refresh, or caller threads) and are invoked without
 * any engine lock held, so they may call back into the engine; destroy(ctx) runs exactly once after the last
 * in-flight callback of this port has returned.
 */
typedef struct mde_observability_port_t {
    void* ctx;
    void (*on_event)(void* ctx, mde_obs_level_t level, const char* name, const char* fields_json,
                     size_t fields_len);
    void (*on_metric)(void* ctx, const char* name, double value, const char* tags_json, size_t tags_len);
    void (*destroy)(void* ctx);
} mde_observability_port_t;

/*
 * default_timeout_ms == 0 selects 3000 ms. When js_runtime != NULL the engine copies the port and takes
 * ownership of ctx (destroy(ctx) runs once when the port is replaced or the engine is destroyed). When
 * js_runtime == NULL: under MDE_WITH_BUILTIN_QUICKJS=0 the engine starts unbound (is_ready == 0, eval/invoke
 * fail fast with MDE_ERR_NOT_READY and reason "no_js_runtime_bound" until a runtime port is bound); under
 * MDE_WITH_BUILTIN_QUICKJS=1 NULL keeps the legacy built-in test VM default. catalog_port / host_port are
 * optional initial providers (copied; NULL leaves the provider unset, see mde_engine_set_catalog_port /
 * mde_engine_set_host_port).
 */
typedef struct mde_engine_config_t {
    const char* env;
    const char* app_id;
    const char* platform;
    const char* app_version;
    const char* os_version;
    uint32_t default_timeout_ms;
    const mde_js_runtime_port_t* js_runtime;
    const mde_catalog_port_t* catalog_port;
    const mde_host_capability_port_t* host_port;
    /* ---- Phase 2C-1 optional tail (zero-initialised callers keep the previous behaviour exactly) ---- */
    const mde_observability_port_t* observability_port;   /* NULL: no-op */
    int32_t compat_bundle_shim;                           /* 0: Phase 2C-0 wrapper, else CDN compat envelope */
    int32_t verify_artifact_md5;                          /* non-zero: verify every artifact that declares an md5 */
    uint32_t max_concurrent_downloads;                    /* 0 -> 4, clamped to 1..16 */
    uint32_t artifact_download_timeout_ms;                /* 0 -> 5000 */
    uint32_t artifact_max_retries;                        /* transient-timeout retries per download, <= 5 */
    uint32_t catalog_refresh_min_interval_ms;             /* 0: background refresh is never throttled */
    /* ---- Phase 3A optional tail ---- */
    uint32_t destroy_join_timeout_ms;                     /* 0: unbounded join; >0: bounded wait before detach (mobile recommended: 2000) */
} mde_engine_config_t;

uint32_t mde_abi_version(void);
mde_status_t mde_envelope_echo(const char* request_json, size_t request_len, mde_buffer_t* out_response);
void mde_buffer_free(mde_buffer_t* buf);
mde_status_t mde_buffer_copy_bytes(const char* src, size_t len, mde_buffer_t* out);

mde_engine_t* mde_engine_create(const mde_engine_config_t* config);
mde_engine_t* mde_engine_create_json(const char* config_json, size_t config_len);
void mde_engine_destroy(mde_engine_t* engine);

int32_t mde_engine_is_ready(const mde_engine_t* engine);
int32_t mde_engine_has_ability(const mde_engine_t* engine, const char* ability_name);
int32_t mde_engine_is_ability_callable(const mde_engine_t* engine, const char* ability_name, const char* api);
mde_status_t mde_engine_loaded_version(const mde_engine_t* engine, const char* ability_name,
                                       mde_buffer_t* out_version);
int32_t mde_engine_last_fallback_code(const mde_engine_t* engine);

/*
 * Phase 2C-1 diagnostics: the last recorded fallback as a human-readable reason (empty, len == 0 with
 * data != NULL when none is recorded). The (code, reason) pair is always read atomically together.
 */
mde_status_t mde_engine_last_fallback_reason(const mde_engine_t* engine, mde_buffer_t* out_reason);

mde_status_t mde_engine_invoke_sync(mde_engine_t* engine, const char* request_json, size_t request_len,
                                    uint32_t timeout_ms, mde_buffer_t* out_response);
mde_status_t mde_engine_invoke_async(mde_engine_t* engine, const char* request_json, size_t request_len,
                                     mde_call_emit_fn on_event, void* user_data, mde_buffer_t* out_call_id);
mde_status_t mde_engine_cancel_call(mde_engine_t* engine, const char* call_id);
/*
 * Evaluates `script` on the engine's bound runtime port under `module_key`, exactly like module loading does:
 * a key starting with "ability:" is wrapped into a lexical function scope (top-level declarations stay
 * private to the module, line numbers are preserved); any other key is handed over verbatim.
 */
mde_status_t mde_engine_eval_script(mde_engine_t* engine, const char* module_key, const char* script,
                                    size_t script_len, uint32_t timeout_ms, mde_buffer_t* out_error);

/*
 * Binds `port` on the engine's Actor thread, destroying the previously bound port. On MDE_ERR_TIMEOUT the
 * engine did NOT take over `port`: neither the old port was destroyed nor `port` installed, so the ownership
 * of `port->ctx` stays with the caller (the queued command is dropped without touching either port).
 */
mde_status_t mde_engine_set_js_runtime_port(mde_engine_t* engine, const mde_js_runtime_port_t* port);
mde_status_t mde_engine_set_catalog_port(mde_engine_t* engine, const mde_catalog_port_t* port);
mde_status_t mde_engine_set_host_port(mde_engine_t* engine, const mde_host_capability_port_t* port);
mde_status_t mde_engine_apply_catalog_json(mde_engine_t* engine, const char* catalog_json, size_t catalog_len);
mde_status_t mde_engine_clear_catalog(mde_engine_t* engine);
mde_status_t mde_engine_sync_catalog(mde_engine_t* engine, uint32_t timeout_ms, mde_sync_outcome_t* out_outcome);

uint64_t mde_engine_handle_create_json(const char* config_json, size_t config_len);
mde_engine_t* mde_engine_handle_get(uint64_t handle);
void mde_engine_handle_destroy(uint64_t handle);
/*
 * Thread-safe handle entries. Each call looks the id up under the engine's own lock, retains the engine for
 * the duration of the call (a concurrent mde_engine_handle_destroy cannot free it underneath) and answers
 * MDE_ERR_INVALID_ARG / 0 for forged or stale ids without touching anything else.
 */
mde_status_t mde_engine_handle_invoke_sync(uint64_t handle, const char* request_json, size_t request_len,
                                           uint32_t timeout_ms, mde_buffer_t* out_response);
mde_status_t mde_engine_handle_apply_catalog_json(uint64_t handle, const char* catalog_json, size_t catalog_len);
mde_status_t mde_engine_handle_clear_catalog(uint64_t handle);
int32_t mde_engine_handle_is_ready(uint64_t handle);
int32_t mde_engine_handle_has_ability(uint64_t handle, const char* ability_name);
/* MDE_ERR_INVALID_ARG when the id is unknown or already destroyed; MDE_OK after unregistering and joining;
 * MDE_ERR_TIMEOUT when destroy_join_timeout_ms expires and a wedged Actor is muted and detached. */
mde_status_t mde_engine_handle_try_destroy(uint64_t handle);

/* ---- Phase 2B: optional built-in QuickJS runtime ---- */

/* Non-zero when this build embeds the built-in QuickJS runtime. */
int32_t mde_has_builtin_quickjs(void);

/* Limits applied when the built-in QuickJS runtime is created; 0 selects the engine default. */
typedef struct mde_quickjs_options_t {
    size_t memory_limit_bytes;
    size_t max_stack_size_bytes;
    size_t gc_threshold_bytes;
    uint32_t max_microtasks;
} mde_quickjs_options_t;

/*
 * Fills *out_port with the built-in QuickJS runtime port (left zero-filled on failure). MDE_ERR_INVALID_ARG
 * when out_port is NULL; MDE_ERR_NOT_READY while this build has no built-in runtime
 * (mde_has_builtin_quickjs() == 0).
 */
mde_status_t mde_make_quickjs_runtime_port(const mde_quickjs_options_t* opts, mde_js_runtime_port_t* out_port);

/* ---- Remaining thread-safe handle entries (same contract as the handle entries above) ---- */
int32_t mde_engine_handle_is_ability_callable(uint64_t handle, const char* ability_name, const char* api);
mde_status_t mde_engine_handle_loaded_version(uint64_t handle, const char* ability_name, mde_buffer_t* out_version);
int32_t mde_engine_handle_last_fallback_code(uint64_t handle);

/* Replaces (port != NULL) or unbinds (port == NULL) the observability port of a live engine. */
mde_status_t mde_engine_set_observability_port(mde_engine_t* engine, const mde_observability_port_t* port);
mde_status_t mde_engine_handle_set_observability_port(uint64_t handle, const mde_observability_port_t* port);
mde_status_t mde_engine_handle_last_fallback_reason(uint64_t handle, mde_buffer_t* out_reason);

/*
 * Phase 2C-1: requests one background catalog refresh and returns at once (the caller never waits for the
 * fetch). MDE_ERR_INVALID_ARG for an unknown / destroyed engine, MDE_ERR_NOT_READY when no catalog provider
 * is available, MDE_ERR_ENGINE_STOPPED once destroy claimed the engine. While a refresh is in flight the
 * request is coalesced; force == 0 keeps the configured catalog_refresh_min_interval_ms since the last
 * successful background refresh (throttled). Both cases still answer MDE_OK and report
 * `catalog.refresh.coalesced` / `catalog.refresh.throttled` / `catalog.refresh.done` through the
 * observability port. The refresh never touches the foreground fallback code / reason.
 */
mde_status_t mde_engine_trigger_background_refresh(mde_engine_t* engine, int32_t force);
mde_status_t mde_engine_handle_trigger_background_refresh(uint64_t handle, int32_t force);
/*
 * on_event != NULL: events are delivered on the Actor thread exactly as with mde_engine_invoke_async.
 * on_event == NULL: the call's events are queued by the Core Duplex Pump (MDE_PUMP_CALL_EVENT) and the pump's
 * host channel must be enabled (MDE_ERR_NOT_READY otherwise).
 */
mde_status_t mde_engine_handle_invoke_async(uint64_t handle, const char* request_json, size_t request_len,
                                            mde_call_emit_fn on_event, void* user_data, mde_buffer_t* out_call_id);
mde_status_t mde_engine_handle_cancel_call(uint64_t handle, const char* call_id);
/* Same lexical "ability:*" wrapping and verbatim pass-through as mde_engine_eval_script. */
mde_status_t mde_engine_handle_eval_script(uint64_t handle, const char* module_key, const char* script,
                                           size_t script_len, uint32_t timeout_ms, mde_buffer_t* out_error);
/*
 * Blocks the calling thread until the catalog is fetched and committed. Never call it on the thread that
 * services mde_engine_handle_pump_poll: the CATALOG_FETCH request must be answered from that thread.
 */
mde_status_t mde_engine_handle_sync_catalog(uint64_t handle, uint32_t timeout_ms, mde_sync_outcome_t* out_outcome);
/* Same sync, additionally reporting THIS call's fallback code through out_fallback_code (0 when the catalog
 * was delivered or nothing was fetched), so the outcome / fallback pair is never read from the engine-wide
 * mde_engine_handle_last_fallback_code after the fact. */
mde_status_t mde_engine_handle_sync_catalog_ex(uint64_t handle, uint32_t timeout_ms, mde_sync_outcome_t* out_outcome,
                                               int32_t* out_fallback_code);
mde_status_t mde_engine_handle_set_js_runtime_port(uint64_t handle, const mde_js_runtime_port_t* port);
mde_status_t mde_engine_handle_set_catalog_port(uint64_t handle, const mde_catalog_port_t* port);
mde_status_t mde_engine_handle_set_host_port(uint64_t handle, const mde_host_capability_port_t* port);

/* ---- Core Duplex Pump ---- */

/*
 * Kinds handed out by mde_engine_handle_pump_poll. The host owes exactly one reply to every HOST_SYNC,
 * CATALOG_FETCH and ARTIFACT_LOAD request, and at least one terminal reply to a HOST_ASYNC request, through
 * the matching mde_engine_handle_pump_reply_* entry quoting the req_id it was polled with. req_id is 0 for
 * MDE_PUMP_NONE, MDE_PUMP_CALL_EVENT and MDE_PUMP_SHUTDOWN, which take no reply.
 */
typedef enum mde_pump_message_kind_t {
    MDE_PUMP_NONE = 0,
    MDE_PUMP_CALL_EVENT = 1,     /* async call event: {"call_id","kind":"named|result|error","event","data","status"} */
    MDE_PUMP_HOST_SYNC = 2,      /* reverse sync host call: {"ability","api","params"} */
    MDE_PUMP_HOST_ASYNC = 3,     /* reverse async host call: {"call_id","ability","api","params"} */
    MDE_PUMP_CATALOG_FETCH = 4,  /* catalog download: {} -> mde_engine_handle_pump_reply_catalog */
    MDE_PUMP_ARTIFACT_LOAD = 5,  /* ability script download: {"url","md5"} -> mde_engine_handle_pump_reply_artifact */
    MDE_PUMP_SHUTDOWN = 6,       /* engine stopping; delivered once, later polls answer MDE_ERR_ENGINE_STOPPED */
    MDE_PUMP_OBSERVABILITY = 7   /* observability event/metric: {"kind":"event|metric",...}; req_id == 0, no reply */
} mde_pump_message_kind_t;

/*
 * enable_host != 0 routes reverse host calls and async call events through the pump instead of the injected
 * host port / on_event callback; enable_catalog != 0 routes catalog fetches and ability script loads through
 * the pump instead of the injected catalog port. Disabling a channel fails / drops everything still queued for
 * it. MDE_ERR_INVALID_ARG for an unknown id, MDE_ERR_REENTRANT on the Actor thread, MDE_ERR_ENGINE_STOPPED
 * once the engine is stopping.
 */
mde_status_t mde_engine_handle_pump_enable(uint64_t handle, int32_t enable_host, int32_t enable_catalog);

/*
 * Enables or disables forwarding structured observability events and metrics through the Core Duplex Pump as
 * MDE_PUMP_OBSERVABILITY (req_id == 0, non-blocking, never displaces MDE_PUMP_CALL_EVENT). Independent from
 * the host/catalog channel toggles in mde_engine_handle_pump_enable.
 */
mde_status_t mde_engine_handle_pump_enable_observability(uint64_t handle, int32_t enable);

/*
 * Waits up to timeout_ms (0 = non-blocking) for the next message. Idle: MDE_OK with *out_kind = MDE_PUMP_NONE,
 * *out_req_id = 0 and an empty payload. Otherwise *out_payload_json owns the kind-specific JSON object above
 * (free it with mde_buffer_free). Requests and call events are served round-robin while both are queued.
 * MDE_ERR_ENGINE_STOPPED once MDE_PUMP_SHUTDOWN has been delivered. Both queues hold at most 256 messages: a
 * full event queue drops its oldest non-terminal event first (a RESULT / ERROR only when nothing else is
 * queued), while a producer of a request waits at most the engine's default timeout for room and then
 * fails with MDE_ERR_TIMEOUT. MDE_ERR_REENTRANT on the Actor thread.
 */
mde_status_t mde_engine_handle_pump_poll(uint64_t handle, uint32_t timeout_ms, mde_pump_message_kind_t* out_kind,
                                         uint64_t* out_req_id, mde_buffer_t* out_payload_json);

/*
 * Completes the HOST_SYNC / HOST_ASYNC request req_id. envelope_json is a reverse reply envelope
 * {"status_code","type","data"}; NULL with status != MDE_OK reports a host failure. For HOST_ASYNC a
 * status_code of 1..98 delivers a chunk and keeps the callback open, 99, >= 100 or a non-OK status finishes it.
 * MDE_ERR_NOT_FOUND when req_id is unknown: late, duplicate, cancelled or timed out requests are dropped.
 */
mde_status_t mde_engine_handle_pump_reply_host(uint64_t handle, uint64_t req_id, mde_status_t status,
                                                const char* envelope_json, size_t envelope_len);

/* Completes the CATALOG_FETCH request req_id; catalog_json is the downloaded catalog document. */
mde_status_t mde_engine_handle_pump_reply_catalog(uint64_t handle, uint64_t req_id, mde_sync_outcome_t outcome,
                                                  int32_t fallback_code, const char* catalog_json,
                                                  size_t catalog_len);

/* Completes the ARTIFACT_LOAD request req_id; script is the ability module source (status != MDE_OK fails it). */
mde_status_t mde_engine_handle_pump_reply_artifact(uint64_t handle, uint64_t req_id, mde_status_t status,
                                                   const char* script, size_t script_len);

#ifdef __cplusplus
}
#endif

#endif /* MDE_C_API_H */
