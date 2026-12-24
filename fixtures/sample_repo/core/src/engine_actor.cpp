// Single-threaded state-machine engine (Spec 4.2): every piece of mutable engine state lives on one Actor
// thread; callers hand commands through a FIFO mailbox and wait on heap-allocated tickets, so a timed-out
// or destroyed engine never leaves a dangling reference behind.
#include "engine_internal.hpp"

#include <chrono>
#include <initializer_list>
#include <cstring>
#include <string>

namespace mde {
namespace {
thread_local mde_engine* t_actor_engine = nullptr;
}  // namespace

TicketRegistry<ActiveCall>& call_tokens() {
    static TicketRegistry<ActiveCall> registry;
    return registry;
}
TicketRegistry<ReverseTicket>& reverse_registry() {
    static TicketRegistry<ReverseTicket> registry;
    return registry;
}
TicketRegistry<FetchTicket>& fetch_registry() {
    static TicketRegistry<FetchTicket> registry;
    return registry;
}
mde_engine* current_actor_engine() {
    return t_actor_engine;
}
void set_current_actor_engine(mde_engine* engine) {
    t_actor_engine = engine;
}
}  // namespace mde

namespace {
using mini_json::Value;

std::string dump_error(mde_status_t status, const char* message) {
    return mini_json::dump(mde::make_error(status, message, Value(nullptr)));
}

// Synthesized reverse reply that tells a JS runtime "this callback will never be answered" (>= 100).
std::string reverse_release_envelope(mde_status_t status, const char* message) {
    Value envelope = Value::make_object();
    envelope.set("status_code", Value(int64_t(112)));
    envelope.set("type", Value(std::string("error")));
    envelope.set("error_code", Value(static_cast<int64_t>(status)));
    envelope.set("message", Value(std::string(message)));
    envelope.set("data", Value(nullptr));
    return mini_json::dump(envelope);
}

}  // namespace

// Caller-thread command plumbing shared with engine_c_api.cpp (declared in engine_internal.hpp).
namespace mde {

bool on_actor_thread(mde_engine* engine) {
    return mde::current_actor_engine() == engine;
}

// ---- Phase 2C-1 diagnostics (any thread; leaf locks only, never held across a host callback) ----

using mini_json::Value;

std::string obs_fields(std::initializer_list<std::pair<const char*, Value>> fields) {
    Value out = Value::make_object();
    for (const auto& field : fields) {
        out.set(field.first, field.second);
    }
    return mini_json::dump(out);
}

// Installs (or, for a port without any callback, unbinds) the diagnostics port. The previous holder is
// destroyed by the last emit still holding a copy, so destroy(ctx) runs exactly once and never under obs_mu.
void bind_observability_port(mde_engine* engine, const mde_observability_port_t* port) {
    std::shared_ptr<mde::ObservabilityHolder> next;
    if (port != nullptr && (port->on_event != nullptr || port->on_metric != nullptr || port->destroy != nullptr)) {
        next = std::make_shared<mde::ObservabilityHolder>();
        next->port = *port;
    }
    {
        std::lock_guard<std::mutex> lock(engine->obs_mu);
        engine->obs = next;
    }
    engine->obs_bound.store(next != nullptr);
}

using Clock = std::chrono::steady_clock;

// Posts one synchronous command and waits until `deadline`. On timeout the caller gives up (MDE_ERR_TIMEOUT)
// while the Actor still completes the command into the heap state, so a deadline that has already passed
// never turns into an unbounded (or default-length) wait.
mde_status_t run_sync_until(mde_engine* engine, Clock::time_point deadline,
                            std::function<void(const std::shared_ptr<mde::SyncCommandState>&)> command,
                            std::string* body, std::shared_ptr<mde::SyncCommandState>* issued) {
    auto state = std::make_shared<mde::SyncCommandState>();
    if (on_actor_thread(engine)) {
        return MDE_ERR_REENTRANT; /* an Actor callback must never wait on its own queue */
    }
    if (issued != nullptr) {
        *issued = state; /* lets the caller address exactly this command later (its own timeout cancel) */
    }
    if (!engine->mbox->post([state, command] { command(state); })) {
        return MDE_ERR_ENGINE_STOPPED;
    }
    std::unique_lock<std::mutex> lock(state->mu);
    if (!state->cv.wait_until(lock, deadline, [&] { return state->done; })) {
        state->abandoned = true;
        return MDE_ERR_TIMEOUT;
    }
    if (body != nullptr) {
        *body = state->response;
    }
    return state->status;
}

// Same, with a relative budget: timeout_ms == 0 selects the engine default.
mde_status_t run_sync(mde_engine* engine, uint32_t timeout_ms,
                      std::function<void(const std::shared_ptr<mde::SyncCommandState>&)> command, std::string* body,
                      std::shared_ptr<mde::SyncCommandState>* issued = nullptr) {
    const uint32_t wait_ms = timeout_ms != 0 ? timeout_ms : engine->default_timeout_ms;
    return run_sync_until(engine, Clock::now() + std::chrono::milliseconds(wait_ms), std::move(command), body,
                          issued);
}

// Actor-thread scope bounding the JS entries run inside it (module eval, invoke_ability, drains, reverse
// continuations): a synchronous infinite loop fails its call once its budget passes instead of wedging the
// Actor. Nested scopes only ever tighten the bound and restore the enclosing one on exit; a scope that
// tightened nothing leaves the port alone. The restore never extends the enclosing deadline: the remaining
// time is rounded down and an already expired (or stop-requested) bound is re-armed as the immediate-abort
// sentinel, so an inline reverse-async loop cannot push the deadline forward iteration by iteration
// (F-1be0656d5f5e).
}  // namespace mde

