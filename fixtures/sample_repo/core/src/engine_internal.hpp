#ifndef MDE_ENGINE_INTERNAL_HPP
#define MDE_ENGINE_INTERNAL_HPP

// Engine-private surface shared by capability_bridge.cpp and engine_actor.cpp (and the concurrency
// test). Never included from include/mde/ or adapters/. All "actor-owned" members of mde_engine are
// touched only on the Actor thread; everything crossing threads goes through a shared_ptr ticket.
#include "mde_internal.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <map>
#include <string>
#include <thread>

namespace mde {

struct CallRequest {
    std::string call_id;
    std::string ability;
    std::string api;
    std::string params_json;                 // always a JSON object
    std::vector<std::string> explicit_events;  // reserved names already stripped
};

// Caller <-> Actor handshake for synchronous commands: the Actor writes only into this heap state.
struct SyncCommandState {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    bool abandoned = false;   // caller timed out: the result is still written, nobody reads it
    mde_status_t status = MDE_OK;
    std::string response;

    void complete(mde_status_t s, std::string body) {
        std::lock_guard<std::mutex> lock(mu);
        if (done) {
            return;
        }
        done = true;
        status = s;
        response = std::move(body);
        cv.notify_all();
    }
};

struct MailboxTask {
    bool is_stop = false;
    std::function<void()> fn;
};

// FIFO command queue of one Actor thread. Posting after stop is rejected (returns false).
struct Mailbox {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<MailboxTask> tasks;
    bool stop = false;

    bool post(std::function<void()> fn) {
        std::lock_guard<std::mutex> lock(mu);
        if (stop) {
            return false;
        }
        tasks.push_back(MailboxTask{false, std::move(fn)});
        cv.notify_one();
        return true;
    }
    void post_stop() {
        std::lock_guard<std::mutex> lock(mu);
        stop = true;
        tasks.push_back(MailboxTask{true, nullptr});
        cv.notify_one();
    }
    bool stop_requested() {
        std::lock_guard<std::mutex> lock(mu);
        return stop;
    }
};

// Ref-counted copy of a host observability port: destroy(ctx) runs exactly once, when the last in-flight
// emit (which copied the shared_ptr under obs_mu) has returned. May run on any thread.
struct ObservabilityHolder {
    mde_observability_port_t port{};
    ~ObservabilityHolder() {
        if (port.destroy != nullptr) {
            try {
                port.destroy(port.ctx);
            } catch (...) {
            }
        }
    }
};

struct ActiveCall {
    std::string call_id;
    mde_call_emit_fn on_event = nullptr;
    void* user_data = nullptr;
    std::vector<std::string> explicit_events;
    std::vector<mini_json::Value> named_events;  // {"name","data"} collected for the sync envelope
    bool settled = false;
    uint64_t token = 0;                            // id in call_tokens()
    bool pump_events = false;                      // events go to the Core Duplex Pump instead of on_event
    std::shared_ptr<SyncCommandState> sync;        // non-null for invoke_sync
};

// One reverse (JS -> host) async callback. Immutable after construction except `released` (Actor only).
struct ReverseTicket {
    bool released = false;
    std::string call_id;
    uint64_t id = 0;
    uint64_t generation = 0;
    mde_host_reply_fn vm_on_reply = nullptr;
    void* reply_user_data = nullptr;
    std::shared_ptr<Mailbox> mbox;
    mde_engine* engine = nullptr;  // compared against current_actor_engine(), never dereferenced off-Actor
};

// One mde_engine_sync_catalog in flight. Guarded by its own mutex; the book keeps it reachable so
// engine shutdown can wake waiting callers.
struct FetchBook {
    std::mutex mu;
    bool stopped = false;
    std::vector<std::shared_ptr<struct FetchTicket>> tickets;
};

struct FetchTicket {
    std::mutex mu;
    std::condition_variable cv;
    bool settled = false;
    bool abandoned = false;
    bool stopped = false;
    mde_sync_outcome_t outcome = MDE_SYNC_NO_DELIVERY;
    int32_t fallback = 0;
    std::string catalog;
    uint64_t request_id = 0;
    uint64_t epoch = 0;
    uint64_t id = 0;
};

// ---- Core Duplex Pump (engine_pump.cpp) ----

// Heap-allocated reply slot of one pump request. The Actor waits on `cv` for a synchronous reply; pump_shutdown
// sets `stopped` so a blocked Actor wakes with MDE_ERR_ENGINE_STOPPED before the engine is joined.
struct PumpRequest {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;                     // a reply arrived
    bool stopped = false;                  // cancelled / engine stopping: `status` carries the reason
    mde_status_t status = MDE_ERR_INTERNAL;
    std::string reply;
    mde_pump_message_kind_t kind = MDE_PUMP_NONE;
    uint64_t req_id = 0;                   // id in EnginePump::pending
    uint64_t ticket_id = 0;                // ReverseTicket / FetchTicket registry id when the request has one
};

struct PumpMessage {
    mde_pump_message_kind_t kind = MDE_PUMP_NONE;
    uint64_t req_id = 0;
    std::string payload_json;
    std::shared_ptr<PumpRequest> request;  // null for CALL_EVENT / SHUTDOWN (no reply)
    bool terminal = false;                 // CALL_EVENT: RESULT / ERROR, the only copy of a call's outcome
};

// Owned by mde_engine through a shared_ptr so a poller blocked in pump_poll keeps it alive across destroy.
struct EnginePump {
    static constexpr size_t kCapacity = 256;
    std::mutex mu;
    std::condition_variable cv;            // something to poll / stopped
    std::condition_variable space;         // room in `requests` again
    std::deque<PumpMessage> requests;      // HOST_SYNC / HOST_ASYNC / CATALOG_FETCH / ARTIFACT_LOAD (FIFO)
    std::deque<PumpMessage> events;        // CALL_EVENT (FIFO, drop-oldest-non-terminal when full)
    bool host_enabled = false;
    bool catalog_enabled = false;
    bool observability_enabled = false;
    std::atomic<bool> observability_enabled_fast{false};
    bool stopped = false;
    bool shutdown_delivered = false;
    bool prefer_events = false;            // round-robin state: the next contested poll serves the events queue
    uint64_t next_req_id = 1;
    std::map<uint64_t, std::shared_ptr<PumpRequest>> pending;   // unanswered requests by req_id
};

bool pump_host_enabled(mde_engine* engine);
bool pump_catalog_enabled(mde_engine* engine);
// Phase 2C-1 Task 4 (engine_refresh.cpp): validates the provider, coalesces / throttles / arms the worker.
mde_status_t request_background_refresh(mde_engine* engine, int32_t force);
// engine_c_api.cpp: foreground (record_fallback) and background (!record_fallback) catalog sync.
}  // namespace mde
// engine_c_api.cpp (global namespace, extern "C" adjacent): foreground (record_fallback) / background sync.
mde_status_t sync_catalog_impl(mde_engine_t* engine, uint32_t timeout_ms, mde_sync_outcome_t* out_outcome,
                               int32_t* out_fallback_code, bool record_fallback);
