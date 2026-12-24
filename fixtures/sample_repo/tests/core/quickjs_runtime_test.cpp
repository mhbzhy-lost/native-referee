// Phase 2B QuickJS runtime: registration, the `events` bridge, Promise microtask draining, bounded runaway
// microtasks, {name, message, stack} exception capture, BigInt / circular JSON fallback, evict_module +
// JS_RunGC and the reverse syncCall / asyncCall host bridge, frozen by the 12 phase2b golden vectors. The
// vectors are replayed once through invoke_sync (or invoke_async when the vector says so) and a subset again
// through invoke_async; an extra check roots an in-flight reverse asyncCall callback across a forced GC.
#include "mde_check.h"
#include "mini_json.hpp"

#include "../shims/phase2a_replay.hpp"
#include "../shims/phase2b_replay.hpp"

#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef MDE_TEST_ALLOC_COUNTERS
extern "C" size_t mde_test_live_buffers(void);
extern "C" size_t mde_test_live_engines(void);
#endif

namespace {

using mde_replay::bool_or_false;
using mde_replay::int_or_zero;
using mde_replay::json_equal;
using mde_replay::str_or_empty;
using mde_replay::ThreadSafeHost;
using mini_json::Value;

constexpr uint32_t kCallTimeoutMs = 200;
constexpr int kSettleSpinMs = 2000;

struct Collected {
    mde_event_kind_t kind;
    std::string name;
    std::string payload;
    mde_status_t status;
};

// Events are produced on the actor thread and inspected on the test thread, so the sink is guarded.
struct Sink {
    std::mutex mu;
    std::vector<Collected> events;

