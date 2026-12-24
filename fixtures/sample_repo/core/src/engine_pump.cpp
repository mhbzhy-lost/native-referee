// Core Duplex Pump (Phase 2B): the single place where the Actor thread and a host that cannot reply inline
// exchange work. Async call events, reverse host calls, catalog fetches and ability script loads are queued
// behind one mutex and two bounded FIFO queues; the Actor waits on a heap-allocated PumpRequest for a
// synchronous reply, and pump_shutdown() fails every waiter before the engine is joined, so destroy never
// deadlocks on a reply that will never come. Lock order: EnginePump::mu -> PumpRequest::mu, never the reverse.
#include "engine_internal.hpp"

#include <algorithm>
#include <chrono>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using mde::EnginePump;
using mde::PumpMessage;
using mde::PumpRequest;
using mini_json::Value;

bool is_host_kind(mde_pump_message_kind_t kind) {
    return kind == MDE_PUMP_HOST_SYNC || kind == MDE_PUMP_HOST_ASYNC;
}

// CALL_EVENT follows the host channel: the host is the consumer of call events.
bool belongs_to_host_channel(mde_pump_message_kind_t kind) {
    return kind == MDE_PUMP_CALL_EVENT || is_host_kind(kind);
}

bool channel_enabled(const EnginePump& pump, mde_pump_message_kind_t kind) {
    return belongs_to_host_channel(kind) ? pump.host_enabled : pump.catalog_enabled;
}

// Event payloads are engine-produced JSON; anything unparseable is passed through as a string.
Value parse_or_string(const std::string& text) {
    Value parsed;
    std::string error;
    if (text.empty()) {
        return Value(nullptr);
    }
    return mini_json::parse(text, parsed, error) ? parsed : Value(text);
}

std::string release_envelope(mde_status_t status, const char* message) {
    Value envelope = Value::make_object();
    envelope.set("status_code", Value(int64_t{112}));
    envelope.set("type", Value(std::string("error")));
    envelope.set("error_code", Value(static_cast<int64_t>(status)));
    envelope.set("message", Value(std::string(message)));
    envelope.set("data", Value(nullptr));
    return mini_json::dump(envelope);
}

int64_t envelope_status_code(const std::string& envelope) {
    Value parsed;
    std::string error;
    if (!mini_json::parse(envelope, parsed, error) || !parsed.is_object()) {
        return -1;
    }
    const Value* code = parsed.find("status_code");
    return code != nullptr && code->is_int() ? code->as_int() : -1;
}

bool terminal_status_code(int64_t code) {
    return code < 0 || code >= 99;
}

// Spec 4.4.2 mirror of the direct-port mapper in capability_bridge.cpp (TU-local there): a negative
// status_code is out of protocol, NONE / FINISH without business data keeps original_status_code, >= 100
// keeps error_code + message, anything else is business data.
Value map_host_envelope(const Value& envelope) {
    const Value* data = envelope.find("data");
    const bool has_data = data != nullptr && !data->is_null();
    const int64_t code = envelope.find("status_code")->as_int();
    if (code < 0) {
        return mde::make_host_failure(MDE_ERR_HOST_BRIDGE, "reverse sync: host returned a negative status_code");
    }
    Value host = Value::make_object();
    if ((code == 0 || code == 99) && !has_data) {
        host.set("ok", Value(false));
        host.set("original_status_code", Value(code));
    } else if (code >= 100) {
        const Value* error_code = envelope.find("error_code");
        host.set("ok", Value(false));
        host.set("original_status_code", Value(code));
        const Value* message = envelope.find("message");
        host.set("error_code", Value(error_code != nullptr && error_code->is_int() ? error_code->as_int() : code));
        host.set("message", Value(message != nullptr && message->is_string() ? message->as_string() : std::string()));
    } else {
        host.set("ok", Value(true));
        host.set("data", has_data ? *data : Value(nullptr));
    }
    return host;
}

void* id_as_user_data(uint64_t id) {
    return reinterpret_cast<void*>(static_cast<uintptr_t>(id));
}

std::string host_payload(const char* call_id, const char* ability, const char* api, const std::string& params) {
    Value payload = Value::make_object();
    if (call_id != nullptr) {
        payload.set("call_id", Value(std::string(call_id)));
    }
    payload.set("ability", Value(std::string(ability)));
    payload.set("api", Value(std::string(api)));
    Value parsed;
    std::string error;
    payload.set("params", mini_json::parse(params, parsed, error) ? parsed : Value::make_object());
    return mini_json::dump(payload);
}