namespace mde {
// Queues one call event for the host (never blocks the Actor); drops it when the host channel is off.
void pump_publish_call_event(mde_engine* engine, const std::string& call_id, mde_event_kind_t kind,
                             const std::string& event_name, const std::string& payload_json, mde_status_t status);
// Queues one structured observability event/metric without blocking or evicting call events.
void pump_publish_observability(mde_engine* engine, std::string payload_json);
// Blocks the Actor until the host answers the reverse sync call (bounded by the engine default timeout).
mini_json::Value pump_reverse_sync(mde_engine* engine, const char* ability, const char* api,
                                   const char* params_json, size_t params_len);
// Queues a reverse async call; the reply reaches dispatch_reverse_reply through reverse_reply_trampoline.
mde_status_t pump_reverse_async(mde_engine* engine, const std::shared_ptr<ReverseTicket>& ticket, const char* ability,
                                const char* api, const char* params_json, size_t params_len);
// Blocks the Actor until the host delivers the ability script (bounded by the engine default timeout).
mde_status_t pump_load_artifact(mde_engine* engine, const std::string& url, const std::string& md5, std::string* script,
                                std::string* error);
// Queues a CATALOG_FETCH request for the ticket; 0 when refused.
uint64_t pump_fetch_catalog(mde_engine* engine, const std::shared_ptr<FetchTicket>& ticket);
// Drops an unanswered request (timeout / cancel path): its waiter wakes with MDE_ERR_CANCELLED.
void pump_cancel_request(mde_engine* engine, uint64_t req_id);
// Forgets every HOST_ASYNC request of a released reverse ticket so late replies answer MDE_ERR_NOT_FOUND.
void pump_forget_reverse(mde_engine* engine, uint64_t reverse_id);
// Pre-join wakeup: fails every waiter, empties both queues and marks the pump stopped (idempotent).
void pump_shutdown(mde_engine* engine);
// Shared body of mde_engine_invoke_async / mde_engine_handle_invoke_async.
mde_status_t engine_invoke_async(mde_engine* engine, const char* request_json, size_t request_len,
                                 mde_call_emit_fn on_event, void* user_data, bool pump_events, mde_buffer_t* out_call_id);

struct LoadedModule {
    std::string md5;
    std::string semver;
    uint64_t generation = 0;
};

// Immutable copy of the actor-owned loaded-module table for lock-free loaded_version queries.
struct LoadedVersions {
    bool base_loaded = false;
    std::string base_semver;
    std::map<std::string, std::string> abilities;
};

// Process-wide registries: ids are handed to external code as void* and never keep a ticket alive.
TicketRegistry<ActiveCall>& call_tokens();
TicketRegistry<ReverseTicket>& reverse_registry();
TicketRegistry<FetchTicket>& fetch_registry();

// thread_local marker of the Actor thread currently running (null on every other thread).
mde_engine* current_actor_engine();
void set_current_actor_engine(mde_engine* engine);

// Test hook (sync command): evicts `ability` only when it is loaded under exactly `generation`.
bool test_stale_evict(mde_engine* engine, const char* ability, uint64_t generation);

// capability_bridge.cpp
mde_status_t parse_call_request(const char* json, size_t len, CallRequest& out);
const char* status_message(mde_status_t status);
mini_json::Value make_host_failure(mde_status_t status, const std::string& message);   // {"ok":false,"code","message"}
mini_json::Value make_error(mde_status_t status, const std::string& message, mini_json::Value detail);
std::string sync_ok_envelope(const std::string& call_id, const std::string& data_json,
                             const std::vector<mini_json::Value>& named_events);
std::string sync_error_envelope(const std::string& call_id, mde_status_t status, const std::string& error_json);
bool is_reserved_event(const std::string& name);
std::string sanitize_params(const char* params_json, size_t params_len);
// Reverse bridge entry points handed to the JS runtime through set_host_bridge (bridge_user_data = engine).
mde_status_t engine_reverse_sync(void* bridge_user_data, const char* ability, const char* api,
                                 const char* params_json, size_t params_len, mde_buffer_t* out_envelope_json);
mde_status_t engine_reverse_async(void* bridge_user_data, const char* ability, const char* api,
                                  const char* params_json, size_t params_len, mde_host_reply_fn on_reply,
                                  void* reply_user_data);
void reverse_reply_trampoline(const char* envelope_json, size_t envelope_len, void* user_data);
// Actor-thread sink handed to the JS runtime as `emit` (emit_user_data = ActiveCall ticket id).
void bridge_emit(const char* call_id, mde_event_kind_t kind, const char* event_name, const char* payload_json,
                 size_t payload_len, mde_status_t status, void* user_data);
void fetch_done_trampoline(mde_sync_outcome_t outcome, int32_t fallback_code, const char* catalog_json,
                           size_t catalog_len, void* user_data);


// Caller-thread command plumbing shared with engine_c_api.cpp: the Actor round-trip, and the check that
// rejects a call made from the Actor thread itself (pointer compare against the thread-local current actor).

inline void reset_out(mde_buffer_t* out) {
    out->data = nullptr;
    out->len = 0;
}
bool on_actor_thread(mde_engine* engine);
using SyncCommandFn = std::function<void(const std::shared_ptr<SyncCommandState>&)>;
using Clock = std::chrono::steady_clock;

mde_status_t run_sync_until(mde_engine* engine, Clock::time_point deadline, SyncCommandFn command, std::string* body,
                          std::shared_ptr<SyncCommandState>* issued = nullptr);
mde_status_t run_sync(mde_engine* engine, uint32_t timeout_ms, SyncCommandFn command, std::string* body,
                      std::shared_ptr<SyncCommandState>* issued);

inline mde_status_t run_sync(mde_engine* engine, uint32_t timeout_ms, SyncCommandFn command, std::string* body) {
    return run_sync(engine, timeout_ms, std::move(command), body, nullptr);
}

// Phase 2C-1 lazy loading: one call parked on an off-actor artifact load (Actor-owned).
struct PendingInvoke {
    CallRequest req;
    std::shared_ptr<ActiveCall> call;
    mde_call_emit_fn on_event = nullptr;
    void* user_data = nullptr;
    bool pump_events = false;
    uint32_t budget_ms = 0;
    std::chrono::steady_clock::time_point started_at;
};

struct PendingLoad {
    std::string load_key;    // "base" or the ability name
    uint64_t epoch = 0;
    uint64_t generation = 0;
    uint64_t seq = 0;
    std::vector<PendingInvoke> waiters;
};

}  // namespace mde

