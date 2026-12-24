// Phase 2C-1 Task 1: pure C99 observability port + fallback reason diagnostics. Structured events / metrics
// on apply, invoke and fallback; the port is a no-op when unbound; re-entrant replacement inside on_event
// never deadlocks (leaf lock obs_mu is released before the callback), (code, reason) is never torn and
// stale pointers / forged handles / nullptr outputs answer deterministically.
#include "mde/mde_c_api.h"
#include "mde_check.h"
#include "mini_json.hpp"
#include "../shims/phase2a_replay.hpp"

#include "../../core/src/mde_internal.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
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

struct Event {
    mde_obs_level_t level;
    std::string name;
    std::string fields;
};

struct Metric {
    std::string name;
    double value;
    std::string tags;
};

struct Sink {
    std::mutex mu;
    std::vector<Event> events;
    std::vector<Metric> metrics;
    std::atomic<int> destroys{0};
    std::atomic<int> on_event_calls{0};
    mde_engine_t* reentrant_engine = nullptr;    // inside on_event: replace the port (must not deadlock)
    mde_observability_port_t reentrant_port{};
    std::atomic<bool> reentered{false};

    static void on_event(void* ctx, mde_obs_level_t level, const char* name, const char* fields, size_t len) {
        auto* self = static_cast<Sink*>(ctx);
        ++self->on_event_calls;
        {
            std::lock_guard<std::mutex> lock(self->mu);
            self->events.push_back({level, name != nullptr ? name : "", fields != nullptr ? std::string(fields, len) : ""});
        }
        if (self->reentrant_engine != nullptr && name != nullptr && std::strcmp(name, "catalog.apply") == 0 && !self->reentered) {
            self->reentered = true;
            (void)mde_engine_set_observability_port(self->reentrant_engine, &self->reentrant_port);
        }
    }
    static void on_metric(void* ctx, const char* name, double value, const char* tags, size_t len) {
        auto* self = static_cast<Sink*>(ctx);
        std::lock_guard<std::mutex> lock(self->mu);
        self->metrics.push_back({name != nullptr ? name : "", value, tags != nullptr ? std::string(tags, len) : ""});
    }
    static void destroy(void* ctx) {
        ++static_cast<Sink*>(ctx)->destroys;
    }
    mde_observability_port_t port() {
        mde_observability_port_t out{};
        out.ctx = this;
        out.on_event = &on_event;
        out.on_metric = &on_metric;
        out.destroy = &destroy;
        return out;
    }
    std::vector<std::string> names(const char* event) {
        std::lock_guard<std::mutex> lock(mu);
        std::vector<std::string> out;
        for (const Event& e : events) {
            if (e.name == event) {
                out.push_back(e.fields);
            }
        }
        return out;
    }
    int count(const char* event) { return static_cast<int>(names(event).size()); }
    // The metric is emitted on the Actor after the reply was posted: wait for it instead of racing it.
    int wait_metric_count(const char* metric, int want) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
        while (metric_count(metric) < want && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return metric_count(metric);
    }
    int metric_count(const char* metric) {
        std::lock_guard<std::mutex> lock(mu);
        int n = 0;
        for (const Metric& m : metrics) {
            n += m.name == metric ? 1 : 0;
        }
        return n;
    }
};

std::string catalog() {
    return mde_replay::make_catalog("1.0.0", kMd5Base1, "alpha", kAlpha, "run");
}

std::string request(const char* call_id, const char* api) {
    return std::string("{\"call_id\":\"") + call_id + "\",\"ability\":\"alpha\",\"api\":\"" + api + "\",\"params\":{}}";
}

mde_status_t invoke(mde_engine_t* engine, const std::string& req) {
    mde_buffer_t response{};
    const mde_status_t status = mde_engine_invoke_sync(engine, req.data(), req.size(), 500, &response);
    mde_replay::free_buf(response);
    return status;
}

