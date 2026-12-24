// C99 ABI trampolines and the uint64 handle table (Spec §2.2.2): every entry is an exception firewall
// (guard_c) over the Actor implementation in engine_actor.cpp, and every raw mde_engine_t* entry borrows
// the engine through RawEngineRef before its first dereference, so a pointer destroy already claimed (or
// that never was an engine) answers deterministically instead of touching freed memory.
#include "engine_internal.hpp"

#include <chrono>
#include <cstring>
#include <cassert>
#include <unordered_map>
#include <unordered_set>

namespace mde {
std::mutex g_handle_mu;
std::unordered_map<uint64_t, mde_engine*> g_handles;
std::unordered_set<mde_engine*> g_live_engines;   // every engine destroy has not claimed yet (refresh worker borrows)
}  // namespace mde

namespace {
uint64_t g_handle_seq = 0;

using mini_json::Value;
using mde::RawEngineRef;
using mde::on_actor_thread;
using mde::run_sync;
using mde::run_sync_until;
using mde::reset_out;
using mde::g_live_engines;

// Atomically takes an engine out of the live set and the handle table: exactly one destroy succeeds, and from
// that point no new borrow can be taken (borrows already held keep the engine alive until they return).
bool claim_engine_for_destroy(mde_engine* engine) {
    std::lock_guard<std::mutex> lock(mde::g_handle_mu);
    if (g_live_engines.erase(engine) == 0) {
        return false; /* already claimed by another destroy */
    }
    if (engine->handle_id != 0) {
        mde::g_handles.erase(engine->handle_id);   // unregistered first: later lookups fail while destroy joins
    }
    return true;
}

}  // namespace

namespace mde {

uint64_t register_engine_handle(mde_engine* engine) {
    std::lock_guard<std::mutex> lock(mde::g_handle_mu);
    const uint64_t id = ++g_handle_seq;
    engine->handle_id = id;
    mde::g_handles[id] = engine;
    return id;
}

// Shared tail of mde_engine_destroy / mde_engine_handle_try_destroy. From the Actor thread the Actor finishes
// the stop itself (it cannot join itself); otherwise the caller joins the Actor (bounded when
// destroy_join_timeout_ms > 0) and drops the owner reference.
mde_status_t destroy_claimed_engine(mde_engine* engine) {
    if (!claim_engine_for_destroy(engine)) {
        return MDE_OK;
    }
    const bool on_loader = engine->loader != nullptr && engine->loader->on_worker_thread();
    const bool on_refresh = engine->on_refresh_thread();
    if (on_actor_thread(engine) || on_loader || on_refresh) {
        engine->self_destruct = true;
        if (on_loader) {
            engine->loader->mark_stopped();
        }
        if (on_refresh) {
            engine->mark_refresh_stopped();
        }
        if (on_loader || on_refresh) {
            engine->arm_js_deadline(MDE_JS_DEADLINE_ABORT_NOW);
            mde::pump_shutdown(engine);
        }
        engine->mbox->post_stop();
        return MDE_OK;
    }
    engine->mbox->post_stop();
    engine->arm_js_deadline(MDE_JS_DEADLINE_ABORT_NOW);   // pre-join bound: a wedged Actor must not outlive join()
    mde::pump_shutdown(engine);   // pre-join wakeup: an Actor blocked on a pump reply must not outlive join()
    engine->stop_background_workers();   // loader + refresh workers join before the Actor-owned state goes away
    if (engine->destroy_join_timeout_ms == 0) {
        if (engine->actor.joinable()) {
            engine->actor.join();
        }
        engine->release();   // freed once the last borrow (handle call / sync_catalog) has returned
        return MDE_OK;
    }
    bool exited = false;
    {
        std::unique_lock<std::mutex> lock(engine->exit_mu);
        exited = engine->exit_cv.wait_for(
            lock, std::chrono::milliseconds(engine->destroy_join_timeout_ms),
            [&] { return engine->actor_exited; });
    }
    if (exited) {
        if (engine->actor.joinable()) {
            engine->actor.join();
        }
        engine->release();
        return MDE_OK;
    }
    // Timed out waiting for a wedged Actor: clear/mute all external callbacks before returning so the caller
    // can safely destroy its own callback contexts without UAF.
    {
        std::lock_guard<std::mutex> lock(engine->port_mu);
        engine->host_port = mde_host_capability_port_t{};
        engine->catalog_port = mde_catalog_port_t{};
    }
    engine->callbacks_muted.store(true, std::memory_order_release);
    engine->emit_obs_event(
        MDE_OBS_ERROR, "engine.destroy.actor_wedged",
        mde::obs_fields({{"timeout_ms", Value(static_cast<int64_t>(engine->destroy_join_timeout_ms))}}));
    mde::bind_observability_port(engine, nullptr);
    bool abandon = false;
    {
        std::lock_guard<std::mutex> lock(engine->exit_mu);
        if (!engine->actor_exited) {
            engine->actor_abandoned = true;
            engine->retain();   // Actor owns this reference and calls release() on exit
            abandon = true;
        }
    }
    if (abandon) {
        if (engine->actor.joinable()) {
            engine->actor.detach();   // caller-only detach: Actor exit never touches engine->actor
        }
        engine->release();            // drop owner reference; wedged Actor releases its retained ref later
        return MDE_ERR_TIMEOUT;
    }
    if (engine->actor.joinable()) {
        engine->actor.join();
    }
    engine->release();
    return MDE_OK;
}

}  // namespace mde