struct mde_engine {
    mde::TargetContext ctx;
    uint32_t default_timeout_ms = 3000;
    std::mutex port_mu;                       // leaf mutex: port copies only, never held across calls
    mde_catalog_port_t catalog_port{};
    mde_host_capability_port_t host_port{};
    mde::SnapshotCell<mde::CatalogSnapshot> cell;
    mde::SnapshotCell<mde::LoadedVersions> loaded_cell;
    // ---- Phase 2C-1 diagnostics (any thread) ----
    // Leaf locks: obs_mu guards only the holder copy, fallback_mu only the (code, reason) pair; neither is
    // ever held across a host callback, a mailbox post or a pump operation.
    mutable std::mutex fallback_mu;
    int32_t fallback_code = 0;
    std::string fallback_reason;
    mutable std::mutex obs_mu;
    std::shared_ptr<mde::ObservabilityHolder> obs;
    std::atomic<bool> obs_bound{false};
    bool compat_bundle_shim = false;
    bool verify_artifact_md5 = false;
    uint32_t max_concurrent_downloads = 4;
    uint32_t artifact_download_timeout_ms = 5000;
    uint32_t artifact_max_retries = 0;
    uint32_t catalog_refresh_min_interval_ms = 0;
    uint32_t destroy_join_timeout_ms = 0;    // 0: legacy unbounded join; >0: bounded wait before safe detach
    std::atomic<bool> runtime_bound{false};  // false until a JS runtime port is bound (fail-fast when QUICKJS=0)
    std::mutex exit_mu;                      // guards {actor_exited, actor_abandoned} destroy handshake
    std::condition_variable exit_cv;
    bool actor_exited = false;
    bool actor_abandoned = false;
    std::atomic<bool> callbacks_muted{false}; // true after destroy timeout detaches a wedged Actor (zero UAF)
    void emit_obs_event(mde_obs_level_t level, const char* name, const std::string& fields_json);
    void emit_obs_metric(const char* name, double value, const std::string& tags_json);
    void record_fallback(int32_t code, const std::string& reason);   // code == 0: clear
    void clear_fallback();
    std::unique_ptr<mde::ArtifactLoader> loader;   // joined by stop_background_workers() before free
    int32_t get_fallback_code() const;
    std::string get_fallback_reason() const;
    // ---- Phase 2C-1 Task 4: throttled single-flight background refresh ----
    // refresh_mu is a leaf lock: it guards only the flags / timestamp below and is never held across the sync,
    // a mailbox post, a pump operation or a host callback.
    std::mutex refresh_stop_mu;          // serializes stop_refresh_worker() across the two destroy paths
    mutable std::mutex refresh_mu;
    std::condition_variable refresh_cv;
    std::thread refresh_thread;          // started lazily by the first accepted trigger; joined before free
    std::thread::id refresh_thread_id{}; // guarded by refresh_mu: detects destroy() from the refresh thread
    bool refresh_started = false;
    bool refresh_stop = false;
    bool refresh_in_flight = false;
    bool refresh_requested = false;
    bool refresh_succeeded = false;     // last_refresh_ok_at is meaningful only after one MDE_SYNC_OK
    mde::Clock::time_point last_refresh_ok_at{};
    void refresh_loop();                // worker body: idle without any engine reference, never retain()s
    void stop_refresh_worker();         // inside stop_background_workers(); idempotent
    void mark_refresh_stopped();        // marks refresh_stop without joining (destroy from refresh thread)
    bool on_refresh_thread() const;     // true when called on refresh_thread
    std::atomic<uint64_t> epoch{1};          // catalog epoch: every read-modify-write happens under port_mu
    std::atomic<uint64_t> call_seq{0};
    std::atomic<bool> self_destruct{false};
    std::atomic<int32_t> refs{1};             // handle-table owner + every active caller-thread borrow
    std::shared_ptr<mde::Mailbox> mbox = std::make_shared<mde::Mailbox>();
    std::shared_ptr<mde::FetchBook> fetch_book = std::make_shared<mde::FetchBook>();
    std::shared_ptr<mde::EnginePump> pump = std::make_shared<mde::EnginePump>();
    std::thread actor;
    uint64_t handle_id = 0;
    // Deadline hook copy of the JS port: the destroying thread arms it while the Actor may be wedged in JS,
    // so it is read and swapped under deadline_mu (never through the actor-owned `js`).
    std::mutex deadline_mu;
    void (*deadline_fn)(void*, uint32_t) = nullptr;
    void* deadline_ctx = nullptr;
    ~mde_engine();   // bookkeeping only: the Actor thread is already joined (or detached) here