// ---- Phase 2C-1 diagnostics: mde_engine methods (any thread) ----

void mde_engine::emit_obs_event(mde_obs_level_t level, const char* name, const std::string& fields_json) {
    const bool c_bound = obs_bound.load(std::memory_order_acquire);
    const bool p_bound = pump->observability_enabled_fast.load(std::memory_order_acquire);
    if (!c_bound && !p_bound) {
        return;
    }
    if (c_bound) {
        std::shared_ptr<mde::ObservabilityHolder> holder;
        {
            std::lock_guard<std::mutex> lock(obs_mu);
            holder = obs;
        }
        if (holder != nullptr && holder->port.on_event != nullptr) {
            try {
                holder->port.on_event(holder->port.ctx, level, name, fields_json.data(), fields_json.size());
            } catch (...) {
            }
        }
    }
    if (p_bound) {
        Value msg = Value::make_object();
        msg.set("kind", Value(std::string("event")));
        msg.set("level", Value(static_cast<int64_t>(level)));
        msg.set("name", Value(std::string(name != nullptr ? name : "")));
        Value fields;
        std::string parse_err;
        msg.set("fields",
                (!fields_json.empty() && mini_json::parse(fields_json, fields, parse_err)) ? fields : Value::make_object());
        mde::pump_publish_observability(this, mini_json::dump(msg));
    }
}

void mde_engine::emit_obs_metric(const char* name, double value, const std::string& tags_json) {
    const bool c_bound = obs_bound.load(std::memory_order_acquire);
    const bool p_bound = pump->observability_enabled_fast.load(std::memory_order_acquire);
    if (!c_bound && !p_bound) {
        return;
    }
    if (c_bound) {
        std::shared_ptr<mde::ObservabilityHolder> holder;
        {
            std::lock_guard<std::mutex> lock(obs_mu);
            holder = obs;
        }
        if (holder != nullptr && holder->port.on_metric != nullptr) {
            try {
                holder->port.on_metric(holder->port.ctx, name, value, tags_json.data(), tags_json.size());
            } catch (...) {
            }
        }
    }
    if (p_bound) {
        Value msg = Value::make_object();
        msg.set("kind", Value(std::string("metric")));
        msg.set("name", Value(std::string(name != nullptr ? name : "")));
        msg.set("value", Value(value));
        Value tags;
        std::string parse_err;
        msg.set("tags",
                (!tags_json.empty() && mini_json::parse(tags_json, tags, parse_err)) ? tags : Value::make_object());
        mde::pump_publish_observability(this, mini_json::dump(msg));
    }
}