namespace {
using mde::destroy_claimed_engine;

std::string config_string(const Value& config, const char* key) {
    const Value* field = config.find(key);
    return field != nullptr && field->is_string() ? field->as_string() : std::string();
}

// Phase 2B / 3A: "runtime" selects the script engine. Missing / null keeps the legacy default (test_vm)
// when MDE_WITH_BUILTIN_QUICKJS=1, and defaults to unbound ("external") when MDE_WITH_BUILTIN_QUICKJS=0.
bool config_runtime(const Value& config, std::string& out) {
    const Value* field = config.find("runtime");
#if MDE_WITH_BUILTIN_QUICKJS
    out = "test_vm";
#else
    out = "external";
#endif
    if (field == nullptr || field->is_null()) {
        return true;
    }
    if (!field->is_string()) {
        return false;
    }
    out = field->as_string();
    return out == "test_vm" || out == "quickjs" || out == "external";
}

// Optional limits for the built-in QuickJS runtime: missing / null / 0 select the runtime default; when
// present the value must be a non-negative integer that fits the option's width
// (mde_make_quickjs_runtime_port range-checks the rest).
bool config_size_option(const Value& config, const char* key, uint64_t max, uint64_t& out) {
    const Value* field = config.find(key);
    out = 0;
    if (field == nullptr || field->is_null()) {
        return true;
    }
    if (!field->is_int() || field->as_int() < 0 || static_cast<uint64_t>(field->as_int()) > max) {
        return false;
    }
    out = static_cast<uint64_t>(field->as_int());
    return true;
}

// Phase 2C-1 optional scalar keys: missing / null keep the default; a present value must have the exact type.
bool config_bool(const Value& config, const char* key, bool& out) {
    const Value* field = config.find(key);
    if (field == nullptr || field->is_null()) {
        return true;
    }
    if (!field->is_bool()) {
        return false;
    }
    out = field->as_bool();
    return true;
}

bool config_u32(const Value& config, const char* key, uint32_t& out) {
    const Value* field = config.find(key);
    if (field == nullptr || field->is_null()) {
        return true;
    }
    if (!field->is_int() || field->as_int() < 0 || static_cast<uint64_t>(field->as_int()) > UINT32_MAX) {
        return false;
    }
    out = static_cast<uint32_t>(field->as_int());
    return true;
}

// Phase 2C-1 tail of mde_engine_config_t -> engine fields (both create paths share it).
void apply_engine_options(mde_engine* engine, const mde_engine_config_t* config) {
    if (config == nullptr) {
        return;
    }
    engine->compat_bundle_shim = config->compat_bundle_shim != 0;
    engine->verify_artifact_md5 = config->verify_artifact_md5 != 0;
    engine->max_concurrent_downloads = config->max_concurrent_downloads != 0 ? config->max_concurrent_downloads : 4;
    engine->artifact_download_timeout_ms =
        config->artifact_download_timeout_ms != 0 ? config->artifact_download_timeout_ms : 5000;
    engine->artifact_max_retries = config->artifact_max_retries;
    engine->catalog_refresh_min_interval_ms = config->catalog_refresh_min_interval_ms;
    engine->destroy_join_timeout_ms = config->destroy_join_timeout_ms;
    mde::bind_observability_port(engine, config->observability_port);
}

// Parses the Phase 2C-1 / 3A JSON config keys into the ABI struct tail; false on a type mismatch.
bool config_phase2c1(const Value& config, mde_engine_config_t& out) {
    bool compat = false;
    bool verify = false;
    if (!config_bool(config, "compat_bundle_shim", compat) || !config_bool(config, "verify_artifact_md5", verify) ||
        !config_u32(config, "max_concurrent_downloads", out.max_concurrent_downloads) ||
        !config_u32(config, "artifact_download_timeout_ms", out.artifact_download_timeout_ms) ||
        !config_u32(config, "artifact_max_retries", out.artifact_max_retries) ||
        !config_u32(config, "catalog_refresh_min_interval_ms", out.catalog_refresh_min_interval_ms) ||
        !config_u32(config, "destroy_join_timeout_ms", out.destroy_join_timeout_ms)) {
        return false;
    }
    out.compat_bundle_shim = compat ? 1 : 0;
    out.verify_artifact_md5 = verify ? 1 : 0;
    return true;
}
}  // namespace