    // Intrusive lifetime: destroy() joins the Actor and drops the owner reference; caller-thread sections that
    // may overlap destroy (handle entries, sync_catalog) hold a borrow, and the last release frees the engine.
    void retain() { refs.fetch_add(1, std::memory_order_relaxed); }
    void release() {
        if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            delete this;
        }
    }
    // Bounds the JS entries that follow (optional port hook): a script still running within_ms later is
    // aborted; a stopped mailbox always gets the shortest bound so join() cannot hang. Any thread.
    void arm_js_deadline(uint32_t within_ms);

    // ---- actor-owned (Actor thread only) ----
    mde_js_runtime_port_t js{};
    bool base_loaded = false;
    std::string base_md5;
    std::string base_semver;
    std::map<std::string, mde::LoadedModule> loaded;
    std::map<std::string, std::shared_ptr<mde::ActiveCall>> calls;             // by call_id
    std::map<uint64_t, std::shared_ptr<mde::ReverseTicket>> reverse_tickets;   // by registry id
    std::shared_ptr<mde::ActiveCall> current_call;                             // inside invoke_ability / drain
    uint64_t generation = 1;
    uint64_t actor_applied_epoch = 1;   // catalog epoch of the last commit applied here (Actor only)
    uint64_t js_deadline_ns = 0;        // steady deadline armed for the Actor's current JS scope (0: none)

    std::map<std::string, mde::PendingLoad> pending_loads;                     // by staged_key(load_key)
    std::map<std::string, std::pair<std::string, std::string>> staged;         // verified bytes: key -> {md5, script}
    std::string auto_call_id();
    void publish_loaded();
    void settle(std::shared_ptr<mde::ActiveCall> call, mde_event_kind_t kind, const std::string& payload,
                mde_status_t status);   // by value: erasing the map entry inside must not dangle the argument
    void release_reverse_ticket(uint64_t id, bool notify_vm);
    void release_call_reverse_tickets(const std::string& call_id, bool notify_vm);
    void dispatch_reverse_reply(const std::shared_ptr<mde::ReverseTicket>& ticket, const std::string& envelope);
    // Phase 2C-1: base + ability are ensured through staged bytes / inline scripts / off-actor loads. A load
    // that must happen off the Actor sets *pending (the pending_loads key) and returns MDE_ERR_NOT_READY.
    mde_status_t ensure_modules(const mde::CatalogSnapshot& snap, const std::string& ability, std::string* error,
                                std::string* pending, std::string* reason);
    mde_status_t eval_module(const std::string& module_key, const std::string& script, std::string* error);
    mde_status_t stage_module(const mde::CatalogEntry& entry, const std::string& load_key, const std::string& module_key,
                              std::string* error, std::string* pending, std::string* reason);
    std::string staged_key(const std::string& load_key) const;   // "epoch:generation:module_key"
    void run_invoke(const mde::PendingInvoke& waiter);         // dispatch now, or park it on a pending load
    void fail_call(const mde::CallRequest& req, const std::shared_ptr<mde::ActiveCall>& call, mde_status_t status,
                   const std::string& detail_text, const std::string& reason, mde::Clock::time_point started_at);
    void on_artifact_complete(const std::shared_ptr<mde::ArtifactResult>& result);   // Actor only
    void stop_background_workers();   // both destroy paths, after post_stop + pump_shutdown; idempotent
    void reload_context();
    void apply_snapshot(std::shared_ptr<const mde::CatalogSnapshot> snap, bool record_fallback = true);
    void actor_invoke(const mde::CallRequest& req, mde_call_emit_fn on_event, void* user_data,
                      const std::shared_ptr<mde::SyncCommandState>& sync, bool pump_events, uint32_t budget_ms);
    bool actor_cancel(const std::string& call_id);   // false when no active call has that id
    bool actor_cancel_sync(const std::string& call_id, const std::shared_ptr<mde::SyncCommandState>& sync);
    bool actor_sync_commit_allowed(uint64_t ticket_epoch);   // port_mu re-check of a sync_catalog commit
    void commit_snapshot(std::shared_ptr<const mde::CatalogSnapshot> snap, uint64_t commit_epoch, bool from_sync,
                         bool record_fallback = true);
    void commit_clear(uint64_t commit_epoch, bool from_sync, bool record_fallback = true);
    void actor_loop();
    void shutdown();
};