// Stores (code, reason) as one pair; a non-zero code also emits `fallback.recorded` (outside fallback_mu).
void mde_engine::record_fallback(int32_t code, const std::string& reason) {
    if (code == 0) {
        clear_fallback();
        return;
    }
    {
        std::lock_guard<std::mutex> lock(fallback_mu);
        fallback_code = code;
        fallback_reason = reason;
    }
    emit_obs_event(MDE_OBS_WARN, "fallback.recorded",
                   mde::obs_fields({{"code", Value(static_cast<int64_t>(code))}, {"reason", Value(reason)}}));
}

void mde_engine::clear_fallback() {
    std::lock_guard<std::mutex> lock(fallback_mu);
    fallback_code = 0;
    fallback_reason.clear();
}

int32_t mde_engine::get_fallback_code() const {
    std::lock_guard<std::mutex> lock(fallback_mu);
    return fallback_code;
}

std::string mde_engine::get_fallback_reason() const {
    std::lock_guard<std::mutex> lock(fallback_mu);
    return fallback_reason;
}


namespace {

using mde::Clock;

using mde::ScopedJsDeadline;

// record_fallback == false (background refresh): a recovered catalog never erases the foreground diagnostics.
void clear_snapshot_on_actor(mde_engine* engine, bool record_fallback) {
    engine->cell.store(std::make_shared<mde::CatalogSnapshot>());
    engine->reload_context();
    if (record_fallback) {
        engine->clear_fallback();
    }
}

}  // namespace

// Bounds the JS entries that follow through the port's optional deadline hook. Callable from any thread: the
// destroying thread (and every scope that exits after stop was requested) arms the immediate-abort sentinel
// so a wedged Actor cannot outlive join() and no later scope re-arms a fresh budget on a stopping engine.
void mde_engine::arm_js_deadline(uint32_t within_ms) {
    if (mbox->stop_requested()) {
        within_ms = MDE_JS_DEADLINE_ABORT_NOW;
    } else if (within_ms == MDE_JS_DEADLINE_ABORT_NOW) {
        --within_ms;  // a legitimate budget of UINT32_MAX ms is not the sentinel
    }
    std::lock_guard<std::mutex> lock(deadline_mu);   // the hook copy is swapped / cleared only under this lock
    if (deadline_fn != nullptr) {
        try {
            deadline_fn(deadline_ctx, within_ms);
        } catch (...) {
        }
    }
}

// ---- Actor-thread helpers (mde_engine methods) ----

std::string mde_engine::auto_call_id() {
    return "mde-call-" + std::to_string(++call_seq);
}

void mde_engine::publish_loaded() {
    auto out = std::make_shared<mde::LoadedVersions>();
    out->base_loaded = base_loaded;
    out->base_semver = base_semver;
    for (const auto& entry : loaded) {
        out->abilities[entry.first] = entry.second.semver;
    }
    loaded_cell.store(std::move(out));
}

void mde_engine::settle(std::shared_ptr<mde::ActiveCall> call, mde_event_kind_t kind, const std::string& payload,
                        mde_status_t status) {
    if (call == nullptr || call->settled) {
        return; /* exactly-once terminal settlement */
    }
    call->settled = true;
    const auto it = calls.find(call->call_id);
    if (it != calls.end() && it->second == call) {
        calls.erase(it);
    }
    release_call_reverse_tickets(call->call_id, true);
    mde::call_tokens().remove(call->token);
    if (call->sync != nullptr) {
        const bool ok = kind == MDE_EVENT_RESULT;
        const std::string body =
            ok ? mde::sync_ok_envelope(call->call_id, payload.empty() ? "null" : payload, call->named_events)
               : mde::sync_error_envelope(call->call_id, status, payload);
        call->sync->complete(ok ? MDE_OK : status, body);
        return;
    }
    if (call->on_event != nullptr && !callbacks_muted.load(std::memory_order_acquire)) {
        try {
            call->on_event(call->call_id.c_str(), kind, "", payload.data(), payload.size(), status, call->user_data);
        } catch (...) {
        }
    }
    if (call->pump_events) {
        mde::pump_publish_call_event(this, call->call_id, kind, "", payload, status);
    }
}

