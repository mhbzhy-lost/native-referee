// Catalog synchronization tail and uint64_t handle-table C99 ABI wrappers split from engine_c_api.cpp.
#include "engine_internal.hpp"

#include <chrono>
#include <cstdint>

namespace {

using mini_json::Value;
using mde::RawEngineRef;
using mde::g_live_engines;
using mde::on_actor_thread;
using mde::reset_out;
using mde::run_sync;
using mde::run_sync_until;
using ScopedEngineRef = mde::HandleRef;

// Human-readable reason for an engine-wide catalog sync fallback code.
const char* catalog_fallback_reason(int32_t code) {
    switch (code) {
        case MDE_ERR_NOT_READY: return "catalog_port_unavailable";
        case MDE_ERR_ENGINE_STOPPED: return "engine_stopped";
        case MDE_ERR_TIMEOUT: return "catalog_fetch_timeout";
        case MDE_ERR_MALFORMED_JSON: return "catalog_malformed_json";
        case MDE_ERR_INTERNAL: return "catalog_fetch_failed";
        default: return "catalog_sync_failed";
    }
}

// record_fallback == false (background refresh): the foreground (code, reason) pair is left untouched.
mde_status_t sync_catalog_run(mde_engine_t* engine, uint32_t timeout_ms, mde_sync_outcome_t* out_outcome,
                              int32_t* out_fallback_code, bool record_fallback) {
    if (out_fallback_code != nullptr) {
        *out_fallback_code = 0;
    }
    if (engine == nullptr || out_outcome == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    *out_outcome = MDE_SYNC_NO_DELIVERY;
    if (on_actor_thread(engine)) {
        return MDE_ERR_REENTRANT;
    }
    RawEngineRef borrow(engine);   // pointer compare first, lookup before the first dereference (F-ecfa886787ce)
    if (borrow.get() == nullptr) {
        *out_outcome = MDE_SYNC_NOT_READY;
        return MDE_ERR_ENGINE_STOPPED; /* destroy already claimed the engine: nothing of it is touched */
    }
    /* Per-call fallback code: mirrored into the engine-wide slot for mde_engine_last_fallback_code and
     * returned through out_fallback_code, so an outcome / fallback pair never depends on a later read of
     * whichever sync touched the slot last (F-97756b9a39e6). */
    const auto set_fallback = [&](int32_t code) {
        if (record_fallback) {
            engine->record_fallback(code, std::string(catalog_fallback_reason(code)));
        }
        if (out_fallback_code != nullptr) {
            *out_fallback_code = code;
        }
    };
    /* The engine-wide slot keeps the last real sync's code until this sync commits or fails: a superseded
     * fetch never owned it (F-d0ff95d7654e). */
    /* One wall-clock budget for fetch_catalog + the Actor commit together (0 -> engine default). */
    const uint32_t budget_ms = timeout_ms != 0 ? timeout_ms : engine->default_timeout_ms;
    const mde::Clock::time_point deadline = mde::Clock::now() + std::chrono::milliseconds(budget_ms);
    mde_catalog_port_t port;
    uint64_t ticket_epoch = 0;
    {
        /* Port and epoch as one snapshot: a swap landing between two reads would let a stale result through. */
        std::lock_guard<std::mutex> lock(engine->port_mu);
        port = engine->catalog_port;
        ticket_epoch = engine->epoch.load();
    }
    const bool via_pump = mde::pump_catalog_enabled(engine);   // the pump answers instead of the port
    if (port.fetch_catalog == nullptr && !via_pump) {
        set_fallback(MDE_ERR_NOT_READY);
        *out_outcome = MDE_SYNC_NOT_READY;
        return MDE_ERR_NOT_READY;
    }
    const auto ticket = std::make_shared<mde::FetchTicket>();
    ticket->epoch = ticket_epoch;
    {
        std::lock_guard<std::mutex> lock(engine->fetch_book->mu);
        if (engine->fetch_book->stopped) {
            set_fallback(MDE_ERR_ENGINE_STOPPED);
            *out_outcome = MDE_SYNC_NOT_READY;
            return MDE_ERR_ENGINE_STOPPED;
        }
        ticket->id = mde::fetch_registry().add(ticket);
        engine->fetch_book->tickets.push_back(ticket);
    }
    uint64_t request_id = 0;
    try {
        if (via_pump) {
            request_id = mde::pump_fetch_catalog(engine, ticket);   /* 0 = refused: a failed download below */
        } else {
            request_id = port.fetch_catalog(port.ctx, &mde::fetch_done_trampoline,
                                            reinterpret_cast<void*>(static_cast<uintptr_t>(ticket->id)));
        }
    } catch (...) {
        std::lock_guard<std::mutex> lock(ticket->mu);
        if (!ticket->settled) {
            ticket->settled = true;
            ticket->outcome = MDE_SYNC_DOWNLOAD_FAILED;
            ticket->fallback = MDE_ERR_INTERNAL;
        }
    }
    {
        std::lock_guard<std::mutex> lock(ticket->mu);
        ticket->request_id = request_id;
        if (request_id == 0 && !ticket->settled) {
            ticket->settled = true; /* provider refused without reporting: treat as a failed download */
            ticket->outcome = MDE_SYNC_DOWNLOAD_FAILED;
            ticket->fallback = MDE_ERR_INTERNAL;
        }
    }
    const auto release_ticket = [&] {
        mde::fetch_registry().remove(ticket->id);
        std::lock_guard<std::mutex> lock(engine->fetch_book->mu);
        auto& list = engine->fetch_book->tickets;
        for (auto it = list.begin(); it != list.end(); ++it) {
            if (it->get() == ticket.get()) {
                list.erase(it);
                break;
            }
        }
    };
    if (request_id > 0) {
        std::unique_lock<std::mutex> lock(ticket->mu);
        if (!ticket->cv.wait_until(lock, deadline, [&] { return ticket->settled; })) {
            ticket->abandoned = true;
            const bool stopped = ticket->stopped; /* read under the ticket lock before releasing it */
            lock.unlock(); /* the book lock is taken below: never hold ticket->mu across it */
            release_ticket();
            if (!stopped && via_pump) { /* stopped: the pump is already shut down */
                mde::pump_cancel_request(engine, request_id);
            } else if (!stopped && port.cancel_request != nullptr) { /* stopped: the provider context may be gone */
                try {
                    port.cancel_request(port.ctx, request_id);
                } catch (...) {
                }
            }
            set_fallback(MDE_ERR_TIMEOUT);
            *out_outcome = MDE_SYNC_DOWNLOAD_FAILED;
            return MDE_ERR_TIMEOUT;
        }
    }
    release_ticket();
    std::lock_guard<std::mutex> lock(ticket->mu);
    if (ticket->stopped) {
        set_fallback(MDE_ERR_ENGINE_STOPPED);
        *out_outcome = MDE_SYNC_NOT_READY;
        return MDE_ERR_ENGINE_STOPPED;
    }
    uint64_t current_epoch = 0;
    {
        std::lock_guard<std::mutex> lock_port(engine->port_mu);
        current_epoch = engine->epoch.load();
    }
    if (ticket->epoch != current_epoch) {
        if (out_fallback_code != nullptr) {
            *out_fallback_code = 0; /* nothing of this fetch was used: no fallback belongs to it */
        }
        *out_outcome = MDE_SYNC_OK; /* fetched fine, but a newer source superseded it: discard */
        return MDE_OK;
    }
    /* The commit shares the remaining budget; a fetch that consumed it all leaves no room for an Actor wait. */
    const auto commit = [&](std::function<void(const std::shared_ptr<mde::SyncCommandState>&)> command) {
        mde_status_t status = MDE_ERR_TIMEOUT;
        if (mde::Clock::now() < deadline) {
            status = run_sync_until(engine, deadline, std::move(command), nullptr);
        }
        if (status == MDE_ERR_TIMEOUT) {
            set_fallback(MDE_ERR_TIMEOUT);
            *out_outcome = MDE_SYNC_DOWNLOAD_FAILED;
        } else if (status == MDE_ERR_ENGINE_STOPPED) {
            set_fallback(MDE_ERR_ENGINE_STOPPED);
            *out_outcome = MDE_SYNC_NOT_READY; /* destroy claimed the engine while the commit was in flight */
        }
        return status;
    };
    if (ticket->outcome == MDE_SYNC_OK) {
        const mde::CatalogParseResult parsed = mde::parse_catalog_json(ticket->catalog.data(), ticket->catalog.size(), engine->ctx);
        if (!parsed.accepted) {
            set_fallback(MDE_ERR_MALFORMED_JSON);
            *out_outcome = MDE_SYNC_DOWNLOAD_FAILED;
            return MDE_OK;
        }
        *out_outcome = MDE_SYNC_OK;
        return commit(
            [engine, snap = std::make_shared<mde::CatalogSnapshot>(parsed.snapshot), ticket_epoch, record_fallback](
                const std::shared_ptr<mde::SyncCommandState>& state) {
                engine->commit_snapshot(snap, ticket_epoch, true, record_fallback); /* re-checked against the live epoch */
                state->complete(MDE_OK, "");
            });
    }
    if (ticket->outcome == MDE_SYNC_NO_DELIVERY) {
        set_fallback(0);
        *out_outcome = MDE_SYNC_NO_DELIVERY;
        return commit([engine, ticket_epoch, record_fallback](const std::shared_ptr<mde::SyncCommandState>& state) {
            engine->commit_clear(ticket_epoch, true, record_fallback);
            state->complete(MDE_OK, "");
        });
    }
    *out_outcome = ticket->outcome;
    set_fallback(ticket->fallback != 0 ? ticket->fallback
                                       : (ticket->outcome == MDE_SYNC_NOT_READY ? MDE_ERR_NOT_READY : MDE_ERR_INTERNAL));
    return MDE_OK;
}

}  // namespace

// Foreground entry and the background refresh worker both land here: one structured `catalog.sync` event.
mde_status_t sync_catalog_impl(mde_engine_t* engine, uint32_t timeout_ms, mde_sync_outcome_t* out_outcome,
                               int32_t* out_fallback_code, bool record_fallback) {
    const int32_t fallback_code = 0;
    int32_t* const code_slot = out_fallback_code != nullptr ? out_fallback_code : const_cast<int32_t*>(&fallback_code);
    mde_sync_outcome_t outcome = MDE_SYNC_NO_DELIVERY;
    mde_sync_outcome_t* const outcome_slot = out_outcome != nullptr ? out_outcome : &outcome;
    const mde_status_t status = sync_catalog_run(engine, timeout_ms, outcome_slot, code_slot, record_fallback);
    if (engine != nullptr && !on_actor_thread(engine)) {
        RawEngineRef borrow(engine);
        if (borrow.get() != nullptr) {
            borrow.get()->emit_obs_event(record_fallback ? MDE_OBS_TRACE : MDE_OBS_INFO, "catalog.sync",
                mde::obs_fields({{"background", Value(!record_fallback)}, {"status", Value(static_cast<int64_t>(status))},
                                 {"outcome", Value(static_cast<int64_t>(*outcome_slot))},
                                 {"fallback_code", Value(static_cast<int64_t>(*code_slot))}}));
        }
    }
    return status;
}

extern "C" {

mde_status_t mde_engine_apply_catalog_json(mde_engine_t* engine, const char* catalog_json, size_t catalog_len) {    MDE_GUARD_BEGIN(mde_status_t)

    if (engine == nullptr || catalog_json == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    if (on_actor_thread(engine)) {
        return MDE_ERR_REENTRANT;
    }
    RawEngineRef borrow(engine);   // pointer compare first, lookup before the first dereference
    if (borrow.get() == nullptr) {
        return MDE_ERR_ENGINE_STOPPED; /* destroy already claimed the engine: nothing of it is touched */
    }
    const mde::CatalogParseResult parsed = mde::parse_catalog_json(catalog_json, catalog_len, engine->ctx);
    if (!parsed.accepted) {
        engine->record_fallback(MDE_ERR_MALFORMED_JSON, "catalog_malformed_json");
        return MDE_ERR_MALFORMED_JSON; /* the previous valid snapshot and the epoch are preserved (F-ed948294cece) */
    }
    uint64_t new_epoch = 0;
    {
        std::lock_guard<std::mutex> lock(engine->port_mu);
        new_epoch = engine->epoch.fetch_add(1) + 1; /* accepted: any in-flight sync result is now stale */
    }
    return run_sync(
        engine, 0,
        [engine, snap = std::make_shared<mde::CatalogSnapshot>(parsed.snapshot), new_epoch](
            const std::shared_ptr<mde::SyncCommandState>& state) {
            engine->commit_snapshot(snap, new_epoch, false);
            state->complete(MDE_OK, "");
        },
        nullptr);
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_clear_catalog(mde_engine_t* engine) {    MDE_GUARD_BEGIN(mde_status_t)

    if (engine == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    if (on_actor_thread(engine)) {
        return MDE_ERR_REENTRANT;
    }
    RawEngineRef borrow(engine);   // pointer compare first, lookup before the first dereference
    if (borrow.get() == nullptr) {
        return MDE_ERR_ENGINE_STOPPED; /* destroy already claimed the engine: nothing of it is touched */
    }
    uint64_t new_epoch = 0;
    {
        std::lock_guard<std::mutex> lock(engine->port_mu);
        new_epoch = engine->epoch.fetch_add(1) + 1;
    }
    return run_sync(
        engine, 0,
        [engine, new_epoch](const std::shared_ptr<mde::SyncCommandState>& state) {
            engine->commit_clear(new_epoch, false);
            state->complete(MDE_OK, "");
        },
        nullptr);
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_sync_catalog(mde_engine_t* engine, uint32_t timeout_ms, mde_sync_outcome_t* out_outcome) {    MDE_GUARD_BEGIN(mde_status_t)

    return sync_catalog_impl(engine, timeout_ms, out_outcome, nullptr, true);
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

uint64_t mde_engine_handle_create_json(const char* config_json, size_t config_len) {    MDE_GUARD_BEGIN(uint64_t)

    mde_engine_t* engine = mde_engine_create_json(config_json, config_len);
    if (engine == nullptr) {
        return 0;
    }
    return mde::register_engine_handle(engine);
    MDE_GUARD_END(0)
}

mde_engine_t* mde_engine_handle_get(uint64_t handle) {    MDE_GUARD_BEGIN(mde_engine_t*)

    std::lock_guard<std::mutex> lock(mde::g_handle_mu);
    const auto it = mde::g_handles.find(handle);
    return it != mde::g_handles.end() ? it->second : nullptr;
    MDE_GUARD_END(nullptr)
}

void mde_engine_handle_destroy(uint64_t handle) {    MDE_GUARD_VOID_BEGIN

    (void)mde_engine_handle_try_destroy(handle);
    MDE_GUARD_VOID_END
}

mde_status_t mde_engine_handle_set_observability_port(uint64_t handle, const mde_observability_port_t* port) {    MDE_GUARD_BEGIN(mde_status_t)

    ScopedEngineRef ref(handle);
    mde_engine* engine = ref.get();
    if (engine == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    mde::bind_observability_port(engine, port);
    return MDE_OK;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_handle_last_fallback_reason(uint64_t handle, mde_buffer_t* out_reason) {    MDE_GUARD_BEGIN(mde_status_t)

    if (out_reason == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    reset_out(out_reason);
    ScopedEngineRef ref(handle);
    mde_engine* engine = ref.get();
    if (engine == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    mde::write_buffer(engine->get_fallback_reason(), out_reason);
    return MDE_OK;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_handle_trigger_background_refresh(uint64_t handle, int32_t force) {    MDE_GUARD_BEGIN(mde_status_t)

    ScopedEngineRef ref(handle);
    mde_engine* engine = ref.get();
    if (engine == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    return mde::request_background_refresh(engine, force);
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_handle_invoke_sync(uint64_t handle, const char* request_json, size_t request_len,
                                           uint32_t timeout_ms, mde_buffer_t* out_response) {    MDE_GUARD_BEGIN(mde_status_t)

    ScopedEngineRef ref(handle);
    return ref.get() != nullptr ? mde_engine_invoke_sync(ref.get(), request_json, request_len, timeout_ms, out_response)
                                : MDE_ERR_INVALID_ARG;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_handle_apply_catalog_json(uint64_t handle, const char* catalog_json, size_t catalog_len) {    MDE_GUARD_BEGIN(mde_status_t)

    ScopedEngineRef ref(handle);
    return ref.get() != nullptr ? mde_engine_apply_catalog_json(ref.get(), catalog_json, catalog_len)
                                : MDE_ERR_INVALID_ARG;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_handle_clear_catalog(uint64_t handle) {    MDE_GUARD_BEGIN(mde_status_t)

    ScopedEngineRef ref(handle);
    return ref.get() != nullptr ? mde_engine_clear_catalog(ref.get()) : MDE_ERR_INVALID_ARG;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

int32_t mde_engine_handle_is_ready(uint64_t handle) {    MDE_GUARD_BEGIN(int32_t)

    ScopedEngineRef ref(handle);
    return ref.get() != nullptr ? mde_engine_is_ready(ref.get()) : 0;
    MDE_GUARD_END(0)
}

int32_t mde_engine_handle_has_ability(uint64_t handle, const char* ability_name) {    MDE_GUARD_BEGIN(int32_t)

    ScopedEngineRef ref(handle);
    return ref.get() != nullptr ? mde_engine_has_ability(ref.get(), ability_name) : 0;
    MDE_GUARD_END(0)
}

mde_status_t mde_engine_handle_try_destroy(uint64_t handle) {    MDE_GUARD_BEGIN(mde_status_t)

    mde_engine_t* engine = nullptr;
    {
        std::lock_guard<std::mutex> lock(mde::g_handle_mu);
        const auto it = mde::g_handles.find(handle);
        if (it == mde::g_handles.end() || g_live_engines.count(it->second) == 0) {
            return MDE_ERR_INVALID_ARG;
        }
        engine = it->second;
        engine->retain();   // keeps it alive through the join even if a raw-pointer destroy wins the race
    }
    const mde_status_t status = mde::destroy_claimed_engine(engine);
    engine->release();
    return status;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

int32_t mde_engine_handle_is_ability_callable(uint64_t handle, const char* ability_name, const char* api) {    MDE_GUARD_BEGIN(int32_t)

    ScopedEngineRef ref(handle);
    return ref.get() != nullptr ? mde_engine_is_ability_callable(ref.get(), ability_name, api) : 0;
    MDE_GUARD_END(0)
}

mde_status_t mde_engine_handle_loaded_version(uint64_t handle, const char* ability_name, mde_buffer_t* out_version) {    MDE_GUARD_BEGIN(mde_status_t)

    ScopedEngineRef ref(handle);
    return ref.get() != nullptr ? mde_engine_loaded_version(ref.get(), ability_name, out_version) : MDE_ERR_INVALID_ARG;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

int32_t mde_engine_handle_last_fallback_code(uint64_t handle) {    MDE_GUARD_BEGIN(int32_t)

    ScopedEngineRef ref(handle);
    return ref.get() != nullptr ? mde_engine_last_fallback_code(ref.get()) : 0;
    MDE_GUARD_END(0)
}

mde_status_t mde_engine_handle_invoke_async(uint64_t handle, const char* request_json, size_t request_len,
                                            mde_call_emit_fn on_event, void* user_data, mde_buffer_t* out_call_id) {    MDE_GUARD_BEGIN(mde_status_t)

    ScopedEngineRef ref(handle);
    if (ref.get() == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    if (on_event == nullptr && !mde::pump_host_enabled(ref.get())) {
        return MDE_ERR_NOT_READY; /* events would have nowhere to go: enable the pump's host channel first */
    }
    return mde::engine_invoke_async(ref.get(), request_json, request_len, on_event, user_data, on_event == nullptr,
                                    out_call_id);
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_handle_cancel_call(uint64_t handle, const char* call_id) {    MDE_GUARD_BEGIN(mde_status_t)

    ScopedEngineRef ref(handle);
    return ref.get() != nullptr ? mde_engine_cancel_call(ref.get(), call_id) : MDE_ERR_INVALID_ARG;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_handle_eval_script(uint64_t handle, const char* module_key, const char* script,
                                           size_t script_len, uint32_t timeout_ms, mde_buffer_t* out_error) {    MDE_GUARD_BEGIN(mde_status_t)

    ScopedEngineRef ref(handle);
    return ref.get() != nullptr ? mde_engine_eval_script(ref.get(), module_key, script, script_len, timeout_ms, out_error)
                                : MDE_ERR_INVALID_ARG;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_handle_sync_catalog(uint64_t handle, uint32_t timeout_ms, mde_sync_outcome_t* out_outcome) {    MDE_GUARD_BEGIN(mde_status_t)

    ScopedEngineRef ref(handle);
    return ref.get() != nullptr ? mde_engine_sync_catalog(ref.get(), timeout_ms, out_outcome) : MDE_ERR_INVALID_ARG;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_handle_sync_catalog_ex(uint64_t handle, uint32_t timeout_ms, mde_sync_outcome_t* out_outcome,
                                               int32_t* out_fallback_code) {    MDE_GUARD_BEGIN(mde_status_t)

    ScopedEngineRef ref(handle);
    return ref.get() != nullptr ? sync_catalog_impl(ref.get(), timeout_ms, out_outcome, out_fallback_code, true)
                                : MDE_ERR_INVALID_ARG;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_handle_set_js_runtime_port(uint64_t handle, const mde_js_runtime_port_t* port) {    MDE_GUARD_BEGIN(mde_status_t)

    ScopedEngineRef ref(handle);
    return ref.get() != nullptr ? mde_engine_set_js_runtime_port(ref.get(), port) : MDE_ERR_INVALID_ARG;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_handle_set_catalog_port(uint64_t handle, const mde_catalog_port_t* port) {    MDE_GUARD_BEGIN(mde_status_t)

    ScopedEngineRef ref(handle);
    return ref.get() != nullptr ? mde_engine_set_catalog_port(ref.get(), port) : MDE_ERR_INVALID_ARG;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_handle_set_host_port(uint64_t handle, const mde_host_capability_port_t* port) {    MDE_GUARD_BEGIN(mde_status_t)

    ScopedEngineRef ref(handle);
    return ref.get() != nullptr ? mde_engine_set_host_port(ref.get(), port) : MDE_ERR_INVALID_ARG;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

}  // extern "C"