    static void emit(const char* call_id, mde_event_kind_t kind, const char* name, const char* payload, size_t payload_len,
                     mde_status_t status, void* user) {
        (void)call_id;
        (void)payload_len; /* payloads are NUL-terminated */
        Sink* self = static_cast<Sink*>(user);
        std::lock_guard<std::mutex> lock(self->mu);
        self->events.push_back(Collected{kind, name != nullptr ? name : "", payload != nullptr ? payload : "", status});
    }
    bool settled() {
        std::lock_guard<std::mutex> lock(mu);
        return !events.empty() && events.back().kind != MDE_EVENT_NAMED;
    }
    std::vector<Collected> snapshot() {
        std::lock_guard<std::mutex> lock(mu);
        return events;
    }
};

void sleep_1ms() {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

// Every key of `expected` must exist in `actual` with an equal value (objects recurse): vectors pin only part of
// a captured error detail through expected_error_detail_partial.
bool json_contains(const Value& expected, const Value& actual) {
    if (!expected.is_object() || !actual.is_object()) {
        return json_equal(expected, actual);
    }
    for (const auto& kv : expected.as_object()) {
        const Value* found = actual.find(kv.first);
        if (found == nullptr || !json_contains(kv.second, *found)) {
            return false;
        }
    }
    return true;
}

Value envelope_from_events(const std::vector<Collected>& events, const std::string& call_id) {
    Value env = Value::make_object();
    env.set("call_id", Value(call_id));
    Value::Array named;
    for (const Collected& event : events) {
        if (event.kind == MDE_EVENT_NAMED) {
            Value item = Value::make_object();
            item.set("name", Value(event.name));
            Value data;
            item.set("data", mde_replay::parse_json(event.payload, data) ? data : Value::make_object());
            named.push_back(item);
        } else if (event.kind == MDE_EVENT_RESULT) {
            Value data;
            env.set("data", mde_replay::parse_json(event.payload, data) ? data : Value::make_object());
            env.set("ok", Value(true));
            env.set("code", Value(static_cast<int64_t>(MDE_OK)));
        } else if (event.kind == MDE_EVENT_ERROR) {
            Value error;
            env.set("error", mde_replay::parse_json(event.payload, error) ? error : Value::make_object());
            env.set("ok", Value(false));
            env.set("code", Value(static_cast<int64_t>(event.status)));
        }
    }
    env.set("events", Value(std::move(named)));
    return env;
}

void check_envelope(const Value& env, const Value& spec, const std::string& prefix) {
    const Value* ok = spec.find(prefix + "ok");
    if (ok != nullptr) {
        const Value* actual = env.find("ok");
        MDE_CHECK(actual != nullptr && actual->is_bool() && actual->as_bool() == ok->as_bool());
    }
    const Value* code = spec.find(prefix + "code");
    if (code != nullptr) {
        const Value* actual = env.find("code");
        MDE_CHECK(actual != nullptr && actual->is_int() && actual->as_int() == code->as_int());
    }
    const Value* data = spec.find(prefix + "data");
    if (data != nullptr) {
        const Value* actual = env.find("data");
        MDE_CHECK(actual != nullptr && json_equal(*actual, *data));
    }
    const Value* error = spec.find(prefix + "error");
    if (error != nullptr) {
        const Value* actual = env.find("error");
        MDE_CHECK(actual != nullptr && json_equal(*actual, *error));
    }
    const Value* error_detail = spec.find(prefix + "error_detail");
    if (error_detail != nullptr) {
        const Value* actual_error = env.find("error");
        const Value* detail = actual_error != nullptr ? actual_error->find("detail") : nullptr;
        // envelope-level failures carry detail == null; the frozen vector pins the whole {code, message, detail} object
        MDE_CHECK(actual_error != nullptr && detail != nullptr);
        if (actual_error != nullptr && detail != nullptr) {
            MDE_CHECK(json_equal(*detail, *error_detail) || json_equal(*actual_error, *error_detail));
        }
    }
    const Value* partial = spec.find(prefix + "error_detail_partial");
    if (partial != nullptr) {
        const Value* actual_error = env.find("error");
        const Value* detail = actual_error != nullptr ? actual_error->find("detail") : nullptr;
        MDE_CHECK(detail != nullptr && json_contains(*partial, *detail));
    }
    const Value* stack_contains = spec.find(prefix + "error_detail_stack_contains");
    if (stack_contains != nullptr) {
        const Value* actual_error = env.find("error");
        const Value* detail = actual_error != nullptr ? actual_error->find("detail") : nullptr;
        const Value* stack = detail != nullptr ? detail->find("stack") : nullptr;
        const std::string text = stack != nullptr && stack->is_string() ? stack->as_string() : "";
        for (const Value& needle : stack_contains->as_array()) {
            MDE_CHECK(text.find(needle.as_string()) != std::string::npos);
        }
    }
    const Value* events = spec.find(prefix + "events");
    if (events != nullptr) {
        const Value* actual = env.find("events");
        MDE_CHECK(actual != nullptr && json_equal(*actual, *events));
    }
}

void check_host_calls(const ThreadSafeHost& host, const Value& spec, const std::string& prefix) {
    const Value* expected = spec.find(prefix + "host_calls");
    if (expected == nullptr) {
        return;
    }
    MDE_CHECK(host.sync_calls() == int_or_zero(expected->find("sync")));
    MDE_CHECK(host.async_calls() == int_or_zero(expected->find("async")));
    MDE_CHECK(host.last_ability() == str_or_empty(expected->find("ability")));
    MDE_CHECK(host.last_api() == str_or_empty(expected->find("api")));
    const Value* params = expected->find("params");
    if (params != nullptr) {
        Value actual;
        MDE_CHECK(mde_replay::parse_json(host.last_params(), actual));
        MDE_CHECK(json_equal(actual, *params));
    }
}

void check_live_callbacks(const mde_js_runtime_port_t& vm, const Value& spec, const std::string& prefix) {
    const Value* expected = spec.find(prefix + "live_callbacks");
    if (expected != nullptr) {
        MDE_CHECK(vm.live_callbacks != nullptr && vm.live_callbacks(vm.ctx) == static_cast<size_t>(int_or_zero(expected)));
    }
}

struct Driver {
    mde_engine_t* engine = nullptr;
    mde_js_runtime_port_t* vm = nullptr;
    ThreadSafeHost* host = nullptr;
    bool via_async = false;

    void run_sync(const Value& request, const Value& spec, const std::string& prefix) {
        const std::string json = mde_replay::build_request(request);
        mde_buffer_t response{};
        const mde_status_t status = mde_engine_invoke_sync(engine, json.data(), json.size(), kCallTimeoutMs, &response);
        MDE_CHECK(status == static_cast<mde_status_t>(int_or_zero(spec.find(prefix + "status"))));
        Value env;
        if (response.data != nullptr) {
            MDE_CHECK(mde_replay::parse_json(std::string(response.data, response.len), env));
        }
        mde_replay::free_buf(response);
        MDE_CHECK(response.data == nullptr);
        MDE_CHECK(env.is_object());
        MDE_CHECK(env.find("code") != nullptr);
        MDE_CHECK(env.find("error") != nullptr || env.find("ok") != nullptr);
        check_envelope(env, spec, prefix);
        check_host_calls(*host, spec, prefix);
        check_live_callbacks(*vm, spec, prefix);
    }

    void wait_terminal(Sink& sink) {
        for (int spin = 0; spin < kSettleSpinMs && !sink.settled(); ++spin) {
            sleep_1ms();
        }
        MDE_CHECK(sink.settled());
    }

    void run_async(const Value& request, const Value& spec, const Value& whole, const std::string& prefix) {
        const std::string call_id = str_or_empty(request.find("call_id"));
        const std::string json = mde_replay::build_request(request);
        Sink sink;
        mde_buffer_t issued{};
        MDE_CHECK(mde_engine_invoke_async(engine, json.data(), json.size(), &Sink::emit, &sink, &issued) == MDE_OK);
        MDE_CHECK(std::string(issued.data != nullptr ? issued.data : "", issued.len) == call_id);
        mde_replay::free_buf(issued);
        if (whole.find("held_replies") != nullptr) {
            for (const Value& batch : whole.find("held_replies")->as_array()) {
                const Value::Array& replies = batch.find("replies")->as_array();
                const bool settle = bool_or_false(batch.find("settle"));
                MDE_CHECK(host->wait_pending(1, kSettleSpinMs));
                for (size_t i = 0; i < replies.size(); ++i) {
                    const std::string envelope = mini_json::dump(replies[i]);
                    /* only a settling batch's final reply consumes the held call; the host stays pending otherwise */
                    const bool terminal = settle && i + 1 == replies.size();
                    MDE_CHECK(terminal ? host->reply_later(envelope) : host->reply_intermediate(envelope));
                }
                if (settle) {
                    wait_terminal(sink);
                }
            }
        }
        wait_terminal(sink);
        std::vector<Collected> events = sink.snapshot();
        check_envelope(envelope_from_events(events, call_id), spec, prefix);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        MDE_CHECK(sink.snapshot().size() == events.size()); /* exactly-once: nothing after the terminal event */
        check_host_calls(*host, spec, prefix);
        check_live_callbacks(*vm, spec, prefix);
    }

    void run(const Value& request, const Value& spec, const std::string& prefix, const Value& whole) {
        if (via_async || whole.find("held_replies") != nullptr) {
            run_async(request, spec, whole, prefix);
        } else {
            run_sync(request, spec, prefix);
        }
    }
};

void run_vector(const Value& vector, bool via_async) {
    const Value* config = vector.find("config");
    MDE_CHECK(config != nullptr && config->is_object());
    const mde_replay::EngineConfig cfg = mde_replay::EngineConfig::from(*config);
    ThreadSafeHost host;
    if (const Value* mock = vector.find("mock_host")) {
        host.apply_vector(*mock);
    }
    mde_js_runtime_port_t vm{};
    MDE_CHECK(mde_replay::make_quickjs_port(*config, &vm));
    mde_host_capability_port_t host_port = host.port();
    mde_engine_config_t raw = cfg.apply(&vm, &host_port);
    mde_engine_t* engine = mde_engine_create(&raw);
    MDE_CHECK(engine != nullptr);
    MDE_CHECK(mde_engine_is_ready(engine) == 0);
    const Value* setup = vector.find("setup_catalogs");
    MDE_CHECK(setup != nullptr && setup->is_array());
    if (setup != nullptr && setup->is_array()) {
        for (const Value& catalog : setup->as_array()) {
            const std::string json = catalog.as_string();
            const mde_status_t st = mde_engine_apply_catalog_json(engine, json.data(), json.size());
            MDE_CHECK(st == MDE_OK);
        }
    }
    MDE_CHECK(mde_engine_is_ready(engine) == 1);
    MDE_CHECK(mde_engine_last_fallback_code(engine) == 0);
    Driver driver{engine, &vm, &host, via_async || str_or_empty(vector.find("invoke_mode")) == "async"};
    if (const Value* scripts = vector.find("eval_scripts")) {
        for (const Value& script : scripts->as_array()) {
            const std::string key = str_or_empty(script.find("module_key"));
            const std::string source = str_or_empty(script.find("source"));
            mde_buffer_t error{};
            const mde_status_t status = mde_engine_eval_script(engine, key.c_str(), source.c_str(), source.size(), kCallTimeoutMs, &error);
            MDE_CHECK(status == static_cast<mde_status_t>(int_or_zero(script.find("expected_status"))));
            if (const Value* expected_error = script.find("expected_error")) {
                Value actual;
                MDE_CHECK(mde_replay::parse_json(std::string(error.data != nullptr ? error.data : "", error.len), actual));
                MDE_CHECK(json_equal(actual, *expected_error));
            }
            mde_replay::free_buf(error);
        }
    }
    const Value* request = vector.find("request");
    MDE_CHECK(request != nullptr);
    if (request != nullptr) {
        driver.run(*request, vector, "expected_", vector);
    }
    if (const Value* post_catalog = vector.find("post_catalog")) {
        const std::string json = post_catalog->as_string();
        MDE_CHECK(mde_engine_apply_catalog_json(engine, json.data(), json.size()) == MDE_OK);
        driver.run(*vector.find("post_request"), vector, "post_expected_", vector);
    }
    if (const Value* followups = vector.find("followups")) {
        for (const Value& followup : followups->as_array()) {
            if (const Value* mock = followup.find("mock_host")) {
                host.apply_vector(*mock);
            }
            driver.run(*followup.find("request"), followup, "expected_", followup);
        }
    }
    /* evict_catalog removes the ability: every followup above still expects the reloaded module */
    if (const Value* evict_catalog = vector.find("evict_catalog")) {
        const std::string json = evict_catalog->as_string();
        MDE_CHECK(mde_engine_apply_catalog_json(engine, json.data(), json.size()) == MDE_OK);
        driver.run(*vector.find("evict_request"), vector, "evict_expected_", vector);
    }
    /* non-settling held replies leave host calls pending: their late terminal answer must be dropped silently */
    (void)host.reply_all(R"({"status_code":99,"type":"ok","error_code":0,"message":"","data":{"late":true}})");
    MDE_CHECK(vm.live_callbacks != nullptr && vm.live_callbacks(vm.ctx) == 0);
    MDE_CHECK(host.pending_count() == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    MDE_CHECK(vm.live_callbacks(vm.ctx) == 0);
    mde_engine_destroy(engine);
    MDE_CHECK(mde_test_live_engines() == 0);
    MDE_CHECK(mde_test_live_buffers() == 0);
}

// Pins the reverse asyncCall callback while the host reply is pending across (1) evict_module's forced JS_RunGC,
// (2) allocation churn that runs further GC cycles and (3) a terminal reply, then a cancel (release notification)
// and a late host reply that must be dropped. `events` and the pinned callback must survive all of it.
void check_reverse_callback_rooted_across_gc() {
    const std::string base_md5 = "0f3e2c1d4b5a69788796a5b4c3d2e1f0";
    const std::string md5_a = "11111111111111111111111111111111";
    const std::string md5_b = "22222222222222222222222222222222";
    const std::string ability_script = R"JS(
(() => {
  __mdeModules["rooted"] = {
    watch: (params, events) => {
      events.defer();
      __mdeHost.asyncCall("rooted", "watch", { id: params.id }, (reply) => {
        events.emit("got", reply.status_code);
        if (reply.status_code === 8) return;
        events.result({ id: params.id, status: reply.status_code });
      });
      return { ignored: true };
    },
  };
})();
)JS";
    const std::string churn = R"JS(
for (let i = 0; i < 20000; i += 1) {
  globalThis["g" + (i % 97)] = { i: i, a: [i], s: "x" + i };
}
globalThis.__mdeChurn = (globalThis.__mdeChurn || 0) + 1;
)JS";
    const std::string request_a = R"({"call_id":"qjs-root-1","ability":"rooted","api":"watch","params":{"id":7},"events":["got"]})";
    const std::string request_b = R"({"call_id":"qjs-root-2","ability":"rooted","api":"watch","params":{"id":8},"events":["got"]})";

    ThreadSafeHost host;
    host.set_hold_async(true);
    mde_quickjs_options_t options{};
    mde_js_runtime_port_t vm{};
    MDE_CHECK(mde_make_quickjs_runtime_port(&options, &vm) == MDE_OK);
    mde_host_capability_port_t host_port = host.port();
    Value config = Value::make_object();
    config.set("env", Value(std::string("prod"))); /* catalog scope must match the engine context */
    config.set("app_id", Value(std::string("app.mde")));
    config.set("platform", Value(std::string("ios")));
    const mde_replay::EngineConfig engine_config = mde_replay::EngineConfig::from(config); /* owns the strings cfg points at */
    mde_engine_config_t cfg = engine_config.apply(&vm, &host_port);
    cfg.default_timeout_ms = kCallTimeoutMs;
    mde_engine_t* engine = mde_engine_create(&cfg);
    MDE_CHECK(engine != nullptr);
    const std::string catalog_a = mde_replay::make_catalog_ex("1.0.0", base_md5, "rooted", ability_script, "watch", md5_a, "1.0.0");
    const std::string catalog_b = mde_replay::make_catalog_ex("1.0.0", base_md5, "rooted", ability_script, "watch", md5_b, "1.0.0");
    MDE_CHECK(mde_engine_apply_catalog_json(engine, catalog_a.data(), catalog_a.size()) == MDE_OK);
    Sink sink_a;
    mde_buffer_t issued{};
    MDE_CHECK(mde_engine_invoke_async(engine, request_a.data(), request_a.size(), &Sink::emit, &sink_a, &issued) == MDE_OK);
    mde_replay::free_buf(issued);
    MDE_CHECK(host.wait_pending(1, kSettleSpinMs));
    MDE_CHECK(vm.live_callbacks(vm.ctx) == 1);
    /* ability md5 change -> evict_module -> forced JS_RunGC on the actor thread while the callback is in flight */
    MDE_CHECK(mde_engine_apply_catalog_json(engine, catalog_b.data(), catalog_b.size()) == MDE_OK);
    MDE_CHECK(vm.live_callbacks(vm.ctx) == 1);
    mde_buffer_t error{};
    MDE_CHECK(mde_engine_eval_script(engine, "rooted:churn", churn.data(), churn.size(), kCallTimeoutMs, &error) == MDE_OK);
    mde_replay::free_buf(error);
    /* terminal host reply -> the pinned callback runs once, settles the call and is released */
    MDE_CHECK(host.reply_later(R"({"status_code":99,"type":"ok","data":{"ok":true}})"));
    Driver driver{engine, &vm, &host, true};
    driver.wait_terminal(sink_a);
    std::vector<Collected> events = sink_a.snapshot();
    Value spec = Value::make_object();
    spec.set("expected_ok", Value(true));
    spec.set("expected_code", Value(static_cast<int64_t>(MDE_OK)));
    Value data = Value::make_object();
    data.set("id", Value(static_cast<int64_t>(7)));
    data.set("status", Value(static_cast<int64_t>(99)));
    spec.set("expected_data", data);
    Value got = Value::make_array();
    Value item = Value::make_object();
    item.set("name", Value(std::string("got")));
    item.set("data", Value(static_cast<int64_t>(99)));
    got.as_array().push_back(item);
    spec.set("expected_events", got);
    Value host_calls = Value::make_object();
    host_calls.set("sync", Value(static_cast<int64_t>(0)));
    host_calls.set("async", Value(static_cast<int64_t>(1)));
    host_calls.set("ability", Value(std::string("rooted")));
    host_calls.set("api", Value(std::string("watch")));
    Value params = Value::make_object();
    params.set("id", Value(static_cast<int64_t>(7)));
    host_calls.set("params", params);
    spec.set("expected_host_calls", host_calls);
    spec.set("expected_live_callbacks", Value(static_cast<int64_t>(0)));
    check_envelope(envelope_from_events(events, "qjs-root-1"), spec, "expected_");
    check_host_calls(host, spec, "expected_");
    check_live_callbacks(vm, spec, "expected_");
    MDE_CHECK(vm.live_callbacks(vm.ctx) == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    MDE_CHECK(sink_a.snapshot().size() == events.size());

    /* second call: cancel -> release notification (status_code 8) runs the callback exactly once, unpins it */
    Sink sink_b;
    MDE_CHECK(mde_engine_invoke_async(engine, request_b.data(), request_b.size(), &Sink::emit, &sink_b, &issued) == MDE_OK);
    mde_replay::free_buf(issued);
    MDE_CHECK(host.wait_pending(1, kSettleSpinMs));
    MDE_CHECK(vm.live_callbacks(vm.ctx) == 1);
    MDE_CHECK(mde_engine_cancel_call(engine, "qjs-root-2") == MDE_OK);
    driver.wait_terminal(sink_b);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const std::vector<Collected> events_b = sink_b.snapshot();
    MDE_CHECK(events_b.back().kind == MDE_EVENT_ERROR && events_b.back().status == MDE_ERR_CANCELLED);
    MDE_CHECK(vm.live_callbacks(vm.ctx) == 0);
    /* the late host reply for the cancelled call is dropped: no event, no callback */
    const size_t before = events_b.size();
    MDE_CHECK(host.reply_later(R"({"status_code":99,"type":"ok","data":{"late":true}})"));
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    MDE_CHECK(sink_b.snapshot().size() == before);
    MDE_CHECK(vm.live_callbacks(vm.ctx) == 0);
    MDE_CHECK(mde_test_live_buffers() == 0);
    mde_engine_destroy(engine);
    MDE_CHECK(mde_test_live_engines() == 0);
}

// Owns everything one spinning engine's config points at (ports, strings); destroy the engine before the rig.
struct SpinRig {
    ThreadSafeHost host;
    mde_host_capability_port_t host_port{};
    mde_js_runtime_port_t vm{};
    mde_replay::EngineConfig config;
    mde_engine_t* engine = nullptr;

    explicit SpinRig(uint32_t default_timeout_ms) {
        mde_quickjs_options_t options{};
        MDE_CHECK(mde_make_quickjs_runtime_port(&options, &vm) == MDE_OK);
        config.env = "prod"; /* catalog scope must match the engine context */
        config.app_id = "app.mde";
        config.platform = "ios";
        config.timeout_ms = default_timeout_ms;
        host_port = host.port();
        const mde_engine_config_t raw = config.apply(&vm, &host_port);
        engine = mde_engine_create(&raw);
        MDE_CHECK(engine != nullptr);
    }
};

// A synchronous JS infinite loop must never wedge the Actor thread: the synchronous caller gives up at its own
// deadline, the JS interrupt handler aborts the loop once the call budget passes, the engine then still serves
// calls and scripts, and mde_engine_destroy (which joins the Actor) returns even while a loop is spinning.
void check_interrupt_aborts_infinite_loop() {
    const std::string base_md5 = "0f3e2c1d4b5a69788796a5b4c3d2e1f0";
    const std::string md5 = "33333333333333333333333333333333";
    const std::string ability_script = R"JS(
(() => {
  __mdeModules["spin"] = {
    loop: (params, events) => { for (;;) {} },
    ping: (params, events) => { events.result({ pong: params.id }); },
  };
})();
)JS";
    const std::string catalog =
        mde_replay::make_catalog_ex("1.0.0", base_md5, "spin", ability_script, "loop,ping", md5, "1.0.0");
    const std::string loop_request = R"({"call_id":"qjs-spin-1","ability":"spin","api":"loop","params":{}})";
    const std::string ping_request = R"({"call_id":"qjs-spin-2","ability":"spin","api":"ping","params":{"id":1}})";
    constexpr uint32_t kLoopBudgetMs = 100;
    const auto ping_still_works = [&](SpinRig& rig) {
        mde_buffer_t response{};
        MDE_CHECK(mde_engine_invoke_sync(rig.engine, ping_request.data(), ping_request.size(), kSettleSpinMs, &response) ==
                  MDE_OK);
        Value env;
        MDE_CHECK(response.data != nullptr && mde_replay::parse_json(std::string(response.data, response.len), env));
        mde_replay::free_buf(response);
        MDE_CHECK(response.data == nullptr);
        const Value* pong = env.find("data") != nullptr ? env.find("data")->find("pong") : nullptr;
        MDE_CHECK(pong != nullptr && pong->is_int() && pong->as_int() == 1);
    };

    SpinRig rig(kLoopBudgetMs);
    MDE_CHECK(mde_engine_apply_catalog_json(rig.engine, catalog.data(), catalog.size()) == MDE_OK);
    /* 1. an ability handler looping forever fails its call once the budget passes: either the caller's own
     * deadline (MDE_ERR_TIMEOUT) or the runtime's interrupt (uncatchable JS "interrupted" error) wins the race */
    mde_buffer_t response{};
    const mde_status_t loop_status =
        mde_engine_invoke_sync(rig.engine, loop_request.data(), loop_request.size(), kLoopBudgetMs, &response);
    MDE_CHECK(loop_status == MDE_ERR_TIMEOUT || loop_status == MDE_ERR_JS_EXCEPTION);
    Value env;
    MDE_CHECK(response.data != nullptr && mde_replay::parse_json(std::string(response.data, response.len), env));
    mde_replay::free_buf(response);
    MDE_CHECK(response.data == nullptr);
    const Value* ok = env.find("ok");
    const Value* code = env.find("code");
    MDE_CHECK(ok != nullptr && ok->is_bool() && !ok->as_bool());
    MDE_CHECK(code != nullptr && code->is_int() && code->as_int() == static_cast<int64_t>(loop_status));
    /* ... and the interrupt handler has aborted the loop, so the Actor still serves the next call */
    ping_still_works(rig);
    /* 2. a bare eval_script loop is bounded the same way */
    const std::string script = "for (;;) {}";
    mde_buffer_t error{};
    const mde_status_t eval_status =
        mde_engine_eval_script(rig.engine, "spin:loop", script.data(), script.size(), kLoopBudgetMs, &error);
    MDE_CHECK(eval_status == MDE_ERR_TIMEOUT || eval_status == MDE_ERR_JS_EXCEPTION);
    mde_replay::free_buf(error);
    ping_still_works(rig);
    MDE_CHECK(mde_test_live_buffers() == 0);
    mde_engine_destroy(rig.engine);
    rig.engine = nullptr;
    MDE_CHECK(mde_test_live_engines() == 0);

    /* 3. destroy while a loop is spinning: the stop request tightens the deadline to 1 ms before join() */
    SpinRig dying(kLoopBudgetMs);
    MDE_CHECK(mde_engine_apply_catalog_json(dying.engine, catalog.data(), catalog.size()) == MDE_OK);
    Sink sink;
    mde_buffer_t issued{};
    MDE_CHECK(mde_engine_invoke_async(dying.engine, loop_request.data(), loop_request.size(), &Sink::emit, &sink, &issued) ==
              MDE_OK);
    mde_replay::free_buf(issued);
    mde_engine_destroy(dying.engine);
    dying.engine = nullptr;
    MDE_CHECK(mde_test_live_engines() == 0);
    MDE_CHECK(mde_test_live_buffers() == 0);
    const std::vector<Collected> events = sink.snapshot();
    MDE_CHECK(!events.empty() && events.back().kind != MDE_EVENT_NAMED);
}

// Nested deadline scopes must never extend the budget. An inline reverse-async loop (every asyncCall is
// answered before it returns, so each continuation re-enters dispatch_reverse_reply under the handler's own
// scope) fails its call at the budget and the Actor keeps serving (F-1be0656d5f5e); a deadline that fires
// inside a Promise reaction is not swallowed by promise_reaction_job: the deferred call fails with the
// "interrupted" detail and a timed-out eval_script reports the abort instead of OK (F-6e784d3ba0c0); a
// release notification whose callback loops is bounded on its own, so cancelCall cannot wedge the Actor
// (F-0f9696f9e45a).
void check_nested_inline_loop_and_release_deadline() {
    const std::string base_md5 = "0f3e2c1d4b5a69788796a5b4c3d2e1f0";
    const std::string md5 = "44444444444444444444444444444444";
    const std::string ability_script = R"JS(
(() => {
  __mdeModules["nested"] = {
    inlineLoop: (params, events) => {
      for (;;) __mdeHost.asyncCall("nested", "tick", {}, (reply) => { globalThis.__ticks = (globalThis.__ticks || 0) + 1; });
    },
    reactionLoop: (params, events) => {
      events.defer();
      Promise.resolve(1).then(() => { for (;;) {} });
    },
    heldLoop: (params, events) => {
      events.defer();
      __mdeHost.asyncCall("nested", "held", {}, (reply) => {
        if (reply.status_code === 8) { for (;;) {} }   /* the release notification loops forever */
        events.result({ ok: true });
      });
    },
    ping: (params, events) => { events.result({ pong: params.id }); },
  };
})();
)JS";
    const std::string catalog =
        mde_replay::make_catalog_ex("1.0.0", base_md5, "nested", ability_script, "inlineLoop,reactionLoop,heldLoop,ping", md5, "1.0.0");
    const std::string inline_request = R"({"call_id":"qjs-nested-1","ability":"nested","api":"inlineLoop","params":{}})";
    const std::string reaction_request = R"({"call_id":"qjs-nested-2","ability":"nested","api":"reactionLoop","params":{}})";
    const std::string held_request = R"({"call_id":"qjs-nested-3","ability":"nested","api":"heldLoop","params":{}})";
    const std::string ping_request = R"({"call_id":"qjs-nested-4","ability":"nested","api":"ping","params":{"id":1}})";
    constexpr uint32_t kLoopBudgetMs = 100;
    const auto ping_still_works = [&](SpinRig& rig) {
        mde_buffer_t response{};
        MDE_CHECK(mde_engine_invoke_sync(rig.engine, ping_request.data(), ping_request.size(), kSettleSpinMs, &response) ==
                  MDE_OK);
        Value env;
        MDE_CHECK(response.data != nullptr && mde_replay::parse_json(std::string(response.data, response.len), env));
        mde_replay::free_buf(response);
        const Value* pong = env.find("data") != nullptr ? env.find("data")->find("pong") : nullptr;
        MDE_CHECK(pong != nullptr && pong->is_int() && pong->as_int() == 1);
    };