// Queues one message. Requests wait at most the engine default timeout for room (bounded backpressure) and
// answer MDE_ERR_TIMEOUT when the host never polls; call events never block the Actor -- a full event queue
// drops its oldest event instead (documented in the C header). Assigns message->req_id for requests.
mde_status_t publish(mde_engine* engine, PumpMessage* message) {
    const std::shared_ptr<EnginePump>& pump = engine->pump;
    std::unique_lock<std::mutex> lock(pump->mu);
    if (pump->stopped) {
        return MDE_ERR_ENGINE_STOPPED;
    }
    if (!channel_enabled(*pump, message->kind)) {
        return MDE_ERR_NOT_READY;
    }
    if (message->kind == MDE_PUMP_CALL_EVENT) {
        while (pump->events.size() >= EnginePump::kCapacity) {
            // Evict observability messages first, then the oldest NAMED event: a queued RESULT / ERROR is
            // the only copy of a call's outcome and is dropped only when nothing else is left.
            auto victim = std::find_if(pump->events.begin(), pump->events.end(),
                                       [](const PumpMessage& m) { return m.kind == MDE_PUMP_OBSERVABILITY; });
            if (victim == pump->events.end()) {
                victim = std::find_if(pump->events.begin(), pump->events.end(),
                                      [](const PumpMessage& m) { return !m.terminal; });
            }
            if (victim == pump->events.end()) {
                victim = pump->events.begin();
            }
            pump->events.erase(victim);
        }
    } else {
        const auto deadline = Clock::now() + std::chrono::milliseconds(engine->default_timeout_ms);
        const auto room = [&] {
            return pump->stopped || !channel_enabled(*pump, message->kind) ||
                   pump->requests.size() < EnginePump::kCapacity;
        };
        if (!pump->space.wait_until(lock, deadline, room)) {
            return MDE_ERR_TIMEOUT;
        }
        if (pump->stopped) {
            return MDE_ERR_ENGINE_STOPPED;
        }
        if (!channel_enabled(*pump, message->kind)) {
            return MDE_ERR_NOT_READY;
        }
        if (pump->next_req_id == 0) {
            pump->next_req_id = 1; /* ids are never 0: 0 means "no request" in the C API */
        }
        message->req_id = pump->next_req_id++;
        message->request->req_id = message->req_id;
        pump->pending[message->req_id] = message->request;
    }
    if (message->kind == MDE_PUMP_CALL_EVENT) {
        pump->events.push_back(std::move(*message));
    } else {
        pump->requests.push_back(std::move(*message));
    }
    pump->cv.notify_all();
    return MDE_OK;
}

// Removes the queued (not yet polled) message of req_id so a dead request is never handed to the host.
void erase_queued(EnginePump& pump, uint64_t req_id) {   // pump.mu held
    auto& queue = pump.requests;
    const size_t before = queue.size();
    queue.erase(std::remove_if(queue.begin(), queue.end(),
                               [req_id](const PumpMessage& m) { return m.req_id == req_id; }),
                queue.end());
    if (queue.size() != before) {
        pump.space.notify_all();   // room again: a producer blocked on backpressure may proceed
    }
}

enum class Take { kKeep, kRemove };

// Looks req_id up. kRemove also drops the pending entry and the queued message, so a second reply to a
// one-shot request (or a reply to a cancelled / timed-out one) answers MDE_ERR_NOT_FOUND.
std::shared_ptr<PumpRequest> find_pending(mde_engine* engine, uint64_t req_id, Take take) {
    std::lock_guard<std::mutex> lock(engine->pump->mu);
    const auto it = engine->pump->pending.find(req_id);
    if (it == engine->pump->pending.end()) {
        return nullptr;
    }
    std::shared_ptr<PumpRequest> request = it->second;
    if (take == Take::kRemove) {
        engine->pump->pending.erase(it);
        erase_queued(*engine->pump, req_id);
    }
    return request;
}

void fail_request(const std::shared_ptr<PumpRequest>& request, mde_status_t reason) {
    std::lock_guard<std::mutex> lock(request->mu);
    if (!request->done) {
        request->stopped = true;
        request->status = reason;
    }
    request->cv.notify_all();
}

