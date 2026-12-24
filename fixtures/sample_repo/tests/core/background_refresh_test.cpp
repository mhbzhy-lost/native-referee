// Phase 2C-1 Task 4: throttled single-flight background catalog refresh. The trigger never blocks the caller
// and a parked fetch never stalls the hot path; five rapid triggers coalesce into one fetch; the minimum
// interval throttles force == 0 and force == 1 bypasses it; background success / failure never touch the
// foreground fallback (code, reason); external destroy and self-destruct during an in-flight refresh join
// cleanly; no provider answers MDE_ERR_NOT_READY and stale / forged engines answer deterministically.
#include "mde/mde_c_api.h"
#include "mde_check.h"
#include "mini_json.hpp"
#include "../shims/phase2a_replay.hpp"
#include "../../core/src/mde_internal.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#ifdef MDE_TEST_ALLOC_COUNTERS
extern "C" size_t mde_test_live_buffers(void);
extern "C" size_t mde_test_live_engines(void);
#endif

namespace {

using mini_json::Value;

constexpr const char* kMd5Base1 = "0123456789abcdef0123456789abcdef";
constexpr const char* kAlpha =
    "{\"kind\":\"ability\",\"ability\":\"alpha\",\"handlers\":{"
    "\"run\":{\"mode\":\"sync_result\",\"result\":{\"alpha\":true}}}}";

std::atomic<int> g_calls{0};

std::string ability(const std::string& name) {
    return "{\"call_id\":\"c-" + std::to_string(++g_calls) + "\",\"ability\":\"" + name +
           "\",\"api\":\"run\",\"params\":{}}";
}

struct Reply {
    mde_status_t status;
    std::string text;
};

Reply invoke(mde_engine_t* engine, const std::string& ability_name, uint32_t timeout_ms = 3000) {
    const std::string req = ability(ability_name);
    mde_buffer_t response{};
    Reply reply{MDE_ERR_INTERNAL, ""};
    reply.status = mde_engine_invoke_sync(engine, req.data(), req.size(), timeout_ms, &response);
    if (response.data != nullptr) {
        reply.text.assign(response.data, response.len);
    }
    mde_replay::free_buf(response);
    return reply;
}

std::string reason_of(mde_engine_t* engine) {
    mde_buffer_t out{};
    MDE_CHECK(mde_engine_last_fallback_reason(engine, &out) == MDE_OK);
    std::string text = out.data != nullptr ? std::string(out.data, out.len) : "";
    mde_replay::free_buf(out);
    return text;
}

// ---- Observability sink -------------------------------------------------------------------------------

struct Event {
    mde_obs_level_t level;
    std::string name;
    std::string fields;
};

struct Sink {
    std::mutex mu;
    std::vector<Event> events;
    std::atomic<int> destroys{0};

    static void on_event(void* ctx, mde_obs_level_t level, const char* name, const char* fields, size_t len) {
        auto* self = static_cast<Sink*>(ctx);
        std::lock_guard<std::mutex> lock(self->mu);
        self->events.push_back(Event{level, name, fields != nullptr ? std::string(fields, len) : std::string()});
    }
    static void on_metric(void* ctx, const char* name, double value, const char* tags, size_t len) {
        (void)ctx;
        (void)name;
        (void)value;
        (void)tags;
        (void)len;
    }
    static void destroy(void* ctx) { ++static_cast<Sink*>(ctx)->destroys; }
    mde_observability_port_t port() {
        mde_observability_port_t out{};
        out.ctx = this;
        out.on_event = &on_event;
        out.on_metric = &on_metric;
        out.destroy = &destroy;
        return out;
    }
    int count(const std::string& name) {
        std::lock_guard<std::mutex> lock(mu);
        int n = 0;
        for (const Event& e : events) {
            if (e.name == name) {
                ++n;
            }
        }
        return n;
    }
    Event last(const std::string& name) {
        std::lock_guard<std::mutex> lock(mu);
        for (auto it = events.rbegin(); it != events.rend(); ++it) {
            if (it->name == name) {
                return *it;
            }
        }
        return Event{MDE_OBS_TRACE, "", "{}"};
    }
};

// ---- Mock catalog provider -----------------------------------------------------------------------------

struct Provider {
    enum class Mode { Inline, Gated, Malformed };
    Mode mode = Mode::Inline;
    std::string catalog;
    std::atomic<int> fetches{0};
    std::mutex mu;                 // guards `body` against a concurrent catalog swap
    std::string body;
    std::atomic<bool> release{false};
    std::atomic<bool> entered{false};
    std::atomic<int> calls_after_release{0};