    SpinRig rig(kLoopBudgetMs);
    MDE_CHECK(mde_engine_apply_catalog_json(rig.engine, catalog.data(), catalog.size()) == MDE_OK);
    /* 1. inline reverse-async loop: each nested scope exits without re-arming the enclosing deadline, so the
     * loop is aborted at the budget (the caller's own deadline and the interrupt race for the same instant) */
    mde_buffer_t response{};
    const auto started = std::chrono::steady_clock::now();
    const mde_status_t inline_status =
        mde_engine_invoke_sync(rig.engine, inline_request.data(), inline_request.size(), kLoopBudgetMs, &response);
    const int64_t elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    MDE_CHECK(inline_status == MDE_ERR_TIMEOUT || inline_status == MDE_ERR_JS_EXCEPTION);
    MDE_CHECK(elapsed_ms < 1000);
    Value env;
    MDE_CHECK(response.data != nullptr && mde_replay::parse_json(std::string(response.data, response.len), env));
    mde_replay::free_buf(response);
    MDE_CHECK(response.data == nullptr);
    const Value* ok = env.find("ok");
    MDE_CHECK(ok != nullptr && ok->is_bool() && !ok->as_bool());
    ping_still_works(rig); /* ... and the Actor is not wedged: the loop really stopped */

    /* 2. the deadline fires inside a Promise reaction: the reaction job swallows the exception, the drain
     * must still fail the deferred call (JS exception, "interrupted" detail) instead of leaving it pending */
    Sink sink;
    mde_buffer_t issued{};
    MDE_CHECK(mde_engine_invoke_async(rig.engine, reaction_request.data(), reaction_request.size(), &Sink::emit, &sink, &issued) ==
              MDE_OK);
    mde_replay::free_buf(issued);
    Driver driver{rig.engine, &rig.vm, &rig.host, true};
    driver.wait_terminal(sink);
    std::vector<Collected> events = sink.snapshot();
    MDE_CHECK(events.back().kind == MDE_EVENT_ERROR && events.back().status == MDE_ERR_JS_EXCEPTION);
    Value error;
    MDE_CHECK(mde_replay::parse_json(events.back().payload, error));
    const Value* message = error.find("detail") != nullptr ? error.find("detail")->find("message") : nullptr;
    MDE_CHECK(message != nullptr && message->is_string() && message->as_string() == "interrupted");
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    MDE_CHECK(sink.snapshot().size() == events.size()); /* exactly once */
    MDE_CHECK(rig.vm.live_callbacks(rig.vm.ctx) == 0);

