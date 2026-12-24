// Legacy JS dual-contract shim, QuickJS helpers, events object, and reverse host bridge
// split from legacy_runtime_port.cpp.
#include "legacy_runtime_internal.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <optional>
#include <unordered_set>

#if defined(__APPLE__) || defined(__linux__)
#include <pthread.h>
#endif

namespace compat::legacy {

namespace {
std::mutex g_pending_mu;
std::unordered_set<PendingReply*> g_pending;
}  // namespace

constexpr size_t kNativeStackReserveBytes = 64u << 10;
constexpr size_t kMinClampedStackBytes = 32u << 10;

// Legacy JS dual-contract shim injected on every fresh context.
// Bridges existing Example dynamic ability bundles (dist-ability/base.iife.js) onto MDE's native runtime:
//   - globalThis.window -> globalThis
//   - globalThis.__mdeModules + globalThis.__mdeRegister
//   - globalThis.__dynamicAbilityModules
//   - globalThis.__legacy_bridge__ -> globalThis.__mdeHost (syncCall 3/4-arg & asyncCall)
//   - globalThis.AbilityEntry ({ call, onResult, onError }) backed by native settlement hooks
constexpr const char* kLegacyDualContractShim = R"JS(
(function(g) {
  if (!g.globalThis) { g.globalThis = g; }
  if (!g.window) { g.window = g; }
  if (!g.__mdeModules || typeof g.__mdeModules !== 'object') {
    g.__mdeModules = Object.create(null);
  }
  if (!g.__dynamicAbilityModules || typeof g.__dynamicAbilityModules !== 'object') {
    g.__dynamicAbilityModules = Object.create(null);
  }
  if (!g.__mdeRegister) {
    g.__mdeRegister = function(ability, handlers) {
      if (typeof ability !== 'string' || !handlers || typeof handlers !== 'object') {
        throw new TypeError('__mdeRegister(ability: string, handlers: object)');
      }
      var mod = Object.create(null);
      var keys = Object.keys(handlers);
      for (var i = 0; i < keys.length; ++i) {
        mod[keys[i]] = handlers[keys[i]];
      }
      g.__mdeModules[ability] = mod;
    };
  }
  if (!g.__mdeLegacyPending || typeof g.__mdeLegacyPending !== 'object') {
    g.__mdeLegacyPending = Object.create(null);
  }
  if (!g.__legacy_bridge__) {
    g.__legacy_bridge__ = {
      syncCall: function(ability, api, params, cb) {
        var host = g.__mdeHost;
        var res = null;
        if (!host || typeof host.syncCall !== 'function') {
          res = { error: true, statusCode: 100, code: 'NO_HOST_BRIDGE', msg: 'host bridge unavailable' };
        } else {
          res = host.syncCall(String(ability), String(api), params === undefined ? {} : params);
          if (res && typeof res === 'object' && res.statusCode === undefined && res.status_code === undefined && !res.error) {
            if (res.ok === true && res.data !== undefined) {
              res = { statusCode: 0, type: 'result', data: res.data };
            } else if (res.ok === false) {
              res = { error: true, statusCode: res.original_status_code || res.error_code || 100, code: String(res.error_code || ''), msg: res.message || '', data: null };
            } else {
              res = { statusCode: 0, type: 'result', data: res };
            }
          }
        }
        if (typeof cb === 'function') {
          cb(res);
          return undefined;
        }
        return res;
      },
      asyncCall: function(ability, api, params, cb) {
        var host = g.__mdeHost;
        if (!host || typeof host.asyncCall !== 'function') {
          if (typeof cb === 'function') {
            cb({ error: true, statusCode: 100, type: 'result', data: null, code: 'NO_HOST_BRIDGE', msg: 'host bridge unavailable' });
            cb({ statusCode: 99, type: 'result', data: null, code: '', msg: '' });
          }
          return undefined;
        }
        return host.asyncCall(String(ability), String(api), params === undefined ? {} : params, cb);
      }
    };
  }
  if (!g.AbilityEntry) {
    g.AbilityEntry = {
      call: function(props) {
        if (!props || typeof props !== 'object') { return; }
        var uuid = String(props.uuid || '');
        var ability = String(props.ability || '');
        var api = String(props.api || '');
        var params = props.params === undefined ? {} : props.params;
        var events = props.events || {};
        var mod = g.__dynamicAbilityModules[ability] || g.__mdeModules[ability];
        if (!mod || typeof mod[api] !== 'function') {
          this.onError({ uuid: uuid, error: { code: 5, message: 'ability api not found: ' + ability + '.' + api, detail: null } });
          return;
        }
        try {
          var ret = mod[api](params, events);
          if (ret && typeof ret.then === 'function') {
            var self = this;
            ret.then(
              function(val) { self.onResult({ uuid: uuid, result: val }); },
              function(err) { self.onError({ uuid: uuid, error: err }); }
            );
          } else if (ret !== undefined) {
            this.onResult({ uuid: uuid, result: ret });
          }
        } catch (e) {
          this.onError({
            uuid: uuid,
            error: {
              name: (e && e.name) ? String(e.name) : 'Error',
              message: (e && e.message) ? String(e.message) : String(e),
              stack: (e && e.stack) ? String(e.stack) : null
            }
          });
        }
      },
      onResult: function(payload) {
        if (g.__mdeLegacySettleResult && payload && typeof payload === 'object') {
          g.__mdeLegacySettleResult(String(payload.uuid || ''), payload.result);
        }
      },
      onError: function(payload) {
        if (g.__mdeLegacySettleError && payload && typeof payload === 'object') {
          g.__mdeLegacySettleError(String(payload.uuid || ''), payload.error);
        }
      }
    };
  }
})(typeof globalThis !== 'undefined' ? globalThis : this);
)JS";