void mde_engine::release_reverse_ticket(uint64_t id, bool notify_vm) {
    const auto it = reverse_tickets.find(id);
    if (it == reverse_tickets.end()) {
        return;
    }
    const std::shared_ptr<mde::ReverseTicket> ticket = it->second;
    reverse_tickets.erase(it);
    ticket->released = true;
    mde::reverse_registry().remove(id);
    mde::pump_forget_reverse(this, id);
    if (notify_vm && ticket->vm_on_reply != nullptr) {
        /* The release notification is a JS entry of its own: bound it like any other, so a runaway release
         * callback cannot wedge the Actor when it runs outside a call scope (cancelCall / clearCatalog /
         * reload_context) (F-0f9696f9e45a). */
        ScopedJsDeadline bound(this, default_timeout_ms);
        const std::string envelope = reverse_release_envelope(MDE_ERR_CANCELLED, "reverse callback released");
        try {
            ticket->vm_on_reply(envelope.data(), envelope.size(), ticket->reply_user_data);
        } catch (...) {
        }
    }
}

void mde_engine::release_call_reverse_tickets(const std::string& call_id, bool notify_vm) {
    std::vector<uint64_t> ids;
    for (const auto& entry : reverse_tickets) {
        if (entry.second->call_id == call_id) {
            ids.push_back(entry.first);
        }
    }
    for (const uint64_t id : ids) {
        release_reverse_ticket(id, notify_vm);
    }
}

void mde_engine::dispatch_reverse_reply(const std::shared_ptr<mde::ReverseTicket>& ticket, const std::string& envelope) {
    if (ticket == nullptr || ticket->released) {
        return;
    }
    Value parsed;
    std::string parse_error;
    int64_t code = -1;
    if (mini_json::parse(envelope, parsed, parse_error) && parsed.is_object()) {
        const Value* status_code = parsed.find("status_code");
        if (status_code != nullptr && status_code->is_int()) {
            code = status_code->as_int();
        }
    }
    if (code != 0 && ticket->vm_on_reply != nullptr) {
        ScopedJsDeadline bound(this, default_timeout_ms);   // a continuation may run unbounded JS
        // A continuation may issue nested reverse host calls: make the ticket's call current again so they are
        // attributed to it (current_call is null while a mailbox-dispatched reply runs outside invoke_ability).
        const std::shared_ptr<mde::ActiveCall> previous = current_call;
        const auto owner = calls.find(ticket->call_id);
        if (owner != calls.end() && !owner->second->settled) {
            current_call = owner->second;
        }
        try {
            ticket->vm_on_reply(envelope.data(), envelope.size(), ticket->reply_user_data);
        } catch (...) {
        }
        current_call = previous;
    }
    if (code < 0 || code >= 99) {
        release_reverse_ticket(ticket->id, false);
    }
}

// Actor-side re-check of a sync_catalog commit (F-4ef97d59f187 / F-680146236735): the port or the catalog may
// have moved on since the caller captured its ticket. Actor thread only; port_mu is a leaf lock.
bool mde_engine::actor_sync_commit_allowed(uint64_t ticket_epoch) {
    std::lock_guard<std::mutex> lock(port_mu);
    return ticket_epoch == epoch.load() && ticket_epoch >= actor_applied_epoch;
}

void mde_engine::commit_snapshot(std::shared_ptr<const mde::CatalogSnapshot> snap, uint64_t commit_epoch,
                                 bool from_sync, bool record_fallback) {
    if (commit_epoch < actor_applied_epoch) {
        return; /* a newer commit was already applied (FIFO makes this a guard, not an expected path) */
    }
    if (from_sync && !actor_sync_commit_allowed(commit_epoch)) {
        return; /* the source moved on after the caller's check: discard */
    }
    apply_snapshot(std::move(snap), record_fallback);
    actor_applied_epoch = commit_epoch;
}