    /* 3. the same abort inside an eval_script's reactions is reported, never a silent OK (bare port: the
     * deadline is armed directly, no caller deadline to race) */
    {
        mde_js_runtime_port_t port{};
        MDE_CHECK(mde_make_quickjs_runtime_port(nullptr, &port) == MDE_OK);
        const std::string script = "Promise.resolve(1).then(() => { for (;;) {} });";
        port.set_deadline(port.ctx, kLoopBudgetMs);
        mde_buffer_t error_buffer{};
        const mde_status_t status = port.eval_script(port.ctx, "nested:reaction-loop", script.data(), script.size(), &error_buffer);
        port.set_deadline(port.ctx, 0);
        MDE_CHECK(status == MDE_ERR_JS_EXCEPTION);
        const std::string detail(error_buffer.data != nullptr ? error_buffer.data : "", error_buffer.len);
        mde_replay::free_buf(error_buffer);
        MDE_CHECK(detail.find("\"message\":\"interrupted\"") != std::string::npos);
        /* a later, unbounded script still runs: the abort is not sticky */
        const std::string after = "if (1 + 1 !== 2) throw new Error('context broken');";
        MDE_CHECK(port.eval_script(port.ctx, "nested:after", after.data(), after.size(), nullptr) == MDE_OK);
        port.destroy(port.ctx);
        MDE_CHECK(mde_test_live_buffers() == 0);
    }

