// Legacy runtime job drain, context lifecycle, mde_js_runtime_port_t entry points, and factory.
// Shim, events object, and reverse host bridge live in legacy_runtime_bridge.cpp.
#include "legacy_runtime_internal.hpp"

#include <cstring>

namespace compat {
namespace {

using namespace legacy;

std::atomic<uint32_t> g_last_leaked_objects{0};

void run_pending_jobs(Shell& sh, Call* call) {
    Call* prev = sh.current_call;
    sh.current_call = call;
    uint32_t unattributed = 0;
    uint32_t& budget = call != nullptr ? call->jobs_run : unattributed;
    while (JS_IsJobPending(sh.rt)) {
        if (sh.interrupted) {
            if (call != nullptr && !call->terminal) {
                settle_error_detail(*call, kInterruptedDetail);
            }
            break;
        }
        if (budget >= sh.opts.max_microtasks) {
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
        ++budget;
        if (rc < 0) {
            if (call != nullptr && !call->terminal) {
                settle_error_detail(*call, capture_exception(sh.ctx));
            } else {
                drop_exception(sh.ctx);
            }
            break;
        }
    }
    sh.current_call = prev;
}

void clear_legacy_calls(Shell& sh) {
    for (auto& kv : sh.active_legacy_calls) {
        if (kv.second != nullptr) {
            kv.second->release();
        }
    }
    sh.active_legacy_calls.clear();
}

void teardown_context(Shell& sh) {
    clear_pending_replies(sh);
    clear_legacy_calls(sh);
    if (sh.drain_call != nullptr) {
        sh.drain_call->release();
        sh.drain_call = nullptr;
    }
    if (sh.ctx != nullptr) {
        JS_FreeContext(sh.ctx);
        sh.ctx = nullptr;
    }
}

bool create_context(Shell& sh) {
    sh.ctx = JS_NewContext(sh.rt);
    if (sh.ctx == nullptr) {
        return false;
    }
    JS_SetContextOpaque(sh.ctx, &sh);
    install_globals(sh);
    return true;
}

mde_status_t port_reset_context(void* ctx) {
    Shell& sh = shell_of(ctx);
    EntryGuard guard(sh);
    teardown_context(sh);
    return create_context(sh) ? MDE_OK : MDE_ERR_INTERNAL;
}

mde_status_t port_eval_script(void* ctx, const char* module_key, const char* script, size_t script_len,
                              mde_buffer_t* out_error) {
    Shell& sh = shell_of(ctx);
    if (sh.ctx == nullptr || script == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    EntryGuard guard(sh);
    std::string source(script, script_len);
    const char* filename = (module_key != nullptr && module_key[0] != '\0') ? module_key : "<eval>";
    JSValue val = JS_Eval(sh.ctx, source.c_str(), source.size(), filename, JS_EVAL_TYPE_GLOBAL);
    const bool failed = JS_IsException(val);
    if (failed) {
        const std::string detail = sh.interrupted ? std::string(kInterruptedDetail) : capture_exception(sh.ctx);
        if (out_error != nullptr) {
            (void)mde_buffer_copy_bytes(detail.data(), detail.size(), out_error);
        }
    }
    JS_FreeValue(sh.ctx, val);
    run_pending_jobs(sh, nullptr);
    return failed ? MDE_ERR_JS_EXCEPTION : MDE_OK;
}

mde_status_t port_evict_module(void* ctx, const char* ability_name) {
    Shell& sh = shell_of(ctx);
    if (sh.ctx == nullptr || ability_name == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    EntryGuard guard(sh);
    JSValue global = JS_GetGlobalObject(sh.ctx);
    for (const char* table_name : {"__mdeModules", "__dynamicAbilityModules"}) {
        JSValue table = JS_GetPropertyStr(sh.ctx, global, table_name);
        if (JS_IsObject(table)) {
            JSAtom atom = JS_NewAtom(sh.ctx, ability_name);
            (void)JS_DeleteProperty(sh.ctx, table, atom, 0);
            JS_FreeAtom(sh.ctx, atom);
        }
        JS_FreeValue(sh.ctx, table);
    }
    JS_FreeValue(sh.ctx, global);
    return MDE_OK;
}

mde_status_t port_invoke_ability(void* ctx, const char* call_id, const char* ability, const char* api,
                                 const char* params_json, size_t params_len,
                                 const char* const* explicit_events, size_t explicit_event_count,
                                 mde_call_emit_fn emit, void* emit_user_data) {
    Shell& sh = shell_of(ctx);
    if (sh.ctx == nullptr || ability == nullptr || api == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    EntryGuard guard(sh);
    Call* call = new Call();
    call->call_id = call_id != nullptr ? call_id : "";
    call->emit = emit;
    call->emit_user_data = emit_user_data;

    JSContext* jctx = sh.ctx;
    JSValue events = make_events(jctx, sh, call, explicit_events, explicit_event_count);
    JSValue params = (params_json != nullptr && params_len > 0)
                         ? JS_ParseJSON(jctx, params_json, params_len, "<params>")
                         : JS_NewObject(jctx);
    if (JS_IsException(params)) {
        drop_exception(jctx);
        params = JS_NewObject(jctx);
    }

    JSValue global = JS_GetGlobalObject(jctx);

    // 1. Check MDE native __mdeModules[ability][api]
    JSValue handler = JS_UNDEFINED;
    JSValue mde_mods = JS_GetPropertyStr(jctx, global, "__mdeModules");
    if (JS_IsObject(mde_mods)) {
        JSValue mod = JS_GetPropertyStr(jctx, mde_mods, ability);
        if (JS_IsObject(mod)) {
            JSValue fn = JS_GetPropertyStr(jctx, mod, api);
            if (JS_IsFunction(jctx, fn)) {
                handler = fn;
            } else {
                JS_FreeValue(jctx, fn);
            }
        }
        JS_FreeValue(jctx, mod);
    }
    JS_FreeValue(jctx, mde_mods);

    // 2. Fallback to legacy __dynamicAbilityModules[ability][api] if not in __mdeModules
    if (JS_IsUndefined(handler)) {
        JSValue legacy_mods = JS_GetPropertyStr(jctx, global, "__dynamicAbilityModules");
        if (JS_IsObject(legacy_mods)) {
            JSValue mod = JS_GetPropertyStr(jctx, legacy_mods, ability);
            if (JS_IsObject(mod)) {
                JSValue fn = JS_GetPropertyStr(jctx, mod, api);
                if (JS_IsFunction(jctx, fn)) {
                    handler = fn;
                } else {
                    JS_FreeValue(jctx, fn);
                }
            }
            JS_FreeValue(jctx, mod);
        }
        JS_FreeValue(jctx, legacy_mods);
    }

    if (JS_IsFunction(jctx, handler)) {
        JSValueConst args[2] = {params, events};
        Call* prev = sh.current_call;
        sh.current_call = call;
        JSValue ret = JS_Call(jctx, handler, JS_UNDEFINED, 2, args);
        sh.current_call = prev;
        if (JS_IsException(ret)) {
            settle_error_detail(*call, sh.interrupted ? std::string(kInterruptedDetail) : capture_exception(jctx));
        } else if (!call->deferred && !call->terminal) {
            if (JS_IsObject(ret)) {
                JSValue then = JS_GetPropertyStr(jctx, ret, "then");
                if (JS_IsFunction(jctx, then)) {
                    JSValue on_ok = JS_NewCFunctionData(jctx, promise_fulfilled, 1, 0, 1, &events);
                    JSValue on_err = JS_NewCFunctionData(jctx, promise_rejected, 1, 0, 1, &events);
                    JSValueConst pargs[2] = {on_ok, on_err};
                    JSValue attached = JS_Call(jctx, then, ret, 2, pargs);
                    if (JS_IsException(attached)) {
                        settle_error_detail(*call, capture_exception(jctx));
                    }
                    JS_FreeValue(jctx, attached);
                    JS_FreeValue(jctx, on_ok);
                    JS_FreeValue(jctx, on_err);
                } else {
                    JS_FreeValue(jctx, then);
                    drop_exception(jctx);
                    call->settle(MDE_EVENT_RESULT, safe_json(jctx, ret), MDE_OK);
                }
                if (JS_IsFunction(jctx, then)) {
                    JS_FreeValue(jctx, then);
                }
            } else {
                call->settle(MDE_EVENT_RESULT, safe_json(jctx, ret), MDE_OK);
            }
        }
        JS_FreeValue(jctx, ret);
        JS_FreeValue(jctx, handler);
        JS_FreeValue(jctx, global);
        JS_FreeValue(jctx, params);
        JS_FreeValue(jctx, events);
        run_pending_jobs(sh, call);
        call->release();
        return MDE_OK;
    }

    // 3. Fallback to legacy AbilityEntry.call({uuid, ability, api, params, events})
    JSValue entry = JS_GetPropertyStr(jctx, global, "AbilityEntry");
    JSValue entry_call = JS_IsObject(entry) ? JS_GetPropertyStr(jctx, entry, "call") : JS_UNDEFINED;
    if (JS_IsFunction(jctx, entry_call)) {
        call->retain();
        sh.active_legacy_calls[call->call_id] = call;
        JSValue props = JS_NewObject(jctx);
        define_prop(jctx, props, "uuid", JS_NewString(jctx, call->call_id.c_str()));
        define_prop(jctx, props, "ability", JS_NewString(jctx, ability));
        define_prop(jctx, props, "api", JS_NewString(jctx, api));
        define_prop(jctx, props, "params", JS_DupValue(jctx, params));
        define_prop(jctx, props, "events", JS_DupValue(jctx, events));
        Call* prev = sh.current_call;
        sh.current_call = call;
        JSValue ret = JS_Call(jctx, entry_call, entry, 1, &props);
        sh.current_call = prev;
        if (JS_IsException(ret)) {
            auto it = sh.active_legacy_calls.find(call->call_id);
            if (it != sh.active_legacy_calls.end()) {
                sh.active_legacy_calls.erase(it);
                call->release();
            }
            settle_error_detail(*call, capture_exception(jctx));
        }
        JS_FreeValue(jctx, ret);
        JS_FreeValue(jctx, props);
        JS_FreeValue(jctx, entry_call);
        JS_FreeValue(jctx, entry);
        JS_FreeValue(jctx, global);
        JS_FreeValue(jctx, params);
        JS_FreeValue(jctx, events);
        run_pending_jobs(sh, call);
        call->release();
        return MDE_OK;
    }

    JS_FreeValue(jctx, entry_call);
    JS_FreeValue(jctx, entry);
    JS_FreeValue(jctx, global);
    JS_FreeValue(jctx, params);
    JS_FreeValue(jctx, events);
    call->release();
    return MDE_ERR_NOT_FOUND;
}

void port_set_host_bridge(void* ctx, mde_reverse_sync_fn sync_fn, mde_reverse_async_fn async_fn,
                          void* bridge_user_data) {
    Shell& sh = shell_of(ctx);
    sh.sync_fn = sync_fn;
    sh.async_fn = async_fn;
    sh.bridge_user_data = bridge_user_data;
}

void port_drain_microtasks(void* ctx) {
    Shell& sh = shell_of(ctx);
    if (sh.ctx == nullptr) {
        return;
    }
    EntryGuard guard(sh);
    run_pending_jobs(sh, sh.drain_call);
}

size_t port_live_callbacks(void* ctx) {
    Shell& sh = shell_of(ctx);
    return sh.pending_replies.size() + sh.active_legacy_calls.size();
}

void port_set_deadline(void* ctx, uint32_t within_ms) {
    Shell& sh = shell_of(ctx);
    if (within_ms == 0) {
        sh.deadline_ns.store(0, std::memory_order_release);
    } else if (within_ms == MDE_JS_DEADLINE_ABORT_NOW) {
        sh.deadline_ns.store(1, std::memory_order_release);
    } else {
        sh.deadline_ns.store(steady_now_ns() + static_cast<uint64_t>(within_ms) * 1000000ull,
                             std::memory_order_release);
    }
}

void port_destroy(void* ctx) {
    Shell* sh = static_cast<Shell*>(ctx);
    if (sh == nullptr) {
        return;
    }
    sh->alive = false;
    teardown_context(*sh);
    if (sh->rt != nullptr) {
        JS_FreeRuntime(sh->rt);
        sh->rt = nullptr;
    }
    g_last_leaked_objects.store(0, std::memory_order_release);
    delete sh;
}

} // namespace

mde_status_t make_legacy_runtime_port(const LegacyRuntimeOptions* opts, mde_js_runtime_port_t* out_port) {
    if (out_port == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    std::memset(out_port, 0, sizeof(*out_port));

    std::call_once(g_events_class_once, [] {
        JSClassDef def{};
        def.class_name = "MdeEvents";
        def.finalizer = events_finalizer;
        g_events_class_id = JS_NewClassID(&g_events_class_id);
        (void)def;
    });

    auto sh = std::make_unique<Shell>();
    if (opts != nullptr) {
        sh->opts = *opts;
    }
    sh->rt = JS_NewRuntime();
    if (sh->rt == nullptr) {
        return MDE_ERR_INTERNAL;
    }
    JS_SetMemoryLimit(sh->rt, sh->opts.memory_limit_bytes);
    JS_SetMaxStackSize(sh->rt, sh->opts.max_stack_size_bytes);
    JS_SetGCThreshold(sh->rt, sh->opts.gc_threshold_bytes);
    JS_SetInterruptHandler(sh->rt, interrupt_handler, sh.get());

    JSClassDef def{};
    def.class_name = "MdeEvents";
    def.finalizer = events_finalizer;
    JS_NewClass(sh->rt, g_events_class_id, &def);
    sh->events_class_id = g_events_class_id;

    if (!create_context(*sh)) {
        JS_FreeRuntime(sh->rt);
        return MDE_ERR_INTERNAL;
    }
    sh->alive = true;

    out_port->ctx = sh.release();
    out_port->reset_context = port_reset_context;
    out_port->eval_script = port_eval_script;
    out_port->evict_module = port_evict_module;
    out_port->invoke_ability = port_invoke_ability;
    out_port->set_host_bridge = port_set_host_bridge;
    out_port->drain_microtasks = port_drain_microtasks;
    out_port->live_callbacks = port_live_callbacks;
    out_port->destroy = port_destroy;
    out_port->set_deadline = port_set_deadline;
    return MDE_OK;
}

uint32_t legacy_last_runtime_leaked_objects() {
    return g_last_leaked_objects.load(std::memory_order_acquire);
}

} // namespace compat