std::string reason_of(mde_engine_t* engine) {
    mde_buffer_t out{};
    const mde_status_t status = mde_engine_last_fallback_reason(engine, &out);
    std::string text = out.data != nullptr ? std::string(out.data, out.len) : "<null>";
    MDE_CHECK(status == MDE_OK);
    mde_replay::free_buf(out);
    return text;
}

// Events / metrics at the lifecycle points; zero-cost no-op when no port is bound.
void case_events_and_noop() {
    // Unbound: every path works and nothing is emitted.
    {
        mde_engine_config_t raw{};
        raw.env = "prod";
        raw.app_id = "app.mde";
        raw.platform = "ios";
        raw.default_timeout_ms = 500;
        mde_js_runtime_port_t vm = mde::make_default_test_vm_port();
        raw.js_runtime = &vm;
        mde_engine_t* engine = mde_engine_create(&raw);
        MDE_CHECK(engine != nullptr);
        MDE_CHECK(mde_engine_apply_catalog_json(engine, catalog().data(), catalog().size()) == MDE_OK);
        MDE_CHECK(invoke(engine, request("n1", "run")) == MDE_OK);
        MDE_CHECK(mde_engine_last_fallback_code(engine) == 0 && reason_of(engine).empty());
        mde_engine_destroy(engine);
    }
    Sink sink;
    mde_observability_port_t port = sink.port();
    mde_engine_config_t raw{};
    raw.env = "prod";
    raw.app_id = "app.mde";
    raw.platform = "ios";
    raw.default_timeout_ms = 500;
    raw.observability_port = &port;
    mde_js_runtime_port_t vm = mde::make_default_test_vm_port();
    raw.js_runtime = &vm;
    mde_engine_t* engine = mde_engine_create(&raw);
    MDE_CHECK(engine != nullptr);
    const std::string good = catalog();
    MDE_CHECK(mde_engine_apply_catalog_json(engine, good.data(), good.size()) == MDE_OK);
    MDE_CHECK(sink.count("catalog.apply") == 1 && sink.names("catalog.apply")[0].find("\"has_base\":true") != std::string::npos);
    MDE_CHECK(invoke(engine, request("o1", "run")) == MDE_OK);
    MDE_CHECK(sink.wait_metric_count("mde.invoke.duration_ms", 1) == 1);
    {
        std::lock_guard<std::mutex> lock(sink.mu);
        MDE_CHECK(!sink.metrics.empty() && sink.metrics[0].value >= 0.0);
        MDE_CHECK(sink.metrics[0].tags.find("\"status\":0") != std::string::npos);
    }
    MDE_CHECK(invoke(engine, request("o2", "missing")) == MDE_ERR_NOT_FOUND);
    const std::vector<std::string> errors = sink.names("invoke.error");
    MDE_CHECK(errors.size() == 1 && errors[0].find("\"api\":\"missing\"") != std::string::npos &&
              errors[0].find("\"status\":5") != std::string::npos);   /* MDE_ERR_NOT_FOUND */
    MDE_CHECK(sink.count("fallback.recorded") == 1);
    MDE_CHECK(mde_engine_last_fallback_code(engine) == MDE_ERR_NOT_FOUND);
    MDE_CHECK(reason_of(engine) == "invoke_failed:not found");
    MDE_CHECK(mde_engine_apply_catalog_json(engine, "{ not json", 10) == MDE_ERR_MALFORMED_JSON);
    MDE_CHECK(sink.count("fallback.recorded") == 2);
    MDE_CHECK(reason_of(engine) == "catalog_malformed_json");
    MDE_CHECK(mde_engine_apply_catalog_json(engine, good.data(), good.size()) == MDE_OK);
    MDE_CHECK(reason_of(engine).empty() && mde_engine_last_fallback_code(engine) == 0);
    // Re-entrant replacement inside on_event: no self-deadlock, the old port is destroyed exactly once.
    Sink next;
    sink.reentrant_engine = engine;
    sink.reentrant_port = next.port();
    MDE_CHECK(mde_engine_apply_catalog_json(engine, good.data(), good.size()) == MDE_OK);
    MDE_CHECK(sink.reentered.load() && sink.destroys.load() == 1);
    MDE_CHECK(next.count("catalog.apply") == 0 && next.count("fallback.recorded") == 0);
    MDE_CHECK(invoke(engine, request("o3", "run")) == MDE_OK && next.wait_metric_count("mde.invoke.duration_ms", 1) == 1);
    MDE_CHECK(mde_engine_set_observability_port(engine, nullptr) == MDE_OK && next.destroys.load() == 1);
    mde_engine_destroy(engine);
    MDE_CHECK(sink.destroys.load() == 1 && next.destroys.load() == 1);
}