    explicit Provider(std::string initial) : catalog(std::move(initial)), body(catalog) {}

    void set_catalog(const std::string& next) {
        std::lock_guard<std::mutex> lock(mu);
        catalog = next;
        body = next;
    }
    static uint64_t fetch(void* ctx, mde_catalog_done_fn on_done, void* user) {
        auto* self = static_cast<Provider*>(ctx);
        ++self->fetches;
        if (self->mode == Mode::Malformed) {
            on_done(MDE_SYNC_OK, 0, "{not json", 10, user);
            return 1;
        }
        if (self->mode == Mode::Inline) {
            std::lock_guard<std::mutex> lock(self->mu);
            const std::string text = self->body;
            on_done(MDE_SYNC_OK, 0, text.data(), text.size(), user);
            return 1;
        }
        self->entered = true;   // Gated: parks inside the host callback until the test releases it
        while (!self->release.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::string text;
        {
            std::lock_guard<std::mutex> lock(self->mu);
            text = self->body;
        }
        on_done(MDE_SYNC_OK, 0, text.data(), text.size(), user);   // ignored when destroy already claimed
        return 1;
    }
    static void cancel(void* ctx, uint64_t request_id) {
        (void)ctx;
        (void)request_id;
    }
    mde_catalog_port_t port() {
        mde_catalog_port_t out{};
        out.ctx = this;
        out.fetch_catalog = &fetch;
        out.cancel_request = &cancel;
        return out;
    }
};

std::string catalog_of(const std::string& alpha_script) {
    return mde_replay::make_catalog("1.0.0", kMd5Base1, "alpha", alpha_script, "run");
}

// The alpha catalog plus a second inline ability 'beta' (a copy of the alpha resource, renamed).
std::string catalog_with_beta() {
    Value doc;
    std::string err;
    MDE_CHECK(mini_json::parse(catalog_of(kAlpha), doc, err));
    Value pages = *doc.find("pages");
    Value page = pages.as_array()[0];
    Value resources = *page.find("resources");
    std::string renamed = mini_json::dump(resources.as_array()[1]);   // [0] is the base
    size_t at = 0;
    while ((at = renamed.find("alpha", at)) != std::string::npos) {
        renamed.replace(at, 5, "beta");
        at += 4;
    }
    Value beta;
    MDE_CHECK(mini_json::parse(renamed, beta, err));
    resources.as_array().push_back(beta);
    page.set("resources", resources);
    pages.as_array()[0] = page;
    doc.set("pages", pages);
    return mini_json::dump(doc);
}

struct Setup {
    Provider provider;
    Sink sink;
    mde_engine_t* engine = nullptr;
    bool owned = true;
    Setup(std::string initial, uint32_t min_interval_ms) : provider(std::move(initial)) {
        mde_catalog_port_t port = provider.port();
        mde_engine_config_t raw{};
        raw.env = "prod";
        raw.app_id = "app.mde";
        raw.platform = "ios";
        raw.default_timeout_ms = 3000;
        raw.catalog_port = &port;
        raw.catalog_refresh_min_interval_ms = min_interval_ms;
        mde_observability_port_t obs = sink.port();
        raw.observability_port = &obs;
        mde_js_runtime_port_t vm = mde::make_default_test_vm_port();
        raw.js_runtime = &vm;
        engine = mde_engine_create(&raw);
        MDE_CHECK(engine != nullptr);
    }
    ~Setup() {
        if (owned) {
            mde_engine_destroy(engine);
        }
    }
};

void spin_until(const std::function<bool()>& pred, int ms = 3000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!pred() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    MDE_CHECK(pred());
}

int64_t int_field(const std::string& fields, const char* key) {
    Value doc;
    std::string err;
    MDE_CHECK(mini_json::parse(fields, doc, err));
    const Value* field = doc.find(key);
    MDE_CHECK(field != nullptr && field->is_int());
    return field->as_int();
}

bool bool_field(const std::string& fields, const char* key) {
    Value doc;
    std::string err;
    MDE_CHECK(mini_json::parse(fields, doc, err));
    const Value* field = doc.find(key);
    MDE_CHECK(field != nullptr && field->is_bool());
    return field->as_bool();
}

void wait_done(Sink& sink, int n) {
    spin_until([&] { return sink.count("catalog.refresh.done") >= n; });
}

// ---- Cases ----------------------------------------------------------------------------------------------

// Trigger while the fetch is parked: returns at once, inline hot path keeps serving, the new catalog
// activates atomically once released, and a foreground failure recorded before / after is never clobbered.
void case_non_blocking_and_foreground_untouched() {
    Setup s(catalog_of(kAlpha), 0);
    MDE_CHECK(mde_engine_apply_catalog_json(s.engine, s.provider.body.data(), s.provider.body.size()) == MDE_OK);
    MDE_CHECK(invoke(s.engine, "alpha").status == MDE_OK);
    MDE_CHECK(mde_engine_has_ability(s.engine, "beta") == 0);
    s.provider.mode = Provider::Mode::Gated;
    s.provider.set_catalog(catalog_with_beta());
    const auto t0 = std::chrono::steady_clock::now();
    MDE_CHECK(mde_engine_trigger_background_refresh(s.engine, 1) == MDE_OK);
    const auto trigger_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0);
    MDE_CHECK(trigger_us < std::chrono::milliseconds(50));   // zero caller blocking
    spin_until([&] { return s.provider.entered.load(); });
    const auto t1 = std::chrono::steady_clock::now();
    for (int i = 0; i < 5; ++i) {
        MDE_CHECK(invoke(s.engine, "alpha").status == MDE_OK);   // hot path: never behind the parked fetch
    }
    const auto hot = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t1);
    MDE_CHECK(hot.count() < 50);
    MDE_CHECK(mde_engine_has_ability(s.engine, "beta") == 0);   // not applied before the fetch lands
    // A foreground failure recorded while the refresh is in flight must survive the background success.
    MDE_CHECK(invoke(s.engine, "missing").status != MDE_OK);
    const std::string foreground_reason = reason_of(s.engine);
    MDE_CHECK(!foreground_reason.empty());
    const int32_t foreground_code = mde_engine_last_fallback_code(s.engine);
    s.provider.release = true;
    spin_until([&] { return mde_engine_has_ability(s.engine, "beta") == 1; });
    wait_done(s.sink, 1);
    const Event done = s.sink.last("catalog.refresh.done");
    MDE_CHECK(int_field(done.fields, "status") == MDE_OK && int_field(done.fields, "outcome") == MDE_SYNC_OK);
    MDE_CHECK(done.level == MDE_OBS_INFO);
    MDE_CHECK(invoke(s.engine, "beta").status == MDE_OK);
    MDE_CHECK(mde_engine_last_fallback_code(s.engine) == foreground_code);
    MDE_CHECK(reason_of(s.engine) == foreground_reason);
    // Background failure (malformed payload): explicit event, no commit, foreground pair untouched.
    MDE_CHECK(mde_engine_clear_catalog(s.engine) == MDE_OK);
    MDE_CHECK(mde_engine_apply_catalog_json(s.engine, s.provider.catalog.data(), s.provider.catalog.size()) == MDE_OK);
    s.provider.mode = Provider::Mode::Inline;
    s.provider.set_catalog("{not json");
    MDE_CHECK(invoke(s.engine, "missing").status == MDE_ERR_NOT_FOUND);   // fresh foreground diagnostics
    const int32_t foreground_code2 = mde_engine_last_fallback_code(s.engine);
    const std::string foreground_reason2 = reason_of(s.engine);
    MDE_CHECK(foreground_code2 == MDE_ERR_NOT_FOUND);
    MDE_CHECK(mde_engine_trigger_background_refresh(s.engine, 1) == MDE_OK);
    wait_done(s.sink, 2);
    const Event failed = s.sink.last("catalog.refresh.done");
    MDE_CHECK(int_field(failed.fields, "fallback_code") == MDE_ERR_MALFORMED_JSON);
    MDE_CHECK(mde_engine_has_ability(s.engine, "beta") == 1);   // committed snapshot unchanged
    MDE_CHECK(mde_engine_last_fallback_code(s.engine) == foreground_code2);
    MDE_CHECK(reason_of(s.engine) == foreground_reason2);
}

