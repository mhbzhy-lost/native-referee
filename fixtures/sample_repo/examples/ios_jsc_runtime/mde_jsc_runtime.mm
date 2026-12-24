#import <Foundation/Foundation.h>
#import <JavaScriptCore/JavaScriptCore.h>

#include "mde_jsc_runtime.h"

#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace {

std::string js_string_to_utf8(JSContextRef ctx, JSStringRef ref) {
    if (ref == nullptr) return std::string();
    const size_t max_bytes = JSStringGetMaximumUTF8CStringSize(ref);
    std::string out(max_bytes, '\0');
    const size_t written = JSStringGetUTF8CString(ref, &out[0], max_bytes);
    if (written > 0) {
        out.resize(written - 1);
    } else {
        out.clear();
    }
    (void)ctx;
    return out;
}

std::string js_value_to_utf8(JSContextRef ctx, JSValueRef value) {
    if (value == nullptr || JSValueIsUndefined(ctx, value) || JSValueIsNull(ctx, value)) {
        return std::string();
    }
    JSStringRef s = JSValueToStringCopy(ctx, value, nullptr);
    std::string out = js_string_to_utf8(ctx, s);
    if (s != nullptr) JSStringRelease(s);
    return out;
}

std::string js_value_to_json(JSContextRef ctx, JSValueRef value) {
    if (value == nullptr || JSValueIsUndefined(ctx, value) || JSValueIsNull(ctx, value)) {
        return "null";
    }
    JSValueRef exc = nullptr;
    JSStringRef json = JSValueCreateJSONString(ctx, value, 0, &exc);
    if (exc != nullptr || json == nullptr) {
        if (json != nullptr) JSStringRelease(json);
        return "null";
    }
    std::string out = js_string_to_utf8(ctx, json);
    JSStringRelease(json);
    return out.empty() ? "null" : out;
}

std::string format_exception(JSContextRef ctx, JSValueRef exc) {
    std::string msg = js_value_to_utf8(ctx, exc);
    NSDictionary* obj = @{@"name": @"JSCError", @"message": [NSString stringWithUTF8String:msg.c_str()] ?: @""};
    NSData* data = [NSJSONSerialization dataWithJSONObject:obj options:0 error:nullptr];
    if (data == nil) return "{\"name\":\"JSCError\",\"message\":\"exception\"}";
    return std::string(static_cast<const char*>(data.bytes), data.length);
}

struct JscState;

std::mutex g_ctx_mu;
std::unordered_map<JSGlobalContextRef, JscState*> g_ctx_map;

JscState* lookup_state(JSContextRef ctx) {
    JSGlobalContextRef global = JSContextGetGlobalContext(ctx);
    std::lock_guard<std::mutex> lock(g_ctx_mu);
    const auto it = g_ctx_map.find(global);
    return it != g_ctx_map.end() ? it->second : nullptr;
}

struct PromiseBinding {
    JscState* state = nullptr;
    std::string call_id;
    mde_call_emit_fn emit = nullptr;
    void* emit_user_data = nullptr;
    bool is_error = false;
    /* Both onFulfilled / onRejected handlers of one Promise share `fired`: whichever runs first settles the
     * call; the sibling binding is erased too so live_callbacks counts each pending Promise exactly once. */
    std::shared_ptr<std::atomic<bool>> fired = std::make_shared<std::atomic<bool>>(false);
    JSObjectRef sibling = nullptr;   // the other handler of the same Promise, nullptr once both are released
};

struct JscState {
    JSGlobalContextRef ctx = nullptr;
    mde_reverse_sync_fn host_sync = nullptr;
    mde_reverse_async_fn host_async = nullptr;
    void* bridge_user_data = nullptr;
    std::atomic<size_t> live_callbacks{0};
    std::unordered_map<JSObjectRef, std::shared_ptr<PromiseBinding>> promise_bindings;
};

JSValueRef host_sync_callback(JSContextRef ctx, JSObjectRef, JSObjectRef, size_t argc, const JSValueRef argv[],
                              JSValueRef* exception) {
    (void)exception;
    JscState* st = lookup_state(ctx);
    if (st == nullptr || st->host_sync == nullptr || argc < 2) {
        return JSValueMakeUndefined(ctx);
    }
    const std::string ability = js_value_to_utf8(ctx, argv[0]);
    const std::string api = js_value_to_utf8(ctx, argv[1]);
    const std::string params = argc >= 3 ? js_value_to_json(ctx, argv[2]) : "{}";
    mde_buffer_t out{};
    const mde_status_t status =
        st->host_sync(st->bridge_user_data, ability.c_str(), api.c_str(), params.data(), params.size(), &out);
    std::string text = (status == MDE_OK && out.data != nullptr) ? std::string(out.data, out.len) : "null";
    mde_buffer_free(&out);
    JSStringRef json_str = JSStringCreateWithUTF8CString(text.c_str());
    JSValueRef parsed = JSValueMakeFromJSONString(ctx, json_str);
    JSStringRelease(json_str);
    return parsed != nullptr ? parsed : JSValueMakeNull(ctx);
}