void mde_engine::commit_clear(uint64_t commit_epoch, bool from_sync, bool record_fallback) {
    if (commit_epoch < actor_applied_epoch) {
        return;
    }
    if (from_sync && !actor_sync_commit_allowed(commit_epoch)) {
        return;
    }
    clear_snapshot_on_actor(this, record_fallback);
    actor_applied_epoch = commit_epoch;
}

void mde_engine::fail_call(const mde::CallRequest& req, const std::shared_ptr<mde::ActiveCall>& call, mde_status_t status,
                           const std::string& detail_text, const std::string& reason,
                           mde::Clock::time_point started_at) {
    std::string payload;
    Value detail;
    std::string parse_error;
    if (mini_json::parse(detail_text, detail, parse_error) && detail.is_object()) {
        payload = detail_text;
    } else {
        payload = mini_json::dump(mde::make_error(status, detail_text.empty() ? mde::status_message(status) : detail_text,
                                                  Value(nullptr)));
    }
    record_fallback(status, reason);
    emit_obs_event(MDE_OBS_ERROR, "invoke.error",
                   mde::obs_fields({{"call_id", Value(call->call_id)}, {"ability", Value(req.ability)},
                                    {"api", Value(req.api)}, {"status", Value(static_cast<int64_t>(status))},
                                    {"reason", Value(reason)}}));
    settle(call, MDE_EVENT_ERROR, payload, status);
    emit_obs_metric("mde.invoke.duration_ms",
                    std::chrono::duration<double, std::milli>(mde::Clock::now() - started_at).count(),
                    mde::obs_fields({{"ability", Value(req.ability)}, {"status", Value(static_cast<int64_t>(status))}}));
}