namespace {
mde_engine* engine_create(const mde::TargetContext& ctx, uint32_t default_timeout_ms, const mde_js_runtime_port_t* js,
                          const mde_catalog_port_t* catalog, const mde_host_capability_port_t* host,
                          const mde_engine_config_t* options, bool allow_default_fallback) {
    auto* engine = new mde_engine();
    engine->ctx = ctx;
    engine->default_timeout_ms = default_timeout_ms != 0 ? default_timeout_ms : 3000;
    engine->cell.store(std::make_shared<mde::CatalogSnapshot>());
    engine->loaded_cell.store(std::make_shared<mde::LoadedVersions>());
    if (js != nullptr) {
        engine->js = *js;
        engine->runtime_bound.store(true, std::memory_order_release);
    } else if (allow_default_fallback) {
        engine->js = mde::make_default_test_vm_port();
        engine->runtime_bound.store(true, std::memory_order_release);
    } else {
        engine->js = mde_js_runtime_port_t{};
        engine->runtime_bound.store(false, std::memory_order_release);
    }
    engine->deadline_fn = engine->js.set_deadline;   // bounds every JS entry with its call budget
    engine->deadline_ctx = engine->js.ctx;
    if (catalog != nullptr) {
        engine->catalog_port = *catalog;
    }
    if (host != nullptr) {
        engine->host_port = *host;
    }
    apply_engine_options(engine, options);
    // Workers borrow the engine and only ever post completions into the mailbox; joined before the engine frees.
    engine->loader = std::make_unique<mde::ArtifactLoader>(
        engine, engine->max_concurrent_downloads, engine->artifact_download_timeout_ms, engine->artifact_max_retries,
        [mbox = engine->mbox, engine](const std::shared_ptr<mde::ArtifactResult>& result) {
            mbox->post([engine, result] { engine->on_artifact_complete(result); });
        });
    mde::note_engine_alloc();
    {
        // Live before the Actor starts: the Actor may already run callbacks that borrow the engine.
        std::lock_guard<std::mutex> lock(mde::g_handle_mu);
        g_live_engines.insert(engine);
    }
    engine->actor = std::thread(&mde_engine::actor_loop, engine);
    return engine;
}
}  // namespace

