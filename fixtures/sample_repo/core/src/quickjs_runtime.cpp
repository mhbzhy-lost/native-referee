// Built-in QuickJS runtime core (limits, stack anchoring, JSON, events, microtask drain, __mdeRegister).
// Host bridge lives in quickjs_runtime_bridge.cpp; port lifecycle/entries live in quickjs_runtime_port.cpp.
#include "quickjs_runtime_internal.hpp"

#include <algorithm>
#include <cstring>
#include <pthread.h>

#if defined(MDE_WITH_BUILTIN_QUICKJS) && MDE_WITH_BUILTIN_QUICKJS

namespace mde::qjs {

constexpr size_t kMinMemoryLimitBytes = 512u << 10;  // must still host JS_NewContext + intrinsics
constexpr size_t kMaxMemoryLimitBytes = 1ull << 30;
constexpr size_t kMinMaxStackSizeBytes = 128u << 10;
constexpr size_t kMaxMaxStackSizeBytes = 64ull << 20;
constexpr size_t kMinGCThresholdBytes = 64u << 10;
constexpr size_t kMaxGCThresholdBytes = 1ull << 30;
constexpr uint32_t kMinMicrotasks = 1;
constexpr uint32_t kMaxMicrotasks = 1u << 20;
// Native stack kept in reserve below the JS limit so the JS-level overflow check fires before the OS guard page.
constexpr size_t kNativeStackReserveBytes = 64u << 10;
// Floor for the clamped JS limit when the headroom is at most the reserve: a near-exhausted stack must still
// get a small usable limit instead of escaping the clamp with the full configured size.
constexpr size_t kMinClampedStackBytes = 32u << 10;

bool resolve_limit(size_t requested, size_t fallback, size_t lo, size_t hi, size_t& out) {
    out = requested == 0 ? fallback : requested;
    return out >= lo && out <= hi;
}

bool resolve_limits(const mde_quickjs_options_t* opts, Limits& out) {
    out = Limits{};
    if (opts == nullptr) {
        return true;
    }
    size_t microtasks = 0;
    const bool ok = resolve_limit(opts->memory_limit_bytes, kDefaultMemoryLimitBytes, kMinMemoryLimitBytes,
                                  kMaxMemoryLimitBytes, out.memory_limit_bytes) &&
                    resolve_limit(opts->max_stack_size_bytes, kDefaultMaxStackSizeBytes, kMinMaxStackSizeBytes,
                                  kMaxMaxStackSizeBytes, out.max_stack_size_bytes) &&
                    resolve_limit(opts->gc_threshold_bytes, kDefaultGCThresholdBytes, kMinGCThresholdBytes,
                                  kMaxGCThresholdBytes, out.gc_threshold_bytes) &&
                    resolve_limit(opts->max_microtasks, kDefaultMaxMicrotasks, kMinMicrotasks, kMaxMicrotasks,
                                  microtasks);
    out.max_microtasks = static_cast<uint32_t>(microtasks);
    return ok;
}

// ---- Small QuickJS helpers ------------------------------------------------------------------

void drop_exception(JSContext* ctx) {
    if (JS_HasException(ctx)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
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

// JS_EXCEPTION, making sure an exception is actually pending (QuickJS APIs only set one on real failures).
JSValue fail(JSContext* ctx) {
    if (!JS_HasException(ctx)) {
        return JS_ThrowInternalError(ctx, "quickjs runtime failure");
    }
    return JS_EXCEPTION;
}

// Bytes left between the current frame and this thread's stack limit; nullopt when the layout is unknown.
// pthread_get_stackaddr_np is Apple-only and reports the HIGH end of a downward-growing stack (base - probe
// bytes are already used, so `size - used` remain); glibc / bionic report the LOW end through
// pthread_getattr_np + pthread_attr_getstack, where the probe's offset from it is the headroom.
std::optional<size_t> thread_stack_headroom() {
#if defined(__APPLE__)
    const pthread_t self = pthread_self();
    const char* base = static_cast<const char*>(pthread_get_stackaddr_np(self));
    const size_t size = pthread_get_stacksize_np(self);
    char probe = 0;
    const ptrdiff_t delta = &probe - base;
    if (delta >= 0) {
        return size_t{0};  // at or above the reported base: nothing usable below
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

// Configured JS stack limit clamped under the real native headroom. An unknown layout keeps the configured
// limit. Below the reserve the limit shrinks with the headroom (half of it, capped at the floor) instead of
// jumping to a floor that may exceed what is actually left; above the reserve it is the surplus. Both
// branches are monotonic in the headroom and the result never exceeds it (F-ce104f77f5bf).
size_t clamp_js_stack(size_t configured, const std::optional<size_t>& headroom) {
    if (!headroom.has_value()) {
        return configured;
    }
    const size_t beyond_reserve =
        *headroom > kNativeStackReserveBytes ? *headroom - kNativeStackReserveBytes : 0;
    const size_t shrinking_floor = std::min(*headroom / 2, kMinClampedStackBytes);
    return std::min(configured, std::max(beyond_reserve, shrinking_floor));
}

// Top of every Actor-thread entry: QuickJS must know the current stack top (the runtime is created on the
// caller thread but driven from the Actor thread) and the JS limit must stay below the real headroom.
void anchor_stack(Shell& sh) {
    JS_UpdateStackTop(sh.rt);
    JS_SetMaxStackSize(sh.rt, clamp_js_stack(sh.limits.max_stack_size_bytes, thread_stack_headroom()));
}

void enter(Shell& sh) {
    if (sh.entry_depth == 0) {
        sh.interrupted = false;  // a new outermost entry: the engine re-armed (or lifted) the deadline for it
    }
    anchor_stack(sh);
    ++sh.entry_depth;
}


// ---- JSON -----------------------------------------------------------------------------------

// JSON.stringify replacer: BigInt becomes its decimal string at any depth; everything else passes through.
JSValue bigint_replacer(JSContext* ctx, JSValueConst /*this_val*/, int argc, JSValueConst* argv) {
    if (argc >= 2 && JS_IsBigInt(ctx, argv[1])) {
        return JS_ToString(ctx, argv[1]);
    }
    return argc >= 2 ? JS_DupValue(ctx, argv[1]) : JS_UNDEFINED;
}

// Safe JSON serialisation with JSON.stringify semantics (undefined / function / Symbol dropped, array holes
// and non-finite numbers -> null) plus the BigInt fallback. A value that cannot be serialised at all
// (circular reference, top-level undefined) degrades to "null" instead of failing the call.
std::string safe_json(JSContext* ctx, JSValueConst value) {
    JSValue replacer = JS_NewCFunction(ctx, bigint_replacer, "", 2);
    JSValue text = JS_IsException(replacer) ? JS_EXCEPTION : JS_JSONStringify(ctx, value, replacer, JS_UNDEFINED);
    JS_FreeValue(ctx, replacer);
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
    std::string parse_error;
    return mini_json::parse(text, parsed, parse_error) ? parsed : mini_json::Value(nullptr);
}

mini_json::Value make_error(mde_status_t code, const std::string& message, mini_json::Value detail) {
    mini_json::Value error = mini_json::Value::make_object();
    error.set("code", mini_json::Value(static_cast<int64_t>(code)));
    error.set("message", mini_json::Value(message));
    error.set("detail", detail);
    return error;
}

// The frozen Phase 2B error shape {name,message,stack} for a thrown value. Error instances surface their own
// properties; any other thrown value is wrapped as name "Throw" with the JSON-serialised value as message
// and a null stack.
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

// Takes the pending exception (owned by us) and serialises its {name,message,stack} detail.
std::string capture_exception(JSContext* ctx) {
    JSValue exc = JS_GetException(ctx);
    std::string out = mini_json::dump(exception_detail(ctx, exc));
    JS_FreeValue(ctx, exc);
    return out;
}

// ---- Settlement -----------------------------------------------------------------------------

void settle_error_detail(Call& call, const std::string& detail_json) {
    call.settle(MDE_EVENT_ERROR, mini_json::dump(make_error(MDE_ERR_JS_EXCEPTION, "JS exception",
                                                            parse_json_or_null(detail_json))),
                MDE_ERR_JS_EXCEPTION);
}

// events.error(v) / rejected promise reason. Error instances -> JS exception with {name,message,stack}
// detail; an engine-shaped error object (integer code) passes through verbatim; anything else becomes a JS
// exception whose message is the value (strings) and whose detail is the JSON-serialised value.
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
    std::string message = "JS exception";
    if (JS_IsString(value)) {
        message = to_std_string(ctx, value);
    }
    const mini_json::Value detail = (parsed.is_object() || parsed.is_array()) ? parsed : mini_json::Value(nullptr);
    call.settle(MDE_EVENT_ERROR, mini_json::dump(make_error(MDE_ERR_JS_EXCEPTION, message, detail)),
                MDE_ERR_JS_EXCEPTION);
}

// ---- events object --------------------------------------------------------------------------

// Reserved names never carry business events: they collide with Promise / Object protocol or the bridge's
// own channels. events.emit answers false for them and the explicit subscription list skips them.
bool is_reserved_event(const std::string& name) {
    static const char* const kReserved[] = {"toJSON",     "emit",  "defer",      "result",    "error",
                                            "__proto__",  "then",  "catch",      "finally",   "constructor",
                                            "prototype"};
    return std::find_if(std::begin(kReserved), std::end(kReserved),
                        [&](const char* reserved) { return name == reserved; }) != std::end(kReserved);
}

JSClassID g_events_class_id = 0;
std::once_flag g_events_class_once;

void events_finalizer(JSRuntime* /*rt*/, JSValue val) {
    Call* call = static_cast<Call*>(JS_GetOpaque(val, g_events_class_id));
    if (call != nullptr) {
        call->release();
    }
}

// `events` is a null-prototype object of a private class carrying its Call; a handler (or a closure that
// captured `events`) therefore always reaches the right call, whatever call is current at that moment.
Call* events_call(JSValueConst events) {
    if (!JS_IsObject(events)) {
        return nullptr;
    }
    return static_cast<Call*>(JS_GetOpaque(events, g_events_class_id));
}

Call* events_call_or_throw(JSContext* ctx, JSValueConst events, const char* method) {
    Call* call = events_call(events);
    if (call == nullptr) {
        JS_ThrowTypeError(ctx, "events.%s must be called on an events object", method);
    }
    return call;
}

std::string payload_json(JSContext* ctx, int argc, JSValueConst* argv) {
    return argc >= 1 ? safe_json(ctx, argv[0]) : std::string("null");
}

// The frozen {name,message,stack} detail of an abort whose exception never surfaced: promise_reaction_job
// swallows the handler's exception (even the uncatchable "interrupted" one), so a deadline that fires inside
// a reaction leaves nothing pending (F-6e784d3ba0c0).
const char* const kInterruptedDetail = R"({"name":"InternalError","message":"interrupted","stack":null})";
// A user `.then` transform queued by a discarded scope cannot run: its derived promise is rejected with the
// pinned-limit artefact, which is reported as what it is instead of as a stack overflow.
const char* const kDiscardedChainDetail =
    R"({"name":"InternalError","message":"promise chain discarded while dropping leaked microtasks","stack":null})";

std::string interrupted_detail(JSContext* ctx) {
    return JS_HasException(ctx) ? capture_exception(ctx) : std::string(kInterruptedDetail);
}

// Settles a non-terminal call with the abort detail; a settled or absent call only drops the pending
// exception, if any.
void fail_interrupted(JSContext* ctx, Call* call) {
    if (call != nullptr && !call->terminal) {
        settle_error_detail(*call, interrupted_detail(ctx));
    } else {
        drop_exception(ctx);
    }
}

// A reaction reached while discard_pending_jobs drops the queue under the pinned JS stack limit: nothing may
// be serialised or settled under that limit (F-f3ee6affca6d). A reaction owned by an in-flight call is
// deferred and replayed once the real limit is back; one owned by a settled call is dropped.
void defer_reaction(JSContext* ctx, Call* call, DeferredKind kind, const std::string& name, int argc,
                    JSValueConst* argv) {
    if (call == nullptr || call->terminal) {
        return;
    }
    DeferredSettlement item;
    item.call = call;
    call->retain();
    item.kind = kind;
    item.name = name;
    for (int i = 0; i < argc; ++i) {
        item.args.push_back(JS_DupValue(ctx, argv[i]));
    }
    shell_of(ctx).deferred_settlements.push_back(std::move(item));
}

// True for the InternalError QuickJS throws at a bytecode entry that failed the pinned-limit check.
bool is_pinned_overflow(JSContext* ctx, JSValueConst value) {
    if (!JS_IsError(ctx, value)) {
        return false;
    }
    JSValue message = JS_GetPropertyStr(ctx, value, "message");
    const bool pinned = JS_IsString(message) && to_std_string(ctx, message) == "stack overflow";
    JS_FreeValue(ctx, message);
    drop_exception(ctx);
    return pinned;
}

// events.emit(name, payload) -> true when the event was emitted; false for reserved names or after settlement.
JSValue events_emit(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    Call* call = events_call_or_throw(ctx, this_val, "emit");
    if (call == nullptr) {
        return JS_EXCEPTION;
    }
    if (argc < 1 || !JS_IsString(argv[0])) {
        return JS_ThrowTypeError(ctx, "events.emit(name: string, payload)");
    }
    const std::string name = to_std_string(ctx, argv[0]);
    if (call->terminal || is_reserved_event(name)) {
        return JS_FALSE;
    }
    call->emit_named(name, payload_json(ctx, argc - 1, argv + 1));
    return JS_TRUE;
}

// events.defer() -> undefined; the returned value is ignored and events.result()/events.error() settle.
JSValue events_defer(JSContext* ctx, JSValueConst this_val, int /*argc*/, JSValueConst* /*argv*/) {
    Call* call = events_call_or_throw(ctx, this_val, "defer");
    if (call == nullptr) {
        return JS_EXCEPTION;
    }
    if (!call->terminal) {
        call->deferred = true;
    }
    return JS_UNDEFINED;
}

// events.result(payload) -> undefined; settles the call with RESULT unless already settled.
JSValue events_result(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    Call* call = events_call_or_throw(ctx, this_val, "result");
    if (call == nullptr) {
        return JS_EXCEPTION;
    }
    if (!call->terminal) {
        call->settle(MDE_EVENT_RESULT, payload_json(ctx, argc, argv), MDE_OK);
    }
    return JS_UNDEFINED;
}

// events.error(error) -> undefined; settles the call with ERROR (see settle_error_value).
JSValue events_error(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    Call* call = events_call_or_throw(ctx, this_val, "error");
    if (call == nullptr) {
        return JS_EXCEPTION;
    }
    if (!call->terminal) {
        if (argc >= 1) {
            settle_error_value(ctx, *call, argv[0]);
        } else {
            settle_error_detail(*call, "null");
        }
    }
    return JS_UNDEFINED;
}

// events[name](payload) for an explicitly subscribed name; func_data[0] is the name.
JSValue explicit_event(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int /*magic*/,
                       JSValue* func_data) {
    Call* call = events_call_or_throw(ctx, this_val, "<event>");
    if (call == nullptr) {
        return JS_EXCEPTION;
    }
    if (shell_of(ctx).discarding_jobs) {
        defer_reaction(ctx, call, DeferredKind::kNamed, to_std_string(ctx, func_data[0]), argc, argv);
    } else if (!call->terminal) {
        call->emit_named(to_std_string(ctx, func_data[0]), payload_json(ctx, argc, argv));
    }
    return JS_UNDEFINED;
}

// Promise reactions attached to a returned thenable; func_data[0] is the events object.
JSValue promise_fulfilled(JSContext* ctx, JSValueConst /*this_val*/, int argc, JSValueConst* argv, int /*magic*/,
                          JSValue* func_data) {
    Call* call = events_call(func_data[0]);
    if (shell_of(ctx).discarding_jobs) {
        defer_reaction(ctx, call, DeferredKind::kFulfilled, std::string(), argc, argv);
    } else if (call != nullptr && !call->terminal) {
        call->settle(MDE_EVENT_RESULT, payload_json(ctx, argc, argv), MDE_OK);
    }
    return JS_UNDEFINED;
}

JSValue promise_rejected(JSContext* ctx, JSValueConst /*this_val*/, int argc, JSValueConst* argv, int /*magic*/,
                         JSValue* func_data) {
    Call* call = events_call(func_data[0]);
    if (shell_of(ctx).discarding_jobs) {
        defer_reaction(ctx, call, DeferredKind::kRejected, std::string(), argc, argv);
    } else if (call != nullptr && !call->terminal) {
        if (argc >= 1) {
            settle_error_value(ctx, *call, argv[0]);
        } else {
            settle_error_detail(*call, "null");
        }
    }
    return JS_UNDEFINED;
}

// Attaches the settlement reactions to a returned thenable; false (with an exception pending or already
// reported) when `then` could not be called.
bool attach_reactions(JSContext* ctx, JSValueConst events, JSValueConst then, JSValueConst thenable) {
    JSValue on_ok = JS_NewCFunctionData(ctx, promise_fulfilled, 1, 0, 1, &events);
    JSValue on_rejected = JS_NewCFunctionData(ctx, promise_rejected, 1, 0, 1, &events);
    JSValueConst args[2] = {on_ok, on_rejected};
    JSValue attached = (JS_IsException(on_ok) || JS_IsException(on_rejected))
                           ? JS_EXCEPTION
                           : JS_Call(ctx, then, thenable, 2, args);
    const bool ok = !JS_IsException(attached);
    JS_FreeValue(ctx, attached);
    JS_FreeValue(ctx, on_ok);
    JS_FreeValue(ctx, on_rejected);
    return ok;
}

// JS_SetPropertyStr consumes its value even on failure.
bool define_property(JSContext* ctx, JSValueConst obj, const char* key, JSValue value) {
    return JS_SetPropertyStr(ctx, obj, key, value) == 1;
}

// Builds the events object for `call`: emit / defer / result / error plus one method per explicit
// (non-reserved) subscription name. Retains the call; the finalizer releases it.
JSValue make_events(JSContext* ctx, Shell& sh, Call* call, const char* const* explicit_events,
                    size_t explicit_event_count) {
    JSValue events = JS_NewObjectProtoClass(ctx, JS_NULL, sh.events_class_id);
    if (JS_IsException(events)) {
        return events;
    }
    JS_SetOpaque(events, call);
    call->retain();
    bool ok = define_property(ctx, events, "emit", JS_NewCFunction(ctx, events_emit, "emit", 2));
    ok = define_property(ctx, events, "defer", JS_NewCFunction(ctx, events_defer, "defer", 0)) && ok;
    ok = define_property(ctx, events, "result", JS_NewCFunction(ctx, events_result, "result", 1)) && ok;
    ok = define_property(ctx, events, "error", JS_NewCFunction(ctx, events_error, "error", 1)) && ok;
    for (size_t i = 0; ok && i < explicit_event_count; ++i) {
        const char* name = explicit_events[i];
        if (name == nullptr || is_reserved_event(name)) {
            continue;
        }
        JSValue key = JS_NewString(ctx, name);
        JSValue method = JS_IsException(key) ? JS_EXCEPTION : JS_NewCFunctionData(ctx, explicit_event, 1, 0, 1, &key);
        JS_FreeValue(ctx, key);
        ok = !JS_IsException(method) && define_property(ctx, events, name, method);
    }
    if (!ok) {
        JS_FreeValue(ctx, events);
        drop_exception(ctx);
        return JS_ThrowInternalError(ctx, "quickjs runtime out of memory");
    }
    return events;
}

// ---- Microtask drain ------------------------------------------------------------------------

// Replays the reactions deferred while the queue was dropped, each under its own call (a toJSON or getter
// consulted by the serialisation attributes to that call). The settlements run with the real JS stack limit.
void replay_deferred(Shell& sh, std::vector<DeferredSettlement>& deferred) {
    Call* const previous_call = sh.current_call;
    for (DeferredSettlement& item : deferred) {
        sh.current_call = item.call;
        if (!item.call->terminal) {
            JSValueConst* args = item.args.empty() ? nullptr : item.args.data();
            const int argc = static_cast<int>(item.args.size());
            switch (item.kind) {
                case DeferredKind::kFulfilled:
                    item.call->settle(MDE_EVENT_RESULT, payload_json(sh.ctx, argc, args), MDE_OK);
                    break;
                case DeferredKind::kRejected:
                    if (argc < 1) {
                        settle_error_detail(*item.call, "null");
                    } else if (is_pinned_overflow(sh.ctx, item.args[0])) {
                        settle_error_detail(*item.call, kDiscardedChainDetail);
                    } else {
                        settle_error_value(sh.ctx, *item.call, item.args[0]);
                    }
                    break;
                case DeferredKind::kNamed:
                    item.call->emit_named(item.name, payload_json(sh.ctx, argc, args));
                    break;
            }
        }
        for (JSValue value : item.args) {
            JS_FreeValue(sh.ctx, value);
        }
        item.call->release();
    }
    sh.current_call = previous_call;
}

// Drops every queued job without running it: with the JS stack limit pinned to one byte below the entry
// frame, every bytecode job (and every plain C function) fails the overflow check at its JS_CallInternal entry
// before the first opcode, so a leaked chain can neither run nor re-enqueue under a later call. The
// C-function-data settlement reactions have no such check and do run: while `discarding_jobs` is set they
// neither serialise nor settle; those of an in-flight call are replayed once anchor_stack() restored the real
// limit, so that call is settled with its real data rather than an artefact of the pin (F-f3ee6affca6d).
void discard_pending_jobs(Shell& sh) {
    if (!JS_IsJobPending(sh.rt)) {
        return;
    }
    JS_SetMaxStackSize(sh.rt, 1);
    sh.discarding_jobs = true;
    for (int64_t guard = 0; JS_IsJobPending(sh.rt) && guard < (int64_t{1} << 20); ++guard) {
        JSContext* job_ctx = nullptr;
        (void)JS_ExecutePendingJob(sh.rt, &job_ctx);
        drop_exception(sh.ctx);
    }
    sh.discarding_jobs = false;
    anchor_stack(sh);
    if (!sh.deferred_settlements.empty()) {
        std::vector<DeferredSettlement> deferred;
        deferred.swap(sh.deferred_settlements);
        replay_deferred(sh, deferred);
    }
}

// Pins the call whose reactions are being drained so a reverse asyncCall issued from a `.then` / await
// continuation is attributed to that call (PendingReply::call); the previous owner is restored on exit.
struct CurrentCallGuard {
    Shell& sh;
    Call* const previous;
    CurrentCallGuard(Shell& sh, Call* call) : sh(sh), previous(sh.current_call) { sh.current_call = call; }
    ~CurrentCallGuard() { sh.current_call = previous; }
};

// Runs pending jobs on behalf of `call` (null: unattributed) until the queue is empty or the per-call budget
// of max_microtasks is spent; a runaway chain fails the call with "microtask budget exceeded" instead of
// hanging the Actor. A job that fails outright (e.g. out of memory) fails the call with its exception.
// A deadline that fires inside a reaction is not swallowed with the reaction's exception: the interrupt poll
// records it and the call fails with the "interrupted" detail (F-6e784d3ba0c0). Whatever is still queued when
// the loop ends is discarded: it must never run under a later call.
void run_pending_jobs(Shell& sh, Call* call) {
    CurrentCallGuard owner_guard(sh, call);
    uint32_t unattributed = 0;
    uint32_t& budget_used = call != nullptr ? call->jobs_run : unattributed;
    while (JS_IsJobPending(sh.rt)) {
        if (sh.interrupted) {
            fail_interrupted(sh.ctx, call);
            break;
        }
        if (budget_used >= sh.limits.max_microtasks) {
            if (call != nullptr && !call->terminal) {
                call->settle(MDE_EVENT_ERROR,
                             mini_json::dump(make_error(MDE_ERR_JS_EXCEPTION, "microtask budget exceeded",
                                                        mini_json::Value(nullptr))),
                             MDE_ERR_JS_EXCEPTION);
            }
            break;
        }
        JSContext* job_ctx = nullptr;
        const int rc = JS_ExecutePendingJob(sh.rt, &job_ctx);
        ++budget_used;
        if (rc < 0) {
            if (call != nullptr && !call->terminal) {
                settle_error_detail(*call, capture_exception(sh.ctx));
            } else {
                drop_exception(sh.ctx);
            }
            break;
        }
        if (sh.interrupted) {  // promise_reaction_job reports a swallowed abort as a successful job
            fail_interrupted(sh.ctx, call);
            break;
        }
    }
    discard_pending_jobs(sh);
}

void set_drain_call(Shell& sh, Call* call) {
    if (sh.drain_call != nullptr) {
        sh.drain_call->release();
    }
    sh.drain_call = call;
    if (call != nullptr) {
        call->retain();
    }
}

// ---- globalThis.__mdeModules / __mdeRegister ------------------------------------------------

// __mdeRegister(ability, handlers): snapshots the handlers' own enumerable string keys into a fresh
// null-prototype module object under globalThis.__mdeModules[ability].
JSValue mde_register(JSContext* ctx, JSValueConst /*this_val*/, int argc, JSValueConst* argv) {
    if (argc < 2 || !JS_IsString(argv[0]) || !JS_IsObject(argv[1])) {
        return JS_ThrowTypeError(ctx, "__mdeRegister(ability: string, handlers: object)");
    }
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue modules = JS_GetPropertyStr(ctx, global, "__mdeModules");
    JS_FreeValue(ctx, global);
    if (JS_IsException(modules)) {
        return JS_EXCEPTION;
    }
    if (!JS_IsObject(modules)) {
        JS_FreeValue(ctx, modules);
        return JS_ThrowInternalError(ctx, "__mdeModules is not an object");
    }
    JSValue module = JS_NewObjectProto(ctx, JS_NULL);
    JSPropertyEnum* names = nullptr;
    uint32_t count = 0;
    bool ok = !JS_IsException(module);
    if (ok) {
        ok = JS_GetOwnPropertyNames(ctx, &names, &count, argv[1], JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) >= 0;
    }
    for (uint32_t i = 0; ok && i < count; ++i) {
        JSValue handler = JS_GetProperty(ctx, argv[1], names[i].atom);
        ok = !JS_IsException(handler) && JS_SetProperty(ctx, module, names[i].atom, handler) >= 0;  // consumes handler
    }
    JS_FreePropertyEnum(ctx, names, count);
    if (ok) {
        const std::string ability = to_std_string(ctx, argv[0]);
        ok = JS_SetPropertyStr(ctx, modules, ability.c_str(), module) == 1;  // consumes module
    } else {
        JS_FreeValue(ctx, module);
    }
    JS_FreeValue(ctx, modules);
    return ok ? JS_UNDEFINED : fail(ctx);
}


}  // namespace mde::qjs

#endif  // MDE_WITH_BUILTIN_QUICKJS