void drop_exception(JSContext* ctx) {
    JSValue exc = JS_GetException(ctx);
    if (!JS_IsNull(exc) && !JS_IsUndefined(exc)) {
        JS_FreeValue(ctx, exc);
    }
}

std::string to_std_string(JSContext* ctx, JSValueConst str) {
    size_t len = 0;
    const char* cstr = JS_ToCStringLen(ctx, &len, str);
    std::string out = cstr != nullptr ? std::string(cstr, len) : std::string();
    if (cstr != nullptr) {
        JS_FreeCString(ctx, cstr);
    }
    return out;
}

std::optional<size_t> thread_stack_headroom() {
#if defined(__APPLE__)
    const pthread_t self = pthread_self();
    const char* base = static_cast<const char*>(pthread_get_stackaddr_np(self));
    const size_t size = pthread_get_stacksize_np(self);
    char probe = 0;
    const ptrdiff_t delta = &probe - base;
    if (delta >= 0) {
        return size_t{0};
    }
    const size_t used = static_cast<size_t>(-(delta + 1)) + 1;
    return used >= size ? size_t{0} : size - used;
#elif defined(__linux__)
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) != 0) {
        return std::nullopt;
    }
    void* low = nullptr;
    size_t size = 0;
    if (pthread_attr_getstack(&attr, &low, &size) != 0) {
        pthread_attr_destroy(&attr);
        return std::nullopt;
    }
    pthread_attr_destroy(&attr);
    char probe = 0;
    const ptrdiff_t offset = &probe - static_cast<const char*>(low);
    return offset > 0 && static_cast<size_t>(offset) < size ? static_cast<size_t>(offset) : size_t{0};
#else
    return std::nullopt;
#endif
}

size_t clamp_js_stack(size_t configured, const std::optional<size_t>& headroom) {
    if (!headroom.has_value()) {
        return configured;
    }
    const size_t beyond_reserve =
        *headroom > kNativeStackReserveBytes ? *headroom - kNativeStackReserveBytes : 0;
    const size_t shrinking_floor = std::min(*headroom / 2, kMinClampedStackBytes);
    return std::min(configured, std::max(beyond_reserve, shrinking_floor));
}