    /* 4. cancelCall -> release notification -> a callback that loops forever is bounded on its own: the
     * cancel answers (its own wait may hit the same deadline), the Actor recovers and the reply is dropped */
    rig.host.set_hold_async(true);
    Sink held_sink;
    MDE_CHECK(mde_engine_invoke_async(rig.engine, held_request.data(), held_request.size(), &Sink::emit, &held_sink, &issued) == MDE_OK);
    mde_replay::free_buf(issued);
    MDE_CHECK(rig.host.wait_pending(1, kSettleSpinMs));
    MDE_CHECK(rig.vm.live_callbacks(rig.vm.ctx) == 1);
    const mde_status_t cancel_status = mde_engine_cancel_call(rig.engine, "qjs-nested-3");
    MDE_CHECK(cancel_status == MDE_OK || cancel_status == MDE_ERR_TIMEOUT);
    driver.wait_terminal(held_sink);
    MDE_CHECK(held_sink.snapshot().back().kind == MDE_EVENT_ERROR && held_sink.snapshot().back().status == MDE_ERR_CANCELLED);
    ping_still_works(rig);
    MDE_CHECK(rig.vm.live_callbacks(rig.vm.ctx) == 0);
    MDE_CHECK(rig.host.reply_all(R"({"status_code":99,"type":"ok","data":{"late":true}})") == 1); /* dropped: ticket released */
    MDE_CHECK(rig.host.pending_count() == 0);
    const size_t before = held_sink.snapshot().size();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    MDE_CHECK(held_sink.snapshot().size() == before);
    MDE_CHECK(mde_test_live_buffers() == 0);
    mde_engine_destroy(rig.engine);
    rig.engine = nullptr;
    MDE_CHECK(mde_test_live_engines() == 0);
}