// Runs one call from its current point: module eval, a possible park on an off-actor load, the handler and its
// drains -- all inside what is left of the call's own budget (the download time counts against it).
void mde_engine::run_invoke(const mde::PendingInvoke& waiter) {
    if (waiter.call->settled) {
        return;   // cancelled / superseded / timed out while the artifact was loading
    }
    const auto elapsed_ms = [&] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(mde::Clock::now() - waiter.started_at).count();
    };
    const int64_t remaining = static_cast<int64_t>(waiter.budget_ms) - elapsed_ms();
    if (remaining <= 0) {
        fail_call(waiter.req, waiter.call, MDE_ERR_TIMEOUT, "artifact load exceeded the call budget",
                  "artifact_load_budget_exhausted", waiter.started_at);
        return;
    }
    if (!runtime_bound.load(std::memory_order_acquire)) {
        fail_call(waiter.req, waiter.call, MDE_ERR_NOT_READY, "no_js_runtime_bound", "no_js_runtime_bound",
                  waiter.started_at);
        return;
    }
    ScopedJsDeadline bound(this, static_cast<uint32_t>(remaining));
    const auto snap = cell.load();
    if (snap == nullptr || !snap->accepted || !snap->is_callable(waiter.req.ability, waiter.req.api)) {
        fail_call(waiter.req, waiter.call, MDE_ERR_NOT_FOUND, "ability or api not declared",
                  "invoke_failed:not found", waiter.started_at);
        return;
    }
    std::string error;
    std::string pending;
    std::string reason;
    const mde_status_t status = ensure_modules(*snap, waiter.req.ability, &error, &pending, &reason);
    if (!pending.empty()) {
        // Off-actor load: park the call (single-flight per (epoch, generation, module)) and return to the loop.
        const std::string key = staged_key(pending);
        const auto it = pending_loads.find(key);
        if (it != pending_loads.end()) {
            it->second.waiters.push_back(waiter);
            return;
        }
        mde::PendingLoad load;
        load.load_key = pending;
        load.epoch = actor_applied_epoch;
        load.generation = generation;
        mde::ArtifactRequest request;
        request.epoch = actor_applied_epoch;
        request.generation = generation;
        request.module_key = pending;
        const mde::CatalogEntry& entry = pending == "base" ? snap->base : *snap->find_ability(pending);
        request.url = entry.url;
        request.md5 = entry.md5;
        request.local_path = entry.local_path;
        request.need_download = entry.need_download;
        request.verify_md5 = verify_artifact_md5 || entry.explicit_delivery_mode;
        load.seq = loader->submit(request);
        emit_obs_event(MDE_OBS_INFO, "artifact.load.start",
                       mde::obs_fields({{"key", Value(key)}, {"seq", Value(static_cast<int64_t>(load.seq))},
                                        {"local_path", Value(entry.local_path)}, {"url", Value(entry.url)}}));
        load.waiters.push_back(waiter);
        pending_loads.emplace(key, std::move(load));
        return;
    }
    if (status != MDE_OK) {
        fail_call(waiter.req, waiter.call, status, error, reason.empty() ? "invoke_failed:" + std::string(mde::status_message(status)) : reason,
                  waiter.started_at);
        return;
    }
    if (waiter.call->settled) {
        return;   // a nested entry (module eval re-entering the host) may have settled it
    }
    std::vector<const char*> names;
    for (const std::string& name : waiter.call->explicit_events) {
        names.push_back(name.c_str());
    }
    mde_status_t invoke_status = MDE_ERR_INTERNAL;
    if (js.invoke_ability == nullptr) {
        fail_call(waiter.req, waiter.call, MDE_ERR_INTERNAL, "invoke_ability unavailable", "invoke_failed:internal error",
                  waiter.started_at);
        return;
    }
    current_call = waiter.call;
    try {
        invoke_status = js.invoke_ability(js.ctx, waiter.call->call_id.c_str(), waiter.req.ability.c_str(),
                                          waiter.req.api.c_str(), waiter.req.params_json.data(), waiter.req.params_json.size(),
                                          names.data(), names.size(), &mde::bridge_emit,
                                          reinterpret_cast<void*>(static_cast<uintptr_t>(waiter.call->token)));
        if (invoke_status == MDE_OK && js.drain_microtasks != nullptr) {
            js.drain_microtasks(js.ctx);
        }
    } catch (...) {
        invoke_status = MDE_ERR_INTERNAL;
    }
    current_call.reset();
    if (invoke_status != MDE_OK && !waiter.call->settled) {
        fail_call(waiter.req, waiter.call, invoke_status, mde::status_message(invoke_status),
                  "invoke_failed:" + std::string(mde::status_message(invoke_status)), waiter.started_at);
        return;
    }
    emit_obs_metric("mde.invoke.duration_ms",
                    std::chrono::duration<double, std::milli>(mde::Clock::now() - waiter.started_at).count(),
                    mde::obs_fields({{"ability", Value(waiter.req.ability)},
                                     {"status", Value(static_cast<int64_t>(waiter.call->settled ? invoke_status : MDE_ERR_CANCELLED))}}));
}

void mde_engine::actor_invoke(const mde::CallRequest& req, mde_call_emit_fn on_event, void* user_data,
                              const std::shared_ptr<mde::SyncCommandState>& sync, bool pump_events, uint32_t budget_ms) {
    const auto older = calls.find(req.call_id);
    if (older != calls.end()) {
        settle(older->second, MDE_EVENT_ERROR, dump_error(MDE_ERR_SUPERSEDED, "superseded by a call with the same id"),
               MDE_ERR_SUPERSEDED);
    }
    const auto call = std::make_shared<mde::ActiveCall>();
    call->call_id = req.call_id;
    call->on_event = on_event;
    call->user_data = user_data;
    call->explicit_events = req.explicit_events;
    call->sync = sync;
    call->pump_events = pump_events;
    call->token = mde::call_tokens().add(call);
    calls[req.call_id] = call;
    mde::PendingInvoke waiter;
    waiter.req = req;
    waiter.call = call;
    waiter.on_event = on_event;
    waiter.user_data = user_data;
    waiter.pump_events = pump_events;
    waiter.budget_ms = budget_ms;
    waiter.started_at = mde::Clock::now();
    run_invoke(waiter);
}