// Blocks the Actor until the host replies, the request is cancelled or the pump shuts down -- never longer
// than the engine default timeout. MDE_OK: *out_status / *out_reply hold the reply; otherwise the reason.
mde_status_t wait_reply(mde_engine* engine, const std::shared_ptr<PumpRequest>& request, mde_status_t* out_status,
                        std::string* out_reply) {
    std::unique_lock<std::mutex> lock(request->mu);
    const auto deadline = Clock::now() + std::chrono::milliseconds(engine->default_timeout_ms);
    if (!request->cv.wait_until(lock, deadline, [&] { return request->done || request->stopped; })) {
        lock.unlock(); /* lock order is EnginePump::mu -> PumpRequest::mu */
        std::lock_guard<std::mutex> pump_lock(engine->pump->mu);
        engine->pump->pending.erase(request->req_id);
        erase_queued(*engine->pump, request->req_id);
        return MDE_ERR_TIMEOUT;
    }
    if (!request->done) {
        return request->status; /* cancelled / engine stopping */
    }
    *out_status = request->status;
    *out_reply = request->reply;
    return MDE_OK;
}

}  // namespace

namespace mde {

bool pump_host_enabled(mde_engine* engine) {
    std::lock_guard<std::mutex> lock(engine->pump->mu);
    return engine->pump->host_enabled && !engine->pump->stopped;
}

bool pump_catalog_enabled(mde_engine* engine) {
    std::lock_guard<std::mutex> lock(engine->pump->mu);
    return engine->pump->catalog_enabled && !engine->pump->stopped;
}

void pump_publish_call_event(mde_engine* engine, const std::string& call_id, mde_event_kind_t kind,
                             const std::string& event_name, const std::string& payload_json, mde_status_t status) {
    const char* kind_name = kind == MDE_EVENT_NAMED ? "named" : kind == MDE_EVENT_RESULT ? "result" : "error";
    Value payload = Value::make_object();
    payload.set("call_id", Value(call_id));
    payload.set("kind", Value(std::string(kind_name)));
    payload.set("event", Value(event_name));
    payload.set("data", parse_or_string(payload_json));
    payload.set("status", Value(static_cast<int64_t>(status)));
    PumpMessage message;
    message.kind = MDE_PUMP_CALL_EVENT;
    message.terminal = kind != MDE_EVENT_NAMED;
    message.payload_json = mini_json::dump(payload);
    (void)publish(engine, &message);   // dropped when the host channel is off: nothing else to do
}

void pump_publish_observability(mde_engine* engine, std::string payload_json) {
    const std::shared_ptr<EnginePump>& pump = engine->pump;
    std::lock_guard<std::mutex> lock(pump->mu);
    if (pump->stopped || !pump->observability_enabled) {
        return;
    }
    if (pump->events.size() >= EnginePump::kCapacity) {
        auto victim = std::find_if(pump->events.begin(), pump->events.end(),
                                   [](const PumpMessage& m) { return m.kind == MDE_PUMP_OBSERVABILITY; });
        if (victim == pump->events.end()) {
            return;  // never displace MDE_PUMP_CALL_EVENT records
        }
        pump->events.erase(victim);
    }
    PumpMessage message;
    message.kind = MDE_PUMP_OBSERVABILITY;
    message.req_id = 0;
    message.payload_json = std::move(payload_json);
    pump->events.push_back(std::move(message));
    pump->cv.notify_all();
}

mini_json::Value pump_reverse_sync(mde_engine* engine, const char* ability, const char* api,
                                   const char* params_json, size_t params_len) {
    const std::shared_ptr<PumpRequest> request = std::make_shared<PumpRequest>();
    request->kind = MDE_PUMP_HOST_SYNC;
    PumpMessage message;
    message.kind = MDE_PUMP_HOST_SYNC;
    message.request = request;
    message.payload_json = host_payload(nullptr, ability, api, sanitize_params(params_json, params_len));
    const mde_status_t published = publish(engine, &message);
    if (published != MDE_OK) {
        return make_host_failure(published, "reverse sync: pump refused the request");
    }
    mde_status_t reply_status = MDE_ERR_INTERNAL;
    std::string reply;
    const mde_status_t waited = wait_reply(engine, request, &reply_status, &reply);
    if (waited != MDE_OK) {
        return make_host_failure(waited, waited == MDE_ERR_TIMEOUT ? "reverse sync: pump reply timed out"
                                                                   : "reverse sync: pump request aborted");
    }
    if (reply_status != MDE_OK) {
        return make_host_failure(MDE_ERR_HOST_BRIDGE, "reverse sync: host invoke_sync failed");
    }
    Value parsed;
    std::string parse_error;
    if (!mini_json::parse(reply, parsed, parse_error) || !parsed.is_object()) {
        return make_host_failure(MDE_ERR_HOST_BRIDGE, "reverse sync: host invoke_sync failed");
    }
    return map_host_envelope(parsed);
}

mde_status_t pump_reverse_async(mde_engine* engine, const std::shared_ptr<ReverseTicket>& ticket, const char* ability,
                                const char* api, const char* params_json, size_t params_len) {
    const std::shared_ptr<PumpRequest> request = std::make_shared<PumpRequest>();
    request->kind = MDE_PUMP_HOST_ASYNC;
    request->ticket_id = ticket->id;
    PumpMessage message;
    message.kind = MDE_PUMP_HOST_ASYNC;
    message.request = request;
    message.payload_json =
        host_payload(ticket->call_id.c_str(), ability, api, sanitize_params(params_json, params_len));
    return publish(engine, &message);
}

mde_status_t pump_load_artifact(mde_engine* engine, const std::string& url, const std::string& md5,
                                std::string* script, std::string* error) {
    const std::shared_ptr<PumpRequest> request = std::make_shared<PumpRequest>();
    request->kind = MDE_PUMP_ARTIFACT_LOAD;
    PumpMessage message;
    message.kind = MDE_PUMP_ARTIFACT_LOAD;
    message.request = request;
    Value payload = Value::make_object();
    payload.set("url", Value(url));
    payload.set("md5", Value(md5));
    message.payload_json = mini_json::dump(payload);
    const mde_status_t published = publish(engine, &message);
    if (published != MDE_OK) {
        *error = std::string("load_artifact via pump refused: ") + status_message(published);
        return published;
    }
    mde_status_t reply_status = MDE_ERR_INTERNAL;
    std::string reply;
    const mde_status_t waited = wait_reply(engine, request, &reply_status, &reply);
    if (waited != MDE_OK) {
        *error = std::string("load_artifact via pump failed: ") + status_message(waited);
        return waited;
    }
    if (reply_status != MDE_OK) {
        *error = std::string("load_artifact failed: ") + status_message(reply_status);
        return reply_status;
    }
    if (reply.empty()) {
        *error = "load_artifact delivered an empty script";
        return MDE_ERR_NOT_READY;
    }
    *script = reply;
    error->clear();
    return MDE_OK;
}

uint64_t pump_fetch_catalog(mde_engine* engine, const std::shared_ptr<FetchTicket>& ticket) {
    const std::shared_ptr<PumpRequest> request = std::make_shared<PumpRequest>();
    request->kind = MDE_PUMP_CATALOG_FETCH;
    request->ticket_id = ticket->id;
    PumpMessage message;
    message.kind = MDE_PUMP_CATALOG_FETCH;
    message.request = request;
    message.payload_json = "{}";
    return publish(engine, &message) == MDE_OK ? message.req_id : 0;
}

void pump_cancel_request(mde_engine* engine, uint64_t req_id) {
    const std::shared_ptr<PumpRequest> request = find_pending(engine, req_id, Take::kRemove);
    if (request == nullptr) {
        return;
    }
    fail_request(request, MDE_ERR_CANCELLED);
}

void pump_forget_reverse(mde_engine* engine, uint64_t reverse_id) {
    std::lock_guard<std::mutex> lock(engine->pump->mu);
    for (auto it = engine->pump->pending.begin(); it != engine->pump->pending.end();) {
        if (it->second->kind == MDE_PUMP_HOST_ASYNC && it->second->ticket_id == reverse_id) {
            it = engine->pump->pending.erase(it);
        } else {
            ++it;
        }
    }
    auto& queue = engine->pump->requests;
    const size_t before = queue.size();
    queue.erase(std::remove_if(queue.begin(), queue.end(),
                               [&](const PumpMessage& m) {
                                   return m.kind == MDE_PUMP_HOST_ASYNC && m.request != nullptr &&
                                          m.request->ticket_id == reverse_id;
                               }),
                queue.end());
    if (queue.size() != before) {
        engine->pump->space.notify_all();   // room again: a producer blocked on backpressure may proceed
    }
}

void pump_shutdown(mde_engine* engine) {
    const std::shared_ptr<EnginePump>& pump = engine->pump;
    std::vector<std::shared_ptr<PumpRequest>> waiters;
    {
        std::lock_guard<std::mutex> lock(pump->mu);
        if (pump->stopped) {
            return;
        }
        pump->stopped = true;
        pump->observability_enabled = false;
        pump->observability_enabled_fast.store(false, std::memory_order_release);
        for (auto& entry : pump->pending) {
            waiters.push_back(entry.second);
        }
        pump->pending.clear();
        pump->requests.clear();
        pump->events.clear();
    }
    for (const auto& waiter : waiters) {
        fail_request(waiter, MDE_ERR_ENGINE_STOPPED);
    }
    pump->cv.notify_all();
    pump->space.notify_all();
}

}  // namespace mde