JSValueRef promise_settle_callback(JSContextRef ctx, JSObjectRef function, JSObjectRef, size_t argc,
                                   const JSValueRef argv[], JSValueRef*) {
    JscState* st = lookup_state(ctx);
    if (st == nullptr) {
        return JSValueMakeUndefined(ctx);
    }
    const auto it = st->promise_bindings.find(function);
    if (it == st->promise_bindings.end()) {
        return JSValueMakeUndefined(ctx);
    }
    std::shared_ptr<PromiseBinding> binding = it->second;
    const JSObjectRef sibling = binding->sibling;
    st->promise_bindings.erase(it);
    if (sibling != nullptr) {
        const auto sib_it = st->promise_bindings.find(sibling);
        if (sib_it != st->promise_bindings.end()) {
            sib_it->second->sibling = nullptr;
            st->promise_bindings.erase(sib_it);
        }
        binding->sibling = nullptr;
    }
    if (binding->fired->exchange(true)) {
        return JSValueMakeUndefined(ctx);
    }
    st->live_callbacks.fetch_sub(1, std::memory_order_acq_rel);
    const JSValueRef arg = argc > 0 ? argv[0] : JSValueMakeNull(ctx);
    if (binding->is_error) {
        const std::string payload = format_exception(ctx, arg);
        binding->emit(binding->call_id.c_str(), MDE_EVENT_ERROR, "", payload.data(), payload.size(),
                      MDE_ERR_JS_EXCEPTION, binding->emit_user_data);
    } else {
        const std::string payload = js_value_to_json(ctx, arg);
        binding->emit(binding->call_id.c_str(), MDE_EVENT_RESULT, "", payload.data(), payload.size(), MDE_OK,
                      binding->emit_user_data);
    }
    return JSValueMakeUndefined(ctx);
}

void release_context(JscState* st) {
    if (st->ctx == nullptr) return;
    {
        std::lock_guard<std::mutex> lock(g_ctx_mu);
        g_ctx_map.erase(st->ctx);
    }
    st->promise_bindings.clear();
    st->live_callbacks.store(0, std::memory_order_release);
    JSGlobalContextRelease(st->ctx);
    st->ctx = nullptr;
}

mde_status_t jsc_reset_context(void* raw_ctx) {
    auto* st = static_cast<JscState*>(raw_ctx);
    release_context(st);
    st->ctx = JSGlobalContextCreate(nullptr);
    if (st->ctx == nullptr) return MDE_ERR_INTERNAL;
    {
        std::lock_guard<std::mutex> lock(g_ctx_mu);
        g_ctx_map[st->ctx] = st;
    }
    JSObjectRef global = JSContextGetGlobalObject(st->ctx);

    JSStringRef mod_name = JSStringCreateWithUTF8CString("__mdeModules");
    JSObjectRef mods = JSObjectMake(st->ctx, nullptr, nullptr);
    JSObjectSetProperty(st->ctx, global, mod_name, mods, kJSPropertyAttributeNone, nullptr);
    JSStringRelease(mod_name);

    JSStringRef sync_name = JSStringCreateWithUTF8CString("__mde_host_sync");
    JSObjectRef sync_fn = JSObjectMakeFunctionWithCallback(st->ctx, sync_name, &host_sync_callback);
    JSObjectSetProperty(st->ctx, global, sync_name, sync_fn, kJSPropertyAttributeNone, nullptr);
    JSStringRelease(sync_name);
    return MDE_OK;
}