// Every "ability:*" script is evaluated inside a lexical wrapper, whatever the runtime: colliding top-level
// declarations of two abilities stay private, a leading "use strict" still turns the module strict, a trailing
// line comment without newline survives and Error.stack keeps the script's own 1-based line numbers.
void check_ability_lexical_isolation() {
    ThreadSafeHost host;
    mde_quickjs_options_t options{};
    mde_js_runtime_port_t vm{};
    MDE_CHECK(mde_make_quickjs_runtime_port(&options, &vm) == MDE_OK);
    mde_host_capability_port_t host_port = host.port();
    mde_engine_config_t cfg{};
    cfg.env = "prod";
    cfg.app_id = "app.mde";
    cfg.platform = "ios";
    cfg.default_timeout_ms = kCallTimeoutMs;
    cfg.js_runtime = &vm;
    cfg.host_port = &host_port;
    mde_engine_t* engine = mde_engine_create(&cfg);
    MDE_CHECK(engine != nullptr);
    if (engine == nullptr) {
        vm.destroy(vm.ctx);
        return;
    }
    const auto eval = [&](const char* key, const std::string& script, std::string* out_error) {
        mde_buffer_t error{};
        const mde_status_t status = mde_engine_eval_script(engine, key, script.data(), script.size(), kCallTimeoutMs, &error);
        if (out_error != nullptr) {
            *out_error = error.data != nullptr ? std::string(error.data, error.len) : std::string();
        }
        mde_replay::free_buf(error);
        return status;
    };
    /* 1. colliding top-level var / function in two abilities */
    const std::string alpha = R"JS(var secret = 'alpha';
function helper() { return secret; }
__mdeModules['alpha'] = { read: () => helper() };)JS";
    const std::string beta = R"JS(var secret = 'beta';