mde_status_t mde_engine_handle_pump_enable(uint64_t handle, int32_t enable_host, int32_t enable_catalog) {    MDE_GUARD_BEGIN(mde_status_t)

    mde::HandleRef ref(handle);
    mde_engine* engine = ref.get();
    if (engine == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    if (mde::current_actor_engine() == engine) {
        return MDE_ERR_REENTRANT;
    }
    const std::shared_ptr<EnginePump>& pump = engine->pump;
    std::vector<std::shared_ptr<PumpRequest>> aborted;   // HOST_SYNC / ARTIFACT_LOAD waiters to fail
    std::vector<uint64_t> reverse_ids;                   // HOST_ASYNC callbacks to fail
    std::vector<uint64_t> fetch_ids;                     // CATALOG_FETCH tickets to fail
    {
        std::lock_guard<std::mutex> lock(pump->mu);
        if (pump->stopped) {
            return MDE_ERR_ENGINE_STOPPED;
        }
        const bool host = enable_host != 0;
        const bool catalog = enable_catalog != 0;
        const auto disable = [&](bool host_channel) {
            for (auto it = pump->pending.begin(); it != pump->pending.end();) {
                const std::shared_ptr<PumpRequest>& request = it->second;
                if (belongs_to_host_channel(request->kind) != host_channel) {
                    ++it;
                    continue;
                }
                if (request->kind == MDE_PUMP_HOST_ASYNC) {
                    reverse_ids.push_back(request->ticket_id);
                } else if (request->kind == MDE_PUMP_CATALOG_FETCH) {
                    fetch_ids.push_back(request->ticket_id);
                } else {
                    aborted.push_back(request);
                }
                it = pump->pending.erase(it);
            }
            pump->requests.erase(std::remove_if(pump->requests.begin(), pump->requests.end(),
                                                [&](const PumpMessage& m) {
                                                    return belongs_to_host_channel(m.kind) == host_channel;
                                                }),
                                 pump->requests.end());
            if (host_channel) {
                pump->events.erase(std::remove_if(pump->events.begin(), pump->events.end(),
                                                  [](const PumpMessage& m) { return m.kind == MDE_PUMP_CALL_EVENT; }),
                                   pump->events.end());
            }
        };
        if (pump->host_enabled && !host) {
            disable(true);
        }
        if (pump->catalog_enabled && !catalog) {
            disable(false);
        }
        pump->host_enabled = host;
        pump->catalog_enabled = catalog;
    }
    /* Outside the pump lock: wake waiters and fail callbacks / tickets through their registries. */
    for (const auto& request : aborted) {
        fail_request(request, MDE_ERR_CANCELLED);
    }
    if (!reverse_ids.empty()) {
        const std::string envelope = release_envelope(MDE_ERR_CANCELLED, "reverse async: host pump channel disabled");
        for (const uint64_t id : reverse_ids) {
            mde::reverse_reply_trampoline(envelope.data(), envelope.size(), id_as_user_data(id));
        }
    }
    if (!fetch_ids.empty()) {
        for (const uint64_t id : fetch_ids) {
            mde::fetch_done_trampoline(MDE_SYNC_DOWNLOAD_FAILED, MDE_ERR_CANCELLED, nullptr, 0, id_as_user_data(id));
        }
    }
    pump->space.notify_all();
    pump->cv.notify_all();
    return MDE_OK;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_handle_pump_enable_observability(uint64_t handle, int32_t enable) {    MDE_GUARD_BEGIN(mde_status_t)

    mde::HandleRef ref(handle);
    mde_engine* engine = ref.get();
    if (engine == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    const std::shared_ptr<EnginePump>& pump = engine->pump;
    const bool enabled = enable != 0;
    {
        std::lock_guard<std::mutex> lock(pump->mu);
        if (pump->stopped) {
            return MDE_ERR_ENGINE_STOPPED;
        }
        if (pump->observability_enabled && !enabled) {
            pump->events.erase(std::remove_if(pump->events.begin(), pump->events.end(),
                                              [](const PumpMessage& m) { return m.kind == MDE_PUMP_OBSERVABILITY; }),
                               pump->events.end());
        }
        pump->observability_enabled = enabled;
        pump->observability_enabled_fast.store(enabled, std::memory_order_release);
    }
    pump->cv.notify_all();
    return MDE_OK;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_handle_pump_poll(uint64_t handle, uint32_t timeout_ms, mde_pump_message_kind_t* out_kind,
                                         uint64_t* out_req_id, mde_buffer_t* out_payload_json) {    MDE_GUARD_BEGIN(mde_status_t)

    if (out_kind == nullptr || out_req_id == nullptr || out_payload_json == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    *out_kind = MDE_PUMP_NONE;
    *out_req_id = 0;
    out_payload_json->data = nullptr;
    out_payload_json->len = 0;
    mde::HandleRef ref(handle);
    mde_engine* engine = ref.get();
    if (engine == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    if (mde::current_actor_engine() == engine) {
        return MDE_ERR_REENTRANT;
    }
    const std::shared_ptr<EnginePump>& pump = engine->pump;
    PumpMessage message;
    {
        std::unique_lock<std::mutex> lock(pump->mu);
        if (pump->stopped && pump->shutdown_delivered) {
            return MDE_ERR_ENGINE_STOPPED;
        }
        const auto ready = [&] { return pump->stopped || !pump->requests.empty() || !pump->events.empty(); };
        const bool available = timeout_ms == 0 ? ready()
                                               : pump->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), ready);
        if (!available) {
            return MDE_OK; /* idle: MDE_PUMP_NONE */
        }
        // Round-robin between the two queues so neither a steady stream of call events nor a burst of host
        // requests starves the other (requests go first when contention starts).
        const bool take_event = !pump->events.empty() && (pump->requests.empty() || pump->prefer_events);
        if (!take_event && !pump->requests.empty()) {
            message = std::move(pump->requests.front());
            pump->requests.pop_front();
            pump->space.notify_all();
            pump->prefer_events = true;
        } else if (take_event) {
            message = std::move(pump->events.front());
            pump->events.pop_front();
            pump->prefer_events = false;
        } else {
            pump->shutdown_delivered = true;
            message.kind = MDE_PUMP_SHUTDOWN;
            message.payload_json = "{}";
        }
    }
    *out_kind = message.kind;
    *out_req_id = message.req_id;
    return mde::write_buffer(message.payload_json, out_payload_json);
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_handle_pump_reply_host(uint64_t handle, uint64_t req_id, mde_status_t status,
                                                const char* envelope_json, size_t envelope_len) {    MDE_GUARD_BEGIN(mde_status_t)

    if (req_id == 0 || (envelope_json == nullptr && envelope_len > 0)) {
        return MDE_ERR_INVALID_ARG;
    }
    mde::HandleRef ref(handle);
    mde_engine* engine = ref.get();
    if (engine == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    // Claim the id under the pump lock (F-6d702f6b83ec): a one-shot HOST_SYNC and a terminal HOST_ASYNC reply
    // are consumed here, so two concurrent replies to the same request cannot both land -- the second one
    // finds nothing and answers MDE_ERR_NOT_FOUND instead of returning MDE_OK again or overwriting the reply.
    // A streaming HOST_ASYNC stays addressable across its intermediate chunks (F-b385953af826): a concurrent
    // poll / cancel never observes a transient NOT_FOUND and a cancel can never be undone by a re-insert.
    std::shared_ptr<PumpRequest> request;
    {
        std::lock_guard<std::mutex> lock(engine->pump->mu);
        const auto it = engine->pump->pending.find(req_id);
        if (it == engine->pump->pending.end()) {
            return MDE_ERR_NOT_FOUND; /* late, duplicate, cancelled or timed out */
        }
        request = it->second;
        if (!is_host_kind(request->kind)) {
            return MDE_ERR_NOT_FOUND;
        }
        const bool terminal_async =
            status != MDE_OK ||
            terminal_status_code(envelope_status_code(std::string(envelope_json != nullptr ? envelope_json : "",
                                                                      envelope_len)));
        if (request->kind == MDE_PUMP_HOST_SYNC || terminal_async) {
            engine->pump->pending.erase(it);
            erase_queued(*engine->pump, req_id);
        }
    }
    if (request->kind == MDE_PUMP_HOST_SYNC) {
        mde_status_t reply_status = status;
        std::string reply;
        Value parsed;
        std::string parse_error;
        const Value* code = nullptr;
        if (status == MDE_OK &&
            (envelope_json == nullptr || !mini_json::parse(envelope_json, envelope_len, parsed, parse_error) ||
             !parsed.is_object() || (code = parsed.find("status_code")) == nullptr || !code->is_int() ||
             code->as_int() < 0)) {
            reply_status = MDE_ERR_HOST_BRIDGE; /* out-of-protocol envelope: the direct port path fails alike */
        } else if (status == MDE_OK) {
            reply.assign(envelope_json, envelope_len);
        }
        {
            std::lock_guard<std::mutex> lock(request->mu);
            if (request->done) { /* claimed by a reply that raced us before the request left `pending` */
                return MDE_ERR_NOT_FOUND;
            }
            request->status = reply_status;
            request->reply = reply;
            request->done = true;
            request->cv.notify_all();
        }
        return MDE_OK;
    }
    const std::string envelope = status != MDE_OK
                                     ? release_envelope(status, "reverse async: host invoke_async failed via pump")
                                     : std::string(envelope_json != nullptr ? envelope_json : "", envelope_len);
    /* the terminal entry was consumed above: later chunks answer MDE_ERR_NOT_FOUND */
    mde::reverse_reply_trampoline(envelope.data(), envelope.size(), id_as_user_data(request->ticket_id));
    return MDE_OK;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_handle_pump_reply_catalog(uint64_t handle, uint64_t req_id, mde_sync_outcome_t outcome,
                                                  int32_t fallback_code, const char* catalog_json,
                                                  size_t catalog_len) {    MDE_GUARD_BEGIN(mde_status_t)

    const bool known_outcome = outcome == MDE_SYNC_OK || outcome == MDE_SYNC_NO_DELIVERY ||
                               outcome == MDE_SYNC_NOT_READY || outcome == MDE_SYNC_DOWNLOAD_FAILED;
    if (req_id == 0 || !known_outcome || (catalog_json == nullptr && catalog_len > 0)) {
        return MDE_ERR_INVALID_ARG;
    }
    mde::HandleRef ref(handle);
    mde_engine* engine = ref.get();
    if (engine == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    const std::shared_ptr<PumpRequest> request = find_pending(engine, req_id, Take::kRemove);
    if (request == nullptr || request->kind != MDE_PUMP_CATALOG_FETCH) {
        return MDE_ERR_NOT_FOUND;
    }
    mde::fetch_done_trampoline(outcome, fallback_code, catalog_json, catalog_len, id_as_user_data(request->ticket_id));
    return MDE_OK;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_handle_pump_reply_artifact(uint64_t handle, uint64_t req_id, mde_status_t status,
                                                   const char* script, size_t script_len) {    MDE_GUARD_BEGIN(mde_status_t)

    if (req_id == 0 || (script == nullptr && script_len > 0)) {
        return MDE_ERR_INVALID_ARG;
    }
    mde::HandleRef ref(handle);
    mde_engine* engine = ref.get();
    if (engine == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    const std::shared_ptr<PumpRequest> request = find_pending(engine, req_id, Take::kRemove);
    if (request == nullptr || request->kind != MDE_PUMP_ARTIFACT_LOAD) {
        return MDE_ERR_NOT_FOUND;
    }
    std::lock_guard<std::mutex> lock(request->mu);
    request->status = status;
    if (status == MDE_OK && script != nullptr) {
        request->reply.assign(script, script_len);
    }
    request->done = true;
    request->cv.notify_all();
    return MDE_OK;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}
