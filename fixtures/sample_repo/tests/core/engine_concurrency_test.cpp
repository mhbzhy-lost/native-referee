// Actor concurrency pins for Review Focus #1–#4 (Spec §4.2.3, §4.3, §4.4): late callbacks after timeout /
// destroy, inline on_done without deadlock, catalog_source_epoch discard, coalesced lazy loading under
// concurrent readers + callers, stale-generation eviction guard, actor self-reentrancy, cancel / supersede /
// stop. Each smoke vector from argv[1] drives one TicketRegistry expiry round trip plus a fresh engine.
// Stage ③ (review r-mxycszgy-9ce07b): remote lazy loading, degraded runtime ports, single sync_catalog
// budget, handle get/destroy and destroy/sync_catalog races, base-eval reset. MDE_TEST_ONLY=<case> isolates one case.
#include "mde_check.h"
#include "mini_json.hpp"

#include "../shims/phase2a_replay.hpp"
#include "../../core/src/engine_internal.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <cstdlib>
#include <thread>
#include <vector>

/* Standard compile-time TSan detection (clang: __has_feature; gcc: __SANITIZE_THREAD__). */
#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define MDE_RUNNING_UNDER_TSAN 1
#endif
#endif
#if !defined(MDE_RUNNING_UNDER_TSAN) && defined(__SANITIZE_THREAD__)
#define MDE_RUNNING_UNDER_TSAN 1
#endif

#ifdef MDE_TEST_ALLOC_COUNTERS
extern "C" size_t mde_test_live_buffers(void);
#endif

