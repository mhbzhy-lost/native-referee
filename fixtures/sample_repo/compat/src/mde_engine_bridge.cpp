#include "mde_engine_bridge.hpp"
#include "legacy_runtime_port.hpp"

#include "../private/legacy_engine_wrapper.hpp"

#include <bridge_result_json.hpp>
#include <mini_json.hpp>

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>

namespace compat {
namespace {

thread_local int t_actor_callback_depth = 0;

struct ActorCallbackScope {
    ActorCallbackScope() { ++t_actor_callback_depth; }
    ~ActorCallbackScope() { --t_actor_callback_depth; }
};

struct DelegatorPortCtx {
    std::weak_ptr<IDynamicEngineDelegator> weak_delegator;
};

std::string json_to_string(const pie::JSON& value) {
    return value.dump();
}

// Convert legacy camelCase bridge envelope ({statusCode, type, data, code, msg}) into MDE's
// snake_case reverse envelope ({status_code, type, data, error_code, message}) while preserving
// existing fields so legacy JS bundles can inspect either spelling.
pie::JSON ensure_mde_envelope(pie::JSON env) {
    if (!env.is_object()) {
        return env;
    }
    const auto sc = env.find("statusCode");
    if (sc != env.end() && sc->is_number_integer() && !env.contains("status_code")) {
        env["status_code"] = sc->get<int>();
    }
    const auto code = env.find("code");
    if (code != env.end() && code->is_string() && !env.contains("error_code")) {
        env["error_code"] = code->get<std::string>();
    }
    const auto msg = env.find("msg");
    if (msg != env.end() && msg->is_string() && !env.contains("message")) {
        env["message"] = msg->get<std::string>();
    }
    if (!env.contains("type")) {
        env["type"] = std::string(kDefaultResultType);
    }
    return env;
}

pie::JSON string_to_json(const char* data, size_t len) {
    if (data == nullptr || len == 0) {
        return pie::JSON::object();
    }
    std::string text(data, len);
    try {
        return pie::JSON::parse(text);
    } catch (...) {
        return pie::JSON::object();
    }
}

mde_status_t bridge_invoke_sync(void* ctx, const char* ability, const char* api, const char* params_json,
                                size_t params_len, mde_buffer_t* out_envelope_json) {
    ActorCallbackScope scope;
    if (out_envelope_json != nullptr) {
        out_envelope_json->data = nullptr;
        out_envelope_json->len = 0;
    }
    auto* port_ctx = static_cast<DelegatorPortCtx*>(ctx);
    auto delegator = port_ctx != nullptr ? port_ctx->weak_delegator.lock() : nullptr;
    if (!delegator) {
        const std::string err = json_to_string(make_engine_adapter_unavailable_error());
        (void)copy_string_to_mde_buffer(err, out_envelope_json);
        return MDE_ERR_HOST_BRIDGE;
    }

    const pie::JSON params = string_to_json(params_json, params_len);
    bool invoked = false;
    pie::JSON captured;
    try {
        delegator->sync_call(ability != nullptr ? ability : "", api != nullptr ? api : "", params,
                             [&](pie::JSON reply) {
                                 if (!invoked) {
                                     invoked = true;
                                     captured = normalize_sync_bridge_result(std::move(reply));
                                 }
                             });
    } catch (...) {
        const std::string err = json_to_string(make_engine_delegator_threw_error());
        (void)copy_string_to_mde_buffer(err, out_envelope_json);
        return MDE_ERR_HOST_BRIDGE;
    }

    if (!invoked) {
        const std::string err = json_to_string(make_execute_error_json(
            static_cast<int>(::mega::MegaStatusCode::BIZ_EXP), "ENGINE_SYNC_CALLBACK_NOT_INVOKED",
            "delegator sync_call returned without invoking callback synchronously"));
        (void)copy_string_to_mde_buffer(err, out_envelope_json);
        return MDE_ERR_HOST_BRIDGE;
    }

    const std::string serialized = json_to_string(ensure_mde_envelope(std::move(captured)));
    return copy_string_to_mde_buffer(serialized, out_envelope_json);
}

mde_status_t bridge_invoke_async(void* ctx, const char* ability, const char* api, const char* params_json,
                                 size_t params_len, mde_host_reply_fn on_reply, void* reply_user_data) {
    ActorCallbackScope scope;
    auto* port_ctx = static_cast<DelegatorPortCtx*>(ctx);
    auto delegator = port_ctx != nullptr ? port_ctx->weak_delegator.lock() : nullptr;
    if (!delegator) {
        if (on_reply != nullptr) {
            const std::string err = json_to_string(make_async_error_json(
                static_cast<int>(::mega::MegaStatusCode::ADAPTER_NOT_FOUND), "ENGINE_ADAPTER_UNAVAILABLE",
                "dynamic ability adapter is unavailable"));
            const std::string fin = json_to_string(make_async_finish_json());
            on_reply(err.data(), err.size(), reply_user_data);
            on_reply(fin.data(), fin.size(), reply_user_data);
        }
        return MDE_ERR_HOST_BRIDGE;
    }

    const pie::JSON params = string_to_json(params_json, params_len);
    try {
        delegator->async_call(ability != nullptr ? ability : "", api != nullptr ? api : "", params,
                              [on_reply, reply_user_data](pie::JSON envelope) {
                                  if (on_reply == nullptr) {
                                      return;
                                  }
                                  pie::JSON mde_env = ensure_mde_envelope(std::move(envelope));
                                  // MDE's dispatch_reverse_reply suppresses status_code == 0; map legacy SUCCESS(0)
                                  // to EXECUTING(1) for MDE routing while keeping legacy camelCase statusCode: 0.
                                  const auto sc = mde_env.find("status_code");
                                  if (sc != mde_env.end() && sc->is_number_integer() && sc->get<int>() == 0) {
                                      mde_env["status_code"] = 1;
                                  }
                                  const std::string serialized = json_to_string(mde_env);
                                  on_reply(serialized.data(), serialized.size(), reply_user_data);
                              });
    } catch (...) {
        if (on_reply != nullptr) {
            const std::string err = json_to_string(make_async_error_json(
                static_cast<int>(::mega::MegaStatusCode::MEGA_EXP), "ENGINE_DELEGATOR_THREW",
                "dynamic engine delegator threw an exception"));
            const std::string fin = json_to_string(make_async_finish_json());
            on_reply(err.data(), err.size(), reply_user_data);
            on_reply(fin.data(), fin.size(), reply_user_data);
        }
        return MDE_ERR_HOST_BRIDGE;
    }
    return MDE_OK;
}

struct AsyncCallBridgeState {
    std::string call_id;
    std::shared_ptr<AbilityEvents> events;
    std::shared_ptr<AbilityErrorCallback> on_error;
    std::shared_ptr<ResultCallback> on_result;
    std::shared_ptr<AbilityGenericEventCallback> on_event;
    std::atomic<size_t>* pending_calls = nullptr;
    std::atomic<bool> settled{false};
};

void finish_async_state(AsyncCallBridgeState* st) {
    if (st == nullptr) {
        return;
    }
    bool expected = false;
    if (st->settled.compare_exchange_strong(expected, true)) {
        if (st->pending_calls != nullptr) {
            st->pending_calls->fetch_sub(1, std::memory_order_acq_rel);
        }
        delete st;
    }
}

void on_mde_call_event(const char* /*call_id*/, mde_event_kind_t kind, const char* event_name,
                       const char* payload_json, size_t payload_len, mde_status_t /*status*/,
                       void* user_data) {
    ActorCallbackScope scope;
    auto* st = static_cast<AsyncCallBridgeState*>(user_data);
    if (st == nullptr) {
        return;
    }
    const pie::JSON payload = string_to_json(payload_json, payload_len);
    if (kind == MDE_EVENT_NAMED) {
        const std::string ev = event_name != nullptr ? event_name : "";
        if (st->events) {
            auto it = st->events->find(ev);
            if (it != st->events->end() && it->second) {
                it->second(payload);
                return;
            }
        }
        if (st->on_event && *st->on_event) {
            (*st->on_event)(ev, payload);
        }
        return;
    }
    if (kind == MDE_EVENT_RESULT) {
        if (st->on_result && *st->on_result) {
            (*st->on_result)(payload);
        }
        finish_async_state(st);
        return;
    }
    if (kind == MDE_EVENT_ERROR) {
        if (st->on_error && *st->on_error) {
            (*st->on_error)(payload);
        }
        finish_async_state(st);
        return;
    }
}

std::string build_config_json(const EngineBridgeContext& ctx) {
    mini_json::Value cfg = mini_json::Value::make_object();
    cfg.set("env", mini_json::Value(ctx.env));
    cfg.set("app_id", mini_json::Value(ctx.app_id));
    cfg.set("platform", mini_json::Value(ctx.platform));
    cfg.set("app_version", mini_json::Value(ctx.app_version));
    cfg.set("os_version", mini_json::Value(ctx.os_version));
    cfg.set("default_timeout_ms", mini_json::Value(static_cast<int64_t>(ctx.default_timeout_ms)));
    cfg.set("destroy_join_timeout_ms", mini_json::Value(static_cast<int64_t>(ctx.destroy_join_timeout_ms)));
    cfg.set("compat_bundle_shim", mini_json::Value(true));
    cfg.set("verify_artifact_md5", mini_json::Value(true));
    return mini_json::dump(cfg);
}

std::mutex g_pool_mutex;
std::weak_ptr<LegacyEngineWrapper> g_idle_wrapper;

} // namespace

uint64_t create_compat_engine_handle(const EngineBridgeContext& ctx) {
    const std::string cfg = build_config_json(ctx);
    const uint64_t handle = mde_engine_handle_create_json(cfg.data(), cfg.size());
    if (handle == 0) {
        return 0;
    }
    mde_js_runtime_port_t port{};
    if (make_legacy_runtime_port(nullptr, &port) == MDE_OK) {
        const mde_status_t st = mde_engine_handle_set_js_runtime_port(handle, &port);
        if (st != MDE_OK && port.destroy != nullptr) {
            port.destroy(port.ctx);
        }
    }
    return handle;
}

void fill_delegator_host_port(std::weak_ptr<IDynamicEngineDelegator> weak_delegator,
                              mde_host_capability_port_t* out_port) {
    if (out_port == nullptr) {
        return;
    }
    std::memset(out_port, 0, sizeof(*out_port));
    // Managed for the lifetime of the wrapper/engine host binding.
    auto* ctx = new DelegatorPortCtx{std::move(weak_delegator)};
    out_port->ctx = ctx;
    out_port->invoke_sync = bridge_invoke_sync;
    out_port->invoke_async = bridge_invoke_async;
}

bool is_current_thread_in_actor_callback() {
    return t_actor_callback_depth > 0;
}

mde_status_t copy_string_to_mde_buffer(const std::string& src, mde_buffer_t* out) {
    if (out == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    return mde_buffer_copy_bytes(src.data(), src.size(), out);
}

std::string take_mde_buffer(mde_buffer_t* buf) {
    if (buf == nullptr || buf->data == nullptr) {
        return {};
    }
    std::string out(buf->data, buf->len);
    mde_buffer_free(buf);
    return out;
}

struct LegacyEngineWrapper::Impl {
    std::string id = generate_uuid_like_string();
    std::atomic<uint64_t> handle{0};
    std::atomic<bool> owns_handle{false};
    std::atomic<size_t> pending_calls{0};

    std::mutex delegator_mu;
    std::weak_ptr<IDynamicEngineDelegator> weak_delegator;
    std::unique_ptr<DelegatorPortCtx> delegator_ctx;

    std::mutex queue_mu;
    std::weak_ptr<SerialQueue> js_queue;
    bool queue_configured = false;

    std::recursive_mutex task_mu;

    void bind_host_port(uint64_t h) {
        if (h == 0) {
            return;
        }
        std::lock_guard<std::mutex> lock(delegator_mu);
        delegator_ctx = std::make_unique<DelegatorPortCtx>(DelegatorPortCtx{weak_delegator});
        mde_host_capability_port_t host{};
        host.ctx = delegator_ctx.get();
        host.invoke_sync = bridge_invoke_sync;
        host.invoke_async = bridge_invoke_async;
        (void)mde_engine_handle_set_host_port(h, &host);
    }

    uint64_t ensure_handle() {
        uint64_t h = handle.load(std::memory_order_acquire);
        if (h != 0) {
            return h;
        }
        h = create_compat_engine_handle();
        if (h != 0) {
            handle.store(h, std::memory_order_release);
            owns_handle.store(true, std::memory_order_release);
            bind_host_port(h);
        }
        return h;
    }

    ~Impl() {
        const uint64_t h = handle.exchange(0, std::memory_order_acq_rel);
        if (h != 0 && owns_handle.load(std::memory_order_acquire)) {
            (void)mde_engine_handle_try_destroy(h);
        }
    }
};

uint32_t last_runtime_leaked_objects() {
    return legacy_last_runtime_leaked_objects();
}

LegacyEngineWrapper::LegacyEngineWrapper() : impl_(std::make_unique<Impl>()) {
    (void)impl_->ensure_handle();
}

LegacyEngineWrapper::~LegacyEngineWrapper() = default;

std::string LegacyEngineWrapper::uuid() {
    return impl_->id;
}

void LegacyEngineWrapper::set_delegator(std::shared_ptr<IDynamicEngineDelegator> delegator) {
    {
        std::lock_guard<std::mutex> lock(impl_->delegator_mu);
        impl_->weak_delegator = std::move(delegator);
    }
    const uint64_t h = impl_->handle.load(std::memory_order_acquire);
    if (h != 0) {
        impl_->bind_host_port(h);
    }
}

const IDynamicEngineDelegator* LegacyEngineWrapper::get_delegator() const {
    std::lock_guard<std::mutex> lock(impl_->delegator_mu);
    return impl_->weak_delegator.lock().get();
}

std::shared_ptr<IDynamicEngineDelegator> LegacyEngineWrapper::delegator() const {
    std::lock_guard<std::mutex> lock(impl_->delegator_mu);
    return impl_->weak_delegator.lock();
}

void LegacyEngineWrapper::set_js_queue(std::weak_ptr<SerialQueue> queue) {
    std::lock_guard<std::mutex> lock(impl_->queue_mu);
    impl_->js_queue = std::move(queue);
    impl_->queue_configured = true;
}

void LegacyEngineWrapper::dispatch(mega::DynamicAbilityCall call) {
    ability_call(std::move(call));
}

void LegacyEngineWrapper::ability_call(AbilityEntryProps props) {
    const uint64_t h = impl_->ensure_handle();
    if (h == 0) {
        if (props.on_error && *props.on_error) {
            (*props.on_error)(make_execute_error_json(
                static_cast<int>(::mega::MegaStatusCode::MEGA_EXP), "ENGINE_UNAVAILABLE",
                "mde engine handle unavailable"));
        }
        return;
    }

    mini_json::Value req = mini_json::Value::make_object();
    req.set("call_id", mini_json::Value(props.uuid));
    req.set("ability", mini_json::Value(props.ability));
    req.set("api", mini_json::Value(props.api));
    mini_json::Value params_val(nullptr);
    std::string parse_err;
    const std::string params_str = props.params.dump();
    if (mini_json::parse(params_str, params_val, parse_err)) {
        req.set("params", params_val);
    } else {
        req.set("params", mini_json::Value::make_object());
    }
    if (props.events && !props.events->empty()) {
        mini_json::Value evs = mini_json::Value::make_array();
        for (const auto& kv : *props.events) {
            evs.as_array().push_back(mini_json::Value(kv.first));
        }
        req.set("events", evs);
    }
    const std::string req_json = mini_json::dump(req);

    auto* st = new AsyncCallBridgeState();
    st->call_id = props.uuid;
    st->events = props.events;
    st->on_error = props.on_error;
    st->on_result = props.on_result;
    st->on_event = props.on_event;
    st->pending_calls = &impl_->pending_calls;
    impl_->pending_calls.fetch_add(1, std::memory_order_acq_rel);

    mde_buffer_t out_call_id{nullptr, 0};
    const mde_status_t rc = mde_engine_handle_invoke_async(
        h, req_json.data(), req_json.size(), on_mde_call_event, st, &out_call_id);
    mde_buffer_free(&out_call_id);
    if (rc != MDE_OK) {
        if (props.on_error && *props.on_error) {
            (*props.on_error)(make_execute_error_json(
                static_cast<int>(::mega::MegaStatusCode::BIZ_EXP), "ENGINE_INVOKE_FAILED",
                "mde_engine_handle_invoke_async returned error"));
        }
        finish_async_state(st);
    }
}

bool LegacyEngineWrapper::reload_with_js_content(std::string js_str, std::string js_file_path) {
    const uint64_t h = impl_->ensure_handle();
    if (h == 0) {
        return false;
    }
    if (is_current_thread_in_actor_callback()) {
        return false;
    }
    // Reset runtime port to clear old modules and state cleanly.
    mde_js_runtime_port_t port{};
    if (make_legacy_runtime_port(nullptr, &port) == MDE_OK) {
        const mde_status_t rst = mde_engine_handle_set_js_runtime_port(h, &port);
        if (rst != MDE_OK) {
            if (port.destroy != nullptr) {
                port.destroy(port.ctx);
            }
            return false;
        }
    }
    mde_buffer_t out_err{nullptr, 0};
    const std::string key = js_file_path.empty() ? std::string("base.js") : js_file_path;
    const mde_status_t rc = mde_engine_handle_eval_script(h, key.c_str(), js_str.data(), js_str.size(), 5000, &out_err);
    mde_buffer_free(&out_err);
    return rc == MDE_OK;
}

bool LegacyEngineWrapper::reload_with_js_content(const std::string& js_content) {
    return reload_with_js_content(js_content, "base.js");
}

bool LegacyEngineWrapper::evaluate_js(const std::string& js_str, const std::string& js_file_path) {
    const uint64_t h = impl_->ensure_handle();
    if (h == 0 || is_current_thread_in_actor_callback()) {
        return false;
    }
    mde_buffer_t out_err{nullptr, 0};
    const std::string key = js_file_path.empty() ? std::string("eval.js") : js_file_path;
    const mde_status_t rc = mde_engine_handle_eval_script(h, key.c_str(), js_str.data(), js_str.size(), 5000, &out_err);
    mde_buffer_free(&out_err);
    return rc == MDE_OK;
}

bool LegacyEngineWrapper::evict_ability_module(const std::string& ability_name) {
    if (ability_name.empty()) {
        return false;
    }
    const std::string script =
        "delete globalThis.__mdeModules[" + mini_json::dump(mini_json::Value(ability_name)) + "];"
        "delete globalThis.__dynamicAbilityModules[" + mini_json::dump(mini_json::Value(ability_name)) + "];";
    return evaluate_js(script, "evict:" + ability_name);
}

void LegacyEngineWrapper::reset() {
    if (is_current_thread_in_actor_callback()) {
        return;
    }
    const uint64_t h = impl_->handle.load(std::memory_order_acquire);
    if (h == 0) {
        return;
    }
    mde_js_runtime_port_t port{};
    if (make_legacy_runtime_port(nullptr, &port) == MDE_OK) {
        if (mde_engine_handle_set_js_runtime_port(h, &port) != MDE_OK && port.destroy != nullptr) {
            port.destroy(port.ctx);
        }
    }
}

bool LegacyEngineWrapper::run_on_js_thread(std::function<void()> task) {
    if (!task) {
        return false;
    }
    // Re-entrancy guard: if we are already inside an Actor reverse callback, run inline to avoid MDE_ERR_REENTRANT.
    if (is_current_thread_in_actor_callback()) {
        std::lock_guard<std::recursive_mutex> lock(impl_->task_mu);
        task();
        return true;
    }
    std::shared_ptr<SerialQueue> queue;
    bool configured = false;
    {
        std::lock_guard<std::mutex> lock(impl_->queue_mu);
        queue = impl_->js_queue.lock();
        configured = impl_->queue_configured;
    }
    if (!configured) {
        std::lock_guard<std::recursive_mutex> lock(impl_->task_mu);
        task();
        return true;
    }
    if (!queue) {
        return false;
    }
    return queue->dispatch_sync([self = shared_from_this(), task = std::move(task)]() mutable {
        std::lock_guard<std::recursive_mutex> lock(self->impl_->task_mu);
        task();
    });
}

size_t LegacyEngineWrapper::pending_calls() const {
    return impl_->pending_calls.load(std::memory_order_acquire);
}

uint64_t LegacyEngineWrapper::engine_handle() const {
    return impl_->handle.load(std::memory_order_acquire);
}

void LegacyEngineWrapper::set_engine_handle(uint64_t handle) {
    const uint64_t old = impl_->handle.exchange(handle, std::memory_order_acq_rel);
    const bool owned = impl_->owns_handle.exchange(false, std::memory_order_acq_rel);
    if (old != 0 && owned && old != handle) {
        (void)mde_engine_handle_try_destroy(old);
    }
    if (handle != 0) {
        impl_->bind_host_port(handle);
    }
}

bool LegacyEngineWrapper::is_in_actor_callback() const {
    return is_current_thread_in_actor_callback();
}

void LegacyEngineWrapper::drain_pending_jobs() {
    // Microtasks are drained automatically by the MDE Actor + LegacyRuntimePort after every entry.
}

std::shared_ptr<LegacyEngineWrapper> get_legacy_wrapper() {
    std::lock_guard<std::mutex> lock(g_pool_mutex);
    if (auto existing = g_idle_wrapper.lock()) {
        return existing;
    }
    auto created = std::make_shared<LegacyEngineWrapper>();
    g_idle_wrapper = created;
    return created;
}

} // namespace compat