// Handle table (defined in engine_actor.cpp): shared by the handle entries there and the pump entries.
namespace mde {

extern std::mutex g_handle_mu;

std::string obs_fields(std::initializer_list<std::pair<const char*, mini_json::Value>> fields);
void bind_observability_port(mde_engine* engine, const mde_observability_port_t* port);
extern std::unordered_map<uint64_t, mde_engine*> g_handles;
extern std::unordered_set<mde_engine*> g_live_engines;   // engines destroy has not claimed (borrow lookups)

uint64_t register_engine_handle(mde_engine* engine);
mde_status_t destroy_claimed_engine(mde_engine* engine);

// Caller-thread borrow of a raw mde_engine_t* that mde_engine_destroy may have run against already: the pointer
// is looked up in the live-engine set under the table lock and only retained while it is still live, so a
// dangling pointer is never dereferenced (F-ecfa886787ce). The engine outlives the borrow; the last release
// frees it.
class RawEngineRef {
public:
    explicit RawEngineRef(mde_engine* engine) {
        std::lock_guard<std::mutex> lock(mde::g_handle_mu);
        if (engine != nullptr && g_live_engines.count(const_cast<mde_engine*>(engine)) != 0) {
            engine_ = engine;
            engine_->retain();
        }
    }
    explicit RawEngineRef(const mde_engine* engine) : RawEngineRef(const_cast<mde_engine*>(engine)) {}
    ~RawEngineRef() {
        if (engine_ != nullptr) engine_->release();
    }
    RawEngineRef(const RawEngineRef&) = delete;
    RawEngineRef& operator=(const RawEngineRef&) = delete;
    mde_engine* get() const { return engine_; }

private:
    mde_engine* engine_ = nullptr;
};

// Handle-table borrow: looks the id up under the table lock and retains the engine. A concurrent
// destroy only unregisters the id, so the borrowed engine stays alive until this object goes out of scope.
class HandleRef {
public:
    explicit HandleRef(uint64_t handle) {
        std::lock_guard<std::mutex> lock(mde::g_handle_mu);
        const auto it = mde::g_handles.find(handle);
        if (it != mde::g_handles.end()) {
            engine_ = it->second;
            engine_->retain();
        }
    }
    ~HandleRef() {
        if (engine_ != nullptr) engine_->release();
    }
    HandleRef(const HandleRef&) = delete;
    HandleRef& operator=(const HandleRef&) = delete;
    mde_engine* get() const { return engine_; }

private:
    mde_engine* engine_ = nullptr;
};

// Actor-thread scope bounding the JS entries that follow through the port's optional deadline hook.
class ScopedJsDeadline {
public:
    ScopedJsDeadline(mde_engine* engine, uint32_t within_ms) : engine_(engine), previous_ns_(engine->js_deadline_ns) {
        const uint64_t candidate = now_ns() + static_cast<uint64_t>(within_ms) * 1000000ull;
        if (previous_ns_ == 0 || candidate < previous_ns_) {
            engine_->js_deadline_ns = candidate;
            engine_->arm_js_deadline(within_ms);
            tightened_ = true;
        }
    }
    ~ScopedJsDeadline() {
        engine_->js_deadline_ns = previous_ns_;
        if (!tightened_) {
            return;  // the port still holds the enclosing bound (or none): nothing to restore
        }
        if (previous_ns_ == 0) {
            engine_->arm_js_deadline(0);
            return;
        }
        const uint64_t now = now_ns();
        if (engine_->mbox->stop_requested() || previous_ns_ <= now || previous_ns_ - now < 1000000ull) {
            engine_->arm_js_deadline(MDE_JS_DEADLINE_ABORT_NOW);
            return;
        }
        engine_->arm_js_deadline(static_cast<uint32_t>((previous_ns_ - now) / 1000000ull));
    }

private:
    static uint64_t now_ns() {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
    }
    mde_engine* engine_;
    uint64_t previous_ns_;
    bool tightened_ = false;
};

}  // namespace mde

#endif /* MDE_ENGINE_INTERNAL_HPP */
