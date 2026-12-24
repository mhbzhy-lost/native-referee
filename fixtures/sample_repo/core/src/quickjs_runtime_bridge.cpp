// Reverse host bridge (globalThis.__mdeHost), pending reply registry, and interrupt polling
// split from quickjs_runtime.cpp.
#include "quickjs_runtime_internal.hpp"

#include <algorithm>
#include <chrono>
#include <unordered_set>

#if defined(MDE_WITH_BUILTIN_QUICKJS) && MDE_WITH_BUILTIN_QUICKJS

namespace mde::qjs {

namespace {
std::mutex g_pending_mu;
std::unordered_set<PendingReply*> g_pending;
}  // namespace

// ---- Reverse host bridge: globalThis.__mdeHost ----------------------------------------------

struct HostCall {
    std::string ability;
    std::string api;
    std::string params;
};

bool parse_host_call(JSContext* ctx, int argc, JSValueConst* argv, bool with_callback, HostCall& out,
                     JSValueConst* out_callback) {
    if (argc < (with_callback ? 4 : 3) || !JS_IsString(argv[0]) || !JS_IsString(argv[1]) ||
        (with_callback && !JS_IsFunction(ctx, argv[3]))) {
        JS_ThrowTypeError(ctx, with_callback
                                   ? "__mdeHost.asyncCall(ability: string, api: string, params, onReply: function)"
                                   : "__mdeHost.syncCall(ability: string, api: string, params)");
        return false;
    }
    out.ability = to_std_string(ctx, argv[0]);
    out.api = to_std_string(ctx, argv[1]);
    out.params = safe_json(ctx, argv[2]);
    if (with_callback) {
        *out_callback = argv[3];
    }
    return true;
}

JSValue reply_from_object(JSContext* ctx, const mini_json::Value& reply) {
    const std::string json = mini_json::dump(reply);
    return JS_ParseJSON(ctx, json.data(), json.size(), "<mdeHost>");
}

// Bridge-level failure as a raw host envelope (what the engine synthesizes for a failed reverse call).
mini_json::Value bridge_error_envelope(const std::string& message) {
    mini_json::Value envelope = mini_json::Value::make_object();
    envelope.set("status_code", mini_json::Value(static_cast<int64_t>(112)));
    envelope.set("type", mini_json::Value(std::string("error")));
    envelope.set("error_code", mini_json::Value(static_cast<int64_t>(MDE_ERR_HOST_BRIDGE)));
    envelope.set("message", mini_json::Value(message));
    envelope.set("data", mini_json::Value(nullptr));
    return envelope;
}

// Bridge-level failure of the synchronous bridge: {ok:false,code:12[,message]}.
JSValue bridge_failure(JSContext* ctx, const std::string& message) {
    mini_json::Value reply = mini_json::Value::make_object();
    reply.set("ok", mini_json::Value(false));
    reply.set("code", mini_json::Value(static_cast<int64_t>(MDE_ERR_HOST_BRIDGE)));
    if (!message.empty()) {
        reply.set("message", mini_json::Value(message));
    }
    return reply_from_object(ctx, reply);
}

// Host envelope {"status_code","type","data"} -> {ok:true,data} | {ok:false,original_status_code[,error_code]
// [,message]}. A negative / missing status code or an unusable envelope is a bridge failure (code 12).
JSValue envelope_to_reply(JSContext* ctx, const char* what, mde_status_t status, const char* envelope_json,
                          size_t envelope_len) {
    mini_json::Value envelope;
    std::string parse_error;
    if (status != MDE_OK) {
        return bridge_failure(ctx, std::string(what) + ": host bridge failed with status " + std::to_string(status));
    }
    if (envelope_json == nullptr || !mini_json::parse(envelope_json, envelope_len, envelope, parse_error) ||
        !envelope.is_object()) {
        return bridge_failure(ctx, std::string(what) + ": malformed host envelope");
    }
    const mini_json::Value* code = envelope.find("status_code");
    if (code == nullptr || !code->is_int()) {
        return bridge_failure(ctx, std::string(what) + ": host envelope lacks an integer status_code");
    }
    if (code->as_int() < 0) {
        return bridge_failure(ctx, std::string(what) + ": host returned a negative status_code");
    }
    if (code->as_int() == 0 && envelope.find("data") != nullptr) {
        mini_json::Value reply = mini_json::Value::make_object();
        reply.set("ok", mini_json::Value(true));
        reply.set("data", *envelope.find("data"));
        return reply_from_object(ctx, reply);
    }
    mini_json::Value reply = mini_json::Value::make_object();
    reply.set("ok", mini_json::Value(false));
    reply.set("original_status_code", *code);
    if (const mini_json::Value* error_code = envelope.find("error_code")) {
        reply.set("error_code", *error_code);
    }
    if (const mini_json::Value* message = envelope.find("message")) {
        reply.set("message", *message);
    }
    return reply_from_object(ctx, reply);
}

int64_t envelope_status_code(const mini_json::Value& envelope) {
    const mini_json::Value* code = envelope.is_object() ? envelope.find("status_code") : nullptr;
    return code != nullptr && code->is_int() ? code->as_int() : -1;
}

// Raw host envelope (the callback sees exactly what the host answered); unusable replies become a 112 envelope.
mini_json::Value raw_envelope(mde_status_t status, const char* envelope_json, size_t envelope_len) {
    if (status != MDE_OK) {
        return bridge_error_envelope("reverse async: host invoke_async failed");
    }
    if (envelope_json == nullptr || envelope_len == 0) {
        return bridge_error_envelope("reverse async: empty host envelope");
    }
    mini_json::Value envelope;
    std::string parse_error;
    if (!mini_json::parse(envelope_json, envelope_len, envelope, parse_error) || !envelope.is_object()) {
        return bridge_error_envelope("reverse async: malformed host envelope");
    }
    return envelope;
}

void deliver_host_reply(PendingReply* raw, mde_status_t status, const char* envelope_json, size_t envelope_len);

void host_reply_trampoline(const char* envelope_json, size_t envelope_len, void* user_data) {
    deliver_host_reply(static_cast<PendingReply*>(user_data), MDE_OK, envelope_json, envelope_len);
}

// Same protocol as the engine (terminal_status_code): < 0 malformed and >= 99 FINISH / ERROR / RELEASE end the
// continuation; NONE (0) is a no-op frame and 1..98 are intermediate stream chunks.
bool is_terminal_envelope(const mini_json::Value& envelope) {
    const int64_t code = envelope_status_code(envelope);
    return code < 0 || code >= 99;
}

void release_pending(std::shared_ptr<PendingReply>& pending) {
    {
        std::lock_guard<std::mutex> lock(g_pending_mu);
        g_pending.erase(pending.get());
    }
    JS_FreeValue(pending->shell->ctx, pending->on_reply);
    if (pending->call != nullptr) {
        pending->call->release();
    }
    pending.reset();
}

void release_pending_replies(Shell& sh) {
    for (std::shared_ptr<PendingReply>& pending : sh.pending_replies) {
        release_pending(pending);
    }
    sh.pending_replies.clear();
}

// Reverse-reply continuation: an Actor-thread QuickJS entry of its own unless it runs inline inside a port
// entry (the host answered before asyncCall returned), in which case the outer entry already anchored the
// stack. A terminal envelope releases the callback before it runs (so a nested release notification for the
// same callback is dropped and the callback fires exactly once); an intermediate reply keeps it pinned.
void deliver_host_reply(PendingReply* raw, mde_status_t status, const char* envelope_json, size_t envelope_len) {
    {
        std::lock_guard<std::mutex> lock(g_pending_mu);
        if (g_pending.count(raw) == 0) {
            return;  // already released (settlement / reset_context / destroy) or already delivered: late reply
        }
    }
    Shell& sh = *raw->shell;
    auto it = std::find_if(sh.pending_replies.begin(), sh.pending_replies.end(),
                           [raw](const std::shared_ptr<PendingReply>& p) { return p.get() == raw; });
    if (it == sh.pending_replies.end()) {
        return;
    }
    std::shared_ptr<PendingReply> pending = *it;
    const bool outer_entry = sh.entry_depth > 0;
    if (!outer_entry) {
        enter(sh);
    }
    JSContext* ctx = sh.ctx;
    const mini_json::Value envelope = raw_envelope(status, envelope_json, envelope_len);
    if (envelope_status_code(envelope) == 0) {  // NONE: a no-op frame, neither handed to the callback nor releasing it
        if (!outer_entry) {
            --sh.entry_depth;
        }
        return;
    }
    const bool terminal = is_terminal_envelope(envelope);
    if (terminal) {  // claim before invoking: the callback cannot run twice
        {
            std::lock_guard<std::mutex> lock(g_pending_mu);
            g_pending.erase(raw);
        }
        sh.pending_replies.erase(it);
    }
    if (pending->in_callback) {
        // Synchronous re-entry: the continuation itself settled its own call (events.result() from inside an
        // intermediate callback, or the callback threw) and the release notification came back through this
        // very record while its JS frame (or the microtasks it queued) is still running. Never invoke the
        // callback again from under itself: the outer invocation releases the record once it returns. A
        // re-entry that is not terminal was not claimed above: unregister it now so no zombie entry stays
        // behind in the registries (F-696db3fd4ed0).
        pending->claimed_during_callback = true;
        if (!terminal) {
            {
                std::lock_guard<std::mutex> lock(g_pending_mu);
                g_pending.erase(raw);
            }
            sh.pending_replies.erase(it);
        }
        if (!outer_entry) {
            --sh.entry_depth;
        }
        return;
    }
    Call* const previous_call = sh.current_call;
    Call* owner = pending->call != nullptr && !pending->call->terminal ? pending->call : nullptr;
    sh.current_call = owner;
    JSValue reply = reply_from_object(ctx, envelope);
    JSValue callback = JS_DupValue(ctx, pending->on_reply);
    JSValueConst args[1] = {reply};
    pending->in_callback = true;
    JSValue result = JS_Call(ctx, callback, JS_UNDEFINED, 1, args);
    const bool failed = JS_IsException(result);
    JS_FreeValue(ctx, result);
    JS_FreeValue(ctx, callback);
    JS_FreeValue(ctx, reply);
    sh.current_call = previous_call;
    if (failed) {
        const std::string detail = capture_exception(ctx);
        if (owner != nullptr && !owner->terminal) {
            settle_error_detail(*owner, detail);  // may re-enter this record with the release envelope
        }
    }
    // The continuation may have queued promise reactions: run them (bounded) under the owning call while
    // this record still retains it. The record stays marked in-callback for that drain too, so a release
    // notification triggered by one of those reactions is treated as a re-entry instead of invoking the
    // callback again from inside its own microtasks (F-696db3fd4ed0).
    run_pending_jobs(sh, owner);
    pending->in_callback = false;
    if (terminal || pending->claimed_during_callback) {
        JS_FreeValue(ctx, pending->on_reply);
        if (pending->call != nullptr) {
            pending->call->release();
        }
        pending->on_reply = JS_UNDEFINED;  // released: the local shared_ptr only keeps the record alive
        pending->call = nullptr;
    }
    if (!outer_entry) {
        --sh.entry_depth;
    }
}

// __mdeHost.syncCall(ability, api, params) -> reply object (see envelope_to_reply). The engine's bridge
// already maps the host envelope to {ok,...}; such an object is returned as is.
JSValue host_sync_call(JSContext* ctx, JSValueConst /*this_val*/, int argc, JSValueConst* argv) {
    Shell& sh = shell_of(ctx);
    HostCall call;
    JSValueConst callback = JS_UNDEFINED;
    if (!parse_host_call(ctx, argc, argv, false, call, &callback)) {
        return JS_EXCEPTION;
    }
    if (sh.sync_fn == nullptr) {
        return bridge_failure(ctx, std::string());
    }
    mde_buffer_t envelope{};
    const mde_status_t status = sh.sync_fn(sh.bridge_user_data, call.ability.c_str(), call.api.c_str(),
                                            call.params.data(), call.params.size(), &envelope);
    mini_json::Value parsed;
    std::string parse_error;
    const bool mapped = status == MDE_OK && envelope.data != nullptr &&
                        mini_json::parse(envelope.data, envelope.len, parsed, parse_error) && parsed.is_object() &&
                        parsed.find("ok") != nullptr && parsed.find("ok")->is_bool();
    JSValue reply = mapped ? JS_ParseJSON(ctx, envelope.data, envelope.len, "<mdeHost>")
                           : envelope_to_reply(ctx, "reverse sync", status, envelope.data, envelope.len);
    mde_buffer_free(&envelope);
    return reply;
}

// __mdeHost.asyncCall(ability, api, params, onReply) -> undefined; onReply(rawEnvelope) exactly once per
// host reply while the callback is pinned, then released on the terminal one.
JSValue host_async_call(JSContext* ctx, JSValueConst /*this_val*/, int argc, JSValueConst* argv) {
    Shell& sh = shell_of(ctx);
    HostCall call;
    JSValueConst callback = JS_UNDEFINED;
    if (!parse_host_call(ctx, argc, argv, true, call, &callback)) {
        return JS_EXCEPTION;
    }
    if (sh.async_fn == nullptr) {
        JSValue reply = reply_from_object(ctx, bridge_error_envelope("reverse async: host bridge unavailable"));
        JSValueConst args[1] = {reply};
        JSValue result = JS_Call(ctx, callback, JS_UNDEFINED, 1, args);
        const bool failed = JS_IsException(result);
        JS_FreeValue(ctx, result);
        JS_FreeValue(ctx, reply);
        return failed ? JS_EXCEPTION : JS_UNDEFINED;
    }
    auto pending = std::make_shared<PendingReply>(PendingReply{&sh, JS_DupValue(ctx, callback), sh.current_call});
    if (pending->call != nullptr) {
        pending->call->retain();
    }
    sh.pending_replies.push_back(pending);
    {
        std::lock_guard<std::mutex> lock(g_pending_mu);
        g_pending.insert(pending.get());
    }
    const mde_status_t status = sh.async_fn(sh.bridge_user_data, call.ability.c_str(), call.api.c_str(),
                                            call.params.data(), call.params.size(), &host_reply_trampoline,
                                            pending.get());
    if (status != MDE_OK) {
        deliver_host_reply(pending.get(), status, nullptr, 0);  // no reply will ever arrive: fail the continuation now
    }
    return JS_UNDEFINED;
}

uint64_t steady_now_ns() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

// Interrupt poll (every ~10k bytecodes and at every JS call entry): an expired deadline aborts the running
// script with an uncatchable "interrupted" error, so a synchronous infinite loop fails its call instead of
// wedging the Actor thread (and mde_engine_destroy, which joins it). The abort is recorded: a Promise
// reaction swallows its exception, so the drains check `interrupted` after every job (F-6e784d3ba0c0).
int on_poll_interrupt(JSRuntime*, void* opaque) {
    Shell& sh = *static_cast<Shell*>(opaque);
    const uint64_t deadline = sh.deadline_ns.load(std::memory_order_relaxed);
    if (deadline != 0 && steady_now_ns() >= deadline) {
        sh.interrupted = true;
        return 1;
    }
    return 0;
}

// ---- Boot / teardown ------------------------------------------------------------------------

bool install_host(Shell& sh) {
    JSContext* ctx = sh.ctx;
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue host = JS_NewObjectProto(ctx, JS_NULL);
    JSValue sync_call = JS_NewCFunction(ctx, host_sync_call, "syncCall", 3);
    JSValue async_call = JS_NewCFunction(ctx, host_async_call, "asyncCall", 4);
    bool ok = JS_IsObject(host) && JS_IsFunction(ctx, sync_call) && JS_IsFunction(ctx, async_call);
    ok = define_property(ctx, host, "syncCall", sync_call) && ok;
    ok = define_property(ctx, host, "asyncCall", async_call) && ok;
    ok = define_property(ctx, global, "__mdeHost", host) && ok;
    JS_FreeValue(ctx, global);
    return ok;
}


}  // namespace mde::qjs

#endif  // MDE_WITH_BUILTIN_QUICKJS
