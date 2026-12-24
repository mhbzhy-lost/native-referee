// Bidirectional capability bridge (Spec §4.3–§4.4): request parsing, reserved-key filtering, explicit /
// generic-onEvent routing, exactly-once terminal settlement through the Actor's in-flight call table, and
// the reverse JS -> host bridge whose async callbacks are TicketRegistry tickets (zero UAF, zero leak).
#include "engine_internal.hpp"

#include <algorithm>
#include <cstring>

namespace mde {

std::string str_or_empty(const mini_json::Value* value) {
    return (value != nullptr && value->is_string()) ? value->as_string() : std::string();
}

// Actor-thread sink handed to the JS runtime as `emit`; user_data carries the ActiveCall ticket id.
void bridge_emit(const char* call_id, mde_event_kind_t kind, const char* event_name, const char* payload_json,
                 size_t payload_len, mde_status_t status, void* user_data) {
    (void)call_id;
    std::shared_ptr<ActiveCall> call = call_tokens().lock(reinterpret_cast<uintptr_t>(user_data));
    if (call == nullptr || call->settled) {
        return; /* late / duplicate emission after terminal settlement */
    }
    const std::string payload = payload_json != nullptr ? std::string(payload_json, payload_len) : std::string();
    if (kind == MDE_EVENT_NAMED) {
        const std::string name = event_name != nullptr ? event_name : "";
        if (is_reserved_event(name)) {
            return;
        }
        std::string parse_error;
        mini_json::Value data(nullptr);
        if (!payload.empty() && !mini_json::parse(payload, data, parse_error)) {
            data = mini_json::Value(nullptr);
        }
        if (data.is_null()) {
            data = mini_json::Value::make_object(); /* missing / null payload normalizes to {} */
        }
        const bool explicit_channel =
            std::find(call->explicit_events.begin(), call->explicit_events.end(), name) != call->explicit_events.end();
        mini_json::Value item = mini_json::Value::make_object();
        if (explicit_channel) {
            item.set("name", mini_json::Value(name));
            item.set("data", data);
        } else {
            mini_json::Value generic = mini_json::Value::make_object();
            generic.set("event", mini_json::Value(name));
            generic.set("data", data);
            item.set("name", mini_json::Value(std::string("onEvent")));
            item.set("data", generic);
        }
        call->named_events.push_back(item);
        const std::string out_name = str_or_empty(item.find("name"));
        const std::string out_payload = mini_json::dump(*item.find("data"));
        if (call->on_event != nullptr) {
            mde_engine* owner = current_actor_engine();
            if (owner == nullptr || !owner->callbacks_muted.load(std::memory_order_acquire)) {
                try {
                    call->on_event(call->call_id.c_str(), MDE_EVENT_NAMED, out_name.c_str(), out_payload.data(),
                                   out_payload.size(), MDE_OK, call->user_data);
                } catch (...) {
                }
            }
        } else if (call->pump_events) {
            if (mde_engine* owner = current_actor_engine()) {
                pump_publish_call_event(owner, call->call_id, MDE_EVENT_NAMED, out_name, out_payload, MDE_OK);
            }
        }
        return;
    }
    mde_engine* owner = current_actor_engine();
    if (owner != nullptr) {
        owner->settle(call, kind, payload, status);
    }
}

// Host-side failure object {"ok":false,"code","message"}; declared here so the protocol mapper below rejects
// out-of-protocol envelopes exactly the way the bridge itself does.
mini_json::Value make_host_failure(mde_status_t status, const std::string& message);

namespace {

bool non_empty(const char* text) {
    return text != nullptr && *text != '\0';
}

// Host-style error reply (status_code >= 100) synthesized by the engine; the VM maps it to MDE_EVENT_ERROR.
std::string reverse_error_envelope(mde_status_t status, const char* message) {
    mini_json::Value envelope = mini_json::Value::make_object();
    envelope.set("status_code", mini_json::Value(int64_t(112)));
    envelope.set("type", mini_json::Value(std::string("error")));
    envelope.set("error_code", mini_json::Value(static_cast<int64_t>(status)));
    envelope.set("message", mini_json::Value(message));
    envelope.set("data", mini_json::Value(nullptr));
    return mini_json::dump(envelope);
}

// Spec §4.4.2: NONE / FINISH without business data is a failure preserving original_status_code;
// >= 100 preserves error_code + message; otherwise the business data is returned. A negative status_code is
// outside the protocol and is a HOST_BRIDGE failure (Phase 2A-Fix #2) -- never business data.
mini_json::Value map_sync_host_envelope(const mini_json::Value& envelope) {
    const mini_json::Value* data = envelope.find("data");
    const bool has_data = data != nullptr && !data->is_null();
    const int64_t code = envelope.find("status_code")->as_int();
    mini_json::Value host = mini_json::Value::make_object();
    if (code < 0) {
        return make_host_failure(MDE_ERR_HOST_BRIDGE, "reverse sync: host returned a negative status_code");
    } else if ((code == 0 || code == 99) && !has_data) {
        host.set("ok", mini_json::Value(false));
        host.set("original_status_code", mini_json::Value(code));
    } else if (code >= 100) {
        const mini_json::Value* error_code = envelope.find("error_code");
        host.set("ok", mini_json::Value(false));
        host.set("original_status_code", mini_json::Value(code));
        host.set("error_code", mini_json::Value((error_code != nullptr && error_code->is_int()) ? error_code->as_int()
                                                                                            : code));
        host.set("message", mini_json::Value(str_or_empty(envelope.find("message"))));
    } else {
        host.set("ok", mini_json::Value(true));
        host.set("data", has_data ? *data : mini_json::Value(nullptr));
    }
    return host;
}

}  // namespace

const char* const kReservedEvents[] = {"then", "catch", "finally", "__proto__", "constructor",
                                       "prototype", "toJSON", "emit", "defer"};

bool is_reserved_event(const std::string& name) {
    for (const char* reserved : kReservedEvents) {
        if (name == reserved) {
            return true;
        }
    }
    return false;
}

std::string sanitize_params(const char* params_json, size_t params_len) {
    mini_json::Value params;
    std::string error;
    if (params_json != nullptr && mini_json::parse(params_json, params_len, params, error) && params.is_object()) {
        return std::string(params_json, params_len);
    }
    return "{}";
}

mde_status_t parse_call_request(const char* json, size_t len, CallRequest& out) {
    out = CallRequest{};
    if (json == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    mini_json::Value request;
    std::string error;
    if (len == 0 || !mini_json::parse(json, len, request, error) || !request.is_object()) {
        return MDE_ERR_MALFORMED_JSON;
    }
    out.call_id = str_or_empty(request.find("call_id"));
    out.ability = str_or_empty(request.find("ability"));
    out.api = str_or_empty(request.find("api"));
    if (out.ability.empty() || out.api.empty()) {
        return MDE_ERR_INVALID_ARG;
    }
    const mini_json::Value* params = request.find("params");
    out.params_json = (params != nullptr && params->is_object()) ? mini_json::dump(*params) : "{}";
    if (const mini_json::Value* events = request.find("events"); events != nullptr && events->is_array()) {
        for (const mini_json::Value& event : events->as_array()) {
            if (event.is_string() && !is_reserved_event(event.as_string())) {
                out.explicit_events.push_back(event.as_string());
            }
        }
    }
    return MDE_OK;
}

const char* status_message(mde_status_t status) {
    switch (status) {
        case MDE_OK: return "ok";
        case MDE_ERR_INVALID_ARG: return "invalid argument";
        case MDE_ERR_MALFORMED_JSON: return "malformed JSON";
        case MDE_ERR_INTERNAL: return "internal error";
        case MDE_ERR_NOT_READY: return "engine not ready";
        case MDE_ERR_NOT_FOUND: return "not found";
        case MDE_ERR_TIMEOUT: return "timed out";
        case MDE_ERR_REENTRANT: return "reentrant call from actor thread rejected";
        case MDE_ERR_CANCELLED: return "call cancelled";
        case MDE_ERR_SUPERSEDED: return "superseded by a call with the same id";
        case MDE_ERR_JS_EXCEPTION: return "JS exception";
        case MDE_ERR_ENGINE_STOPPED: return "engine stopped";
        case MDE_ERR_HOST_BRIDGE: return "host bridge failure";
    }
    return "unknown status";
}

mini_json::Value make_error(mde_status_t status, const std::string& message, mini_json::Value detail) {
    mini_json::Value error = mini_json::Value::make_object();
    error.set("code", mini_json::Value(static_cast<int64_t>(status)));
    error.set("message", mini_json::Value(message));
    error.set("detail", detail);
    return error;
}

std::string sync_ok_envelope(const std::string& call_id, const std::string& data_json,
                             const std::vector<mini_json::Value>& named_events) {
    mini_json::Value envelope = mini_json::Value::make_object();
    envelope.set("ok", mini_json::Value(true));
    envelope.set("code", mini_json::Value(int64_t(0)));
    envelope.set("call_id", mini_json::Value(call_id));
    mini_json::Value data(nullptr);
    std::string parse_error;
    mini_json::parse(data_json, data, parse_error);
    envelope.set("data", data);
    mini_json::Value events = mini_json::Value::make_array();
    for (const mini_json::Value& item : named_events) {
        events.as_array().push_back(item);
    }
    envelope.set("events", events);
    return mini_json::dump(envelope);
}

std::string sync_error_envelope(const std::string& call_id, mde_status_t status, const std::string& error_json) {
    mini_json::Value error;
    std::string parse_error;
    if (!mini_json::parse(error_json, error, parse_error) || !error.is_object()) {
        error = make_error(status, error_json.empty() ? status_message(status) : error_json, mini_json::Value(nullptr));
    }
    mini_json::Value envelope = mini_json::Value::make_object();
    envelope.set("ok", mini_json::Value(false));
    envelope.set("code", mini_json::Value(static_cast<int64_t>(status)));
    envelope.set("call_id", mini_json::Value(call_id));
    envelope.set("error", error);
    return mini_json::dump(envelope);
}

// Host-side failure object: {"ok":false,"code","message"} (envelope-shaped so the runtime can wrap it as-is).
mini_json::Value make_host_failure(mde_status_t status, const std::string& message) {
    mini_json::Value failure = mini_json::Value::make_object();
    failure.set("ok", mini_json::Value(false));
    failure.set("code", mini_json::Value(static_cast<int64_t>(status)));
    failure.set("message", mini_json::Value(message));
    return failure;
}

mde_status_t engine_reverse_sync(void* bridge_user_data, const char* ability, const char* api,
                                 const char* params_json, size_t params_len, mde_buffer_t* out_envelope_json) {
    auto* engine = static_cast<mde_engine*>(bridge_user_data);
    if (out_envelope_json == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    out_envelope_json->data = nullptr;
    out_envelope_json->len = 0;
    // The JS runtime wraps this object as {"host": ...}; the bridge itself stays envelope-shaped.
    mini_json::Value host;
    if (engine == nullptr || !non_empty(ability) || !non_empty(api)) {
        host = make_host_failure(MDE_ERR_INVALID_ARG, "reverse sync: ability and api must be non-empty strings");
    } else {
        if (pump_host_enabled(engine)) {
            return write_buffer(mini_json::dump(pump_reverse_sync(engine, ability, api, params_json, params_len)),
                                out_envelope_json);
        }
        mde_host_capability_port_t port{};
        {
            std::lock_guard<std::mutex> lock(engine->port_mu);
            port = engine->host_port;
        }
        mde_buffer_t envelope{};
        mini_json::Value parsed;
        std::string parse_error;
        mde_status_t status = MDE_ERR_HOST_BRIDGE;
        if (port.invoke_sync != nullptr) {
            try {
                const std::string params = sanitize_params(params_json, params_len);
                status = port.invoke_sync(port.ctx, ability, api, params.data(), params.size(), &envelope);
            } catch (...) {
                status = MDE_ERR_HOST_BRIDGE;
            }
        }
        bool usable = false;
        if (status == MDE_OK && envelope.data != nullptr &&
            mini_json::parse(std::string(envelope.data, envelope.len), parsed, parse_error) && parsed.is_object()) {
            const mini_json::Value* status_code = parsed.find("status_code");
            // map_sync_host_envelope turns a negative status_code into the HOST_BRIDGE failure itself
            usable = status_code != nullptr && status_code->is_int();
        }
        mde_buffer_free(&envelope);
        host = usable ? map_sync_host_envelope(parsed)
                      : make_host_failure(MDE_ERR_HOST_BRIDGE, "reverse sync: host invoke_sync failed");
    }
    return write_buffer(mini_json::dump(host), out_envelope_json);
}

mde_status_t engine_reverse_async(void* bridge_user_data, const char* ability, const char* api,
                                  const char* params_json, size_t params_len, mde_host_reply_fn on_reply,
                                  void* reply_user_data) {
    auto* engine = static_cast<mde_engine*>(bridge_user_data);
    if (engine == nullptr || on_reply == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    auto ticket = std::make_shared<ReverseTicket>();
    ticket->vm_on_reply = on_reply;
    ticket->reply_user_data = reply_user_data;
    ticket->generation = engine->generation;
    ticket->mbox = engine->mbox;
    ticket->engine = engine;
    ticket->call_id = engine->current_call != nullptr ? engine->current_call->call_id : std::string();
    ticket->id = reverse_registry().add(ticket);
    engine->reverse_tickets[ticket->id] = ticket;
    if (!non_empty(ability) || !non_empty(api)) {
        engine->dispatch_reverse_reply(ticket, reverse_error_envelope(MDE_ERR_INVALID_ARG,
                                                                     "reverse async: ability and api must be non-empty"));
        return MDE_OK;
    }
    mde_host_capability_port_t port{};
    {
        std::lock_guard<std::mutex> lock(engine->port_mu);
        port = engine->host_port;
    }
    mde_status_t status = MDE_ERR_HOST_BRIDGE;
    if (pump_host_enabled(engine)) {
        try {
            const std::string params = sanitize_params(params_json, params_len);
            status = pump_reverse_async(engine, ticket, ability, api, params.data(), params.size());
        } catch (...) {
            status = MDE_ERR_HOST_BRIDGE;
        }
    } else if (port.invoke_async != nullptr) {
        try {
            const std::string params = sanitize_params(params_json, params_len);
            status = port.invoke_async(port.ctx, ability, api, params.data(), params.size(), &reverse_reply_trampoline,
                                       reinterpret_cast<void*>(static_cast<uintptr_t>(ticket->id)));
        } catch (...) {
            status = MDE_ERR_HOST_BRIDGE;
        }
        if (status != MDE_OK) {
            status = MDE_ERR_HOST_BRIDGE;
        }
    }
    if (status != MDE_OK) {
        /* missing port / synchronous error / exception: synthesize error + FINISH so the callback is
         * released exactly once without any exception crossing into JS */
        engine->dispatch_reverse_reply(ticket, reverse_error_envelope(status, "reverse async: host invoke_async failed"));
    }
    return MDE_OK;
}

void reverse_reply_trampoline(const char* envelope_json, size_t envelope_len, void* user_data) {
    if (envelope_json == nullptr) {
        return;
    }
    std::shared_ptr<ReverseTicket> ticket = reverse_registry().lock(reinterpret_cast<uintptr_t>(user_data));
    if (ticket == nullptr) {
        return; /* released (cancel / supersede / reload / destroy): late reply dropped */
    }
    mde_engine* current = current_actor_engine();
    if (current == ticket->engine) {
        current->dispatch_reverse_reply(ticket, std::string(envelope_json, envelope_len));
        return;
    }
    std::weak_ptr<ReverseTicket> weak = ticket;
    ticket->mbox->post([weak, body = std::string(envelope_json, envelope_len)] {
        std::shared_ptr<ReverseTicket> live = weak.lock();
        if (live != nullptr) {
            if (mde_engine* engine = current_actor_engine()) {
                engine->dispatch_reverse_reply(live, body);
            }
        }
    });
}

void fetch_done_trampoline(mde_sync_outcome_t outcome, int32_t fallback_code, const char* catalog_json,
                           size_t catalog_len, void* user_data) {
    std::shared_ptr<FetchTicket> ticket = fetch_registry().lock(reinterpret_cast<uintptr_t>(user_data));
    if (ticket == nullptr) {
        return; /* timed out / abandoned: late on_done finds no ticket */
    }
    std::lock_guard<std::mutex> lock(ticket->mu);
    if (ticket->settled) {
        return; /* at most once effective */
    }
    ticket->settled = true;
    ticket->outcome = outcome;
    ticket->fallback = fallback_code;
    if (catalog_json != nullptr && catalog_len > 0) {
        ticket->catalog.assign(catalog_json, catalog_len);
    }
    ticket->cv.notify_all();
}

}  // namespace mde