void anchor_stack(Shell& sh) {
    if (sh.rt != nullptr) {
        JS_UpdateStackTop(sh.rt);
        JS_SetMaxStackSize(sh.rt, clamp_js_stack(sh.opts.max_stack_size_bytes, thread_stack_headroom()));
    }
}


uint64_t steady_now_ns() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

int interrupt_handler(JSRuntime* /*rt*/, void* opaque) {
    Shell* sh = static_cast<Shell*>(opaque);
    if (sh == nullptr) {
        return 0;
    }
    const uint64_t dl = sh->deadline_ns.load(std::memory_order_acquire);
    if (dl != 0 && steady_now_ns() >= dl) {
        sh->interrupted = true;
        return 1;
    }
    return 0;
}

std::string safe_json(JSContext* ctx, JSValueConst value) {
    JSValue text = JS_JSONStringify(ctx, value, JS_UNDEFINED, JS_UNDEFINED);
    if (JS_IsException(text) || JS_IsUndefined(text)) {
        drop_exception(ctx);
        JS_FreeValue(ctx, text);
        return "null";
    }
    std::string out = to_std_string(ctx, text);
    JS_FreeValue(ctx, text);
    return out;
}

mini_json::Value parse_json_or_null(const std::string& text) {
    mini_json::Value parsed;
    std::string err;
    return mini_json::parse(text, parsed, err) ? parsed : mini_json::Value(nullptr);
}

mini_json::Value make_error(mde_status_t code, const std::string& message, mini_json::Value detail) {
    mini_json::Value err = mini_json::Value::make_object();
    err.set("code", mini_json::Value(static_cast<int64_t>(code)));
    err.set("message", mini_json::Value(message));
    err.set("detail", detail);
    return err;
}

mini_json::Value exception_detail(JSContext* ctx, JSValueConst exc) {
    mini_json::Value detail = mini_json::Value::make_object();
    if (JS_IsError(ctx, exc)) {
        JSValue name = JS_GetPropertyStr(ctx, exc, "name");
        JSValue message = JS_GetPropertyStr(ctx, exc, "message");
        JSValue stack = JS_GetPropertyStr(ctx, exc, "stack");
        detail.set("name", mini_json::Value(JS_IsString(name) ? to_std_string(ctx, name) : std::string("Error")));
        detail.set("message", mini_json::Value(JS_IsString(message) ? to_std_string(ctx, message) : std::string()));
        detail.set("stack", JS_IsString(stack) ? mini_json::Value(to_std_string(ctx, stack)) : mini_json::Value(nullptr));
        JS_FreeValue(ctx, name);
        JS_FreeValue(ctx, message);
        JS_FreeValue(ctx, stack);
        drop_exception(ctx);
    } else {
        JSValue text = JS_JSONStringify(ctx, exc, JS_UNDEFINED, JS_UNDEFINED);
        mini_json::Value message(nullptr);
        if (!JS_IsException(text) && !JS_IsUndefined(text)) {
            message = parse_json_or_null(to_std_string(ctx, text));
        }
        JS_FreeValue(ctx, text);
        drop_exception(ctx);
        detail.set("name", mini_json::Value(std::string("Throw")));
        detail.set("message", message);
        detail.set("stack", mini_json::Value(nullptr));
    }
    return detail;
}

std::string capture_exception(JSContext* ctx) {
    JSValue exc = JS_GetException(ctx);
    std::string out = mini_json::dump(exception_detail(ctx, exc));
    JS_FreeValue(ctx, exc);
    return out;
}

void settle_error_detail(Call& call, const std::string& detail_json) {
    call.settle(MDE_EVENT_ERROR,
                mini_json::dump(make_error(MDE_ERR_JS_EXCEPTION, "JS exception",
                                           parse_json_or_null(detail_json))),
                MDE_ERR_JS_EXCEPTION);
}