// Five rapid triggers while the fetch is parked: one fetch, the rest coalesced.
void case_single_flight_coalescing() {
    Setup s(catalog_of(kAlpha), 0);
    MDE_CHECK(mde_engine_apply_catalog_json(s.engine, s.provider.body.data(), s.provider.body.size()) == MDE_OK);
    s.provider.mode = Provider::Mode::Gated;
    MDE_CHECK(mde_engine_trigger_background_refresh(s.engine, 1) == MDE_OK);
    spin_until([&] { return s.provider.entered.load(); });
    for (int i = 0; i < 4; ++i) {
        MDE_CHECK(mde_engine_trigger_background_refresh(s.engine, 1) == MDE_OK);
    }
    MDE_CHECK(s.provider.fetches.load() == 1);
    MDE_CHECK(s.sink.count("catalog.refresh.coalesced") == 4);
    s.provider.release = true;
    spin_until([&] { return s.sink.count("catalog.refresh.done") == 1; }, 3000);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    MDE_CHECK(s.provider.fetches.load() == 1);   // coalesced requests do not queue a second run
}

// Minimum interval: force == 0 is throttled right after a success, force == 1 bypasses, and after the
// interval a plain trigger refreshes again.
void case_min_interval_throttling() {
    Setup s(catalog_of(kAlpha), 400);
    MDE_CHECK(mde_engine_apply_catalog_json(s.engine, s.provider.body.data(), s.provider.body.size()) == MDE_OK);
    MDE_CHECK(mde_engine_trigger_background_refresh(s.engine, 0) == MDE_OK);   // first: nothing to throttle
    wait_done(s.sink, 1);
    MDE_CHECK(s.provider.fetches.load() == 1);
    const int throttled_before = s.sink.count("catalog.refresh.throttled");
    MDE_CHECK(mde_engine_trigger_background_refresh(s.engine, 0) == MDE_OK);
    MDE_CHECK(s.sink.count("catalog.refresh.throttled") == throttled_before + 1);
    MDE_CHECK(bool_field(s.sink.last("catalog.refresh.throttled").fields, "force") == false);
    MDE_CHECK(int_field(s.sink.last("catalog.refresh.throttled").fields, "min_interval_ms") == 400);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    MDE_CHECK(s.provider.fetches.load() == 1);   // throttled: zero fetches
    MDE_CHECK(mde_engine_trigger_background_refresh(s.engine, 1) == MDE_OK);   // bypass
    wait_done(s.sink, 2);
    MDE_CHECK(s.provider.fetches.load() == 2);
    MDE_CHECK(mde_engine_trigger_background_refresh(s.engine, 0) == MDE_OK);   // still inside the window
    MDE_CHECK(s.sink.count("catalog.refresh.throttled") == throttled_before + 2);
    MDE_CHECK(s.provider.fetches.load() == 2);
    std::this_thread::sleep_for(std::chrono::milliseconds(450));
    MDE_CHECK(mde_engine_trigger_background_refresh(s.engine, 0) == MDE_OK);   // window elapsed
    wait_done(s.sink, 3);
    MDE_CHECK(s.provider.fetches.load() == 3);
}