mde_status_t jsc_eval_script(void* raw_ctx, const char* module_key, const char* script, size_t script_len,
                             mde_buffer_t* out_error) {
    auto* st = static_cast<JscState*>(raw_ctx);
    if (out_error != nullptr) {
        out_error->data = nullptr;
        out_error->len = 0;
    }
    if (st->ctx == nullptr) {
        const mde_status_t rc = jsc_reset_context(st);
        if (rc != MDE_OK) return rc;
    }
    const std::string src(script != nullptr ? script : "", script_len);
    JSStringRef js_src = JSStringCreateWithUTF8CString(src.c_str());
    JSStringRef js_url = JSStringCreateWithUTF8CString(module_key != nullptr ? module_key : "script");
    JSValueRef exc = nullptr;
    JSEvaluateScript(st->ctx, js_src, nullptr, js_url, 1, &exc);
    JSStringRelease(js_url);
    JSStringRelease(js_src);
    if (exc != nullptr) {
        if (out_error != nullptr) {
            const std::string err = format_exception(st->ctx, exc);
            mde_buffer_copy_bytes(err.data(), err.size(), out_error);
        }
        return MDE_ERR_JS_EXCEPTION;
    }
    return MDE_OK;
}

mde_status_t jsc_evict_module(void* raw_ctx, const char* ability_name) {
    auto* st = static_cast<JscState*>(raw_ctx);
    if (st->ctx == nullptr || ability_name == nullptr) return MDE_OK;
    JSObjectRef global = JSContextGetGlobalObject(st->ctx);
    JSStringRef mod_key = JSStringCreateWithUTF8CString("__mdeModules");
    JSValueRef mods_val = JSObjectGetProperty(st->ctx, global, mod_key, nullptr);
    JSStringRelease(mod_key);
    if (JSValueIsObject(st->ctx, mods_val)) {
        JSObjectRef mods = JSValueToObject(st->ctx, mods_val, nullptr);
        JSStringRef name = JSStringCreateWithUTF8CString(ability_name);
        JSObjectDeleteProperty(st->ctx, mods, name, nullptr);
        JSStringRelease(name);
    }
    return MDE_OK;
}

mde_status_t jsc_invoke_ability(void* raw_ctx, const char* call_id, const char* ability, const char* api,
                                const char* params_json, size_t params_len, const char* const*, size_t,
                                mde_call_emit_fn emit, void* emit_user_data) {
    auto* st = static_cast<JscState*>(raw_ctx);
    if (st->ctx == nullptr) return MDE_ERR_NOT_READY;
    JSObjectRef global = JSContextGetGlobalObject(st->ctx);
    JSStringRef mod_key = JSStringCreateWithUTF8CString("__mdeModules");
    JSValueRef mods_val = JSObjectGetProperty(st->ctx, global, mod_key, nullptr);
    JSStringRelease(mod_key);
    if (!JSValueIsObject(st->ctx, mods_val)) return MDE_ERR_NOT_FOUND;

    JSObjectRef mods = JSValueToObject(st->ctx, mods_val, nullptr);
    JSStringRef ab_key = JSStringCreateWithUTF8CString(ability);
    JSValueRef ab_val = JSObjectGetProperty(st->ctx, mods, ab_key, nullptr);
    JSStringRelease(ab_key);
    if (!JSValueIsObject(st->ctx, ab_val)) return MDE_ERR_NOT_FOUND;

    JSObjectRef ab_obj = JSValueToObject(st->ctx, ab_val, nullptr);
    JSStringRef api_key = JSStringCreateWithUTF8CString(api);
    JSValueRef fn_val = JSObjectGetProperty(st->ctx, ab_obj, api_key, nullptr);
    JSStringRelease(api_key);
    if (!JSValueIsObject(st->ctx, fn_val)) return MDE_ERR_NOT_FOUND;
    JSObjectRef fn = JSValueToObject(st->ctx, fn_val, nullptr);
    if (!JSObjectIsFunction(st->ctx, fn)) return MDE_ERR_NOT_FOUND;

    const std::string pjson(params_json != nullptr ? params_json : "{}", params_len > 0 ? params_len : 2);
    JSStringRef pstr = JSStringCreateWithUTF8CString(pjson.c_str());
    JSValueRef arg0 = JSValueMakeFromJSONString(st->ctx, pstr);
    JSStringRelease(pstr);
    if (arg0 == nullptr) arg0 = JSObjectMake(st->ctx, nullptr, nullptr);

    JSValueRef exc = nullptr;
    JSValueRef result = JSObjectCallAsFunction(st->ctx, fn, ab_obj, 1, &arg0, &exc);
    if (exc != nullptr) {
        const std::string err = format_exception(st->ctx, exc);
        emit(call_id, MDE_EVENT_ERROR, "", err.data(), err.size(), MDE_ERR_JS_EXCEPTION, emit_user_data);
        return MDE_OK;
    }

    if (JSValueIsObject(st->ctx, result)) {
        JSObjectRef res_obj = JSValueToObject(st->ctx, result, nullptr);
        JSStringRef then_key = JSStringCreateWithUTF8CString("then");
        JSValueRef then_val = JSObjectGetProperty(st->ctx, res_obj, then_key, nullptr);
        JSStringRelease(then_key);
        if (JSValueIsObject(st->ctx, then_val)) {
            JSObjectRef then_fn = JSValueToObject(st->ctx, then_val, nullptr);
            if (JSObjectIsFunction(st->ctx, then_fn)) {
                auto on_ok = std::make_shared<PromiseBinding>();
                on_ok->state = st;
                on_ok->call_id = call_id;
                on_ok->emit = emit;
                on_ok->emit_user_data = emit_user_data;
                on_ok->is_error = false;
                auto on_err = std::make_shared<PromiseBinding>();
                on_err->state = st;
                on_err->call_id = call_id;
                on_err->emit = emit;
                on_err->emit_user_data = emit_user_data;
                on_err->is_error = true;
                on_err->fired = on_ok->fired;   /* one shared "settled" flag per Promise */
                JSObjectRef ok_fn = JSObjectMakeFunctionWithCallback(st->ctx, nullptr, &promise_settle_callback);
                JSObjectRef err_fn = JSObjectMakeFunctionWithCallback(st->ctx, nullptr, &promise_settle_callback);
                on_ok->sibling = err_fn;
                on_err->sibling = ok_fn;
                st->promise_bindings[ok_fn] = on_ok;
                st->promise_bindings[err_fn] = on_err;
                st->live_callbacks.fetch_add(1, std::memory_order_acq_rel);
                JSValueRef then_args[2] = {ok_fn, err_fn};
                JSValueRef then_exc = nullptr;
                JSObjectCallAsFunction(st->ctx, then_fn, res_obj, 2, then_args, &then_exc);
                if (then_exc != nullptr) {
                    st->promise_bindings.erase(ok_fn);
                    st->promise_bindings.erase(err_fn);
                    st->live_callbacks.fetch_sub(1, std::memory_order_acq_rel);
                    const std::string err = format_exception(st->ctx, then_exc);
                    emit(call_id, MDE_EVENT_ERROR, "", err.data(), err.size(), MDE_ERR_JS_EXCEPTION, emit_user_data);
                }
                return MDE_OK;
            }
        }
    }

    const std::string payload = js_value_to_json(st->ctx, result);
    emit(call_id, MDE_EVENT_RESULT, "", payload.data(), payload.size(), MDE_OK, emit_user_data);
    return MDE_OK;
}