namespace {

using mde_replay::int_or_zero;
using mde_replay::json_equal;
using mini_json::Value;

constexpr uint32_t kWaitMs = 300;
constexpr const char* kMd5Base1 = "0123456789abcdef0123456789abcdef";
constexpr const char* kMd5Base2 = "fedcba9876543210fedcba9876543210";
constexpr const char* kAlpha =
    "{\"kind\":\"ability\",\"ability\":\"alpha\",\"handlers\":{"
    "\"run\":{\"mode\":\"sync_result\",\"result\":{\"alpha\":true}},"
    "\"watch\":{\"mode\":\"reverse_async\",\"target_ability\":\"net\",\"target_api\":\"watch\"},"
    "\"hook\":{\"mode\":\"reenter_hook\"},"
    "\"slow\":{\"mode\":\"sync_result\",\"result\":{\"slow\":true}}}}";
constexpr const char* kBeta =
    "{\"kind\":\"ability\",\"ability\":\"beta\",\"handlers\":{\"run\":{\"mode\":\"sync_result\",\"result\":{\"beta\":true}}}}";

void sleep_ms(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

template <typename Pred>
void spin_until(const char* what, Pred pred) {
    for (int i = 0; i < 500 && !pred(); ++i) {
        sleep_ms(1);
    }
    MDE_CHECK(pred());
    (void)what;
}

// Thin counting wrapper around the default Test VM port: proves the plugin port contract and pins the
// coalesced lazy-load invariant (one base eval, one ability eval) while optionally slowing one api.
struct PortState;

struct CountingPort {
    std::mutex mu;
    int base_evals = 0;
    int ability_evals = 0;
    int reset_calls = 0;
    int destroy_calls = 0;
    std::string delay_api;
    int delay_ms = 0;
    PortState* last = nullptr;   // most recent wrapper: gives tests access to the VM behind the port

    std::pair<int, int> evals() {
        std::lock_guard<std::mutex> lock(mu);
        return {base_evals, ability_evals};
    }
    int resets() {
        std::lock_guard<std::mutex> lock(mu);
        return reset_calls;
    }
    int destroys() {
        std::lock_guard<std::mutex> lock(mu);
        return destroy_calls;
    }
};

// Per-port state: every counting_port() wraps its own default Test VM, so an engine may swap ports while the
// previous one is destroyed (the engine owns the PortState and frees it through destroy).
struct PortState {
    CountingPort* cp;
    mde_js_runtime_port_t inner;
};

mde_status_t cp_reset(void* ctx) {
    auto* st = static_cast<PortState*>(ctx);
    {
        std::lock_guard<std::mutex> lock(st->cp->mu);
        ++st->cp->reset_calls;
    }
    return st->inner.reset_context(st->inner.ctx);
}

mde_status_t cp_eval(void* ctx, const char* module_key, const char* script, size_t len, mde_buffer_t* out_error) {
    auto* st = static_cast<PortState*>(ctx);
    {
        std::lock_guard<std::mutex> lock(st->cp->mu);
        if (std::strncmp(module_key, "base:", 5) == 0) {
            ++st->cp->base_evals;
        } else {
            ++st->cp->ability_evals;
        }
    }
    return st->inner.eval_script(st->inner.ctx, module_key, script, len, out_error);
}

mde_status_t cp_evict(void* ctx, const char* ability) {
    auto* st = static_cast<PortState*>(ctx);
    return st->inner.evict_module(st->inner.ctx, ability);
}

mde_status_t cp_invoke(void* ctx, const char* call_id, const char* ability, const char* api, const char* params,
                       size_t len, const char* const* events, size_t count, mde_call_emit_fn emit, void* emit_user) {
    auto* st = static_cast<PortState*>(ctx);
    int delay = 0;
    {
        std::lock_guard<std::mutex> lock(st->cp->mu);
        if (api != nullptr && st->cp->delay_api == api) {
            delay = st->cp->delay_ms;
        }
    }
    if (delay > 0) {
        sleep_ms(delay);
    }
    return st->inner.invoke_ability(st->inner.ctx, call_id, ability, api, params, len, events, count, emit,
                                    emit_user);
}

void cp_bridge(void* ctx, mde_reverse_sync_fn sync_fn, mde_reverse_async_fn async_fn, void* user) {
    auto* st = static_cast<PortState*>(ctx);
    st->inner.set_host_bridge(st->inner.ctx, sync_fn, async_fn, user);
}

void cp_drain(void* ctx) {
    auto* st = static_cast<PortState*>(ctx);
    st->inner.drain_microtasks(st->inner.ctx);
}

size_t cp_live(void* ctx) {
    auto* st = static_cast<PortState*>(ctx);
    return st->inner.live_callbacks(st->inner.ctx);
}

void cp_destroy(void* ctx) {
    auto* st = static_cast<PortState*>(ctx);
    {
        std::lock_guard<std::mutex> lock(st->cp->mu);
        ++st->cp->destroy_calls;
    }
    st->inner.destroy(st->inner.ctx);
    delete st;
}

mde_js_runtime_port_t counting_port(CountingPort& cp) {
    auto* st = new PortState{&cp, mde::make_default_test_vm_port()};
    cp.last = st;
    mde_js_runtime_port_t port{};
    port.ctx = st;
    port.reset_context = &cp_reset;
    port.eval_script = &cp_eval;
    port.evict_module = &cp_evict;
    port.invoke_ability = &cp_invoke;
    port.set_host_bridge = &cp_bridge;
    port.drain_microtasks = &cp_drain;
    port.live_callbacks = &cp_live;
    port.destroy = &cp_destroy;
    return port;
}

// Mock catalog port: Inline replies inside fetch_catalog, Gated replies from a worker thread once the test
// releases the gate (deterministic "mid-sync" interleavings), Never / Silent never reply, Fail reports a
// fixed outcome.
struct CatalogMock {
    enum class Mode { Inline, Gated, Never, Silent, Fail };
    Mode mode = Mode::Inline;
    std::string catalog;
    mde_sync_outcome_t outcome = MDE_SYNC_DOWNLOAD_FAILED;
    int32_t fallback = 0;
    std::vector<uint64_t> cancelled;
    std::atomic<int> fetches{0};
    std::shared_ptr<std::promise<void>> gate = std::make_shared<std::promise<void>>();
    std::mutex worker_mu; /* guards `worker` across the fetching thread and release() */
    std::thread worker;
    std::once_flag released;

    ~CatalogMock() { release(); } /* never leave a joinable std::thread behind: that would std::terminate */

    mde_catalog_port_t port() {
        mde_catalog_port_t out{};
        out.ctx = this;
        out.fetch_catalog = &fetch;
        out.cancel_request = &cancel;
        return out;
    }

    static uint64_t fetch(void* ctx, mde_catalog_done_fn on_done, void* user) {
        auto* self = static_cast<CatalogMock*>(ctx);
        switch (self->mode) {
            case Mode::Inline:
                ++self->fetches;
                on_done(MDE_SYNC_OK, 0, self->catalog.data(), self->catalog.size(), user);
                return 1;
            case Mode::Gated: {
                const std::string body = self->catalog;
                std::shared_ptr<std::promise<void>> gate = self->gate;
                std::thread worker([gate, body, on_done, user] {
                    gate->get_future().wait();
                    on_done(MDE_SYNC_OK, 0, body.data(), body.size(), user);
                });
                {
                    /* Register the worker before publishing fetches: whoever observes fetches > 0 can join it. */
                    std::lock_guard<std::mutex> lock(self->worker_mu);
                    self->worker = std::move(worker);
                }
                ++self->fetches;
                return 42;
            }
            case Mode::Never:
                ++self->fetches;
                return 43;
            case Mode::Silent:
                ++self->fetches;
                return 0;
            case Mode::Fail:
                ++self->fetches;
                on_done(self->outcome, self->fallback, nullptr, 0, user);
                return 0;
        }
        return 0;
    }

    static void cancel(void* ctx, uint64_t request_id) {
        static_cast<CatalogMock*>(ctx)->cancelled.push_back(request_id);
    }

    void release() {
        std::call_once(released, [this] { gate->set_value(); });
        std::thread worker;
        {
            std::lock_guard<std::mutex> lock(worker_mu);
            worker = std::move(this->worker);
        }
        if (worker.joinable()) {
            worker.join();
        }
    }
};

// js_override lets a case hand in a deliberately degraded runtime port.
mde_engine_t* make_engine_with_port(CountingPort& cp, const mde_catalog_port_t* catalog_port, mde_host_capability_port_t* host,
                                    mde_js_runtime_port_t* js_override = nullptr) {
    mde_js_runtime_port_t js{};
    if (js_override == nullptr) js = counting_port(cp);
    mde_engine_config_t raw{};
    raw.env = "prod";
    raw.app_id = "app.mde";
    raw.platform = "ios";
    raw.app_version = "10.5.0";
    raw.os_version = "17.2";
    raw.default_timeout_ms = kWaitMs;
    raw.js_runtime = js_override != nullptr ? js_override : &js;
    raw.catalog_port = catalog_port;
    raw.host_port = host;
    return mde_engine_create(&raw);
}

mde_engine_t* make_engine(CountingPort& cp, CatalogMock* catalog, mde_host_capability_port_t* host) {
    mde_catalog_port_t catalog_port = catalog != nullptr ? catalog->port() : mde_catalog_port_t{};
    return make_engine_with_port(cp, catalog != nullptr ? &catalog_port : nullptr, host);
}

std::string request(const char* call_id, const char* api) {
    return std::string("{\"call_id\":\"") + call_id + "\",\"ability\":\"alpha\",\"api\":\"" + api + "\",\"params\":{}}";
}

mde_status_t apply(mde_engine_t* engine, const std::string& catalog) {
    return mde_engine_apply_catalog_json(engine, catalog.data(), catalog.size());
}

std::mutex g_check_mu;

Value invoke(mde_engine_t* engine, const std::string& request_json, uint32_t timeout_ms, mde_status_t* out_status) {
    mde_buffer_t response{};
    const mde_status_t status = mde_engine_invoke_sync(engine, request_json.data(), request_json.size(), timeout_ms, &response);
    Value env;
    const bool ok = response.data != nullptr && mde_replay::parse_json(std::string(response.data, response.len), env);
    mde_replay::free_buf(response);
    {
        std::lock_guard<std::mutex> lock(g_check_mu);
        MDE_CHECK(ok);
    }
    if (out_status != nullptr) {
        *out_status = status;
    }
    return env;
}

std::mutex g_collect_mu;

struct Collected {
    mde_event_kind_t kind;
    std::string payload;
    mde_status_t status;
};

void collect(const char* call_id, mde_event_kind_t kind, const char* event_name, const char* payload,
             size_t payload_len, mde_status_t status, void* user_data) {
    (void)call_id;
    (void)event_name;
    std::lock_guard<std::mutex> lock(g_collect_mu);
    auto* out = static_cast<std::vector<Collected>*>(user_data);
    out->push_back(Collected{kind, std::string(payload, payload_len), status});
}

size_t collected_size(const std::vector<Collected>& events) {
    std::lock_guard<std::mutex> lock(g_collect_mu);
    return events.size();
}

// Review Focus #1 — late catalog / invoke completions after timeout and after destroy.
void case_late_callbacks() {
    const std::string base1 = mde_replay::make_catalog("1.0.0", kMd5Base1, "alpha", kAlpha, "run,watch,hook,slow");
    CountingPort cp;
    cp.delay_api = "slow";
    cp.delay_ms = 40;
    CatalogMock catalog;
    catalog.mode = CatalogMock::Mode::Gated;
    catalog.catalog = base1;
    mde_engine_t* engine = make_engine(cp, &catalog, nullptr);
    MDE_CHECK(engine != nullptr);
    mde_sync_outcome_t outcome = MDE_SYNC_OK;
    MDE_CHECK(mde_engine_sync_catalog(engine, 10, &outcome) == MDE_ERR_TIMEOUT);
    MDE_CHECK(outcome == MDE_SYNC_DOWNLOAD_FAILED);
    MDE_CHECK(catalog.cancelled.size() == 1 && catalog.cancelled[0] == 42);
    MDE_CHECK(mde_engine_is_ready(engine) == 0);
    MDE_CHECK(mde_engine_last_fallback_code(engine) == MDE_ERR_TIMEOUT);

    /* invoke_sync timeout while the slow command keeps running on the actor and lands in heap state later */
    MDE_CHECK(apply(engine, base1) == MDE_OK);
    mde_status_t status = MDE_OK;
    Value env = invoke(engine, request("late-1", "slow"), 10, &status);
    MDE_CHECK(status == MDE_ERR_TIMEOUT);
    MDE_CHECK(!mde_replay::bool_or_false(env.find("ok")) && int_or_zero(env.find("code")) == MDE_ERR_TIMEOUT);
    MDE_CHECK(mde_replay::str_or_empty(env.find("call_id")) == "late-1");
    std::thread pending_caller([&] {
        mde_status_t pending_status = MDE_OK;
        Value pending_env = invoke(engine, request("late-2", "slow"), kWaitMs, &pending_status);
        MDE_CHECK(pending_status == MDE_OK && mde_replay::bool_or_false(pending_env.find("ok")));
    });
    sleep_ms(5);
    mde_engine_destroy(engine); /* joins only after the in-flight slow command completed */
    pending_caller.join();
    MDE_CHECK(mde_test_live_engines() == 0);
    catalog.release(); /* the gated on_done fires after destroy: dropped, no UAF under ASan */
    MDE_CHECK(mde_test_live_buffers() == 0);
}

// Review Focus #3 — inline on_done settles once without deadlocking; apply / clear / set_catalog_port
// mid-sync bump catalog_source_epoch and the stale fetch result is discarded. Also pins fallback semantics.
void case_epoch_and_fallbacks() {
    const std::string base1 = mde_replay::make_catalog("1.0.0", kMd5Base1, "alpha", kAlpha, "run,watch,hook,slow");
    const std::string beta = mde_replay::make_catalog("1.0.0", kMd5Base1, "beta", kBeta, "run");
    {
        CountingPort cp;
        CatalogMock catalog;
        catalog.catalog = base1;
        mde_engine_t* engine = make_engine(cp, &catalog, nullptr);
        MDE_CHECK(engine != nullptr);
        mde_sync_outcome_t outcome = MDE_SYNC_OK;
        MDE_CHECK(mde_engine_sync_catalog(engine, 10, &outcome) == MDE_OK);
        MDE_CHECK(outcome == MDE_SYNC_OK && catalog.fetches == 1 && catalog.cancelled.empty());
        MDE_CHECK(mde_engine_is_ready(engine) == 1 && mde_engine_has_ability(engine, "alpha") == 1);
        mde_engine_destroy(engine);
        MDE_CHECK(mde_test_live_engines() == 0);
    }
    for (int variant = 0; variant < 3; ++variant) {
        CountingPort cp;
        CatalogMock catalog;
        catalog.mode = CatalogMock::Mode::Gated;
        catalog.catalog = beta;
        mde_engine_t* engine = make_engine(cp, &catalog, nullptr);
        MDE_CHECK(engine != nullptr);
        MDE_CHECK(apply(engine, base1) == MDE_OK);
        mde_status_t result = MDE_ERR_INTERNAL;
        mde_sync_outcome_t outcome = MDE_SYNC_OK;
        std::thread caller([&] { result = mde_engine_sync_catalog(engine, kWaitMs, &outcome); });
        spin_until("fetch started", [&] { return catalog.fetches.load() == 1; });
        if (variant == 0) {
            MDE_CHECK(apply(engine, base1) == MDE_OK);
        } else if (variant == 1) {
            MDE_CHECK(mde_engine_clear_catalog(engine) == MDE_OK);
        } else {
            CatalogMock replacement;
            replacement.catalog = base1;
            mde_catalog_port_t replacement_port = replacement.port();
            MDE_CHECK(mde_engine_set_catalog_port(engine, &replacement_port) == MDE_OK);
        }
        catalog.release();
        caller.join();
        MDE_CHECK(result == MDE_OK);
        MDE_CHECK(mde_engine_has_ability(engine, "beta") == 0); /* stale result discarded */
        MDE_CHECK(mde_engine_is_ready(engine) == (variant == 1 ? 0 : 1));
        mde_engine_destroy(engine);
        MDE_CHECK(mde_test_live_engines() == 0);
    }
    struct Fallback {
        CatalogMock::Mode mode;
        mde_sync_outcome_t outcome;
        int32_t port_fallback;
        mde_status_t status;
        int32_t expected_code;
        int ready_after;
    };
    const Fallback fallbacks[] = {
        {CatalogMock::Mode::Fail, MDE_SYNC_DOWNLOAD_FAILED, MDE_ERR_HOST_BRIDGE, MDE_OK, MDE_ERR_HOST_BRIDGE, 1},
        {CatalogMock::Mode::Fail, MDE_SYNC_NOT_READY, 0, MDE_OK, MDE_ERR_NOT_READY, 1},
        {CatalogMock::Mode::Silent, MDE_SYNC_DOWNLOAD_FAILED, 0, MDE_OK, MDE_ERR_INTERNAL, 1},
        {CatalogMock::Mode::Never, MDE_SYNC_DOWNLOAD_FAILED, 0, MDE_ERR_TIMEOUT, MDE_ERR_TIMEOUT, 1},
        {CatalogMock::Mode::Fail, MDE_SYNC_NO_DELIVERY, 0, MDE_OK, 0, 0},
    };
    for (const Fallback& item : fallbacks) {
        CountingPort cp;
        CatalogMock catalog;
        catalog.mode = item.mode;
        catalog.outcome = item.outcome;
        catalog.fallback = item.port_fallback;
        mde_engine_t* engine = make_engine(cp, &catalog, nullptr);
        MDE_CHECK(engine != nullptr);
        MDE_CHECK(apply(engine, base1) == MDE_OK);
        MDE_CHECK(apply(engine, base1) == MDE_OK); /* second valid apply must not disturb anything */
        mde_sync_outcome_t outcome = MDE_SYNC_OK;
        const mde_status_t status = mde_engine_sync_catalog(engine, 10, &outcome);
        MDE_CHECK(status == item.status);
        MDE_CHECK(outcome == item.outcome);
        MDE_CHECK(mde_engine_last_fallback_code(engine) == item.expected_code);
        MDE_CHECK(mde_engine_is_ready(engine) == item.ready_after);
        if (item.ready_after == 1) {
            mde_status_t call_status = MDE_ERR_INTERNAL;
            Value env = invoke(engine, request("fb", "run"), kWaitMs, &call_status);
            MDE_CHECK(call_status == MDE_OK && mde_replay::bool_or_false(env.find("ok")));
        } else {
            MDE_CHECK(mde_engine_has_ability(engine, "alpha") == 0);
            mde_status_t call_status = MDE_OK;
            Value env = invoke(engine, request("fb", "run"), kWaitMs, &call_status);
            MDE_CHECK(call_status == MDE_ERR_NOT_FOUND && int_or_zero(env.find("code")) == MDE_ERR_NOT_FOUND);
        }
        mde_engine_destroy(engine);
        MDE_CHECK(mde_test_live_engines() == 0);
    }
    {
        CountingPort cp;
        mde_engine_t* engine = make_engine(cp, nullptr, nullptr);
        MDE_CHECK(engine != nullptr);
        mde_sync_outcome_t outcome = MDE_SYNC_OK;
        MDE_CHECK(mde_engine_sync_catalog(engine, 10, &outcome) == MDE_ERR_NOT_READY);
        MDE_CHECK(outcome == MDE_SYNC_NOT_READY && mde_engine_last_fallback_code(engine) == MDE_ERR_NOT_READY);
        MDE_CHECK(mde_engine_clear_catalog(engine) == MDE_OK); /* evicting with no base loaded is a no-op */
        MDE_CHECK(!mde::test_stale_evict(engine, "alpha", 0));
        mde_engine_destroy(engine);
        MDE_CHECK(mde_test_live_engines() == 0);
    }
}

// Review Focus #2 — 8 readers + 4 callers coalesce into one base / ability eval; a stale-generation
// eviction can never remove a module loaded under a newer generation.
void case_coalesced_lazy_load() {
    const std::string base1 = mde_replay::make_catalog("1.0.0", kMd5Base1, "alpha", kAlpha, "run,watch,hook,slow");
    const std::string base2 = mde_replay::make_catalog("2.0.0", kMd5Base2, "alpha", kAlpha, "run,watch,hook,slow");
    const std::string base2_only = mde_replay::make_catalog("2.0.0", kMd5Base2, "", "", "");
    CountingPort cp;
    CatalogMock catalog;
    catalog.catalog = base1;
    mde_engine_t* engine = make_engine(cp, &catalog, nullptr);
    MDE_CHECK(engine != nullptr);
    mde_sync_outcome_t outcome = MDE_SYNC_OK;
    MDE_CHECK(mde_engine_sync_catalog(engine, kWaitMs, &outcome) == MDE_OK);
    std::atomic<int> armed{0};
    std::atomic<bool> go{false};
    std::atomic<int> bad_ready{0};
    std::atomic<int> bad_has{0};
    std::atomic<int> bad_callable{0};
    std::atomic<int> bad_invoke{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; ++i) {
        threads.emplace_back([&] {
            ++armed;
            while (!go.load()) {
                std::this_thread::yield();
            }
            for (int round = 0; round < 200; ++round) {
                if (mde_engine_is_ready(engine) != 1) ++bad_ready;
                if (mde_engine_has_ability(engine, "alpha") != 1) ++bad_has;
                if (mde_engine_is_ability_callable(engine, "alpha", "run") != 1) ++bad_callable;
            }
        });
    }
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&] {
            ++armed;
            while (!go.load()) {
                std::this_thread::yield();
            }
            mde_buffer_t response{};
            const std::string req = request("coalesce", "run");
            const mde_status_t status = mde_engine_invoke_sync(engine, req.data(), req.size(), kWaitMs, &response);
            Value env;
            const bool parsed = response.data != nullptr && mde_replay::parse_json(std::string(response.data, response.len), env);
            mde_replay::free_buf(response);
            if (!parsed || status != MDE_OK || !json_equal(*env.find("data"), mde_replay::parse_json("{\"alpha\":true}"))) {
                ++bad_invoke;
            }
        });
    }
    while (armed.load() < 12) {
        std::this_thread::yield();
    }
    go.store(true);
    for (std::thread& thread : threads) {
        thread.join();
    }
    MDE_CHECK(bad_ready.load() == 0);
    MDE_CHECK(bad_has.load() == 0);
    MDE_CHECK(bad_callable.load() == 0);
    MDE_CHECK(bad_invoke.load() == 0);
    MDE_CHECK(cp.evals() == std::make_pair(1, 1));

    MDE_CHECK(apply(engine, base2) == MDE_OK); /* base reload: generation bump, modules dropped */
    MDE_CHECK(mde_engine_loaded_version(engine, nullptr, nullptr) == MDE_ERR_INVALID_ARG);
    mde_buffer_t version{};
    MDE_CHECK(mde_engine_invoke_sync(engine, request("gen2", "run").data(), request("gen2", "run").size(), kWaitMs, &version) == MDE_OK);
    mde_replay::free_buf(version);
    MDE_CHECK(cp.evals() == std::make_pair(2, 2));
    MDE_CHECK(mde_engine_loaded_version(engine, "alpha", &version) == MDE_OK);
    MDE_CHECK(version.data != nullptr && std::string(version.data) == "1.0.0");
    mde_replay::free_buf(version);
    MDE_CHECK(mde_engine_loaded_version(engine, nullptr, &version) == MDE_OK);
    MDE_CHECK(version.data != nullptr && std::string(version.data) == "2.0.0");
    mde_replay::free_buf(version);
    MDE_CHECK(apply(engine, base2) == MDE_OK); /* identical snapshot keeps the module loaded */
    MDE_CHECK(!mde::test_stale_evict(engine, "alpha", 1)); /* stale generation cannot evict a gen-2 module */
    mde_status_t status = MDE_ERR_INTERNAL;
    Value env = invoke(engine, request("gen2b", "run"), kWaitMs, &status);
    MDE_CHECK(status == MDE_OK && mde_replay::bool_or_false(env.find("ok")));
    MDE_CHECK(cp.evals() == std::make_pair(2, 2));
    MDE_CHECK(apply(engine, base2_only) == MDE_OK); /* authoritative removal evicts under the live generation */
    MDE_CHECK(mde::test_stale_evict(engine, "alpha", 2) == false); /* already gone */
    env = invoke(engine, request("gone", "run"), kWaitMs, &status);
    MDE_CHECK(status == MDE_ERR_NOT_FOUND && int_or_zero(env.find("code")) == MDE_ERR_NOT_FOUND);
    MDE_CHECK(apply(engine, base2) == MDE_OK);
    env = invoke(engine, request("back", "run"), kWaitMs, &status);
    MDE_CHECK(status == MDE_OK && mde_replay::bool_or_false(env.find("ok")));
    MDE_CHECK(cp.evals() == std::make_pair(2, 3));
    mde_engine_destroy(engine);
    MDE_CHECK(mde_test_live_engines() == 0);
}