// Artifact completion (worker or watchdog): stale keys are dropped; bytes land under their (epoch, generation)
// key only, so a context that moved on re-runs ensure_modules for its still-active waiters.
void mde_engine::on_artifact_complete(const std::shared_ptr<mde::ArtifactResult>& result) {
    const std::string key = result->request.key();
    const auto it = pending_loads.find(key);
    if (it == pending_loads.end()) {
        return;   // stale (timed out sequence, reloaded context or stopped engine): nothing to resume
    }
    mde::PendingLoad load = it->second;
    pending_loads.erase(it);
    const bool ok = result->status == MDE_OK;
    emit_obs_event(ok ? MDE_OBS_INFO : MDE_OBS_ERROR, ok ? "artifact.load.ok" : "artifact.load.error",
                   mde::obs_fields({{"key", Value(key)}, {"seq", Value(static_cast<int64_t>(result->seq))},
                                    {"status", Value(static_cast<int64_t>(result->status))},
                                    {"attempts", Value(static_cast<int64_t>(result->attempts))},
                                    {"reason", Value(result->reason)}}));
    emit_obs_metric("mde.artifact.load_ms", result->load_ms, mde::obs_fields({{"key", Value(key)}}));
    if (ok) {
        staged[key] = {result->request.md5, result->script};
    } else {
        record_fallback(result->status, result->reason);
    }
    for (const mde::PendingInvoke& waiter : load.waiters) {
        if (ok) {
            run_invoke(waiter);   // chains base -> ability when the ability itself still needs loading
        } else if (!waiter.call->settled) {
            fail_call(waiter.req, waiter.call, result->status, result->reason, result->reason, waiter.started_at);
        }
    }
}

bool mde_engine::actor_cancel(const std::string& call_id) {
    const auto it = calls.find(call_id);
    if (it == calls.end()) {
        return false;
    }
    settle(it->second, MDE_EVENT_ERROR, dump_error(MDE_ERR_CANCELLED, "call cancelled"), MDE_ERR_CANCELLED);
    return true;
}

// Cancels the active call with that id only when it is the very command `sync` was issued for: a later call
// that reused the id after an invoke_sync timeout is a different command (F-23e5c5f4cd8d).
bool mde_engine::actor_cancel_sync(const std::string& call_id, const std::shared_ptr<mde::SyncCommandState>& sync) {
    const auto it = calls.find(call_id);
    if (it == calls.end() || it->second->sync != sync) {
        return false;
    }
    settle(it->second, MDE_EVENT_ERROR, dump_error(MDE_ERR_CANCELLED, "call cancelled"), MDE_ERR_CANCELLED);
    return true;
}

// Joins every background worker this engine owns (idempotent). Both destroy paths run it after post_stop() and
// pump_shutdown(), so a worker blocked on a pump reply is already awake; one wedged inside a host callback is
// joined the moment that callback returns. Workers never retain the engine, so nothing outlives this call.
void mde_engine::stop_background_workers() {
    if (loader != nullptr) {
        loader->stop_and_join();
    }
    stop_refresh_worker();
}

void mde_engine::shutdown() {
    mde::pump_shutdown(this);   // every pump waiter fails before the Actor-owned state is torn down
    {
        std::lock_guard<std::mutex> lock(mbox->mu);
        mbox->stop = true;
    }
    stop_background_workers();   // self-destruct path: no loader / refresh worker outlives the Actor
    pending_loads.clear();
    staged.clear();
    const auto pending = calls;
    for (const auto& entry : pending) {
        settle(entry.second, MDE_EVENT_ERROR, dump_error(MDE_ERR_ENGINE_STOPPED, "engine stopped"), MDE_ERR_ENGINE_STOPPED);
    }
    const auto leftover = reverse_tickets;
    for (const auto& entry : leftover) {
        release_reverse_ticket(entry.first, false);
    }
    std::vector<std::shared_ptr<mde::FetchTicket>> tickets;
    {
        std::lock_guard<std::mutex> lock(fetch_book->mu);
        fetch_book->stopped = true;
        tickets = fetch_book->tickets;
        fetch_book->tickets.clear();
    }
    for (const auto& ticket : tickets) {
        std::lock_guard<std::mutex> lock(ticket->mu);
        if (!ticket->settled) {
            ticket->settled = true;
            ticket->stopped = true;
        }
        ticket->cv.notify_all();
        mde::fetch_registry().remove(ticket->id);
    }
    if (js.destroy != nullptr) {
        {
            std::lock_guard<std::mutex> lock(deadline_mu);   // no arming may reach a port that is being freed
            deadline_fn = nullptr;
            deadline_ctx = nullptr;
        }
        try {
            js.destroy(js.ctx);
        } catch (...) {
        }
    }
    js = mde_js_runtime_port_t{};
}