// nullptr / stale pointer / forged handle safety and the handle pair.
void case_diagnostics_safety() {
    mde_buffer_t out{};
    mde_buffer_t sentinel{};
    sentinel.data = const_cast<char*>("x");
    sentinel.len = 1;
    MDE_CHECK(mde_engine_last_fallback_reason(nullptr, &out) == MDE_ERR_INVALID_ARG && out.data == nullptr && out.len == 0);
    mde_engine_config_t raw{};
    raw.default_timeout_ms = 500;
    raw.env = "prod";
    raw.app_id = "app.mde";
    raw.platform = "ios";
    mde_engine_t* engine = mde_engine_create(&raw);
    MDE_CHECK(engine != nullptr);
    MDE_CHECK(mde_engine_last_fallback_reason(engine, nullptr) == MDE_ERR_INVALID_ARG);
    out = sentinel;
    MDE_CHECK(mde_engine_last_fallback_reason(engine, &out) == MDE_OK && out.data != nullptr && out.len == 0);
    mde_replay::free_buf(out);
    MDE_CHECK(mde_engine_apply_catalog_json(engine, "{ not json", 10) == MDE_ERR_MALFORMED_JSON);
    out = sentinel;
    MDE_CHECK(mde_engine_last_fallback_reason(engine, &out) == MDE_OK && out.data != nullptr && out.len == 22 &&
              std::string(out.data, out.len) == "catalog_malformed_json");
    mde_replay::free_buf(out);
    mde_engine_destroy(engine);
    MDE_CHECK(mde_engine_last_fallback_reason(engine, &out) == MDE_ERR_INVALID_ARG && out.data == nullptr && out.len == 0);
    MDE_CHECK(mde_engine_set_observability_port(engine, nullptr) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(mde_engine_last_fallback_reason(nullptr, nullptr) == MDE_ERR_INVALID_ARG);

    // Golden vector table: the eight mde_engine_last_fallback_reason contracts (default smoke vector file).
    {
        mde_engine_t* vec = mde_engine_create(&raw);
        MDE_CHECK(vec != nullptr);
        struct Probe {
            mde_engine_t* engine;
            mde_buffer_t* out;
            mde_status_t status;
            size_t len;
        };
        mde_buffer_t scratch{};
        const Probe probes[] = {
            {nullptr, &scratch, MDE_ERR_INVALID_ARG, 0},   /* null engine */
            {vec, nullptr, MDE_ERR_INVALID_ARG, 0},        /* null out */
            {vec, &scratch, MDE_OK, 0},                    /* nothing recorded: empty, non-null */
            {vec, &scratch, MDE_OK, 0},                    /* idempotent read */
            {vec, &scratch, MDE_OK, 0},                    /* still empty before any failure */
            {vec, &scratch, MDE_OK, 22},                   /* after malformed apply */
            {vec, &scratch, MDE_OK, 22},                   /* pair is sticky until recovery */
            {vec, &scratch, MDE_OK, 0},                    /* cleared by a valid apply */
        };
        for (int i = 0; i < 8; ++i) {
            if (i == 5) {
                MDE_CHECK(mde_engine_apply_catalog_json(vec, "{ not json", 10) == MDE_ERR_MALFORMED_JSON);
            }
            if (i == 7) {
                const std::string good = catalog();
                MDE_CHECK(mde_engine_apply_catalog_json(vec, good.data(), good.size()) == MDE_OK);
            }
            scratch = mde_buffer_t{};
            const mde_status_t status = mde_engine_last_fallback_reason(probes[i].engine, probes[i].out);
            const bool delivers = probes[i].status == MDE_OK;
            MDE_CHECK(status == probes[i].status);
            MDE_CHECK((scratch.data != nullptr) == delivers && scratch.len == (delivers ? probes[i].len : 0));
            if (delivers && probes[i].len != 0) {
                MDE_CHECK(std::string(scratch.data, scratch.len) == "catalog_malformed_json");
            }
            mde_replay::free_buf(scratch);
            MDE_RECORD_VECTOR();
        }
        mde_engine_destroy(vec);
    }

    // Handle pair.
    const std::string config =
        "{\"env\":\"prod\",\"app_id\":\"app.mde\",\"platform\":\"ios\",\"default_timeout_ms\":500,\"runtime\":\"test_vm\"}";
    const uint64_t h = mde_engine_handle_create_json(config.data(), config.size());
    MDE_CHECK(h != 0);
    Sink sink;
    mde_observability_port_t port = sink.port();
    MDE_CHECK(mde_engine_handle_set_observability_port(h, &port) == MDE_OK);
    MDE_CHECK(mde_engine_handle_last_fallback_reason(h, nullptr) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(mde_engine_handle_last_fallback_reason(h, &out) == MDE_OK && out.data != nullptr && out.len == 0);
    mde_replay::free_buf(out);
    const std::string good = catalog();
    MDE_CHECK(mde_engine_handle_apply_catalog_json(h, good.data(), good.size()) == MDE_OK);
    MDE_CHECK(sink.count("catalog.apply") == 1);
    MDE_CHECK(mde_engine_handle_apply_catalog_json(h, "bad", 3) == MDE_ERR_MALFORMED_JSON);
    MDE_CHECK(mde_engine_handle_last_fallback_reason(h, &out) == MDE_OK && out.data != nullptr && out.len == 22 &&
              std::string(out.data, out.len) == "catalog_malformed_json");
    mde_replay::free_buf(out);
    MDE_CHECK(mde_engine_handle_set_observability_port(0xdead, &port) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(mde_engine_handle_last_fallback_reason(0xdead, &out) == MDE_ERR_INVALID_ARG && out.data == nullptr && out.len == 0);
    mde_engine_handle_destroy(h);
    MDE_CHECK(sink.destroys.load() == 1);
    MDE_CHECK(mde_engine_handle_last_fallback_reason(h, &out) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(mde_engine_handle_set_observability_port(h, nullptr) == MDE_ERR_INVALID_ARG);
}

// Replacing the port from another thread while invokes run: old destroy() exactly once, no crash.
void case_concurrent_replace() {
    Sink a;
    Sink b;
    mde_observability_port_t pa = a.port();
    mde_observability_port_t pb = b.port();
    mde_engine_config_t raw{};
    raw.env = "prod";
    raw.app_id = "app.mde";
    raw.platform = "ios";
    raw.default_timeout_ms = 500;
    raw.observability_port = &pa;
    mde_js_runtime_port_t vm = mde::make_default_test_vm_port();
    raw.js_runtime = &vm;
    mde_engine_t* engine = mde_engine_create(&raw);
    MDE_CHECK(engine != nullptr);
    const std::string good = catalog();
    MDE_CHECK(mde_engine_apply_catalog_json(engine, good.data(), good.size()) == MDE_OK);
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 3; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; !stop.load(); ++i) {
                (void)invoke(engine, request(("c" + std::to_string(i)).c_str(), "run"));
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
    }
    threads.emplace_back([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        (void)mde_engine_set_observability_port(engine, &pb);   // old port: destroyed once, after its last emit
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        stop = true;
    });
    for (std::thread& th : threads) {
        th.join();
    }
    mde_engine_destroy(engine);   // frees the port that was bound last
    MDE_CHECK(a.destroys.load() == 1 && b.destroys.load() == 1);
    MDE_CHECK(a.count("catalog.apply") == 1 && b.count("catalog.apply") == 0);
    MDE_CHECK(a.on_event_calls.load() == a.count("catalog.apply") + a.count("catalog.sync") + a.count("invoke.error") +
                                         a.count("fallback.recorded"));
    MDE_CHECK(b.metric_count("mde.invoke.duration_ms") > 0);
}

// Phase 3A: MDE_PUMP_OBSERVABILITY forwards structured events/metrics non-blockingly and survives host disable.
void case_pump_observability() {
    MDE_CHECK(mde_engine_handle_pump_enable_observability(0, 1) == MDE_ERR_INVALID_ARG);
    const std::string config = "{\"env\":\"prod\",\"app_id\":\"app.mde\",\"platform\":\"ios\",\"default_timeout_ms\":500}";
    const uint64_t h = mde_engine_handle_create_json(config.data(), config.size());
    MDE_CHECK(h != 0);
    MDE_CHECK(mde_engine_handle_pump_enable_observability(h, 1) == MDE_OK);

    const std::string good = catalog();
    MDE_CHECK(mde_engine_handle_apply_catalog_json(h, good.data(), good.size()) == MDE_OK);
    MDE_CHECK(mde_engine_handle_apply_catalog_json(h, "bad", 3) == MDE_ERR_MALFORMED_JSON);

    bool saw_apply = false;
    bool saw_fallback = false;
    for (int i = 0; i < 16; ++i) {
        mde_pump_message_kind_t kind = MDE_PUMP_NONE;
        uint64_t req_id = 0;
        mde_buffer_t payload{};
        MDE_CHECK(mde_engine_handle_pump_poll(h, 50, &kind, &req_id, &payload) == MDE_OK);
        if (kind == MDE_PUMP_NONE) {
            mde_replay::free_buf(payload);
            break;
        }
        MDE_CHECK(kind == MDE_PUMP_OBSERVABILITY);
        MDE_CHECK(req_id == 0);
        Value doc;
        std::string err;
        MDE_CHECK(payload.data != nullptr && mini_json::parse(std::string(payload.data, payload.len), doc, err));
        const Value* msg_kind = doc.find("kind");
        const Value* name = doc.find("name");
        MDE_CHECK(msg_kind != nullptr && msg_kind->is_string() && msg_kind->as_string() == "event");
        if (name != nullptr && name->is_string()) {
            if (name->as_string() == "catalog.apply") {
                saw_apply = true;
            } else if (name->as_string() == "fallback.recorded") {
                saw_fallback = true;
            }
        }
        mde_replay::free_buf(payload);
    }
    MDE_CHECK(saw_apply && saw_fallback);

    MDE_CHECK(mde_engine_handle_pump_enable_observability(h, 0) == MDE_OK);
    MDE_CHECK(mde_engine_handle_apply_catalog_json(h, good.data(), good.size()) == MDE_OK);
    mde_pump_message_kind_t kind = MDE_PUMP_NONE;
    uint64_t req_id = 0;
    mde_buffer_t payload{};
    MDE_CHECK(mde_engine_handle_pump_poll(h, 0, &kind, &req_id, &payload) == MDE_OK);
    MDE_CHECK(kind == MDE_PUMP_NONE && req_id == 0);
    mde_replay::free_buf(payload);

    mde_engine_handle_destroy(h);
    MDE_CHECK(mde_engine_handle_pump_enable_observability(h, 1) == MDE_ERR_INVALID_ARG);
}

}  // namespace

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    case_events_and_noop();
    case_diagnostics_safety();
    case_concurrent_replace();
    case_pump_observability();
#ifdef MDE_TEST_ALLOC_COUNTERS
    MDE_CHECK(mde_test_live_buffers() == 0);
    MDE_CHECK(mde_test_live_engines() == 0);
#endif
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