// Review Focus #3/#4 — actor self-reentrancy is rejected, cancel settles exactly once, a duplicate call_id
// supersedes the older call, and destroy settles in-flight calls with ENGINE_STOPPED exactly once.
void case_reentrancy_cancel_supersede_stop() {
    const std::string base1 = mde_replay::make_catalog("1.0.0", kMd5Base1, "alpha", kAlpha, "run,watch,hook,slow");
    CountingPort cp;
    CatalogMock catalog;
    catalog.catalog = base1;
    mde_replay::MockHost host;
    host.hold_async = true;
    mde_host_capability_port_t host_port = host.port();
    mde_engine_t* engine = make_engine(cp, &catalog, &host_port);
    MDE_CHECK(engine != nullptr);
    MDE_CHECK(apply(engine, base1) == MDE_OK);
    struct Reenter {
        mde_engine_t* engine;
        mde_status_t sync = MDE_OK;
        mde_status_t async = MDE_OK;
        mde_status_t cancel = MDE_OK;
        mde_status_t eval = MDE_OK;
        mde_status_t apply = MDE_OK;
        mde_status_t clear = MDE_OK;
        mde_status_t sync_catalog = MDE_OK;
    } reenter{engine};
    mde::test_vm_set_reenter_callback(&cp.last->inner, [](void* user) {
        auto* r = static_cast<Reenter*>(user);
        mde_buffer_t buf{};
        r->sync = mde_engine_invoke_sync(r->engine, "{}", 2, 10, &buf);
        mde_replay::free_buf(buf);
        r->async = mde_engine_invoke_async(r->engine, request("re", "run").data(), request("re", "run").size(), nullptr, nullptr, &buf);
        mde_replay::free_buf(buf);
        r->cancel = mde_engine_cancel_call(r->engine, "hook-1");
        r->eval = mde_engine_eval_script(r->engine, "k", "{}", 2, 10, &buf);
        mde_replay::free_buf(buf);
        r->apply = mde_engine_apply_catalog_json(r->engine, "{}", 2);
        r->clear = mde_engine_clear_catalog(r->engine);
        mde_sync_outcome_t outcome = MDE_SYNC_OK;
        r->sync_catalog = mde_engine_sync_catalog(r->engine, 10, &outcome);
    }, &reenter);
    mde_status_t status = MDE_ERR_INTERNAL;
    Value env = invoke(engine, request("hook-1", "hook"), kWaitMs, &status);
    MDE_CHECK(status == MDE_OK && json_equal(*env.find("data"), mde_replay::parse_json("{\"ok\":true}")));
    MDE_CHECK(reenter.sync == MDE_ERR_REENTRANT && reenter.cancel == MDE_ERR_REENTRANT);
    MDE_CHECK(reenter.eval == MDE_ERR_REENTRANT && reenter.apply == MDE_ERR_REENTRANT);
    MDE_CHECK(reenter.clear == MDE_ERR_REENTRANT && reenter.sync_catalog == MDE_ERR_REENTRANT);
    MDE_CHECK(reenter.async == MDE_OK); /* non-blocking submission from the actor thread is allowed */
    spin_until("reentrant async call drained", [&] { return cp.last->inner.live_callbacks(cp.last->inner.ctx) == 0; });

    std::vector<Collected> cancelled_events;
    mde_buffer_t call_id{};
    MDE_CHECK(mde_engine_invoke_async(engine, request("watch-1", "watch").data(), request("watch-1", "watch").size(),
                                      &collect, &cancelled_events, &call_id) == MDE_OK);
    MDE_CHECK(call_id.data != nullptr && std::string(call_id.data) == "watch-1");
    mde_replay::free_buf(call_id);
    spin_until("reverse call reached the host", [&] { return host.async_calls == 1; });
    MDE_CHECK(mde_engine_cancel_call(engine, "watch-1") == MDE_OK);
    spin_until("cancelled call settled", [&] { return collected_size(cancelled_events) == 1; });
    MDE_CHECK(cancelled_events.size() == 1 && cancelled_events[0].kind == MDE_EVENT_ERROR);
    MDE_CHECK(cancelled_events.size() == 1 && cancelled_events[0].status == MDE_ERR_CANCELLED);
    MDE_CHECK(mde_engine_cancel_call(engine, "watch-1") == MDE_ERR_NOT_FOUND);
    host.reply_later("{\"status_code\":99,\"type\":\"finish\",\"data\":null}", 0); /* late host reply */
    sleep_ms(5);
    MDE_CHECK(collected_size(cancelled_events) == 1);

    std::vector<Collected> superseded_events;
    std::vector<Collected> survivor_events;
    MDE_CHECK(mde_engine_invoke_async(engine, request("dup", "watch").data(), request("dup", "watch").size(),
                                      &collect, &superseded_events, &call_id) == MDE_OK);
    mde_replay::free_buf(call_id);
    spin_until("first dup reached the host", [&] { return host.async_calls == 2; });
    MDE_CHECK(mde_engine_invoke_async(engine, request("dup", "watch").data(), request("dup", "watch").size(),
                                      &collect, &survivor_events, &call_id) == MDE_OK);
    mde_replay::free_buf(call_id);
    spin_until("older dup settled", [&] { return collected_size(superseded_events) == 1; });
    MDE_CHECK(superseded_events.size() == 1 && superseded_events[0].status == MDE_ERR_SUPERSEDED);
    MDE_CHECK(superseded_events.size() == 1 && superseded_events[0].kind == MDE_EVENT_ERROR);
    host.reply_later("{\"status_code\":1,\"type\":\"result\",\"data\":{\"stale\":true}}", 0); /* superseded ticket */
    sleep_ms(5);
    MDE_CHECK(collected_size(superseded_events) == 1 && collected_size(survivor_events) == 0);
    mde_engine_destroy(engine); /* survivor still pending: settled exactly once with ENGINE_STOPPED */
    spin_until("pending call stopped", [&] { return collected_size(survivor_events) == 1; });
    MDE_CHECK(survivor_events.size() == 1 && survivor_events[0].status == MDE_ERR_ENGINE_STOPPED);
    MDE_CHECK(survivor_events.size() == 1 && survivor_events[0].kind == MDE_EVENT_ERROR);
    sleep_ms(5);
    MDE_CHECK(survivor_events.size() == 1);
    MDE_CHECK(mde_test_live_engines() == 0);

    mde_replay::MockHost host2;
    host2.hold_async = true;
    mde_host_capability_port_t host_port2 = host2.port();
    mde_engine_t* engine2 = make_engine(cp, &catalog, &host_port2);
    MDE_CHECK(engine2 != nullptr);
    MDE_CHECK(apply(engine2, base1) == MDE_OK);
    mde_status_t stopped_status = MDE_OK;
    Value stopped_env;
    std::thread blocked([&] { stopped_env = invoke(engine2, request("pending", "watch"), kWaitMs, &stopped_status); });
    spin_until("sync reverse call reached the host", [&] { return host2.async_calls == 1; });
    mde_engine_destroy(engine2);
    blocked.join();
    MDE_CHECK(stopped_status == MDE_ERR_ENGINE_STOPPED);
    MDE_CHECK(!mde_replay::bool_or_false(stopped_env.find("ok")) && int_or_zero(stopped_env.find("code")) == MDE_ERR_ENGINE_STOPPED);
    MDE_CHECK(mde_test_live_engines() == 0);
    MDE_CHECK(cp.destroys() >= 1); /* the engine released the runtime port it owned */
}

