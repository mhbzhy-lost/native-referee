// Built-in QuickJS runtime bootstrap/teardown, mde_js_runtime_port_t entry points, and C99 factory
// split from quickjs_runtime.cpp.
#include "quickjs_runtime_internal.hpp"

#if defined(MDE_WITH_BUILTIN_QUICKJS) && MDE_WITH_BUILTIN_QUICKJS

namespace mde::qjs {

bool install_globals(Shell& sh) {
    JSContext* ctx = sh.ctx;
    JS_SetContextOpaque(ctx, &sh);
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue modules = JS_NewObjectProto(ctx, JS_NULL);
    JSValue register_fn = JS_NewCFunction(ctx, mde_register, "__mdeRegister", 2);
    bool ok = JS_IsObject(modules) && JS_IsFunction(ctx, register_fn);
    ok = define_property(ctx, global, "__mdeModules", modules) && ok;
    ok = define_property(ctx, global, "__mdeRegister", register_fn) && ok;
    JS_FreeValue(ctx, global);
    ok = install_host(sh) && ok;  // always present: answers a 112 envelope until a bridge is set
    if (!ok) {
        drop_exception(ctx);
    }
    return ok;
}

void teardown(Shell& sh) {
    if (sh.ctx != nullptr) {
        JS_FreeContext(sh.ctx);  // pending jobs keep a context reference until JS_FreeRuntime releases them
        sh.ctx = nullptr;
    }
    if (sh.rt != nullptr) {
        JS_FreeRuntime(sh.rt);
        sh.rt = nullptr;
    }
    sh.alive = false;
}

bool bootstrap(Shell& sh) {
    std::call_once(g_events_class_once, [] { JS_NewClassID(&g_events_class_id); });
    sh.rt = JS_NewRuntime();
    if (sh.rt == nullptr) {
        return false;
    }
    JS_SetMemoryLimit(sh.rt, sh.limits.memory_limit_bytes);
    JS_SetMaxStackSize(sh.rt, sh.limits.max_stack_size_bytes);
    JS_SetGCThreshold(sh.rt, sh.limits.gc_threshold_bytes);
    JS_SetInterruptHandler(sh.rt, on_poll_interrupt, &sh);
    JSClassDef events_class{};
    events_class.class_name = "mde_events";
    events_class.finalizer = events_finalizer;
    if (JS_NewClass(sh.rt, g_events_class_id, &events_class) != 0) {
        teardown(sh);
        return false;
    }
    sh.events_class_id = g_events_class_id;
    sh.ctx = JS_NewContext(sh.rt);
    if (sh.ctx == nullptr) {
        teardown(sh);
        return false;
    }
    if (!install_globals(sh)) {
        teardown(sh);
        return false;
    }
    sh.alive = true;
    return true;
}

// ---- Port entry points ----------------------------------------------------------------------

mde_status_t port_eval_script(void* vctx, const char* module_key, const char* script, size_t script_len,
                              mde_buffer_t* out_error) {
    Shell& sh = shell_of(vctx);
    if (module_key == nullptr || (script == nullptr && script_len != 0)) {
        return MDE_ERR_INVALID_ARG;
    }
    if (!sh.alive) {
        return MDE_ERR_INTERNAL;
    }
    if (out_error != nullptr) {
        out_error->data = nullptr;
        out_error->len = 0;
    }
    EntryGuard guard(sh);
    JSValue result = JS_Eval(sh.ctx, script != nullptr ? script : "", script_len, module_key, JS_EVAL_TYPE_GLOBAL);
    if (!JS_IsException(result)) {
        JS_FreeValue(sh.ctx, result);
        run_pending_jobs(sh, nullptr);  // reactions the script queued belong to it, never to a later call
        if (!sh.interrupted) {
            return MDE_OK;
        }
        // The script's deadline fired inside one of its reactions: report the abort instead of a silent OK
        // (F-6e784d3ba0c0).
        const std::string detail = interrupted_detail(sh.ctx);
        if (out_error != nullptr) {
            const mde_status_t status = mde::write_buffer(detail, out_error);
            if (status != MDE_OK) {
                return status;
            }
        }
        return MDE_ERR_JS_EXCEPTION;
    }
    std::string detail = capture_exception(sh.ctx);
    discard_pending_jobs(sh);  // queued before the throw: must not run under a later call either
    // The engine hands "ability:*" scripts down inside the lexical wrapper (js_bundle_envelope.cpp). A parse
    // error is reported against the wrapper's own token stream; re-parse the unwrapped source once so the
    // SyntaxError keeps the module's original message and 1-based position (the frozen Phase 2B shape).
    // JS_EVAL_FLAG_COMPILE_ONLY parses without executing, so re-parsing never runs top-level code or leaks jobs.
    const mini_json::Value thrown = parse_json_or_null(detail);
    const mini_json::Value* thrown_name = thrown.find("name");
    if (mde::is_ability_module_key(module_key) && thrown_name != nullptr && thrown_name->is_string() &&
        thrown_name->as_string() == "SyntaxError") {
        const char* inner = nullptr;
        size_t inner_len = 0;
        if (mde::unwrap_ability_script(script != nullptr ? script : "", script_len, &inner, &inner_len) && inner_len > 0) {
            // QuickJS's lexer stops on a NUL terminator, never on the length alone: hand it an owned copy.
            const std::string source(inner, inner_len);
            JSValue probe = JS_Eval(sh.ctx, source.data(), source.size(), module_key,
                                    JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
            const bool failed = JS_IsException(probe);
            JS_FreeValue(sh.ctx, probe);
            if (failed && JS_HasException(sh.ctx)) {
                const mini_json::Value original = parse_json_or_null(capture_exception(sh.ctx));
                const mini_json::Value* name = original.find("name");
                if (name != nullptr && name->is_string() && name->as_string() == "SyntaxError") {
                    detail = mini_json::dump(original);
                }
            } else {
                drop_exception(sh.ctx);  // cannot happen for a wrapped SyntaxError; never leak a pending value
            }
        }
    }
    if (out_error != nullptr) {
        const mde_status_t status = mde::write_buffer(detail, out_error);
        if (status != MDE_OK) {
            return status;
        }
    }
    return MDE_ERR_JS_EXCEPTION;
}

mde_status_t port_evict_module(void* vctx, const char* ability_name) {
    Shell& sh = shell_of(vctx);
    if (ability_name == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    if (!sh.alive) {
        return MDE_ERR_INTERNAL;
    }
    EntryGuard guard(sh);
    JSContext* ctx = sh.ctx;
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue modules = JS_GetPropertyStr(ctx, global, "__mdeModules");
    JS_FreeValue(ctx, global);
    if (JS_IsException(modules)) {
        JS_FreeValue(ctx, modules);
        drop_exception(ctx);
        return MDE_ERR_INTERNAL;
    }
    if (JS_IsObject(modules)) {
        JSAtom atom = JS_NewAtom(ctx, ability_name);
        if (atom != JS_ATOM_NULL) {
            JS_DeleteProperty(ctx, modules, atom, 0);
            JS_FreeAtom(ctx, atom);
        }
    }
    JS_FreeValue(ctx, modules);
    drop_exception(ctx);
    JS_RunGC(sh.rt);
    return MDE_OK;
}

// Handler protocol (see the file comment). Returns MDE_OK whenever the call was driven (settled now or
// handed to the drain); lookup / argument failures answer with a status and emit nothing.
mde_status_t port_invoke_ability(void* vctx, const char* call_id, const char* ability, const char* api,
                                 const char* params_json, size_t params_len, const char* const* explicit_events,
                                 size_t explicit_event_count, mde_call_emit_fn emit, void* emit_user_data) {
    Shell& sh = shell_of(vctx);
    if (call_id == nullptr || ability == nullptr || api == nullptr || emit == nullptr ||
        (params_json == nullptr && params_len != 0)) {
        return MDE_ERR_INVALID_ARG;
    }
    if (!sh.alive) {
        return MDE_ERR_INTERNAL;
    }
    const bool has_params = params_json != nullptr && params_len != 0;
    mini_json::Value probe;
    std::string parse_error;
    if (has_params && !mini_json::parse(params_json, params_len, probe, parse_error)) {
        return MDE_ERR_MALFORMED_JSON;
    }
    EntryGuard guard(sh);
    JSContext* ctx = sh.ctx;
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue modules = JS_GetPropertyStr(ctx, global, "__mdeModules");
    JS_FreeValue(ctx, global);
    JSValue module = JS_IsObject(modules) ? JS_GetPropertyStr(ctx, modules, ability) : JS_UNDEFINED;
    JS_FreeValue(ctx, modules);
    JSValue handler = JS_IsObject(module) ? JS_GetPropertyStr(ctx, module, api) : JS_UNDEFINED;
    JS_FreeValue(ctx, module);
    if (JS_IsException(handler)) {
        drop_exception(ctx);
        return MDE_ERR_NOT_FOUND;
    }
    if (!JS_IsFunction(ctx, handler)) {
        JS_FreeValue(ctx, handler);
        return MDE_ERR_NOT_FOUND;
    }
    Call* call = new Call();
    call->call_id = call_id;
    call->emit = emit;
    call->emit_user_data = emit_user_data;
    JSValue params = has_params ? JS_ParseJSON(ctx, params_json, params_len, "<params>") : JS_NewObject(ctx);
    JSValue events = JS_IsException(params) ? JS_EXCEPTION
                                            : make_events(ctx, sh, call, explicit_events, explicit_event_count);
    if (JS_IsException(events)) {
        drop_exception(ctx);
        call->settle(MDE_EVENT_ERROR, mini_json::dump(make_error(MDE_ERR_INTERNAL, "quickjs runtime out of memory",
                                                                mini_json::Value(nullptr))),
                     MDE_ERR_INTERNAL);
    } else {
        Call* const previous_call = sh.current_call;
        sh.current_call = call;
        JSValueConst args[2] = {params, events};
        JSValue returned = JS_Call(ctx, handler, JS_UNDEFINED, 2, args);
        sh.current_call = previous_call;
        if (JS_IsException(returned)) {
            settle_error_detail(*call, capture_exception(ctx));
        } else if (!call->terminal && !call->deferred) {
            JSValue then = JS_IsObject(returned) ? JS_GetPropertyStr(ctx, returned, "then") : JS_UNDEFINED;
            if (JS_IsException(then) || JS_IsFunction(ctx, then)) {
                const bool attached = !JS_IsException(then) && attach_reactions(ctx, events, then, returned);
                if (!attached) {
                    settle_error_detail(*call, capture_exception(ctx));
                }
            } else {
                call->settle(MDE_EVENT_RESULT, safe_json(ctx, returned), MDE_OK);
            }
            JS_FreeValue(ctx, then);
        }
        JS_FreeValue(ctx, returned);
        JS_FreeValue(ctx, events);  // handlers / continuations that kept `events` hold their own reference
        if (!call->terminal) {      // the engine's drain_microtasks runs the reactions and settles the call
            set_drain_call(sh, call);
        } else {
            // Settled in this frame (threw, or answered synchronously): whatever it queued is orphaned and
            // must never run under a later call with no call to attribute to (F-a6e17d3116e3).
            discard_pending_jobs(sh);
        }
    }
    JS_FreeValue(ctx, params);
    JS_FreeValue(ctx, handler);
    call->release();  // frame reference
    return MDE_OK;
}

void port_set_host_bridge(void* vctx, mde_reverse_sync_fn sync_fn, mde_reverse_async_fn async_fn,
                          void* bridge_user_data) {
    Shell& sh = shell_of(vctx);
    if (!sh.alive) {
        return;
    }
    EntryGuard guard(sh);
    sh.sync_fn = sync_fn;
    sh.async_fn = async_fn;
    sh.bridge_user_data = bridge_user_data;
}

// Bounded microtask drain attributed to the call invoke_ability left pending (see run_pending_jobs).
void port_drain_microtasks(void* vctx) {
    Shell& sh = shell_of(vctx);
    if (!sh.alive) {
        return;
    }
    EntryGuard guard(sh);
    Call* const call = sh.drain_call;
    run_pending_jobs(sh, call);
    set_drain_call(sh, nullptr);
}

size_t port_live_callbacks(void* vctx) {
    return shell_of(vctx).pending_replies.size();
}

// Bounds every JS entry that follows: an entry still running `within_ms` later is aborted with a JS
// exception (0 lifts the bound; MDE_JS_DEADLINE_ABORT_NOW is already expired, never a fresh 1 ms budget).
// Any thread may call it; the engine arms it with the call budget before each entry.
void port_set_deadline(void* vctx, uint32_t within_ms) {
    Shell& sh = shell_of(vctx);
    uint64_t deadline = 0;
    if (within_ms == MDE_JS_DEADLINE_ABORT_NOW) {
        deadline = 1;  // already in the past on every steady clock
    } else if (within_ms != 0) {
        deadline = steady_now_ns() + static_cast<uint64_t>(within_ms) * 1000000ull;
    }
    sh.deadline_ns.store(deadline, std::memory_order_relaxed);
}

void port_destroy(void* vctx) {
    Shell& sh = shell_of(vctx);
    if (sh.rt != nullptr) {
        anchor_stack(sh);
    }
    release_pending_replies(sh);
    sh.current_call = nullptr;
    set_drain_call(sh, nullptr);
    teardown(sh);
    delete &sh;
}

// Drops every piece of JS state (modules, globals, pending jobs, pinned callbacks) and boots a fresh runtime;
// the engine reloads its modules on the next call.
mde_status_t port_reset_context(void* vctx) {
    Shell& sh = shell_of(vctx);
    if (sh.rt != nullptr) {
        anchor_stack(sh);  // no guard: the teardown below frees the anchored runtime
    }
    release_pending_replies(sh);
    sh.current_call = nullptr;
    set_drain_call(sh, nullptr);
    teardown(sh);
    return bootstrap(sh) ? MDE_OK : MDE_ERR_INTERNAL;
}

}  // namespace mde::qjs

using namespace mde::qjs;

extern "C" {

int32_t mde_has_builtin_quickjs(void) {    MDE_GUARD_BEGIN(int32_t)

    return 1;
    MDE_GUARD_END(0)
}

// Test probes: the native headroom seen from the calling thread (-1: unknown layout) and the stack clamp.
int64_t mde_test_quickjs_stack_headroom(void) {    MDE_GUARD_BEGIN(int64_t)

    const std::optional<size_t> headroom = thread_stack_headroom();
    return headroom.has_value() ? static_cast<int64_t>(*headroom) : -1;
    MDE_GUARD_END(-1)
}

size_t mde_test_quickjs_clamp_stack(size_t configured, int64_t headroom) {    MDE_GUARD_BEGIN(size_t)

    return clamp_js_stack(configured, headroom < 0 ? std::optional<size_t>()
                                                   : std::optional<size_t>(static_cast<size_t>(headroom)));
    MDE_GUARD_END(0)
}

mde_status_t mde_make_quickjs_runtime_port(const mde_quickjs_options_t* opts, mde_js_runtime_port_t* out_port) {    MDE_GUARD_BEGIN(mde_status_t)

    if (out_port == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    *out_port = mde_js_runtime_port_t{};  // zero-filled on failure
    Limits limits;
    if (!resolve_limits(opts, limits)) {
        return MDE_ERR_INVALID_ARG;
    }
    auto* shell = new Shell();
    shell->limits = limits;
    if (!bootstrap(*shell)) {
        delete shell;
        return MDE_ERR_INTERNAL;
    }
    out_port->ctx = shell;
    out_port->reset_context = port_reset_context;
    out_port->eval_script = port_eval_script;
    out_port->evict_module = port_evict_module;
    out_port->invoke_ability = port_invoke_ability;
    out_port->drain_microtasks = port_drain_microtasks;
    out_port->set_host_bridge = port_set_host_bridge;
    out_port->live_callbacks = port_live_callbacks;
    out_port->destroy = port_destroy;
    out_port->set_deadline = port_set_deadline;
    return MDE_OK;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

}  // extern "C"

#else  // !MDE_WITH_BUILTIN_QUICKJS

extern "C" {

int32_t mde_has_builtin_quickjs(void) {    MDE_GUARD_BEGIN(int32_t)

    return 0;
    MDE_GUARD_END(0)
}

mde_status_t mde_make_quickjs_runtime_port(const mde_quickjs_options_t* opts, mde_js_runtime_port_t* output_port) {    MDE_GUARD_BEGIN(mde_status_t)

    (void)opts;
    if (output_port == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    *output_port = mde_js_runtime_port_t{};
    return MDE_ERR_NOT_READY;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

}  // extern "C"

#endif  // MDE_WITH_BUILTIN_QUICKJS