void settle_error_value(JSContext* ctx, Call& call, JSValueConst value) {
    if (JS_IsError(ctx, value)) {
        call.settle(MDE_EVENT_ERROR,
                    mini_json::dump(make_error(MDE_ERR_JS_EXCEPTION, "JS exception", exception_detail(ctx, value))),
                    MDE_ERR_JS_EXCEPTION);
        return;
    }
    const std::string text = safe_json(ctx, value);
    const mini_json::Value parsed = parse_json_or_null(text);
    const mini_json::Value* code = parsed.is_object() ? parsed.find("code") : nullptr;
    if (code != nullptr && code->is_int()) {
        call.settle(MDE_EVENT_ERROR, text, MDE_ERR_JS_EXCEPTION);
        return;
    }
    std::string message = JS_IsString(value) ? to_std_string(ctx, value) : std::string("JS exception");
    const mini_json::Value detail = (parsed.is_object() || parsed.is_array()) ? parsed : mini_json::Value(nullptr);
    call.settle(MDE_EVENT_ERROR, mini_json::dump(make_error(MDE_ERR_JS_EXCEPTION, message, detail)),
                MDE_ERR_JS_EXCEPTION);
}

bool is_reserved_event(const std::string& name) {
    static const char* const kReserved[] = {"toJSON",     "emit",  "defer",      "result",    "error",
                                            "__proto__",  "then",  "catch",      "finally",   "constructor",
                                            "prototype"};
    return std::find_if(std::begin(kReserved), std::end(kReserved),
                        [&](const char* r) { return name == r; }) != std::end(kReserved);
}

JSClassID g_events_class_id = 0;
std::once_flag g_events_class_once;

void events_finalizer(JSRuntime* /*rt*/, JSValue val) {
    Call* call = static_cast<Call*>(JS_GetOpaque(val, g_events_class_id));
    if (call != nullptr) {
        call->release();
    }
}

Call* events_call(JSValueConst events) {
    return JS_IsObject(events) ? static_cast<Call*>(JS_GetOpaque(events, g_events_class_id)) : nullptr;
}

JSValue events_emit(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    Call* call = events_call(this_val);
    if (call == nullptr || argc < 1 || !JS_IsString(argv[0])) {
        return JS_FALSE;
    }
    const std::string name = to_std_string(ctx, argv[0]);
    if (call->terminal || is_reserved_event(name)) {
        return JS_FALSE;
    }
    call->emit_named(name, argc >= 2 ? safe_json(ctx, argv[1]) : std::string("null"));
    return JS_TRUE;
}

JSValue events_defer(JSContext* ctx, JSValueConst this_val, int /*argc*/, JSValueConst* /*argv*/) {
    Call* call = events_call(this_val);
    if (call != nullptr && !call->terminal) {
        call->deferred = true;
    }
    return JS_UNDEFINED;
}

JSValue events_result(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    Call* call = events_call(this_val);
    if (call != nullptr && !call->terminal) {
        call->settle(MDE_EVENT_RESULT, argc >= 1 ? safe_json(ctx, argv[0]) : std::string("null"), MDE_OK);
    }
    return JS_UNDEFINED;
}

JSValue events_error(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    Call* call = events_call(this_val);
    if (call != nullptr && !call->terminal) {
        if (argc >= 1) {
            settle_error_value(ctx, *call, argv[0]);
        } else {
            settle_error_detail(*call, "null");
        }
    }
    return JS_UNDEFINED;
}

JSValue explicit_event(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int /*magic*/,
                       JSValue* func_data) {
    Call* call = events_call(this_val);
    if (call != nullptr && !call->terminal) {
        call->emit_named(to_std_string(ctx, func_data[0]), argc >= 1 ? safe_json(ctx, argv[0]) : std::string("null"));
    }
    return JS_UNDEFINED;
}

JSValue promise_fulfilled(JSContext* ctx, JSValueConst /*this_val*/, int argc, JSValueConst* argv, int /*magic*/,
                          JSValue* func_data) {
    Call* call = events_call(func_data[0]);
    if (call != nullptr && !call->terminal) {
        call->settle(MDE_EVENT_RESULT, argc >= 1 ? safe_json(ctx, argv[0]) : std::string("null"), MDE_OK);
    }
    return JS_UNDEFINED;
}

