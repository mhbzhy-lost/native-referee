#include "mde_internal.hpp"

#include <deque>
#include <functional>
#include <mutex>
#include <unordered_map>

// Built-in deterministic in-memory test JS runtime (Spec §4.5). Module scripts are JSON declarations:
//   base    : {"kind":"base","version":"1.0.0","fail":true?}
//   ability : {"kind":"ability","ability":"demo","handlers":{"<api>":{"mode":...}}}
// Handler modes: sync_result ("$params" substitution), async_stream (events / result / duplicate_result /
// late_event, all queued as microtasks so the engine must drain them), throw (structured error),
// non_serializable (result degrades to "null"), reverse_sync / reverse_async (host bridge) and reenter_hook.
// The VM deliberately emits duplicate terminal results and late events: exactly-once filtering is the
// engine bridge's job (ActiveCallRegistry), never the VM's.

namespace mde {
namespace {

struct PendingReverse {
    std::string call_id;
    mde_call_emit_fn emit = nullptr;
    void* emit_user_data = nullptr;
    mini_json::Value received{mini_json::Value::make_array()};
};

struct TestVmState;

// Reverse-async tokens are handed to the host as opaque void*. A late reply may carry a token whose
// PendingReverse was already released, so the owner is resolved through this table instead of ever
// dereferencing the token. Entries are removed when the callback settles, resets or the VM is destroyed.
std::mutex g_token_mu;
std::unordered_map<const void*, TestVmState*> g_token_owners;

void forget_token(const void* token) {
    std::lock_guard<std::mutex> lock(g_token_mu);
    g_token_owners.erase(token);
}

void forget_all_tokens(const std::unordered_map<PendingReverse*, std::shared_ptr<PendingReverse>>& pending) {
    std::lock_guard<std::mutex> lock(g_token_mu);
    for (const auto& entry : pending) {
        g_token_owners.erase(static_cast<const void*>(entry.first));
    }
}

TestVmState* token_owner(const void* token) {
    std::lock_guard<std::mutex> lock(g_token_mu);
    auto it = g_token_owners.find(token);
    return (it == g_token_owners.end()) ? nullptr : it->second;
}

using Microtask = std::function<void()>;

struct TestVmState {
    bool base_loaded = false;
    std::unordered_map<std::string, mini_json::Value> abilities;
    mde_reverse_sync_fn host_sync = nullptr;
    mde_reverse_async_fn host_async = nullptr;
    void* bridge_user_data = nullptr;
    mutable std::mutex live_mu;
    std::deque<Microtask> microtasks;
    std::unordered_map<PendingReverse*, std::shared_ptr<PendingReverse>> pending;
    void (*reenter_fn)(void*) = nullptr;
    void* reenter_user_data = nullptr;
};

TestVmState* state(void* ctx) {
    return static_cast<TestVmState*>(ctx);
}

std::string str_of(const mini_json::Value* value) {
    return (value != nullptr && value->is_string()) ? value->as_string() : std::string();
}

mde_status_t write_error(const std::string& message, mde_buffer_t* out_error) {
    mini_json::Value error = mini_json::Value::make_object();
    error.set("message", mini_json::Value(message));
    return write_buffer(mini_json::dump(error), out_error);
}

std::string host_bridge_error(mde_status_t status, const std::string& message) {
    mini_json::Value error = mini_json::Value::make_object();
    error.set("code", mini_json::Value(static_cast<int64_t>(status)));
    error.set("message", mini_json::Value(message));
    return mini_json::dump(error);
}

// "$params" string leaves anywhere inside a result tree are replaced by the call's params object.
void substitute_params(mini_json::Value& node, const mini_json::Value& params) {
    if (node.is_string() && node.as_string() == "$params") {
        node = params;
        return;
    }
    if (node.is_array()) {
        for (auto& item : node.as_array()) {
            substitute_params(item, params);
        }
        return;
    }
    if (node.is_object()) {
        for (auto& kv : node.as_object()) {
            substitute_params(kv.second, params);
        }
    }
}

mde_status_t vm_reset_context(void* ctx) {
    TestVmState* st = state(ctx);
    st->base_loaded = false;
    st->abilities.clear();
    std::unordered_map<PendingReverse*, std::shared_ptr<PendingReverse>> dropped;
    {
        std::lock_guard<std::mutex> lock(st->live_mu);
        st->microtasks.clear();
        dropped.swap(st->pending);
    }
    forget_all_tokens(dropped);
    return MDE_OK;
}

mde_status_t vm_eval_script(void* ctx, const char* module_key, const char* script, size_t script_len,
                            mde_buffer_t* out_error) {
    (void)module_key;
    TestVmState* st = state(ctx);
    if (out_error != nullptr) {
        out_error->data = nullptr;
        out_error->len = 0;
    }
    mini_json::Value root;
    std::string err;
    const char* inner = nullptr;
    size_t inner_len = 0;
    mde::unwrap_ability_script(script, script_len, &inner, &inner_len);  // pass-through when not wrapped
    if (inner == nullptr || !mini_json::parse(inner, inner_len, root, err) || !root.is_object()) {
        write_error("test-vm: malformed module script: " + err, out_error);
        return MDE_ERR_MALFORMED_JSON;
    }
    const std::string kind = str_of(root.find("kind"));
    if (kind == "base") {
        const mini_json::Value* fail = root.find("fail");
        if (fail != nullptr && fail->is_bool() && fail->as_bool()) {
            st->base_loaded = false; /* failed base evaluation is never cached */
            write_error("test-vm: base script requested failure (\"fail\":true)", out_error);
            return MDE_ERR_JS_EXCEPTION;
        }
        st->base_loaded = true;
        return MDE_OK;
    }
    if (kind == "ability") {
        if (!st->base_loaded) {
            write_error("test-vm: ability evaluated before base", out_error);
            return MDE_ERR_NOT_READY;
        }
        const std::string ability = str_of(root.find("ability"));
        if (ability.empty()) {
            write_error("test-vm: ability script without \"ability\"", out_error);
            return MDE_ERR_MALFORMED_JSON;
        }
        st->abilities[ability] = root; /* raw string key: injection-like names never become code */
        return MDE_OK;
    }
    write_error("test-vm: unknown module kind", out_error);
    return MDE_ERR_MALFORMED_JSON;
}

mde_status_t vm_evict_module(void* ctx, const char* ability_name) {
    TestVmState* st = state(ctx);
    if (ability_name != nullptr) {
        st->abilities.erase(ability_name); /* no-op when the base was never loaded */
    }
    return MDE_OK;
}

void vm_on_reply(const char* envelope_json, size_t envelope_len, void* user_data);

void emit_to(const PendingReverse& pending, mde_event_kind_t kind, const char* event_name,
             const std::string& payload, mde_status_t status) {
    pending.emit(pending.call_id.c_str(), kind, event_name, payload.data(), payload.size(), status,
                 pending.emit_user_data);
}

void append_received(PendingReverse& pending, const std::string& type, const mini_json::Value& data) {
    mini_json::Value item = mini_json::Value::make_object();
    item.set("type", mini_json::Value(type));
    item.set("data", data);
    pending.received.as_array().push_back(item);
}

// Top-level status_code governs lifecycle only: 0 = no event, 1..98 = payload, 99 = FINISH (sole release
// signal), >= 100 = error. Nested data.status_code values are business payload and never interpreted.
void vm_on_reply(const char* envelope_json, size_t envelope_len, void* user_data) {
    auto* key = static_cast<PendingReverse*>(user_data);
    TestVmState* st = token_owner(key);
    if (st == nullptr) {
        return; /* token released by reset / destroy */
    }
    std::shared_ptr<PendingReverse> keep;
    {
        std::lock_guard<std::mutex> lock(st->live_mu);
        auto it = st->pending.find(key);
        if (it == st->pending.end()) {
            return; /* stale reply after FINISH / reset */
        }
        keep = it->second;
    }
    auto finish = [&]() {
        {
            std::lock_guard<std::mutex> lock(st->live_mu);
            st->pending.erase(key);
        }
        forget_token(key);
    };
    mini_json::Value envelope;
    std::string err;
    if (envelope_json == nullptr || !mini_json::parse(envelope_json, envelope_len, envelope, err) ||
        !envelope.is_object()) {
        finish();
        emit_to(*keep, MDE_EVENT_ERROR, "", host_bridge_error(MDE_ERR_HOST_BRIDGE, "test-vm: malformed host reply"),
                MDE_ERR_HOST_BRIDGE);
        return;
    }
    const mini_json::Value* status_code = envelope.find("status_code");
    const int64_t code = (status_code != nullptr && status_code->is_int()) ? status_code->as_int() : -1;
    const std::string type = str_of(envelope.find("type"));
    const mini_json::Value* data = envelope.find("data");
    const mini_json::Value null_data(nullptr);
    const mini_json::Value& payload = (data != nullptr) ? *data : null_data;
    if (code == 0) {
        return; /* NONE: callback stays open */
    }
    if (code < 0 || code >= 100) {
        finish();
        const mini_json::Value* error_code = envelope.find("error_code");
        mini_json::Value error = mini_json::Value::make_object();
        error.set("code", mini_json::Value((error_code != nullptr && error_code->is_int()) ? error_code->as_int()
                                                                                       : code));
        error.set("message", mini_json::Value(str_of(envelope.find("message"))));
        error.set("detail", payload);
        emit_to(*keep, MDE_EVENT_ERROR, "", mini_json::dump(error), MDE_ERR_HOST_BRIDGE);
        return;
    }
    if (!payload.is_null()) {
        append_received(*keep, type, payload);
    }
    if (code == 99) {
        finish();
        mini_json::Value result = mini_json::Value::make_object();
        result.set("received", keep->received);
        result.set("finished", mini_json::Value(true));
        emit_to(*keep, MDE_EVENT_RESULT, "", mini_json::dump(result), MDE_OK);
    }
}

mde_status_t vm_invoke_ability(void* ctx, const char* call_id, const char* ability, const char* api,
                               const char* params_json, size_t params_len, const char* const* explicit_events,
                               size_t explicit_event_count, mde_call_emit_fn emit, void* emit_user_data) {
    (void)explicit_events;
    (void)explicit_event_count; /* routing / reserved-key filtering belongs to the engine bridge */
    TestVmState* st = state(ctx);
    if (call_id == nullptr || ability == nullptr || api == nullptr || emit == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    auto module = st->abilities.find(ability);
    if (module == st->abilities.end()) {
        return MDE_ERR_NOT_FOUND;
    }
    const mini_json::Value* handlers = module->second.find("handlers");
    const mini_json::Value* handler = (handlers != nullptr && handlers->is_object()) ? handlers->find(api) : nullptr;
    if (handler == nullptr || !handler->is_object()) {
        return MDE_ERR_NOT_FOUND;
    }
    mini_json::Value params;
    std::string params_err;
    const bool params_ok =
        params_json != nullptr && mini_json::parse(params_json, params_len, params, params_err) && params.is_object();
    if (params_json != nullptr && !params_ok && !params_err.empty()) {
        return MDE_ERR_MALFORMED_JSON;
    }
    if (!params_ok) {
        params = mini_json::Value::make_object(); /* non-object params coerce to {} */
    }

    const std::string mode = str_of(handler->find("mode"));
    const mini_json::Value* result_ptr = handler->find("result");
    const mini_json::Value null_value(nullptr);
    const mini_json::Value& result = (result_ptr != nullptr) ? *result_ptr : null_value;

    auto emit_now = [&](mde_event_kind_t kind, const char* name, const std::string& payload, mde_status_t status) {
        emit(call_id, kind, name, payload.data(), payload.size(), status, emit_user_data);
    };
    auto queue = [&](mde_event_kind_t kind, std::string name, std::string payload, mde_status_t status) {
        std::string id(call_id);
        std::lock_guard<std::mutex> lock(st->live_mu);
        st->microtasks.push_back([emit, id, emit_user_data, kind, name, payload, status]() {
            emit(id.c_str(), kind, name.c_str(), payload.data(), payload.size(), status, emit_user_data);
        });
    };

    if (mode == "sync_result") {
        mini_json::Value out = result;
        substitute_params(out, params);
        emit_now(MDE_EVENT_RESULT, "", mini_json::dump(out), MDE_OK);
        return MDE_OK;
    }
    if (mode == "async_stream") {
        const mini_json::Value* events = handler->find("events");
        if (events != nullptr && events->is_array()) {
            for (const auto& event : events->as_array()) {
                const mini_json::Value* data = event.find("data");
                queue(MDE_EVENT_NAMED, str_of(event.find("name")),
                      mini_json::dump((data != nullptr) ? *data : null_value), MDE_OK);
            }
        }
        const std::string result_json = mini_json::dump(result);
        queue(MDE_EVENT_RESULT, "", result_json, MDE_OK);
        const mini_json::Value* duplicate = handler->find("duplicate_result");
        if (duplicate != nullptr && duplicate->is_bool() && duplicate->as_bool()) {
            queue(MDE_EVENT_RESULT, "", result_json, MDE_OK); /* terminal twice: the bridge must drop this */
        }
        const mini_json::Value* late = handler->find("late_event");
        if (late != nullptr && late->is_object()) {
            const mini_json::Value* data = late->find("data");
            queue(MDE_EVENT_NAMED, str_of(late->find("name")),
                  mini_json::dump((data != nullptr) ? *data : null_value), MDE_OK);
        }
        return MDE_OK;
    }
    if (mode == "throw") {
        const mini_json::Value* code = handler->find("code");
        const mini_json::Value* detail = handler->find("detail");
        mini_json::Value error = mini_json::Value::make_object();
        error.set("code", mini_json::Value((code != nullptr && code->is_int()) ? code->as_int() : int64_t{500}));
        error.set("message", mini_json::Value(str_of(handler->find("message"))));
        error.set("detail", (detail != nullptr) ? *detail : null_value);
        emit_now(MDE_EVENT_ERROR, "", mini_json::dump(error), MDE_ERR_JS_EXCEPTION);
        return MDE_OK;
    }
    if (mode == "non_serializable") {
        emit_now(MDE_EVENT_RESULT, "", "null", MDE_OK); /* cyclic value degrades to null */
        return MDE_OK;
    }
    if (mode == "reverse_sync" || mode == "reverse_async") {
        const std::string target_ability = str_of(handler->find("target_ability"));
        const std::string target_api = str_of(handler->find("target_api"));
        const bool is_sync = (mode == "reverse_sync");
        if ((is_sync && st->host_sync == nullptr) || (!is_sync && st->host_async == nullptr)) {
            emit_now(MDE_EVENT_ERROR, "", host_bridge_error(MDE_ERR_HOST_BRIDGE, "test-vm: host bridge missing"),
                     MDE_ERR_HOST_BRIDGE);
            return MDE_OK;
        }
        if (is_sync) {
            mde_buffer_t envelope{};
            const mde_status_t host_status = st->host_sync(st->bridge_user_data, target_ability.c_str(),
                                                           target_api.c_str(), params_json, params_len, &envelope);
            mini_json::Value wrapped = mini_json::Value::make_object();
            mini_json::Value parsed;
            std::string parse_err;
            if (host_status == MDE_OK && envelope.data != nullptr &&
                mini_json::parse(std::string(envelope.data, envelope.len), parsed, parse_err)) {
                wrapped.set("host", parsed);
            } else {
                mini_json::Value host = mini_json::Value::make_object();
                host.set("ok", mini_json::Value(false));
                host.set("code", mini_json::Value(static_cast<int64_t>(
                                    host_status != MDE_OK ? host_status : MDE_ERR_HOST_BRIDGE)));
                host.set("message", mini_json::Value(std::string("test-vm: host invoke_sync failed")));
                wrapped.set("host", host);
            }
            mde_buffer_free(&envelope);
            emit_now(MDE_EVENT_RESULT, "", mini_json::dump(wrapped), MDE_OK);
            return MDE_OK;
        }
        auto pending = std::make_shared<PendingReverse>();
        pending->call_id = call_id;
        pending->emit = emit;
        pending->emit_user_data = emit_user_data;
        {
            std::lock_guard<std::mutex> lock(st->live_mu);
            st->pending.emplace(pending.get(), pending);
        }
        {
            std::lock_guard<std::mutex> lock(g_token_mu);
            g_token_owners.emplace(pending.get(), st);
        }
        const mde_status_t host_status = st->host_async(st->bridge_user_data, target_ability.c_str(),
                                                        target_api.c_str(), params_json, params_len, &vm_on_reply,
                                                        pending.get());
        if (host_status != MDE_OK) {
            {
                std::lock_guard<std::mutex> lock(st->live_mu);
                st->pending.erase(pending.get());
            }
            forget_token(pending.get());
            emit_now(MDE_EVENT_ERROR, "",
                     host_bridge_error(MDE_ERR_HOST_BRIDGE, "test-vm: host invoke_async failed"),
                     MDE_ERR_HOST_BRIDGE);
        }
        return MDE_OK;
    }
    if (mode == "reenter_hook") {
        if (st->reenter_fn != nullptr) {
            st->reenter_fn(st->reenter_user_data);
        }
        emit_now(MDE_EVENT_RESULT, "", "{\"ok\":true}", MDE_OK);
        return MDE_OK;
    }
    return MDE_ERR_NOT_FOUND;
}

void vm_set_host_bridge(void* ctx, mde_reverse_sync_fn sync_fn, mde_reverse_async_fn async_fn,
                        void* bridge_user_data) {
    TestVmState* st = state(ctx);
    st->host_sync = sync_fn;
    st->host_async = async_fn;
    st->bridge_user_data = bridge_user_data;
}

void vm_drain_microtasks(void* ctx) {
    TestVmState* st = state(ctx);
    size_t guard = 0;
    for (;;) {
        Microtask task;
        {
            std::lock_guard<std::mutex> lock(st->live_mu);
            if (st->microtasks.empty()) {
                break;
            }
            task = std::move(st->microtasks.front());
            st->microtasks.pop_front();
        }
        task();
        if (++guard > 4096) {
            std::lock_guard<std::mutex> lock(st->live_mu);
            st->microtasks.clear(); /* a runaway producer must not spin the actor thread forever */
            break;
        }
    }
}

size_t vm_live_callbacks(void* ctx) {
    TestVmState* st = state(ctx);
    std::lock_guard<std::mutex> lock(st->live_mu);
    return st->microtasks.size() + st->pending.size();
}

void vm_destroy(void* ctx) {
    TestVmState* st = state(ctx);
    forget_all_tokens(st->pending);
    delete st;
}

}  // namespace

mde_js_runtime_port_t make_default_test_vm_port() {
    mde_js_runtime_port_t port{};
    port.ctx = new TestVmState();
    port.reset_context = &vm_reset_context;
    port.eval_script = &vm_eval_script;
    port.evict_module = &vm_evict_module;
    port.invoke_ability = &vm_invoke_ability;
    port.set_host_bridge = &vm_set_host_bridge;
    port.drain_microtasks = &vm_drain_microtasks;
    port.live_callbacks = &vm_live_callbacks;
    port.destroy = &vm_destroy;
    return port;
}

void test_vm_set_reenter_callback(mde_js_runtime_port_t* port, void (*fn)(void*), void* user_data) {
    if (port == nullptr || port->ctx == nullptr) {
        return;
    }
    TestVmState* st = state(port->ctx);
    st->reenter_fn = fn;
    st->reenter_user_data = user_data;
}

}  // namespace mde