mde_engine::~mde_engine() {
    assert(!refresh_thread.joinable());   // both destroy paths stop the worker before the last release
    obs.reset();   // the last holder: the host port's destroy(ctx) runs exactly once, no emit can be in flight
    mde::note_engine_free();
}

extern "C" {

mde_engine_t* mde_engine_create(const mde_engine_config_t* config) {    MDE_GUARD_BEGIN(mde_engine_t*)

    if (config == nullptr) {
        return nullptr;
    }
    mde::TargetContext ctx;
    ctx.env = config->env != nullptr ? config->env : "";
    ctx.app_id = config->app_id != nullptr ? config->app_id : "";
    ctx.platform = config->platform != nullptr ? config->platform : "";
    ctx.app_version = config->app_version != nullptr ? config->app_version : "";
    ctx.os_version = config->os_version != nullptr ? config->os_version : "";
#if MDE_WITH_BUILTIN_QUICKJS
    const bool allow_default_fallback = config->js_runtime == nullptr;
#else
    const bool allow_default_fallback = false;
#endif
    return engine_create(ctx, config->default_timeout_ms, config->js_runtime, config->catalog_port, config->host_port,
                         config, allow_default_fallback);
    MDE_GUARD_END(nullptr)
}

mde_engine_t* mde_engine_create_json(const char* config_json, size_t config_len) {    MDE_GUARD_BEGIN(mde_engine_t*)

    if (config_json == nullptr) {
        return nullptr;
    }
    Value config;
    std::string parse_error;
    if (!mini_json::parse(config_json, config_len, config, parse_error) || !config.is_object()) {
        return nullptr;
    }
    mde::TargetContext ctx;
    ctx.env = config_string(config, "env");
    ctx.app_id = config_string(config, "app_id");
    ctx.platform = config_string(config, "platform");
    ctx.app_version = config_string(config, "app_version");
    ctx.os_version = config_string(config, "os_version");
    const Value* timeout = config.find("default_timeout_ms");
    // Phase 2A-Fix #3: the field is optional (missing / null -> engine default) but, when present, it must be
    // an integer that round-trips through uint32_t -- a wrapped -1 or 2^32 silently changes the timeout.
    uint32_t timeout_ms = 0;
    if (timeout != nullptr && !timeout->is_null()) {
        if (!timeout->is_int() || timeout->as_int() < 0 || static_cast<uint64_t>(timeout->as_int()) > UINT32_MAX) {
            return nullptr;
        }
        timeout_ms = static_cast<uint32_t>(timeout->as_int());
    }
    std::string runtime;
    if (!config_runtime(config, runtime)) {
        return nullptr;
    }
    mde_engine_config_t options{};   // Phase 2C-1 tail (the Phase 2A keys are read above)
    if (!config_phase2c1(config, options)) {
        return nullptr;
    }
    if (runtime == "quickjs") {
        uint64_t memory_limit_bytes = 0;
        uint64_t max_stack_size_bytes = 0;
        uint64_t gc_threshold_bytes = 0;
        uint64_t max_microtasks = 0;
        if (!config_size_option(config, "memory_limit_bytes", SIZE_MAX, memory_limit_bytes) ||
            !config_size_option(config, "max_stack_size_bytes", SIZE_MAX, max_stack_size_bytes) ||
            !config_size_option(config, "gc_threshold_bytes", SIZE_MAX, gc_threshold_bytes) ||
            !config_size_option(config, "max_microtasks", UINT32_MAX, max_microtasks)) {
            return nullptr;
        }
        mde_quickjs_options_t opts{};
        opts.memory_limit_bytes = static_cast<size_t>(memory_limit_bytes);
        opts.max_stack_size_bytes = static_cast<size_t>(max_stack_size_bytes);
        opts.gc_threshold_bytes = static_cast<size_t>(gc_threshold_bytes);
        opts.max_microtasks = static_cast<uint32_t>(max_microtasks);
        mde_js_runtime_port_t port{};
        // MDE_ERR_NOT_READY on builds without the built-in runtime: the request cannot be honoured.
        if (mde_make_quickjs_runtime_port(&opts, &port) != MDE_OK) {
            return nullptr;
        }
        return engine_create(ctx, timeout_ms, &port, nullptr, nullptr, &options, false);
    }
    if (runtime == "test_vm") {
        mde_js_runtime_port_t port = mde::make_default_test_vm_port();
        return engine_create(ctx, timeout_ms, &port, nullptr, nullptr, &options, false);
    }
    return engine_create(ctx, timeout_ms, nullptr, nullptr, nullptr, &options, false);
    MDE_GUARD_END(nullptr)
}

void mde_engine_destroy(mde_engine_t* engine) {    MDE_GUARD_VOID_BEGIN

    if (engine == nullptr) {
        return;
    }
    (void)destroy_claimed_engine(engine);
    MDE_GUARD_VOID_END
}

int32_t mde_engine_is_ready(const mde_engine_t* engine) {    MDE_GUARD_BEGIN(int32_t)

    if (engine == nullptr) {
        return 0;
    }
    RawEngineRef borrow(engine);   // pointer compare first, lookup before the first dereference
    if (borrow.get() == nullptr) {
        return 0;
    }
    if (!borrow.get()->runtime_bound.load(std::memory_order_acquire)) {
        return 0;
    }
    const auto snap = engine->cell.load();
    return snap != nullptr && snap->accepted && snap->has_base ? 1 : 0;
    MDE_GUARD_END(0)
}

int32_t mde_engine_has_ability(const mde_engine_t* engine, const char* ability_name) {    MDE_GUARD_BEGIN(int32_t)

    if (engine == nullptr || ability_name == nullptr) {
        return 0;
    }
    RawEngineRef borrow(engine);   // pointer compare first, lookup before the first dereference
    if (borrow.get() == nullptr) {
        return 0;
    }
    const auto snap = engine->cell.load();
    return snap != nullptr && snap->find_ability(ability_name) != nullptr ? 1 : 0;
    MDE_GUARD_END(0)
}

int32_t mde_engine_is_ability_callable(const mde_engine_t* engine, const char* ability_name, const char* api) {    MDE_GUARD_BEGIN(int32_t)

    if (engine == nullptr || ability_name == nullptr || api == nullptr) {
        return 0;
    }
    RawEngineRef borrow(engine);   // pointer compare first, lookup before the first dereference
    if (borrow.get() == nullptr) {
        return 0;
    }
    const auto snap = engine->cell.load();
    return snap != nullptr && snap->is_callable(ability_name, api) ? 1 : 0;
    MDE_GUARD_END(0)
}

mde_status_t mde_engine_loaded_version(const mde_engine_t* engine, const char* ability_name, mde_buffer_t* out_version) {    MDE_GUARD_BEGIN(mde_status_t)

    if (engine == nullptr || out_version == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    reset_out(out_version);
    RawEngineRef borrow(engine);   // pointer compare first, lookup before the first dereference
    if (borrow.get() == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    const auto loaded = engine->loaded_cell.load();
    if (loaded == nullptr) {
        return MDE_ERR_NOT_READY;
    }
    if (ability_name == nullptr || ability_name[0] == '\0') {
        if (!loaded->base_loaded) {
            return MDE_ERR_NOT_READY;
        }
        mde::write_buffer(loaded->base_semver, out_version);
        return MDE_OK;
    }
    const auto snap = engine->cell.load();
    if (snap == nullptr || snap->find_ability(ability_name) == nullptr) {
        return MDE_ERR_NOT_FOUND;
    }
    const auto it = loaded->abilities.find(ability_name);
    if (it == loaded->abilities.end()) {
        return MDE_ERR_NOT_READY;
    }
    mde::write_buffer(it->second, out_version);
    return MDE_OK;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

int32_t mde_engine_last_fallback_code(const mde_engine_t* engine) {    MDE_GUARD_BEGIN(int32_t)

    RawEngineRef borrow(engine);   // pointer compare first, lookup before the first dereference
    return borrow.get() != nullptr ? borrow.get()->get_fallback_code() : 0;
    MDE_GUARD_END(0)
}

mde_status_t mde_engine_last_fallback_reason(const mde_engine_t* engine, mde_buffer_t* out_reason) {    MDE_GUARD_BEGIN(mde_status_t)

    if (out_reason == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    reset_out(out_reason);
    RawEngineRef borrow(engine);   // pointer compare first, lookup before the first dereference
    if (borrow.get() == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    mde::write_buffer(borrow.get()->get_fallback_reason(), out_reason);
    return MDE_OK;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_set_observability_port(mde_engine_t* engine, const mde_observability_port_t* port) {    MDE_GUARD_BEGIN(mde_status_t)

    RawEngineRef borrow(engine);
    if (borrow.get() == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    mde::bind_observability_port(borrow.get(), port);
    return MDE_OK;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_trigger_background_refresh(mde_engine_t* engine, int32_t force) {    MDE_GUARD_BEGIN(mde_status_t)

    RawEngineRef borrow(engine);   // pointer compare first, lookup before the first dereference
    if (borrow.get() == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    return mde::request_background_refresh(borrow.get(), force);
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_invoke_sync(mde_engine_t* engine, const char* request_json, size_t request_len,
                                    uint32_t timeout_ms, mde_buffer_t* out_response) {    MDE_GUARD_BEGIN(mde_status_t)

    if (engine == nullptr || out_response == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    reset_out(out_response);
    if (on_actor_thread(engine)) {
        return MDE_ERR_REENTRANT;
    }
    RawEngineRef borrow(engine);   // pointer compare first, lookup before the first dereference
    if (borrow.get() == nullptr) {
        return MDE_ERR_ENGINE_STOPPED; /* destroy already claimed the engine: nothing of it is touched */
    }
    mde::CallRequest req;
    const mde_status_t parsed = mde::parse_call_request(request_json, request_len, req);
    if (parsed != MDE_OK) {
        mde::write_buffer(mde::sync_error_envelope(req.call_id, parsed, ""), out_response);
        return parsed;
    }
    if (req.call_id.empty()) {
        req.call_id = engine->auto_call_id();
    }
    if (!borrow.get()->runtime_bound.load(std::memory_order_acquire)) {
        borrow.get()->record_fallback(MDE_ERR_NOT_READY, "no_js_runtime_bound");
        mde::write_buffer(
            mde::sync_error_envelope(
                req.call_id, MDE_ERR_NOT_READY,
                mini_json::dump(mde::make_error(MDE_ERR_NOT_READY, "no_js_runtime_bound", Value(nullptr)))),
            out_response);
        return MDE_ERR_NOT_READY;
    }
    std::string body;
    std::shared_ptr<mde::SyncCommandState> issued;
    const uint32_t budget_ms = timeout_ms != 0 ? timeout_ms : engine->default_timeout_ms;
    const mde_status_t status = run_sync(
        engine, timeout_ms,
        [engine, req, budget_ms](const std::shared_ptr<mde::SyncCommandState>& state) {
            engine->actor_invoke(req, nullptr, nullptr, state, false, budget_ms);
        },
        &body, &issued);
    if (status == MDE_ERR_TIMEOUT) {
        /* Only the command this call issued: a later call that reused the id must not be cancelled. */
        engine->mbox->post([engine, id = req.call_id, issued] { engine->actor_cancel_sync(id, issued); });
        mde::write_buffer(mde::sync_error_envelope(req.call_id, MDE_ERR_TIMEOUT, ""), out_response);
        return MDE_ERR_TIMEOUT;
    }
    if (body.empty()) {
        mde::write_buffer(mde::sync_error_envelope(req.call_id, MDE_ERR_ENGINE_STOPPED, ""), out_response);
        return MDE_ERR_ENGINE_STOPPED;
    }
    mde::write_buffer(body, out_response);
    return status;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}
mde_status_t mde_engine_invoke_async(mde_engine_t* engine, const char* request_json, size_t request_len,
                                     mde_call_emit_fn on_event, void* user_data, mde_buffer_t* out_call_id) {    MDE_GUARD_BEGIN(mde_status_t)

    if (engine == nullptr || out_call_id == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    reset_out(out_call_id);
    RawEngineRef borrow(engine);   // pointer compare first, lookup before the first dereference
    if (borrow.get() == nullptr) {
        return MDE_ERR_ENGINE_STOPPED; /* destroy already claimed the engine: nothing of it is touched */
    }
    return mde::engine_invoke_async(borrow.get(), request_json, request_len, on_event, user_data, false, out_call_id);
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_cancel_call(mde_engine_t* engine, const char* call_id) {    MDE_GUARD_BEGIN(mde_status_t)

    if (engine == nullptr || call_id == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    if (on_actor_thread(engine)) {
        return MDE_ERR_REENTRANT;
    }
    RawEngineRef borrow(engine);   // pointer compare first, lookup before the first dereference
    if (borrow.get() == nullptr) {
        return MDE_ERR_ENGINE_STOPPED; /* destroy already claimed the engine: nothing of it is touched */
    }
    return run_sync(
        engine, 0,
        [engine, id = std::string(call_id)](const std::shared_ptr<mde::SyncCommandState>& state) {
            state->complete(engine->actor_cancel(id) ? MDE_OK : MDE_ERR_NOT_FOUND, "");
        },
        nullptr);
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_eval_script(mde_engine_t* engine, const char* module_key, const char* script, size_t script_len,
                                    uint32_t timeout_ms, mde_buffer_t* out_error) {    MDE_GUARD_BEGIN(mde_status_t)

    if (engine == nullptr || module_key == nullptr || (script == nullptr && script_len > 0)) {
        return MDE_ERR_INVALID_ARG;
    }
    if (out_error != nullptr) {
        reset_out(out_error);
    }
    if (on_actor_thread(engine)) {
        return MDE_ERR_REENTRANT;
    }
    RawEngineRef borrow(engine);   // pointer compare first, lookup before the first dereference
    if (borrow.get() == nullptr) {
        return MDE_ERR_ENGINE_STOPPED; /* destroy already claimed the engine: nothing of it is touched */
    }
    if (!borrow.get()->runtime_bound.load(std::memory_order_acquire)) {
        borrow.get()->record_fallback(MDE_ERR_NOT_READY, "no_js_runtime_bound");
        if (out_error != nullptr) {
            mde::write_buffer("no_js_runtime_bound", out_error);
        }
        return MDE_ERR_NOT_READY;
    }
    std::string body;
    const uint32_t budget_ms = timeout_ms != 0 ? timeout_ms : engine->default_timeout_ms;
    const mde_status_t status = run_sync(
        engine, timeout_ms,
        [engine, key = std::string(module_key), source = std::string(script != nullptr ? script : "", script_len),
         budget_ms](const std::shared_ptr<mde::SyncCommandState>& state) {
            if (!engine->runtime_bound.load(std::memory_order_acquire) || engine->js.eval_script == nullptr) {
                engine->record_fallback(MDE_ERR_NOT_READY, "no_js_runtime_bound");
                state->complete(MDE_ERR_NOT_READY, "no_js_runtime_bound");
                return;
            }
            mde::ScopedJsDeadline bound(engine, budget_ms);
            mde_buffer_t error{};
            mde_status_t result = MDE_ERR_INTERNAL;
            try {
                if (engine->js.eval_script != nullptr) {
                    const std::string eval_source =
                        mde::is_ability_module_key(key.c_str()) ? mde::wrap_ability_script(source) : source;
                    result = engine->js.eval_script(engine->js.ctx, key.c_str(), eval_source.data(), eval_source.size(),
                                                    &error);
                }
            } catch (...) {
                result = MDE_ERR_INTERNAL;
            }
            std::string text;
            if (error.data != nullptr) {
                text.assign(error.data, error.len);
                mde_buffer_free(&error);
            }
            state->complete(result, text);
        },
        &body);
    if (out_error != nullptr && !body.empty()) {
        mde::write_buffer(body, out_error);
    }
    return status;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_set_js_runtime_port(mde_engine_t* engine, const mde_js_runtime_port_t* port) {    MDE_GUARD_BEGIN(mde_status_t)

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
#if MDE_WITH_BUILTIN_QUICKJS
    const mde_js_runtime_port_t replacement = port != nullptr ? *port : mde::make_default_test_vm_port();
    bool next_bound = true;
#else
    const mde_js_runtime_port_t replacement = port != nullptr ? *port : mde_js_runtime_port_t{};
    bool next_bound = port != nullptr;
#endif
    return run_sync(
        engine, 0,
        [engine, replacement, next_bound](const std::shared_ptr<mde::SyncCommandState>& state) {
            {
                /* The caller already gave up (MDE_ERR_TIMEOUT): the queued command must neither take over
                 * `replacement` nor destroy the port still bound, so ownership stays with the caller. */
                std::lock_guard<std::mutex> st_lock(state->mu);
                if (state->abandoned) {
                    return;
                }
            }
            engine->reload_context();
            {
                std::lock_guard<std::mutex> lock(engine->deadline_mu);   // swap the deadline hook with the port
                if (engine->js.destroy != nullptr) {
                    try {
                        engine->js.destroy(engine->js.ctx);
                    } catch (...) {
                    }
                }
                engine->js = replacement;
                engine->deadline_fn = replacement.set_deadline;
                engine->deadline_ctx = replacement.ctx;
            }
            engine->runtime_bound.store(next_bound, std::memory_order_release);
            if (next_bound && engine->js.set_host_bridge != nullptr) {
                try {
                    engine->js.set_host_bridge(engine->js.ctx, &mde::engine_reverse_sync, &mde::engine_reverse_async,
                                               engine);
                } catch (...) {
                }
            }
            state->complete(MDE_OK, "");
        },
        nullptr);
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_set_catalog_port(mde_engine_t* engine, const mde_catalog_port_t* port) {    MDE_GUARD_BEGIN(mde_status_t)

    if (engine == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    if (on_actor_thread(engine)) {
        return MDE_ERR_REENTRANT; /* rejected before touching the port / epoch: no Actor round-trip */
    }
    RawEngineRef borrow(engine);   // pointer compare first, lookup before the first dereference
    if (borrow.get() == nullptr) {
        return MDE_ERR_ENGINE_STOPPED; /* destroy already claimed the engine: nothing of it is touched */
    }
    uint64_t new_epoch = 0;
    {
        std::lock_guard<std::mutex> lock(engine->port_mu);
        engine->catalog_port = port != nullptr ? *port : mde_catalog_port_t{};
        new_epoch = engine->epoch.fetch_add(1) + 1;   // port and epoch move together, under one lock
    }
    if (port == nullptr) {
        return run_sync(engine, 0, [engine, new_epoch](const std::shared_ptr<mde::SyncCommandState>& state) {
            engine->commit_clear(new_epoch, false);
            state->complete(MDE_OK, "");
        }, nullptr);
    }
    return MDE_OK;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

mde_status_t mde_engine_set_host_port(mde_engine_t* engine, const mde_host_capability_port_t* port) {    MDE_GUARD_BEGIN(mde_status_t)

    if (engine == nullptr) {
        return MDE_ERR_INVALID_ARG;
    }
    RawEngineRef borrow(engine);   // pointer compare first, lookup before the first dereference
    if (borrow.get() == nullptr) {
        return MDE_ERR_ENGINE_STOPPED; /* destroy already claimed the engine: nothing of it is touched */
    }
    std::lock_guard<std::mutex> lock(engine->port_mu);
    engine->host_port = port != nullptr ? *port : mde_host_capability_port_t{};
    return MDE_OK;
    MDE_GUARD_END(MDE_ERR_INTERNAL)
}

}  // extern "C"