JSValue promise_rejected(JSContext* ctx, JSValueConst /*this_val*/, int argc, JSValueConst* argv, int /*magic*/,
                         JSValue* func_data) {
    Call* call = events_call(func_data[0]);
    if (call != nullptr && !call->terminal) {
        if (argc >= 1) {
            settle_error_value(ctx, *call, argv[0]);
        } else {
            settle_error_detail(*call, "null");
        }
    }
    return JS_UNDEFINED;
}

bool define_prop(JSContext* ctx, JSValueConst obj, const char* key, JSValue val) {
    return JS_SetPropertyStr(ctx, obj, key, val) == 1;
}

JSValue make_events(JSContext* ctx, Shell& sh, Call* call, const char* const* explicit_events,
                    size_t explicit_event_count) {
    JSValue events = JS_NewObjectProtoClass(ctx, JS_NULL, sh.events_class_id);
    if (JS_IsException(events)) {
        return events;
    }
    JS_SetOpaque(events, call);
    call->retain();
    bool ok = define_prop(ctx, events, "emit", JS_NewCFunction(ctx, events_emit, "emit", 2));
    ok = define_prop(ctx, events, "defer", JS_NewCFunction(ctx, events_defer, "defer", 0)) && ok;
    ok = define_prop(ctx, events, "result", JS_NewCFunction(ctx, events_result, "result", 1)) && ok;
    ok = define_prop(ctx, events, "error", JS_NewCFunction(ctx, events_error, "error", 1)) && ok;
    for (size_t i = 0; ok && i < explicit_event_count; ++i) {
        const char* name = explicit_events[i];
        if (name == nullptr || is_reserved_event(name)) {
            continue;
        }
        JSValue key = JS_NewString(ctx, name);
        JSValue method = JS_NewCFunctionData(ctx, explicit_event, 1, 0, 1, &key);
        JS_FreeValue(ctx, key);
        ok = define_prop(ctx, events, name, method);
    }
    if (!ok) {
        JS_FreeValue(ctx, events);
        return JS_ThrowInternalError(ctx, "out of memory creating events");
    }
    return events;
}

void release_pending_reply(PendingReply* pr) {
    if (pr == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_pending_mu);
        g_pending.erase(pr);
    }
    if (pr->shell != nullptr && pr->shell->ctx != nullptr && !JS_IsUndefined(pr->on_reply)) {
        JS_FreeValue(pr->shell->ctx, pr->on_reply);
        pr->on_reply = JS_UNDEFINED;
    }
    if (pr->call != nullptr) {
        pr->call->release();
        pr->call = nullptr;
    }
}

void clear_pending_replies(Shell& sh) {
    std::vector<std::shared_ptr<PendingReply>> drained;
    drained.swap(sh.pending_replies);
    for (auto& pr : drained) {
        release_pending_reply(pr.get());
    }
}

// Mirror snake_case status_code -> camelCase statusCode on reverse envelopes so legacy JS bundles
// checking `env.statusCode` and MDE native JS checking `env.status_code` both work identically.
std::string mirror_envelope_keys(const char* json_str, size_t len) {
    if (json_str == nullptr || len == 0) {
        return "{}";
    }
    mini_json::Value env;
    std::string err;
    if (!mini_json::parse(json_str, len, env, err) || !env.is_object()) {
        return std::string(json_str, len);
    }
    const auto* sc = env.find("status_code");
    if (sc != nullptr && env.find("statusCode") == nullptr) {
        env.set("statusCode", *sc);
    }
    const auto* sc_camel = env.find("statusCode");
    if (sc_camel != nullptr && env.find("status_code") == nullptr) {
        env.set("status_code", *sc_camel);
    }
    return mini_json::dump(env);
}