// Destroy from an external thread and self-destruct inside on_event, both with a refresh parked in the host
// callback: the engine frees once the callback returns, with no leak and no use-after-free.
void case_destroy_during_refresh() {
    // External thread.
    {
        Setup s(catalog_of(kAlpha), 0);
        MDE_CHECK(mde_engine_apply_catalog_json(s.engine, s.provider.body.data(), s.provider.body.size()) == MDE_OK);
        s.provider.mode = Provider::Mode::Gated;
        MDE_CHECK(mde_engine_trigger_background_refresh(s.engine, 1) == MDE_OK);
        spin_until([&] { return s.provider.entered.load(); });
        std::thread releaser([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            s.provider.release = true;
        });
        mde_engine_t* stale = s.engine;
        const auto t0 = std::chrono::steady_clock::now();
        mde_engine_destroy(s.engine);
        s.engine = nullptr;
        releaser.join();
        const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
        MDE_CHECK(waited.count() >= 100 && waited.count() < 3000);   // joined only once the callback returned
        spin_until([&] { return s.sink.destroys.load() == 1; }, 3000);   // freed once the last borrow returned
#ifdef MDE_TEST_ALLOC_COUNTERS
        spin_until([&] { return mde_test_live_engines() == 0; }, 3000);
#endif
        MDE_CHECK(mde_engine_trigger_background_refresh(stale, 1) == MDE_ERR_INVALID_ARG);   // stale pointer
    }
    // Self-destruct: destroy inside a call event callback while a refresh is in flight.
    {
        Setup s(catalog_of(kAlpha), 0);
        MDE_CHECK(mde_engine_apply_catalog_json(s.engine, s.provider.body.data(), s.provider.body.size()) == MDE_OK);
        s.provider.mode = Provider::Mode::Gated;
        MDE_CHECK(mde_engine_trigger_background_refresh(s.engine, 1) == MDE_OK);
        spin_until([&] { return s.provider.entered.load(); });
        struct Bomb {
            mde_engine_t* engine;
            std::atomic<int> events{0};
        } bomb{s.engine, 0};
        const auto on_event = [](const char* call_id, mde_event_kind_t kind, const char* event_name,
                                 const char* payload_json, size_t payload_len, mde_status_t status, void* user_data) {
            (void)call_id;
            (void)event_name;
            (void)payload_json;
            (void)payload_len;
            (void)status;
            (void)kind;
            auto* self = static_cast<Bomb*>(user_data);
            if (++self->events == 1) {
                mde_engine_destroy(self->engine);   // Actor thread: self-destruct path joins the refresh worker
            }
        };
        std::thread releaser([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            s.provider.release = true;
        });
        const std::string req = ability("alpha");
        mde_buffer_t call_id{};
        MDE_CHECK(mde_engine_invoke_async(s.engine, req.data(), req.size(), on_event, &bomb, &call_id) == MDE_OK);
        mde_replay::free_buf(call_id);
        spin_until([&] { return bomb.events.load() >= 1; });
        s.engine = nullptr;   // already destroyed from the Actor
        s.owned = false;
        releaser.join();
#ifdef MDE_TEST_ALLOC_COUNTERS
        spin_until([&] { return mde_test_live_engines() == 0; }, 5000);
#endif
        spin_until([&] { return s.sink.destroys.load() == 1; }, 3000);
    }
    // Variant 3: destroy called from inside fetch_catalog running on the refresh worker thread itself
    // must not UAF on refresh_mu after ~IterationBorrow drops the last reference.
    {
        struct RefreshSelfDestroy {
            std::atomic<mde_engine_t*> engine{nullptr};
            std::atomic<int> called{0};
            static uint64_t fetch(void* ctx, mde_catalog_done_fn on_done, void* user_data) {
                auto* self = static_cast<RefreshSelfDestroy*>(ctx);
                ++self->called;
                mde_engine_t* e = self->engine.exchange(nullptr);
                if (e != nullptr) {
                    mde_engine_destroy(e);
                }
                if (on_done != nullptr) {
                    on_done(MDE_SYNC_NO_DELIVERY, 0, nullptr, 0, user_data);
                }
                return 1;
            }
            static void cancel(void*, uint64_t) {}
        } rsd;
        mde_catalog_port_t cport{};
        cport.ctx = &rsd;
        cport.fetch_catalog = &RefreshSelfDestroy::fetch;
        cport.cancel_request = &RefreshSelfDestroy::cancel;
        mde_engine_config_t cfg{};
        cfg.env = "prod";
        cfg.app_id = "app.mde";
        cfg.platform = "ios";
        cfg.app_version = "1.0.0";
        cfg.os_version = "1.0.0";
        cfg.default_timeout_ms = 2000;
        cfg.catalog_port = &cport;
        mde_js_runtime_port_t vm = mde::make_default_test_vm_port();
        cfg.js_runtime = &vm;
        mde_engine_t* engine = mde_engine_create(&cfg);
        MDE_CHECK(engine != nullptr);
        rsd.engine.store(engine);
        MDE_CHECK(mde_engine_trigger_background_refresh(engine, 1) == MDE_OK);
#ifdef MDE_TEST_ALLOC_COUNTERS
        spin_until([&] { return rsd.called.load() >= 1 && mde_test_live_engines() == 0; }, 5000);
        MDE_CHECK(mde_test_live_engines() == 0);
#endif
    }
}