void jsc_set_host_bridge(void* raw_ctx, mde_reverse_sync_fn sync_fn, mde_reverse_async_fn async_fn,
                         void* bridge_user_data) {
    auto* st = static_cast<JscState*>(raw_ctx);
    st->host_sync = sync_fn;
    st->host_async = async_fn;
    st->bridge_user_data = bridge_user_data;
}

// Documented no-op: JavaScriptCore drains microtasks before returning from outermost API calls.
void jsc_drain_microtasks(void*) {}

size_t jsc_live_callbacks(void* raw_ctx) {
    auto* st = static_cast<JscState*>(raw_ctx);
    return st->live_callbacks.load(std::memory_order_acquire);
}

void jsc_destroy(void* raw_ctx) {
    auto* st = static_cast<JscState*>(raw_ctx);
    release_context(st);
    delete st;
}

}  // namespace

extern "C" mde_status_t mde_make_jsc_runtime_port(mde_js_runtime_port_t* out_port) {
    if (out_port == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    *out_port = mde_js_runtime_port_t{};
    auto* st = new JscState();
    if (jsc_reset_context(st) != MDE_OK) {
        delete st;
        return MDE_ERR_INTERNAL;
    }
    out_port->ctx = st;
    out_port->reset_context = &jsc_reset_context;
    out_port->eval_script = &jsc_eval_script;
    out_port->evict_module = &jsc_evict_module;
    out_port->invoke_ability = &jsc_invoke_ability;
    out_port->set_host_bridge = &jsc_set_host_bridge;
    out_port->drain_microtasks = &jsc_drain_microtasks;
    out_port->live_callbacks = &jsc_live_callbacks;
    out_port->destroy = &jsc_destroy;
    out_port->set_deadline = nullptr;  // JSC exposes no public interrupt API
    return MDE_OK;
}