void host_reply_callback(const char* envelope_json, size_t envelope_len, void* user_data) {
    PendingReply* pr = static_cast<PendingReply*>(user_data);
    {
        std::lock_guard<std::mutex> lock(g_pending_mu);
        if (g_pending.find(pr) == g_pending.end()) {
            return;
        }
    }
    Shell* sh = pr->shell;
    if (sh == nullptr || sh->ctx == nullptr || !sh->alive) {
        return;
    }
    bool is_terminal = false;
    const std::string normalized_env = mirror_envelope_keys(envelope_json, envelope_len);
    if (!normalized_env.empty()) {
        mini_json::Value env;
        std::string err;
        if (mini_json::parse(normalized_env, env, err) && env.is_object()) {
            const mini_json::Value* sc = env.find("status_code");
            if (sc == nullptr) {
                sc = env.find("statusCode");
            }
            if (sc != nullptr && sc->is_int()) {
                const int64_t code = sc->as_int();
                if (code == 99 || code >= 100) {
                    is_terminal = true;
                }
            }
        }
    }
    JSContext* ctx = sh->ctx;
    EntryGuard guard(*sh);
    JSValue arg = !normalized_env.empty()
                      ? JS_ParseJSON(ctx, normalized_env.data(), normalized_env.size(), "<host_reply>")
                      : JS_NULL;
    if (JS_IsException(arg)) {
        drop_exception(ctx);
        arg = JS_NULL;
    }
    Call* prev_call = sh->current_call;
    sh->current_call = pr->call;
    pr->in_callback = true;
    JSValue ret = JS_Call(ctx, pr->on_reply, JS_UNDEFINED, 1, &arg);
    pr->in_callback = false;
    sh->current_call = prev_call;
    JS_FreeValue(ctx, arg);
    if (JS_IsException(ret)) {
        if (pr->call != nullptr && !pr->call->terminal) {
            settle_error_detail(*pr->call, capture_exception(ctx));
        } else {
            drop_exception(ctx);
        }
    }
    JS_FreeValue(ctx, ret);
    if (is_terminal || pr->claimed_during_callback) {
        auto it = std::find_if(sh->pending_replies.begin(), sh->pending_replies.end(),
                               [&](const std::shared_ptr<PendingReply>& p) { return p.get() == pr; });
        if (it != sh->pending_replies.end()) {
            auto hold = *it;
            sh->pending_replies.erase(it);
            release_pending_reply(hold.get());
        }
    }
}

JSValue host_sync_call(JSContext* ctx, JSValueConst /*this_val*/, int argc, JSValueConst* argv) {
    Shell& sh = shell_of(ctx);
    if (sh.sync_fn == nullptr || argc < 2 || !JS_IsString(argv[0]) || !JS_IsString(argv[1])) {
        return JS_ThrowInternalError(ctx, "host sync bridge unavailable or invalid args");
    }
    const std::string ability = to_std_string(ctx, argv[0]);
    const std::string api = to_std_string(ctx, argv[1]);
    const std::string params = argc >= 3 ? safe_json(ctx, argv[2]) : std::string("{}");
    mde_buffer_t out{nullptr, 0};
    const mde_status_t st =
        sh.sync_fn(sh.bridge_user_data, ability.c_str(), api.c_str(), params.data(), params.size(), &out);
    JSValue parsed = JS_NULL;
    if (out.data != nullptr && out.len > 0) {
        parsed = JS_ParseJSON(ctx, out.data, out.len, "<host_sync>");
        if (JS_IsException(parsed)) {
            drop_exception(ctx);
            parsed = JS_NULL;
        }
    }
    mde_buffer_free(&out);
    if (st != MDE_OK && JS_IsNull(parsed)) {
        return JS_ThrowInternalError(ctx, "host syncCall failed");
    }
    return parsed;
}