void mde_engine::actor_loop() {
    mde::set_current_actor_engine(this);
    if (js.set_host_bridge != nullptr) {
        try {
            js.set_host_bridge(js.ctx, &mde::engine_reverse_sync, &mde::engine_reverse_async, this);
        } catch (...) { /* a refusing runtime simply gets no reverse bridge */
        }
    }
    for (;;) {
        mde::MailboxTask task;
        {
            std::unique_lock<std::mutex> lock(mbox->mu);
            mbox->cv.wait(lock, [&] { return !mbox->tasks.empty(); });
            task = std::move(mbox->tasks.front());
            mbox->tasks.pop_front();
        }
        if (task.is_stop) {
            break;
        }
        try {
            if (task.fn) {
                task.fn();
            }
        } catch (...) {
        }
    }
    shutdown();
    mde::set_current_actor_engine(nullptr);
    if (self_destruct.load()) {
        /* mde_engine_destroy() was called from inside the Actor: destroy_claimed_engine() already unregistered
         * the engine; finish without joining ourselves. */
        actor.detach();
        release();
        return;
    }
    bool abandoned = false;
    {
        std::lock_guard<std::mutex> lock(exit_mu);
        actor_exited = true;
        abandoned = actor_abandoned;
        exit_cv.notify_all();
    }
    if (abandoned) {
        release();
    }
}

// ---- Engine-internal services (not part of the C99 ABI) ----

bool mde::test_stale_evict(mde_engine* engine, const char* ability, uint64_t generation) {
    if (engine == nullptr || ability == nullptr) {
        return false;
    }
    bool evicted = false;
    const mde_status_t status = run_sync(
        engine, 0,
        [engine, name = std::string(ability), generation, &evicted](const std::shared_ptr<mde::SyncCommandState>& state) {
            const auto it = engine->loaded.find(name);
            if (it != engine->loaded.end() && it->second.generation == generation) {
                if (engine->js.evict_module != nullptr) {
                    engine->js.evict_module(engine->js.ctx, name.c_str());
                }
                engine->loaded.erase(it);
                engine->publish_loaded();
                evicted = true;
            }
            state->complete(MDE_OK, "");
        },
        nullptr, nullptr);
    return status == MDE_OK && evicted;
}

mde_status_t mde::engine_invoke_async(mde_engine* engine, const char* request_json, size_t request_len,
                                      mde_call_emit_fn on_event, void* user_data, bool pump_events,
                                      mde_buffer_t* out_call_id) {
    if (engine == nullptr || out_call_id == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    reset_out(out_call_id);
    mde::CallRequest req;
    const mde_status_t parsed = mde::parse_call_request(request_json, request_len, req);
    if (parsed != MDE_OK) {
        return parsed;
    }
    if (req.call_id.empty()) {
        req.call_id = engine->auto_call_id();
    }
    if (!engine->runtime_bound.load(std::memory_order_acquire)) {
        engine->record_fallback(MDE_ERR_NOT_READY, "no_js_runtime_bound");
        return MDE_ERR_NOT_READY;
    }
    if (!engine->mbox->post([engine, req, on_event, user_data, pump_events] {
            engine->actor_invoke(req, on_event, user_data, nullptr, pump_events, engine->default_timeout_ms);
        })) {
        return MDE_ERR_ENGINE_STOPPED;
    }
    mde::write_buffer(req.call_id, out_call_id);
    return MDE_OK;
}