void check_handle_table() {
    const uint64_t missing = mde_engine_handle_create_json("not json", 8);
    MDE_CHECK(missing == 0 && mde_engine_handle_get(0) == nullptr && mde_engine_handle_get(7) == nullptr);
    const char* config = "{\"env\":\"prod\",\"app_id\":\"app.mde\",\"platform\":\"ios\",\"app_version\":\"1\",\"os_version\":\"1\"}";
    const uint64_t handle = mde_engine_handle_create_json(config, std::strlen(config));
    MDE_CHECK(handle >= 1 && handle < (uint64_t(1) << 53));
    mde_engine_t* engine = mde_engine_handle_get(handle);
    MDE_CHECK(engine != nullptr && mde_engine_is_ready(engine) == 0);
    mde_engine_handle_destroy(handle);
    MDE_CHECK(mde_engine_handle_get(handle) == nullptr);
    MDE_CHECK(mde_test_live_engines() == 0);
    mde_engine_handle_destroy(handle); /* double destroy is a no-op */
}

// ---- Stage ③ (review r-mxycszgy-9ce07b) ----

mini_json::Value* member(Value& obj, const char* key) {
    if (!obj.is_object()) return nullptr;
    for (auto& kv : obj.as_object()) {
        if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

void strip_script(const std::string&, Value* artifact) {
    auto& obj = artifact->as_object();
    for (auto it = obj.begin(); it != obj.end();) {
        it = it->first == "script" ? obj.erase(it) : it + 1;
    }
}

void set_base_fail(const std::string& key, Value* artifact) {
    if (key == "base") {
        artifact->set("script", Value(std::string("{\"kind\":\"base\",\"version\":\"1.0.0\",\"fail\":true}")));
    }
}

// Rewrites the artifact scripts of a catalog document through editor(delivery_key, artifact).
template <typename Editor>
std::string edit_artifacts(const std::string& catalog, Editor editor) {
    Value doc = mde_replay::parse_json(catalog);
    for (auto& page : member(doc, "pages")->as_array()) {
        for (auto& res : member(page, "resources")->as_array()) {
            for (auto& entry : member(res, "entries")->as_array()) {
                editor(member(res, "delivery_key")->as_string(), member(entry, "artifact"));
            }
        }
    }
    return mini_json::dump(doc);
}

// Catalog port that only serves load_artifact: the catalog carries no inline scripts, so lazy loading has to
// fetch the code (keyed by URL, falling back to `script`).
struct ArtifactMock {
    std::string script;
    std::map<std::string, std::string> by_url;
    mde_status_t status = MDE_OK;
    std::vector<std::string> loaded;   // "url|expected_md5" per load_artifact call

    mde_catalog_port_t port() {
        mde_catalog_port_t out{};
        out.ctx = this;
        out.load_artifact = &load;
        return out;
    }
    static mde_status_t load(void* ctx, const char* url, const char* md5, mde_buffer_t* out) {
        auto* self = static_cast<ArtifactMock*>(ctx);
        const std::string key = url != nullptr ? url : "";
        self->loaded.push_back(key + "|" + (md5 != nullptr ? md5 : ""));
        const auto it = self->by_url.find(key);
        mde::write_buffer(self->status == MDE_OK ? (it != self->by_url.end() ? it->second : self->script) : std::string(), out);
        return self->status;
    }
};

// Stage ③ #2 — remote abilities: without an inline script the code comes from load_artifact; an empty result
// is NOT_READY, never reaches eval_script and never lands in `loaded`; a later good load recovers.
void case_remote_ability_lazy_load() {
    const std::string remote = edit_artifacts(mde_replay::make_catalog("1.0.0", kMd5Base1, "alpha", kAlpha, "run"),
                                              [](const std::string& key, Value* artifact) {
                                                  if (key != "base") strip_script(key, artifact);
                                              });
    const std::string all_remote =
        edit_artifacts(mde_replay::make_catalog("1.0.0", kMd5Base1, "alpha", kAlpha, "run"), &strip_script);
    mde_buffer_t version{};
    {
        CountingPort cp;
        ArtifactMock artifacts;
        artifacts.script = kAlpha;
        mde_catalog_port_t port = artifacts.port();
        mde_engine_t* engine = make_engine_with_port(cp, &port, nullptr);
        MDE_CHECK(engine != nullptr && apply(engine, remote) == MDE_OK);
        mde_status_t status = MDE_ERR_INTERNAL;
        Value env = invoke(engine, request("remote-1", "run"), kWaitMs, &status);
        MDE_CHECK(status == MDE_OK && json_equal(*env.find("data"), mde_replay::parse_json("{\"alpha\":true}")));
        MDE_CHECK(artifacts.loaded.size() == 1u &&
                  artifacts.loaded[0] == "https://cdn.mde/alpha.js|aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
        MDE_CHECK(cp.evals() == std::make_pair(1, 1));
        version = mde_buffer_t{};
        MDE_CHECK(mde_engine_loaded_version(engine, "alpha", &version) == MDE_OK && version.data != nullptr &&
                  std::string(version.data, version.len) == "1.0.0");
        mde_replay::free_buf(version);
        env = invoke(engine, request("remote-2", "run"), kWaitMs, &status); /* cached: no second load */
        MDE_CHECK(status == MDE_OK && artifacts.loaded.size() == 1u && cp.evals().second == 1);
        mde_engine_destroy(engine);
    }
    {
        CountingPort cp;
        ArtifactMock empty; /* serves an empty script */
        mde_catalog_port_t port = empty.port();
        mde_engine_t* engine = make_engine_with_port(cp, &port, nullptr);
        MDE_CHECK(engine != nullptr && apply(engine, remote) == MDE_OK);
        mde_status_t status = MDE_ERR_INTERNAL;
        Value env = invoke(engine, request("remote-empty", "run"), kWaitMs, &status);
        MDE_CHECK(status == MDE_ERR_NOT_READY && int_or_zero(env.find("code")) == MDE_ERR_NOT_READY);
        MDE_CHECK(cp.evals().second == 0 && empty.loaded.size() == 1u);
        version = mde_buffer_t{};
        MDE_CHECK(mde_engine_loaded_version(engine, "alpha", &version) == MDE_ERR_NOT_READY && version.data == nullptr);
        empty.script = kAlpha; /* provider recovers: the retry succeeds and is cached */
        env = invoke(engine, request("remote-retry", "run"), kWaitMs, &status);
        MDE_CHECK(status == MDE_OK && cp.evals() == std::make_pair(1, 1) && empty.loaded.size() == 2u);
        mde_engine_destroy(engine);
    }
    {
        // A failing provider answers with its own status; the base itself may also be remote.
        CountingPort cp;
        ArtifactMock failing;
        failing.status = MDE_ERR_HOST_BRIDGE;
        mde_catalog_port_t port = failing.port();
        mde_engine_t* engine = make_engine_with_port(cp, &port, nullptr);
        MDE_CHECK(engine != nullptr && apply(engine, remote) == MDE_OK);
        mde_status_t status = MDE_ERR_INTERNAL;
        Value env = invoke(engine, request("remote-fail", "run"), kWaitMs, &status);
        MDE_CHECK(status == MDE_ERR_HOST_BRIDGE && cp.evals().second == 0);
        mde_engine_destroy(engine);

        CountingPort cp2;
        failing.status = MDE_OK;
        failing.by_url["https://cdn.mde/base.js"] = "{\"kind\":\"base\",\"version\":\"1.0.0\"}";
        failing.script = kAlpha;
        mde_catalog_port_t port2 = failing.port();
        mde_engine_t* engine2 = make_engine_with_port(cp2, &port2, nullptr);
        MDE_CHECK(engine2 != nullptr && apply(engine2, all_remote) == MDE_OK);
        env = invoke(engine2, request("remote-base", "run"), kWaitMs, &status);
        MDE_CHECK(status == MDE_OK && cp2.evals() == std::make_pair(1, 1));
        MDE_CHECK(failing.loaded.size() == 3u &&
                  failing.loaded[1] == "https://cdn.mde/base.js|0123456789abcdef0123456789abcdef");
        mde_engine_destroy(engine2);
    }
    MDE_CHECK(mde_test_live_engines() == 0);
}

mde_status_t ok_eval(void*, const char*, const char*, size_t, mde_buffer_t* out_error) {
    out_error->data = nullptr;
    out_error->len = 0;
    return MDE_OK;
}
bool g_throw_eval = false;
mde_status_t maybe_throw_eval(void* ctx, const char* key, const char* script, size_t len, mde_buffer_t* out_error) {
    if (g_throw_eval) throw std::runtime_error("eval exploded");
    return ok_eval(ctx, key, script, len, out_error);
}
void throw_bridge(void*, mde_reverse_sync_fn, mde_reverse_async_fn, void*) {
    throw std::runtime_error("bridge refused");
}

// Stage ③ #3 — a partially populated or throwing runtime port degrades to MDE_ERR_INTERNAL instead of
// crashing (null invoke_ability) or terminating the process (set_host_bridge throwing on the Actor).
void case_degraded_ports() {
    const std::string base1 = mde_replay::make_catalog("1.0.0", kMd5Base1, "alpha", kAlpha, "run");
    {
        CountingPort cp;
        mde_engine_t* engine = make_engine(cp, nullptr, nullptr);
        MDE_CHECK(engine != nullptr && apply(engine, base1) == MDE_OK);
        mde_js_runtime_port_t broken = counting_port(cp);
        broken.invoke_ability = nullptr;
        MDE_CHECK(mde_engine_set_js_runtime_port(engine, &broken) == MDE_OK);
        mde_status_t status = MDE_OK;
        Value env = invoke(engine, request("degraded-1", "run"), kWaitMs, &status);
        MDE_CHECK(status == MDE_ERR_INTERNAL && int_or_zero(env.find("code")) == MDE_ERR_INTERNAL);
        mde_js_runtime_port_t fixed = counting_port(cp);
        MDE_CHECK(mde_engine_set_js_runtime_port(engine, &fixed) == MDE_OK);
        env = invoke(engine, request("degraded-2", "run"), kWaitMs, &status);
        MDE_CHECK(status == MDE_OK && json_equal(*env.find("data"), mde_replay::parse_json("{\"alpha\":true}")));
        mde_engine_destroy(engine);
    }
    {
        CountingPort cp;
        mde_js_runtime_port_t js = counting_port(cp);
        js.set_host_bridge = &throw_bridge;
        mde_engine_t* engine = make_engine_with_port(cp, nullptr, nullptr, &js);
        MDE_CHECK(engine != nullptr && apply(engine, base1) == MDE_OK); /* Actor started despite the throw */
        mde_status_t status = MDE_ERR_INTERNAL;
        Value env = invoke(engine, request("bridge-throw", "run"), kWaitMs, &status);
        MDE_CHECK(status == MDE_OK);
        mde_js_runtime_port_t again = counting_port(cp);
        again.set_host_bridge = &throw_bridge;
        MDE_CHECK(mde_engine_set_js_runtime_port(engine, &again) == MDE_OK); /* neither aborts nor hangs */
        mde_js_runtime_port_t throwing = counting_port(cp);
        throwing.eval_script = &maybe_throw_eval;
        MDE_CHECK(mde_engine_set_js_runtime_port(engine, &throwing) == MDE_OK);
        g_throw_eval = true;
        env = invoke(engine, request("eval-throw", "run"), kWaitMs, &status);
        g_throw_eval = false;
        MDE_CHECK(status == MDE_ERR_INTERNAL);
        mde_engine_destroy(engine);
    }
    MDE_CHECK(mde_test_live_engines() == 0);
}

// Stage ③ #4 — sync_catalog spends ONE wall-clock budget on fetch_catalog + the Actor commit together: a
// slow fetch shrinks the commit wait instead of adding a second full timeout on top.
void case_sync_catalog_single_budget() {
    const std::string catalog = mde_replay::make_catalog("1.0.0", kMd5Base1, "alpha", kAlpha, "run,slow");
    {
        CountingPort cp;
        cp.delay_api = "slow";
        cp.delay_ms = 200;
        CatalogMock gated;
        gated.mode = CatalogMock::Mode::Gated;
        gated.catalog = catalog;
        mde_engine_t* engine = make_engine(cp, &gated, nullptr);
        MDE_CHECK(engine != nullptr && apply(engine, catalog) == MDE_OK);
        mde_status_t slow_status = MDE_ERR_INTERNAL;
        std::thread slow_caller([&] { invoke(engine, request("budget-slow", "slow"), 1000, &slow_status); });
        sleep_ms(20); /* let the 200ms command occupy the Actor */
        std::thread releaser([&] {
            sleep_ms(50);
            gated.release();
        });
        mde_sync_outcome_t outcome = MDE_SYNC_NO_DELIVERY;
        const auto t0 = std::chrono::steady_clock::now();
        const mde_status_t status = mde_engine_sync_catalog(engine, 150, &outcome);
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        const int32_t fallback_after_timeout = mde_engine_last_fallback_code(engine);
        const bool cancelled_empty = gated.cancelled.empty();
        releaser.join();
        slow_caller.join();
        MDE_CHECK(status == MDE_ERR_TIMEOUT && outcome == MDE_SYNC_DOWNLOAD_FAILED);
        MDE_CHECK(fallback_after_timeout == MDE_ERR_TIMEOUT && cancelled_empty);
#ifdef MDE_RUNNING_UNDER_TSAN
        MDE_CHECK(elapsed >= 140 && elapsed < 450); /* TSan serialisation inflates the ~150ms budget */
#else
        MDE_CHECK(elapsed >= 140 && elapsed < 220); /* ~150ms total, not 50ms fetch + 150ms commit */
#endif
        MDE_CHECK(slow_status == MDE_OK);
        MDE_CHECK(mde_engine_is_ready(engine) == 1); /* the abandoned commit still landed once the Actor freed up */
        mde_engine_destroy(engine);
    }
    {
        // Sanity: an inline fetch on an idle Actor still completes far inside the same budget.
        CountingPort cp;
        CatalogMock inline_mock;
        inline_mock.catalog = catalog;
        mde_engine_t* engine = make_engine(cp, &inline_mock, nullptr);
        mde_sync_outcome_t outcome = MDE_SYNC_NO_DELIVERY;
        const auto t0 = std::chrono::steady_clock::now();
        const mde_status_t status = mde_engine_sync_catalog(engine, 150, &outcome);
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        MDE_CHECK(status == MDE_OK && outcome == MDE_SYNC_OK && elapsed < 100);
        mde_engine_destroy(engine);
    }
    MDE_CHECK(mde_test_live_engines() == 0);
}

// Stage ③ #5 — handle entries retain the engine for the duration of each call: a concurrent
// mde_engine_handle_destroy never frees an engine underneath a caller (ASan would report a UAF), and the
// engine is really gone once every caller has returned.
void case_handle_destroy_race() {
    const std::string catalog = mde_replay::make_catalog("1.0.0", kMd5Base1, "alpha", kAlpha, "run");
    const char* config = "{\"env\":\"prod\",\"app_id\":\"app.mde\",\"platform\":\"ios\",\"app_version\":\"1\",\"os_version\":\"1\",\"runtime\":\"test_vm\"}";
    struct Worker {
        int calls = 0;
        int bad = 0;
    };
    for (int round = 0; round < 8; ++round) {
        const uint64_t handle = mde_engine_handle_create_json(config, std::strlen(config));
        MDE_CHECK(handle >= 1);
        MDE_CHECK(mde_engine_handle_apply_catalog_json(handle, catalog.data(), catalog.size()) == MDE_OK);
        const std::string req = request("race", "run");
        std::atomic<bool> stop{false};
        std::atomic<int> total{0};
        Worker results[4];
        std::vector<std::thread> workers;
        for (int w = 0; w < 4; ++w) {
            workers.emplace_back([&, w] {
                Worker r;
                while (!stop.load()) {
                    ++r.calls;
                    if (mde_engine_handle_is_ready(handle) > 1) ++r.bad;
                    if (mde_engine_handle_has_ability(handle, "alpha") > 1) ++r.bad;
                    mde_buffer_t response{};
                    const mde_status_t st = mde_engine_handle_invoke_sync(handle, req.data(), req.size(), 50, &response);
                    if (st == MDE_OK) {
                        if (response.data == nullptr) ++r.bad;
                    } else if (st != MDE_ERR_INVALID_ARG && st != MDE_ERR_ENGINE_STOPPED) {
                        ++r.bad;
                    }
                    mde_buffer_free(&response);
                    ++total;
                }
                results[w] = r;
            });
        }
        spin_until("workers started", [&] { return total.load() >= 16; });
        MDE_CHECK(mde_engine_handle_try_destroy(handle) == MDE_OK);
        MDE_CHECK(mde_engine_handle_try_destroy(handle) == MDE_ERR_INVALID_ARG); /* second destroy: unknown id */
        MDE_CHECK(mde_engine_handle_get(handle) == nullptr);
        stop.store(true);
        for (std::thread& t : workers) t.join();
        int calls = 0;
        for (const Worker& r : results) {
            calls += r.calls;
            MDE_CHECK(r.bad == 0);
        }
        MDE_CHECK(calls >= 16);
        MDE_CHECK(mde_test_live_engines() == 0); /* every borrow returned: the engine is freed */
    }
}

// Catalog port whose cancel_request blocks until released: lets a case destroy the engine while a
// sync_catalog caller is still executing inside the port.
struct CancelGateMock {
    std::promise<void> hit_promise;
    std::shared_future<void> hit = hit_promise.get_future().share();
    std::promise<void> gate_promise;

    mde_catalog_port_t port() {
        mde_catalog_port_t out{};
        out.ctx = this;
        out.fetch_catalog = &fetch;
        out.cancel_request = &cancel;
        return out;
    }
    static uint64_t fetch(void*, mde_catalog_done_fn, void*) { return 43; /* never answers */ }
    static void cancel(void* ctx, uint64_t) {
        auto* self = static_cast<CancelGateMock*>(ctx);
        self->hit_promise.set_value();
        self->gate_promise.get_future().share().wait();
    }
};

// Stage ③ #5 — mde_engine_destroy while sync_catalog is blocked in fetch_catalog: the blocked caller wakes
// with MDE_ERR_ENGINE_STOPPED and its borrow keeps the engine alive until it has returned.
void case_sync_catalog_destroy_race() {
    for (int round = 0; round < 3; ++round) {
        CountingPort cp;
        CatalogMock gated;
        gated.mode = CatalogMock::Mode::Gated;
        gated.catalog = mde_replay::make_catalog("1.0.0", kMd5Base1, "alpha", kAlpha, "run");
        mde_engine_t* engine = make_engine(cp, &gated, nullptr);
        mde_status_t status = MDE_ERR_INTERNAL;
        mde_sync_outcome_t outcome = MDE_SYNC_OK;
        std::thread blocked([&] { status = mde_engine_sync_catalog(engine, kWaitMs, &outcome); });
        spin_until("fetch started", [&] { return gated.fetches.load() > 0; });
        mde_engine_destroy(engine);
        blocked.join();
        MDE_CHECK(status == MDE_ERR_ENGINE_STOPPED && outcome == MDE_SYNC_NOT_READY);
        gated.release(); /* late on_done lands on an unregistered ticket and is dropped */
        MDE_CHECK(mde_test_live_engines() == 0);
    }

    {
        // The caller is still executing inside the port's cancel_request when destroy runs: its borrow keeps
        // the engine alive (live_engines stays 1) until it has returned, then the engine is really freed.
        CancelGateMock gate;
        mde_catalog_port_t port = gate.port();
        CountingPort cp;
        mde_engine_t* engine = make_engine_with_port(cp, &port, nullptr);
        mde_status_t status = MDE_ERR_INTERNAL;
        mde_sync_outcome_t outcome = MDE_SYNC_OK;
        std::thread caller([&] { status = mde_engine_sync_catalog(engine, 20, &outcome); });
        gate.hit.wait();
        mde_engine_destroy(engine);
        MDE_CHECK(mde_test_live_engines() == 1); /* retained by the caller blocked inside cancel_request */
        gate.gate_promise.set_value();
        caller.join();
        MDE_CHECK(status == MDE_ERR_TIMEOUT && outcome == MDE_SYNC_DOWNLOAD_FAILED);
        MDE_CHECK(mde_test_live_engines() == 0);
    }
}

// Stage ③ #8 — a failed base eval resets the JS context before the error is reported (no dirty half-executed
// state survives) and is retried on the next call instead of being cached.
void case_base_eval_failure_resets() {
    const std::string good = mde_replay::make_catalog("1.0.0", kMd5Base1, "alpha", kAlpha, "run");
    const std::string bad_base = edit_artifacts(good, &set_base_fail);
    CountingPort cp;
    mde_engine_t* engine = make_engine(cp, nullptr, nullptr);
    MDE_CHECK(engine != nullptr && apply(engine, bad_base) == MDE_OK);
    mde_status_t status = MDE_ERR_INTERNAL;
    Value env = invoke(engine, request("base-fail", "run"), kWaitMs, &status);
    MDE_CHECK(status == MDE_ERR_JS_EXCEPTION && cp.evals() == std::make_pair(1, 0));
    MDE_CHECK(cp.resets() == 1); /* dirty context cleared immediately */
    mde_buffer_t version{};
    MDE_CHECK(mde_engine_loaded_version(engine, nullptr, &version) == MDE_ERR_NOT_READY && version.data == nullptr);
    MDE_CHECK(apply(engine, good) == MDE_OK);
    env = invoke(engine, request("base-retry", "run"), kWaitMs, &status);
    MDE_CHECK(status == MDE_OK && cp.evals() == std::make_pair(2, 1) && cp.resets() == 1);
    mde_engine_destroy(engine);
    MDE_CHECK(mde_test_live_engines() == 0);
}

// ---- Phase 2A-Fix (review r-mxymn72t-e64816) ----

// Releases a group of racing threads on one atomic flag so they hit the engine within microseconds.
struct StartLine {
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};

    void arrive_and_wait() {
        ready.fetch_add(1);
        while (!go.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    }

    void start_when(int expected) {
        while (ready.load() < expected) {
            std::this_thread::yield();
        }
        go.store(true, std::memory_order_release);
    }
};

// Many abilities: parsing the document on the sync_catalog caller thread takes tens of milliseconds under
// ASan, which widens the window between its epoch check and its Actor commit for other threads to race in.
constexpr int kWideAbilities = 6000;

std::string wide_catalog(int abilities) {
    using Value = mini_json::Value;
    Value doc = Value::make_object();
    doc.set("schema_version", Value(int64_t(2)));
    Value scope = Value::make_object();
    scope.set("env", Value(std::string("prod")));
    scope.set("app_id", Value(std::string("app.mde")));
    scope.set("platform", Value(std::string("ios")));
    doc.set("scope", scope);
    doc.set("bundle_version", Value(std::string("1")));
    Value resources = Value::make_array();
    auto resource = [&](const std::string& key, const std::string& md5, const std::string& script, Value meta) {
        Value entry = Value::make_object();
        entry.set("entry_key", Value("p1:" + key + ":js:" + key + ":1.0.0:ios"));
        entry.set("version", Value(std::string("1.0.0")));
        Value artifact = Value::make_object();
        artifact.set("url", Value("https://cdn.mde/" + key + ".js"));
        artifact.set("md5", Value(md5));
        artifact.set("size", Value(int64_t(10)));
        artifact.set("script", Value(script));
        entry.set("artifact", artifact);
        entry.set("meta", meta);
        Value res = Value::make_object();
        res.set("delivery_key", Value(key));
        res.set("file_type", Value(std::string("js")));
        res.set("resource_id", Value(key));
        res.set("priority", Value(int64_t(1)));
        Value entries = Value::make_array();
        entries.as_array().push_back(entry);
        res.set("entries", entries);
        resources.as_array().push_back(res);
    };
    Value base_meta = Value::make_object();
    base_meta.set("role", Value(std::string("base")));
    base_meta.set("semver", Value(std::string("1.0.0")));
    resource("base", kMd5Base1, "{\"kind\":\"base\",\"version\":\"1.0.0\"}", base_meta);
    char md5[33];
    for (int i = 0; i < abilities; ++i) {
        std::snprintf(md5, sizeof md5, "%032x", static_cast<unsigned>(i));
        const std::string name = "a" + std::to_string(i);
        Value meta = Value::make_object();
        meta.set("role", Value(std::string("ability")));
        meta.set("ability_name", Value(name));
        meta.set("semver", Value(std::string("1.0.0")));
        meta.set("min_base_version", Value(std::string("1.0.0")));
        Value api_list = Value::make_array();
        api_list.as_array().push_back(Value(std::string("run")));
        meta.set("apis", api_list);
        resource(name, md5,
                 "{\"kind\":\"ability\",\"ability\":\"" + name +
                     "\",\"handlers\":{\"run\":{\"mode\":\"sync_result\",\"result\":{\"ok\":true}}}}",
                 meta);
    }
    Value page = Value::make_object();
    page.set("page_id", Value(std::string("p1")));
    page.set("biz_id", Value(std::string("b1")));
    page.set("resources", resources);
    Value pages = Value::make_array();
    pages.as_array().push_back(page);
    doc.set("pages", pages);
    return mini_json::dump(doc);
}

// F-ecfa886787ce — a raw mde_engine_t* is only borrowed after a lookup in the live-engine set and never
// dereferenced otherwise: sync_catalog racing destroy, and sync_catalog on a pointer whose engine is already
// gone, both report MDE_ERR_ENGINE_STOPPED without a use-after-free.
void case_raw_borrow_destroy_race() {
    const std::string base1 = mde_replay::make_catalog("1.0.0", kMd5Base1, "alpha", kAlpha, "run");
    for (int round = 0; round < 24; ++round) {
        CountingPort cp;
        CatalogMock catalog;
        catalog.catalog = base1;
        mde_engine_t* engine = make_engine(cp, &catalog, nullptr);
        MDE_CHECK(engine != nullptr);
        StartLine line;
        mde_status_t sync_status = MDE_OK;
        mde_sync_outcome_t outcome = MDE_SYNC_DOWNLOAD_FAILED;
        std::thread racer_a([&] {
            line.arrive_and_wait();
            sync_status = mde_engine_sync_catalog(engine, kWaitMs, &outcome);
        });
        std::thread racer_b([&] {
            line.arrive_and_wait();
            mde_engine_destroy(engine);
        });
        line.start_when(2);
        racer_a.join();
        racer_b.join();
        /* whichever linearised first wins: the fetch committed (MDE_OK) or the stop landed first */
        MDE_CHECK(sync_status == MDE_OK || sync_status == MDE_ERR_ENGINE_STOPPED);
        MDE_CHECK(sync_status != MDE_ERR_ENGINE_STOPPED || outcome == MDE_SYNC_NOT_READY);
        MDE_CHECK(mde_test_live_engines() == 0);
    }
    {
        // A pointer that outlived its engine: the lookup finds nothing and nothing dereferences the pointer.
        CountingPort cp;
        CatalogMock catalog;
        catalog.catalog = base1;
        mde_engine_t* engine = make_engine(cp, &catalog, nullptr);
        MDE_CHECK(engine != nullptr);
        mde_engine_destroy(engine);
        MDE_CHECK(mde_test_live_engines() == 0);
        mde_sync_outcome_t outcome = MDE_SYNC_OK;
        MDE_CHECK(mde_engine_sync_catalog(engine, 10, &outcome) == MDE_ERR_ENGINE_STOPPED);
        MDE_CHECK(outcome == MDE_SYNC_NOT_READY && catalog.fetches == 0);
    }
}

// Phase 2C0 Task 3 (Spec §2.2.2): every raw mde_engine_* entry borrows the engine before its first dereference,
// so a raw pointer that destroy already claimed answers deterministically (query -> 0 / INVALID_ARG, command ->
// ENGINE_STOPPED, out buffers cleared) and a destroy racing the borrow never frees the engine under the caller.
struct RawEntriesCase {
    const char* name;
    mde_status_t (*run)(mde_engine_t*);
    mde_status_t stale_status;
};

mde_status_t raw_invoke_sync(mde_engine_t* engine) {
    mde_buffer_t response{};
    const mde_status_t status = mde_engine_invoke_sync(engine, "{\"call_id\":\"c1\",\"ability\":\"alpha\",\"api\":\"run\"}", 46, 50, &response);
    MDE_CHECK(response.data == nullptr && response.len == 0);   // an out buffer is always cleared
    return status;
}

mde_status_t raw_invoke_async(mde_engine_t* engine) {
    mde_buffer_t call_id{};
    call_id.data = const_cast<char*>("sentinel");
    call_id.len = 8;
    const mde_status_t status = mde_engine_invoke_async(engine, "{\"call_id\":\"c2\",\"ability\":\"alpha\",\"api\":\"run\"}", 46, nullptr, nullptr, &call_id);
    MDE_CHECK(call_id.data == nullptr && call_id.len == 0);
    return status;
}

mde_status_t raw_cancel_call(mde_engine_t* engine) { return mde_engine_cancel_call(engine, "c1"); }
mde_status_t raw_eval_script(mde_engine_t* engine) {
    mde_buffer_t error{};
    const mde_status_t status = mde_engine_eval_script(engine, "ability:alpha", "1", 1, 50, &error);
    MDE_CHECK(error.data == nullptr && error.len == 0);
    return status;
}
mde_status_t raw_set_js_runtime_port(mde_engine_t* engine) { return mde_engine_set_js_runtime_port(engine, nullptr); }
mde_status_t raw_set_catalog_port(mde_engine_t* engine) { return mde_engine_set_catalog_port(engine, nullptr); }
mde_status_t raw_set_host_port(mde_engine_t* engine) { return mde_engine_set_host_port(engine, nullptr); }
mde_status_t raw_apply_catalog_json(mde_engine_t* engine) {
    return mde_engine_apply_catalog_json(engine, "{\"kind\":\"base\",\"version\":\"1.0.0\"}", 33);
}
mde_status_t raw_clear_catalog(mde_engine_t* engine) { return mde_engine_clear_catalog(engine); }

void check_raw_entries_on_stale_pointer(mde_engine_t* stale) {
    const RawEntriesCase cases[] = {
        {"invoke_sync", &raw_invoke_sync, MDE_ERR_ENGINE_STOPPED},
        {"invoke_async", &raw_invoke_async, MDE_ERR_ENGINE_STOPPED},
        {"cancel_call", &raw_cancel_call, MDE_ERR_ENGINE_STOPPED},
        {"eval_script", &raw_eval_script, MDE_ERR_ENGINE_STOPPED},
        {"set_js_runtime_port", &raw_set_js_runtime_port, MDE_ERR_ENGINE_STOPPED},
        {"set_catalog_port", &raw_set_catalog_port, MDE_ERR_ENGINE_STOPPED},
        {"set_host_port", &raw_set_host_port, MDE_ERR_ENGINE_STOPPED},
        {"apply_catalog_json", &raw_apply_catalog_json, MDE_ERR_ENGINE_STOPPED},
        {"clear_catalog", &raw_clear_catalog, MDE_ERR_ENGINE_STOPPED},
    };
    MDE_CHECK(mde_engine_is_ready(stale) == 0);
    MDE_CHECK(mde_engine_has_ability(stale, "alpha") == 0);
    MDE_CHECK(mde_engine_is_ability_callable(stale, "alpha", "run") == 0);
    MDE_CHECK(mde_engine_last_fallback_code(stale) == 0);
    mde_buffer_t version{};
    version.data = const_cast<char*>("sentinel");
    version.len = 8;
    MDE_CHECK(mde_engine_loaded_version(stale, "alpha", &version) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(version.data == nullptr && version.len == 0);
    for (const RawEntriesCase& c : cases) {
        const mde_status_t got = c.run(stale);
        if (got != c.stale_status) { std::fprintf(stderr, "raw entry %s: got %d want %d\n", c.name, got, c.stale_status); }
        MDE_CHECK(got == c.stale_status);
    }
}

void case_raw_entry_stale_pointer() {
    const std::string base1 = mde_replay::make_catalog("1.0.0", kMd5Base1, "alpha", kAlpha, "run");
    for (int round = 0; round < 24; ++round) {
        CountingPort cp;
        CatalogMock catalog;
        catalog.catalog = base1;
        mde_engine_t* engine = make_engine(cp, &catalog, nullptr);
        MDE_CHECK(engine != nullptr && apply(engine, base1) == MDE_OK);
        StartLine line;
        std::atomic<bool> done{false};
        std::thread caller([&] {
            line.arrive_and_wait();
            while (!done.load()) {
                (void)mde_engine_is_ready(engine);
                (void)mde_engine_has_ability(engine, "alpha");
                (void)mde_engine_set_host_port(engine, nullptr);
                mde_buffer_t response{};
                (void)mde_engine_invoke_sync(engine, "{\"call_id\":\"c9\",\"ability\":\"alpha\",\"api\":\"run\"}", 47, 20, &response);
                mde_buffer_free(&response);
            }
        });
        std::thread destroyer([&] {
            line.arrive_and_wait();
            mde_engine_destroy(engine);
        });
        line.start_when(2);
        destroyer.join();
        done.store(true);
        caller.join();
        /* the stale pointer keeps its address: every entry answers deterministically, nothing is freed twice */
        check_raw_entries_on_stale_pointer(engine);
        MDE_CHECK(mde_test_live_engines() == 0);
    }
    {
        // A pointer that was never an engine (only ever compared, never dereferenced), plus null-engine contract.
        alignas(16) int not_an_engine = 0;
        check_raw_entries_on_stale_pointer(reinterpret_cast<mde_engine_t*>(&not_an_engine));
        mde_buffer_t call_id{};
        call_id.data = const_cast<char*>("sentinel");
        call_id.len = 8;
        MDE_CHECK(mde_engine_invoke_async(nullptr, "{}", 2, nullptr, nullptr, &call_id) == MDE_ERR_INVALID_ARG);
        MDE_CHECK(mde_engine_invoke_async(nullptr, "{}", 2, nullptr, nullptr, nullptr) == MDE_ERR_INVALID_ARG);
        MDE_CHECK(mde_test_live_engines() == 0);
    }
}

// F-23e5c5f4cd8d — the cancel posted after an invoke_sync timeout only settles the sync command it was issued
// for: a later async call that reused the call_id is not cancelled by it.
void case_timeout_cancel_token() {
    const std::string base1 = mde_replay::make_catalog("1.0.0", kMd5Base1, "alpha", kAlpha, "run,watch,slow");
    CountingPort cp;
    cp.delay_api = "slow";
    cp.delay_ms = 150;
    CatalogMock catalog;
    catalog.catalog = base1;
    mde_replay::MockHost host;
    host.hold_async = true;
    mde_host_capability_port_t host_port = host.port();
    mde_engine_t* engine = make_engine(cp, &catalog, &host_port);
    MDE_CHECK(engine != nullptr && apply(engine, base1) == MDE_OK);
    std::vector<Collected> blocker_events;
    mde_buffer_t call_id{};
    const std::string blocker = request("blocker", "slow");
    MDE_CHECK(mde_engine_invoke_async(engine, blocker.data(), blocker.size(), &collect, &blocker_events, &call_id) == MDE_OK);
    mde_replay::free_buf(call_id);
    sleep_ms(5); /* the actor picked the blocker and is busy for ~150ms: every later command queues up */
    mde_status_t sync_status = MDE_OK;
    std::thread timed_out([&] {
        mde_buffer_t response{};
        const std::string req = request("dup-1", "run");
        sync_status = mde_engine_invoke_sync(engine, req.data(), req.size(), 60, &response);
        mde_replay::free_buf(response);
    });
    sleep_ms(10); /* queue the async dup-1 before the sync caller has even timed out */
    std::vector<Collected> events;
    const std::string dup = request("dup-1", "watch");
    MDE_CHECK(mde_engine_invoke_async(engine, dup.data(), dup.size(), &collect, &events, &call_id) == MDE_OK);
    mde_replay::free_buf(call_id);
    timed_out.join();
    MDE_CHECK(sync_status == MDE_ERR_TIMEOUT);
    /* Actor queue order: blocker, sync dup-1, async dup-1, late cancel(dup-1). */
    spin_until("async dup-1 reached the host", [&] { return host.async_calls == 1; });
    sleep_ms(20); /* the late cancel ran right behind the async dup-1 */
    MDE_CHECK(collected_size(events) == 0); /* it must not settle the async dup-1 */
    host.reply_later("{\"status_code\":99,\"type\":\"result\",\"data\":{\"won\":true}}", 0); /* payload + FINISH */
    spin_until("async dup-1 settled", [&] { return collected_size(events) == 1; });
    MDE_CHECK(events.size() == 1 && events[0].kind == MDE_EVENT_RESULT && events[0].status == MDE_OK);
    MDE_CHECK(events.size() == 1 && events[0].payload.find("\"won\":true") != std::string::npos);
    mde_engine_destroy(engine);
    MDE_CHECK(mde_test_live_engines() == 0);
}

// F-4ef97d59f187 / F-c9d77f767f17 — the catalog port captured by sync_catalog and the epoch it compares
// against are one atomic snapshot: a port swap (to another provider or to nullptr) that lands between the
// caller's check and its commit must discard the stale provider's result.
void case_port_swap_discards_stale_fetch() {
    const std::string wide = wide_catalog(kWideAbilities);
    int conclusive = 0;
    for (int variant = 0; variant < 3; ++variant) {
        CountingPort cp;
        CatalogMock stale; /* the provider that gets swapped out */
        stale.catalog = wide;
        if (variant == 2) stale.mode = CatalogMock::Mode::Gated; /* the reply lands after the swap */
        mde_engine_t* engine = make_engine(cp, &stale, nullptr);
        MDE_CHECK(engine != nullptr);
        CatalogMock fresh;
        fresh.catalog = mde_replay::make_catalog("1.0.0", kMd5Base1, "beta", kBeta, "run");
        mde_catalog_port_t fresh_port = fresh.port();
        mde_status_t status = MDE_ERR_INTERNAL;
        mde_sync_outcome_t outcome = MDE_SYNC_DOWNLOAD_FAILED;
        std::atomic<bool> caller_done{false};
        std::thread caller([&] {
            status = mde_engine_sync_catalog(engine, kWaitMs, &outcome);
            caller_done.store(true);
        });
        spin_until("fetch started", [&] { return stale.fetches.load() == 1; });
        const mde_status_t swap = variant == 1 ? mde_engine_set_catalog_port(engine, nullptr)
                                               : mde_engine_set_catalog_port(engine, &fresh_port);
        const bool swapped_inside_window = !caller_done.load();
        if (variant == 2) stale.release();
        caller.join();
        MDE_CHECK(swap == MDE_OK && status == MDE_OK && outcome == MDE_SYNC_OK);
        if (swapped_inside_window) {
            ++conclusive;
            MDE_CHECK(mde_engine_has_ability(engine, "a0") == 0); /* nothing from the swapped-out provider */
            if (variant == 1) MDE_CHECK(mde_engine_is_ready(engine) == 0);
        }
        mde_engine_destroy(engine);
        MDE_CHECK(mde_test_live_engines() == 0);
    }
    MDE_CHECK(conclusive >= 2); /* both inline variants raced inside the caller's commit window */
}

// F-680146236735 — a sync_catalog result that passed the caller-thread check is re-validated on the Actor
// against the current epoch: a newer apply / clear that landed meanwhile wins.
void case_stale_sync_commit_discarded() {
    const std::string wide = wide_catalog(kWideAbilities);
    const std::string small2 = mde_replay::make_catalog("2.0.0", kMd5Base2, "beta", kBeta, "run");
    int conclusive = 0;
    for (int round = 0; round < 3; ++round) {
        CountingPort cp;
        CatalogMock stale;
        stale.catalog = wide;
        mde_engine_t* engine = make_engine(cp, &stale, nullptr);
        MDE_CHECK(engine != nullptr);
        mde_status_t status = MDE_ERR_INTERNAL;
        mde_sync_outcome_t outcome = MDE_SYNC_DOWNLOAD_FAILED;
        std::atomic<bool> caller_done{false};
        std::thread caller([&] {
            status = mde_engine_sync_catalog(engine, kWaitMs, &outcome);
            caller_done.store(true);
        });
        spin_until("fetch replied", [&] { return stale.fetches.load() == 1; });
        MDE_CHECK(apply(engine, small2) == MDE_OK); /* newer apply lands while the caller is still parsing */
        const bool applied_inside_window = !caller_done.load();
        caller.join();
        MDE_CHECK(status == MDE_OK && outcome == MDE_SYNC_OK);
        if (applied_inside_window) {
            ++conclusive;
            MDE_CHECK(mde_engine_has_ability(engine, "beta") == 1 && mde_engine_has_ability(engine, "a0") == 0);
        }
        mde_engine_destroy(engine);
        MDE_CHECK(mde_test_live_engines() == 0);
    }
    MDE_CHECK(conclusive >= 2);
    {
        // NO_DELIVERY guard: the stale "clear" commit waits behind a busy actor while a newer apply lands.
        const std::string alpha = mde_replay::make_catalog("1.0.0", kMd5Base1, "alpha", kAlpha, "run,slow");
        const std::string gamma = mde_replay::make_catalog("3.0.0", kMd5Base1, "gamma", kBeta, "run");
        CountingPort cp;
        cp.delay_api = "slow";
        cp.delay_ms = 120;
        CatalogMock no_delivery;
        no_delivery.mode = CatalogMock::Mode::Fail;
        no_delivery.outcome = MDE_SYNC_NO_DELIVERY;
        mde_engine_t* engine = make_engine(cp, &no_delivery, nullptr);
        MDE_CHECK(engine != nullptr && apply(engine, alpha) == MDE_OK);
        std::vector<Collected> blocker_events;
        mde_buffer_t call_id{};
        const std::string blocker = request("blocker", "slow");
        MDE_CHECK(mde_engine_invoke_async(engine, blocker.data(), blocker.size(), &collect, &blocker_events, &call_id) == MDE_OK);
        mde_replay::free_buf(call_id);
        sleep_ms(5);
        mde_status_t status = MDE_ERR_INTERNAL;
        mde_sync_outcome_t outcome = MDE_SYNC_DOWNLOAD_FAILED;
        std::thread caller([&] { status = mde_engine_sync_catalog(engine, kWaitMs, &outcome); });
        caller.join(); /* the stale clear is queued behind the blocker */
        MDE_CHECK(status == MDE_OK && outcome == MDE_SYNC_NO_DELIVERY);
        MDE_CHECK(apply(engine, gamma) == MDE_OK); /* queued after the stale clear */
        MDE_CHECK(mde_engine_has_ability(engine, "gamma") == 1 && mde_engine_has_ability(engine, "alpha") == 0);
        mde_engine_destroy(engine);
        MDE_CHECK(mde_test_live_engines() == 0);
    }
}

// F-ed948294cece — a malformed apply is rejected before it touches the catalog epoch, so an in-flight
// sync_catalog that reports afterwards still commits.
void case_malformed_apply_keeps_inflight_sync() {
    const std::string base1 = mde_replay::make_catalog("1.0.0", kMd5Base1, "alpha", kAlpha, "run");
    CountingPort cp;
    CatalogMock gated;
    gated.mode = CatalogMock::Mode::Gated;
    gated.catalog = base1;
    mde_engine_t* engine = make_engine(cp, &gated, nullptr);
    MDE_CHECK(engine != nullptr);
    mde_status_t status = MDE_ERR_INTERNAL;
    mde_sync_outcome_t outcome = MDE_SYNC_DOWNLOAD_FAILED;
    std::thread caller([&] { status = mde_engine_sync_catalog(engine, kWaitMs, &outcome); });
    spin_until("fetch started", [&] { return gated.fetches.load() == 1; });
    MDE_CHECK(apply(engine, "{ not json") == MDE_ERR_MALFORMED_JSON);
    MDE_CHECK(mde_engine_last_fallback_code(engine) == MDE_ERR_MALFORMED_JSON);
    MDE_CHECK(mde_engine_is_ready(engine) == 0); /* a rejected apply leaves the previous state untouched */
    gated.release();
    caller.join();
    MDE_CHECK(status == MDE_OK && outcome == MDE_SYNC_OK);
    MDE_CHECK(mde_engine_is_ready(engine) == 1 && mde_engine_has_ability(engine, "alpha") == 1);
    MDE_CHECK(mde_engine_last_fallback_code(engine) == 0);
    mde_engine_destroy(engine);
    MDE_CHECK(mde_test_live_engines() == 0);
}

// F-440e071553e1 — mde_engine_set_catalog_port called from an Actor callback is rejected at once as
// reentrant (no Actor round-trip, no port / epoch change) instead of deadlocking against its own queue.
void case_set_port_reentrant() {
    const std::string base1 = mde_replay::make_catalog("1.0.0", kMd5Base1, "alpha", kAlpha, "run,hook");
    CountingPort cp;
    CatalogMock catalog;
    catalog.catalog = base1;
    mde_engine_t* engine = make_engine(cp, &catalog, nullptr);
    MDE_CHECK(engine != nullptr && apply(engine, base1) == MDE_OK);
    struct Rec {
        mde_engine_t* engine;
        mde_status_t status = MDE_OK;
        long long elapsed_ms = -1;
    } rec{engine};
    mde::test_vm_set_reenter_callback(&cp.last->inner, [](void* user) {
        auto* r = static_cast<Rec*>(user);
        const auto t0 = std::chrono::steady_clock::now();
        r->status = mde_engine_set_catalog_port(r->engine, nullptr);
        r->elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    }, &rec);
    mde_status_t status = MDE_ERR_INTERNAL;
    Value env = invoke(engine, request("hook-1", "hook"), kWaitMs, &status);
    MDE_CHECK(status == MDE_OK && mde_replay::bool_or_false(env.find("ok")));
    MDE_CHECK(rec.status == MDE_ERR_REENTRANT);
    MDE_CHECK(rec.elapsed_ms >= 0 && rec.elapsed_ms < 50); /* rejected immediately: no Actor wait */
    MDE_CHECK(mde_engine_is_ready(engine) == 1 && mde_engine_has_ability(engine, "alpha") == 1);
    mde_sync_outcome_t outcome = MDE_SYNC_DOWNLOAD_FAILED;
    MDE_CHECK(mde_engine_sync_catalog(engine, kWaitMs, &outcome) == MDE_OK && outcome == MDE_SYNC_OK);
    MDE_CHECK(catalog.fetches == 1); /* the port is still installed */
    mde_engine_destroy(engine);
    MDE_CHECK(mde_test_live_engines() == 0);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1) {
        mini_json::Value smoke;
        MDE_CHECK(mde_replay::parse_json(mde_replay::read_file_all(argv[1]), smoke) && smoke.is_array());
        if (smoke.is_array()) {
            for (const mini_json::Value& entry : smoke.as_array()) {
                mde::TicketRegistry<mini_json::Value> registry;
                std::shared_ptr<mini_json::Value> token = std::make_shared<mini_json::Value>(entry);
                const uint64_t id = registry.add(token);
                MDE_CHECK(id >= 1 && registry.lock(id) == token);
                token.reset();
                MDE_CHECK(registry.lock(id) == nullptr && registry.size() == 0); /* expired -> unregistered */
                const uint64_t second = registry.add(std::make_shared<mini_json::Value>(entry));
                registry.remove(second);
                MDE_CHECK(registry.lock(second) == nullptr);
                CountingPort cp;
                mde_engine_t* engine = make_engine(cp, nullptr, nullptr);
                MDE_CHECK(engine != nullptr && mde_engine_is_ready(engine) == 0 && mde_engine_has_ability(engine, "x") == 0);
                MDE_CHECK(mde_engine_last_fallback_code(engine) == 0);
                mde_status_t status = mde_engine_loaded_version(engine, nullptr, nullptr);
                MDE_CHECK(status == MDE_ERR_INVALID_ARG);
                mde_buffer_t version{};
                status = mde_engine_loaded_version(engine, nullptr, &version);
                MDE_CHECK(status == MDE_ERR_NOT_READY && version.data == nullptr);
                mde_engine_destroy(engine);
                MDE_CHECK(mde_test_live_engines() == 0);
                MDE_RECORD_VECTOR();
            }
        }
    }
    case_late_callbacks();
    case_epoch_and_fallbacks();
    case_coalesced_lazy_load();
    case_reentrancy_cancel_supersede_stop();
    check_handle_table();
    const char* only = std::getenv("MDE_TEST_ONLY");
    const struct {
        const char* name;
        void (*fn)();
    } stage3[] = {
        {"remote", &case_remote_ability_lazy_load},   {"degraded", &case_degraded_ports},
        {"budget", &case_sync_catalog_single_budget}, {"handle_race", &case_handle_destroy_race},
        {"sync_race", &case_sync_catalog_destroy_race}, {"resets", &case_base_eval_failure_resets},
        {"raw_entry", &case_raw_entry_stale_pointer},
        {"raw_borrow", &case_raw_borrow_destroy_race}, {"cancel_token", &case_timeout_cancel_token},
        {"port_swap", &case_port_swap_discards_stale_fetch},
        {"epoch_commit", &case_stale_sync_commit_discarded},
        {"malformed_apply", &case_malformed_apply_keeps_inflight_sync},
        {"set_port_reentrant", &case_set_port_reentrant},
    };
    for (const auto& c : stage3) {
        if (only == nullptr || std::strstr(only, c.name) != nullptr) c.fn();
    }
    MDE_CHECK(mde_test_live_buffers() == 0);
    MDE_CHECK(mde_test_live_engines() == 0);
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