JSValue host_async_call(JSContext* ctx, JSValueConst /*this_val*/, int argc, JSValueConst* argv) {
    Shell& sh = shell_of(ctx);
    if (sh.async_fn == nullptr || argc < 2 || !JS_IsString(argv[0]) || !JS_IsString(argv[1])) {
        return JS_UNDEFINED;
    }
    const std::string ability = to_std_string(ctx, argv[0]);
    const std::string api = to_std_string(ctx, argv[1]);
    const std::string params = argc >= 3 ? safe_json(ctx, argv[2]) : std::string("{}");
    JSValue cb = (argc >= 4 && JS_IsFunction(ctx, argv[3])) ? JS_DupValue(ctx, argv[3]) : JS_UNDEFINED;
    std::shared_ptr<PendingReply> pr;
    if (!JS_IsUndefined(cb)) {
        pr = std::make_shared<PendingReply>();
        pr->shell = &sh;
        pr->on_reply = cb;
        pr->call = sh.current_call;
        if (pr->call != nullptr) {
            pr->call->retain();
        }
        sh.pending_replies.push_back(pr);
        std::lock_guard<std::mutex> lock(g_pending_mu);
        g_pending.insert(pr.get());
    }
    const mde_status_t st = sh.async_fn(sh.bridge_user_data, ability.c_str(), api.c_str(), params.data(),
                                        params.size(), pr ? host_reply_callback : nullptr, pr.get());
    if (st != MDE_OK && pr) {
        auto it = std::find(sh.pending_replies.begin(), sh.pending_replies.end(), pr);
        if (it != sh.pending_replies.end()) {
            sh.pending_replies.erase(it);
        }
        release_pending_reply(pr.get());
    }
    return JS_UNDEFINED;
}

JSValue legacy_settle_result(JSContext* ctx, JSValueConst /*this_val*/, int argc, JSValueConst* argv) {
    Shell& sh = shell_of(ctx);
    if (argc < 1 || !JS_IsString(argv[0])) {
        return JS_UNDEFINED;
    }
    const std::string uuid = to_std_string(ctx, argv[0]);
    auto it = sh.active_legacy_calls.find(uuid);
    if (it == sh.active_legacy_calls.end()) {
        return JS_UNDEFINED;
    }
    Call* call = it->second;
    sh.active_legacy_calls.erase(it);
    if (!call->terminal) {
        call->settle(MDE_EVENT_RESULT, argc >= 2 ? safe_json(ctx, argv[1]) : std::string("null"), MDE_OK);
    }
    call->release();
    return JS_UNDEFINED;
}

JSValue legacy_settle_error(JSContext* ctx, JSValueConst /*this_val*/, int argc, JSValueConst* argv) {
    Shell& sh = shell_of(ctx);
    if (argc < 1 || !JS_IsString(argv[0])) {
        return JS_UNDEFINED;
    }
    const std::string uuid = to_std_string(ctx, argv[0]);
    auto it = sh.active_legacy_calls.find(uuid);
    if (it == sh.active_legacy_calls.end()) {
        return JS_UNDEFINED;
    }
    Call* call = it->second;
    sh.active_legacy_calls.erase(it);
    if (!call->terminal) {
        if (argc >= 2) {
            settle_error_value(ctx, *call, argv[1]);
        } else {
            settle_error_detail(*call, "null");
        }
    }
    call->release();
    return JS_UNDEFINED;
}

void install_globals(Shell& sh) {
    JSContext* ctx = sh.ctx;
    JSValue global = JS_GetGlobalObject(ctx);

    JSValue host = JS_NewObjectProto(ctx, JS_NULL);
    define_prop(ctx, host, "syncCall", JS_NewCFunction(ctx, host_sync_call, "syncCall", 3));
    define_prop(ctx, host, "asyncCall", JS_NewCFunction(ctx, host_async_call, "asyncCall", 4));
    define_prop(ctx, global, "__mdeHost", host);

    define_prop(ctx, global, "__mdeLegacySettleResult",
                JS_NewCFunction(ctx, legacy_settle_result, "__mdeLegacySettleResult", 2));
    define_prop(ctx, global, "__mdeLegacySettleError",
                JS_NewCFunction(ctx, legacy_settle_error, "__mdeLegacySettleError", 2));
    JS_FreeValue(ctx, global);

    JSValue shim_res = JS_Eval(ctx, kLegacyDualContractShim, std::strlen(kLegacyDualContractShim),
                               "<mde-legacy-shim>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(shim_res)) {
        drop_exception(ctx);
    }
    JS_FreeValue(ctx, shim_res);
}


}  // namespace compat::legacy