function helper() { return secret; }
__mdeModules['beta'] = { read: () => helper() };)JS";
    MDE_CHECK(eval("ability:alpha", alpha, nullptr) == MDE_OK);
    MDE_CHECK(eval("ability:beta", beta, nullptr) == MDE_OK);
    std::string leak;
    MDE_CHECK(eval("ability:leak-probe", "if (globalThis.secret !== undefined) throw new Error('leak');", &leak) == MDE_OK);
    for (const char* ability : {"alpha", "beta"}) {
        Sink sink;
        MDE_CHECK(vm.invoke_ability(vm.ctx, "call-1", ability, "read", "{}", 2, nullptr, 0, &Sink::emit, &sink) == MDE_OK);
        std::vector<Collected> events = sink.snapshot();
        MDE_CHECK(events.size() == 1u && events[0].kind == MDE_EVENT_RESULT);
        MDE_CHECK(events.size() == 1u && events[0].payload == std::string("\"") + ability + "\"");
    }
    /* 2. leading "use strict" directive keeps the module strict */
    MDE_CHECK(eval("ability:strict", "\"use strict\";\nx = 1;", &leak) == MDE_ERR_JS_EXCEPTION);
    MDE_CHECK(leak.find("ReferenceError") != std::string::npos);
    /* 3. trailing line comment without newline */
    MDE_CHECK(eval("ability:trailing", "globalThis.__trailing = 1; // trailing comment", &leak) == MDE_OK);
    /* 4. 1-based line numbering in Error.stack */
    MDE_CHECK(eval("ability:lines", "var a = 1;\nvar b = 2;\nthrow new Error('line3');", &leak) == MDE_ERR_JS_EXCEPTION);
    MDE_CHECK(leak.find("(ability:lines:3:") != std::string::npos);  // the script's own line 3, not shifted
    MDE_CHECK(leak.find("\"stack\":\"    at <anonymous> (ability:lines:3:") != std::string::npos);  // innermost frame: own line 3
    /* 5. SyntaxError re-parse probe must compile only: never execute unwrapped top-level code or leak globals */
    MDE_CHECK(eval("ability:redecl-exports", "globalThis.__probeSideEffect = 1;\nconst exports = {};", &leak) ==
              MDE_ERR_JS_EXCEPTION);
    MDE_CHECK(leak.find("SyntaxError") != std::string::npos);
    MDE_CHECK(eval("ability:probe-check",
                   "if (globalThis.__probeSideEffect !== undefined) throw new Error('probe-executed');", &leak) ==
              MDE_OK);
    MDE_CHECK(eval("base", "var exports = 1;", &leak) == MDE_OK);
    /* Genuine syntax error still preserves its own 1-based line number under COMPILE_ONLY */
    MDE_CHECK(eval("ability:syntax-line2", "var ok = 1;\nconst = ;", &leak) == MDE_ERR_JS_EXCEPTION);
    MDE_CHECK(leak.find("SyntaxError") != std::string::npos);
    MDE_CHECK(leak.find("ability:syntax-line2:2") != std::string::npos);
    mde_engine_destroy(engine);
    MDE_CHECK(mde_test_live_engines() == 0);
}

}  // namespace

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    MDE_SET_VECTOR_FILE("spec/vectors/phase2b_quickjs_vectors.json");
    Value vectors;
    MDE_CHECK(mde_replay::parse_json(mde_replay::read_file_all("spec/vectors/phase2b_quickjs_vectors.json"), vectors));
    if (vectors.is_array()) {
        for (const Value& vector : vectors.as_array()) {
            run_vector(vector, false);
            MDE_RECORD_VECTOR();
        }
        /* async entry point: Promise chains, explicit events and deferred reverse callbacks through invoke_async */
        for (size_t i : {size_t{1}, size_t{2}, size_t{3}, size_t{5}, size_t{10}, size_t{11}}) {
            if (i < vectors.as_array().size()) {
                run_vector(vectors.as_array()[i], true);
            }
        }
    }
    check_reverse_callback_rooted_across_gc();
    check_interrupt_aborts_infinite_loop();
    check_nested_inline_loop_and_release_deadline();
    check_ability_lexical_isolation();
    MDE_CHECK(mde_test_live_buffers() == 0);
    MDE_CHECK(mde_test_live_engines() == 0);
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