// No catalog provider (and no pump channel): MDE_ERR_NOT_READY, nothing started. Forged handles, nullptr.
void case_unavailable_and_invalid() {
    mde_engine_config_t bare{};
    bare.env = "prod";
    bare.app_id = "app.mde";
    bare.platform = "ios";
    mde_engine_t* engine = mde_engine_create(&bare);
    MDE_CHECK(engine != nullptr);
    MDE_CHECK(mde_engine_trigger_background_refresh(engine, 1) == MDE_ERR_NOT_READY);
    MDE_CHECK(mde_engine_trigger_background_refresh(nullptr, 1) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(mde_engine_handle_trigger_background_refresh(0, 1) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(mde_engine_handle_trigger_background_refresh(999999, 0) == MDE_ERR_INVALID_ARG);
    mde_engine_destroy(engine);
    // Handle entry (no catalog port can ride a JSON config): same provider check through the handle borrow.
    const std::string cfg = "{\"env\":\"prod\",\"app_id\":\"app.mde\",\"platform\":\"ios\"}";
    const uint64_t handle = mde_engine_handle_create_json(cfg.data(), cfg.size());
    MDE_CHECK(handle != 0);
    MDE_CHECK(mde_engine_handle_trigger_background_refresh(handle, 1) == MDE_ERR_NOT_READY);
    MDE_CHECK(mde_engine_handle_try_destroy(handle) == MDE_OK);
    MDE_CHECK(mde_engine_handle_trigger_background_refresh(handle, 1) == MDE_ERR_INVALID_ARG);
}

}  // namespace

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    case_non_blocking_and_foreground_untouched();
    case_single_flight_coalescing();
    case_min_interval_throttling();
    case_destroy_during_refresh();
    case_unavailable_and_invalid();
    for (int i = 0; i < 8; ++i) {
        MDE_RECORD_VECTOR();   // one golden vector per case above (default smoke vector count)
    }
#ifdef MDE_TEST_ALLOC_COUNTERS
    MDE_CHECK(mde_test_live_buffers() == 0);
    MDE_CHECK(mde_test_live_engines() == 0);
#endif
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
