// Single-threaded actor engine + bidirectional capability bridge (Spec §4.2–§4.4), frozen by the 12
// engine golden vectors (sync envelope, auto call_id, event routing / reserved-key filtering, exactly-once
// settlement, nested JS errors, reverse host bridge, hot reload + eviction), plus the missing / throwing /
// non-OK host port synthesis paths. Every engine is destroyed and live counters must return to zero.
#include "mde_check.h"
#include "mini_json.hpp"

#include "../shims/phase2a_replay.hpp"
#include "../../core/src/mde_internal.hpp"

#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef MDE_TEST_ALLOC_COUNTERS
extern "C" size_t mde_test_live_buffers(void);
#endif

namespace {

using mde_replay::bool_or_false;
using mde_replay::int_or_zero;
using mde_replay::json_equal;
using mde_replay::make_catalog;
using mde_replay::str_or_empty;
using mini_json::Value;

constexpr uint32_t kCallTimeoutMs = 200;

struct Collected {
    mde_event_kind_t kind;
    std::string name;
    std::string payload;
    mde_status_t status;
};

std::mutex g_collect_mu;

void collect(const char* call_id, mde_event_kind_t kind, const char* event_name, const char* payload,
             size_t payload_len, mde_status_t status, void* user_data) {
    (void)call_id;
    std::lock_guard<std::mutex> lock(g_collect_mu);
    auto* out = static_cast<std::vector<Collected>*>(user_data);
    out->push_back(Collected{kind, event_name != nullptr ? event_name : "",
                             payload != nullptr ? std::string(payload, payload_len) : std::string(), status});
}

// Envelope-level assertions shared by the sync and async drivers (prefix selects expected_* / post_expected_*).
void check_envelope(const Value& env, const Value& vector, const std::string& prefix) {
    if (vector.find(prefix + "status") != nullptr) { /* envelope code always mirrors the returned status */
        const int64_t status = int_or_zero(vector.find(prefix + "status"));
        MDE_CHECK(int_or_zero(env.find("code")) == status);
        MDE_CHECK(bool_or_false(env.find("ok")) == (status == 0));
    }
    if (const Value* ok = vector.find(prefix + "ok")) {
        MDE_CHECK(bool_or_false(env.find("ok")) == bool_or_false(ok));
    }
    if (const Value* code = vector.find(prefix + "code")) {
        MDE_CHECK(int_or_zero(env.find("code")) == int_or_zero(code));
    }
    if (const Value* expected_prefix = vector.find(prefix + "call_id_prefix")) {
        MDE_CHECK(str_or_empty(env.find("call_id")).rfind(str_or_empty(expected_prefix), 0) == 0);
    }
    if (const Value* data = vector.find(prefix + "data")) {
        MDE_CHECK(env.find("data") != nullptr && json_equal(*env.find("data"), *data));
    }
    if (const Value* detail = vector.find(prefix + "error_detail")) {
        const Value* error = env.find("error");
        MDE_CHECK(error != nullptr && error->find("detail") != nullptr && json_equal(*error->find("detail"), *detail));
    }
    if (const Value* events = vector.find(prefix + "events")) {
        MDE_CHECK(env.find("events") != nullptr && json_equal(*env.find("events"), *events));
    }
}

void run_sync(mde_engine_t* engine, const Value& request, const Value& vector, const char* prefix) {
    const std::string json = mde_replay::build_request(request);
    mde_buffer_t response{};
    const mde_status_t status = mde_engine_invoke_sync(engine, json.data(), json.size(), kCallTimeoutMs, &response);
    MDE_CHECK(status == static_cast<mde_status_t>(int_or_zero(vector.find(std::string(prefix) + "status"))));
    Value env;
    MDE_CHECK(response.data != nullptr && mde_replay::parse_json(std::string(response.data, response.len), env));
    if (response.data != nullptr) {
        check_envelope(env, vector, prefix);
    }
    mde_replay::free_buf(response);
}

// Drives the same vector through mde_engine_invoke_async and rebuilds an envelope from the event stream so
// both entry points must agree on routing, payload shape and exactly-once terminal settlement.
void run_async(mde_engine_t* engine, const Value& request, const Value& vector, const char* prefix) {
    const std::string json = mde_replay::build_request(request);
    std::vector<Collected> events;
    mde_buffer_t call_id{};
    MDE_CHECK(mde_engine_invoke_async(engine, json.data(), json.size(), &collect, &events, &call_id) == MDE_OK);
    for (int spin = 0; spin < 400; ++spin) {
        {
            std::lock_guard<std::mutex> lock(g_collect_mu);
            if (!events.empty() && events.back().kind != MDE_EVENT_NAMED) {
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::vector<Collected> snapshot;
    {
        std::lock_guard<std::mutex> lock(g_collect_mu);
        snapshot = events;
    }
    MDE_CHECK(!snapshot.empty() && snapshot.back().kind != MDE_EVENT_NAMED);
    if (snapshot.empty() || snapshot.back().kind == MDE_EVENT_NAMED) {
        mde_replay::free_buf(call_id);
        return;
    }
    const Collected terminal = snapshot.back();
    Value env = Value::make_object();
    env.set("ok", Value(terminal.kind == MDE_EVENT_RESULT));
    env.set("code", Value(static_cast<int64_t>(terminal.status)));
    env.set("call_id", Value(std::string(call_id.data != nullptr ? call_id.data : "")));
    Value collected = Value::make_array();
    for (size_t i = 0; i + 1 < snapshot.size(); ++i) {
        Value item = Value::make_object();
        item.set("name", Value(snapshot[i].name));
        Value data;
        mde_replay::parse_json(snapshot[i].payload.empty() ? "{}" : snapshot[i].payload, data);
        item.set("data", data);
        collected.as_array().push_back(item);
    }
    env.set("events", collected);
    Value payload;
    mde_replay::parse_json(terminal.payload, payload);
    env.set(terminal.kind == MDE_EVENT_RESULT ? "data" : "error", payload);
    check_envelope(env, vector, prefix);
    const size_t settled_count = snapshot.size();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    {
        std::lock_guard<std::mutex> lock(g_collect_mu);
        MDE_CHECK(events.size() == settled_count); /* nothing may follow the terminal settlement */
    }
    mde_replay::free_buf(call_id);
}

void run_vector(const Value& vector, bool via_async) {
    const mde_replay::EngineConfig cfg = mde_replay::EngineConfig::from(*vector.find("config"));
    mde_replay::MockHost host;
    const Value* mock = vector.find("mock_host");
    if (mock != nullptr) {
        host.sync_reply = str_or_empty(mock->find("sync_reply"));
        if (const Value* replies = mock->find("async_replies")) {
            for (const Value& reply : replies->as_array()) {
                host.async_replies.push_back(reply.as_string());
            }
        }
    }
    mde_host_capability_port_t host_port = host.port();
    mde_js_runtime_port_t vm = mde::make_default_test_vm_port();
    mde_engine_config_t raw = cfg.apply(&vm, mock != nullptr ? &host_port : nullptr);
    mde_engine_t* engine = mde_engine_create(&raw);
    MDE_CHECK(engine != nullptr);
    if (engine == nullptr) {
        return;
    }
    MDE_CHECK(mde_engine_is_ready(engine) == 0);
    for (const Value& catalog : vector.find("setup_catalogs")->as_array()) {
        const std::string json = catalog.as_string();
        MDE_CHECK(mde_engine_apply_catalog_json(engine, json.data(), json.size()) == MDE_OK);
    }
    MDE_CHECK(mde_engine_is_ready(engine) == 1);
    MDE_CHECK(mde_engine_last_fallback_code(engine) == 0);
    if (via_async) {
        run_async(engine, *vector.find("request"), vector, "expected_");
    } else {
        run_sync(engine, *vector.find("request"), vector, "expected_");
    }
    if (const Value* post = vector.find("post_catalog")) {
        const std::string json = post->as_string();
        MDE_CHECK(mde_engine_apply_catalog_json(engine, json.data(), json.size()) == MDE_OK);
        run_sync(engine, *vector.find("post_request"), vector, "post_expected_");
    }
    if (const Value* evict = vector.find("evict_catalog")) {
        const std::string json = evict->as_string();
        MDE_CHECK(mde_engine_apply_catalog_json(engine, json.data(), json.size()) == MDE_OK);
        run_sync(engine, *vector.find("evict_request"), vector, "evict_expected_");
    }
    MDE_CHECK(vm.live_callbacks(vm.ctx) == 0);
    mde_engine_destroy(engine);
    MDE_CHECK(mde_test_live_engines() == 0);
}

const char* kBridgeAbility =
    "{\"kind\":\"ability\",\"ability\":\"demo\",\"handlers\":{"
    "\"sync\":{\"mode\":\"reverse_sync\",\"target_ability\":\"storage\",\"target_api\":\"get\"},"
    "\"async\":{\"mode\":\"reverse_async\",\"target_ability\":\"net\",\"target_api\":\"watch\"}}}";

mde_engine_config_t simple_config(mde_js_runtime_port_t* vm, mde_host_capability_port_t* host) {
    mde_engine_config_t raw{};
    raw.env = "prod";
    raw.app_id = "app.mde";
    raw.platform = "ios";
    raw.app_version = "10.5.0";
    raw.os_version = "17.2";
    raw.default_timeout_ms = 500;
    raw.js_runtime = vm;
    raw.host_port = host;
    return raw;
}

Value invoke_json(mde_engine_t* engine, const char* api) {
    const std::string request = std::string("{\"call_id\":\"x\",\"ability\":\"demo\",\"api\":\"") + api + "\",\"params\":{}}";
    mde_buffer_t response{};
    const mde_status_t status = mde_engine_invoke_sync(engine, request.data(), request.size(), kCallTimeoutMs, &response);
    Value env;
    MDE_CHECK(response.data != nullptr && mde_replay::parse_json(std::string(response.data, response.len), env));
    MDE_CHECK(status == static_cast<mde_status_t>(int_or_zero(env.find("code"))));
    mde_replay::free_buf(response);
    return env;
}

// Missing, throwing and non-OK host ports must synthesize HOST_BRIDGE (12) failures and release every
// reverse callback (the VM reports zero live callbacks afterwards).
void check_host_port_synthesis() {
    const std::string catalog = make_catalog("1.0.0", "0123456789abcdef0123456789abcdef", "demo", kBridgeAbility, "sync,async");
    struct Variant {
        const char* label;
        bool with_port;
        bool throwing;
        mde_status_t async_status;
    };
    const Variant variants[] = {{"missing", false, false, MDE_OK}, {"throwing", true, true, MDE_OK},
                                {"async-non-ok", true, false, MDE_ERR_NOT_FOUND}};
    for (const Variant& variant : variants) {
        mde_replay::MockHost host;
        host.throw_on_invoke = variant.throwing;
        host.async_return_status = variant.async_status;
        mde_host_capability_port_t port = host.port();
        mde_js_runtime_port_t vm = mde::make_default_test_vm_port();
        mde_engine_config_t raw = simple_config(&vm, variant.with_port ? &port : nullptr);
        mde_engine_t* engine = mde_engine_create(&raw);
        MDE_CHECK(engine != nullptr);
        if (engine == nullptr) {
            continue;
        }
        MDE_CHECK(mde_engine_apply_catalog_json(engine, catalog.data(), catalog.size()) == MDE_OK);
        Value sync_env = invoke_json(engine, "sync");
        const Value* host_value = sync_env.find("data") != nullptr ? sync_env.find("data")->find("host") : nullptr;
        MDE_CHECK(host_value != nullptr && host_value->find("ok") != nullptr && !bool_or_false(host_value->find("ok")));
        MDE_CHECK(host_value != nullptr && int_or_zero(host_value->find("code")) == MDE_ERR_HOST_BRIDGE);
        Value async_env = invoke_json(engine, "async");
        MDE_CHECK(!bool_or_false(async_env.find("ok")) && int_or_zero(async_env.find("code")) == MDE_ERR_HOST_BRIDGE);
        MDE_CHECK(vm.live_callbacks(vm.ctx) == 0);
        mde_engine_destroy(engine);
        MDE_CHECK(mde_test_live_engines() == 0);
    }
}

// Phase 2A-Fix #2 (Spec §4.4.2): a negative status_code is outside the host protocol and must surface as a
// HOST_BRIDGE failure -- never as business data, never as a silently-OK envelope.
void check_reverse_sync_negative_status_code() {
    const std::string catalog = make_catalog("1.0.0", "0123456789abcdef0123456789abcdef", "demo", kBridgeAbility, "sync,async");
    const char* replies[] = {R"({"status_code":-1,"data":{"x":1}})", R"({"status_code":-1})"};
    for (const char* reply : replies) {
        mde_replay::MockHost host;
        host.sync_reply = reply;
        mde_host_capability_port_t port = host.port();
        mde_js_runtime_port_t vm = mde::make_default_test_vm_port();
        mde_engine_config_t raw = simple_config(&vm, &port);
        mde_engine_t* engine = mde_engine_create(&raw);
        MDE_CHECK(engine != nullptr);
        if (engine == nullptr) {
            continue;
        }
        MDE_CHECK(mde_engine_apply_catalog_json(engine, catalog.data(), catalog.size()) == MDE_OK);
        Value sync_env = invoke_json(engine, "sync");
        const Value* host_value = sync_env.find("data") != nullptr ? sync_env.find("data")->find("host") : nullptr;
        MDE_CHECK(host_value != nullptr && host_value->find("ok") != nullptr && !bool_or_false(host_value->find("ok")));
        MDE_CHECK(host_value != nullptr && int_or_zero(host_value->find("code")) == MDE_ERR_HOST_BRIDGE);
        MDE_CHECK(host_value != nullptr && host_value->find("data") == nullptr); /* no business data leaks through */
        MDE_CHECK(vm.live_callbacks(vm.ctx) == 0);
        mde_engine_destroy(engine);
        MDE_CHECK(mde_test_live_engines() == 0);
    }
}

// Phase 2A-Fix #3: mde_engine_create_json must reject default_timeout_ms values that cannot round-trip
// through uint32_t instead of wrapping them (-1 -> UINT32_MAX, 2^32 -> 0).
void check_create_json_timeout_validation() {
    const char* prefix = "{\"env\":\"prod\",\"app_id\":\"app.mde\",\"platform\":\"ios\","
                         "\"app_version\":\"10.5.0\",\"os_version\":\"17.2\",\"default_timeout_ms\":";
    const char* rejected[] = {"-1", "4294967296", "4294967297", "\"100\"", "true", "1.5"};
    for (const char* raw : rejected) {
        const std::string json = std::string(prefix) + raw + "}";
        mde_engine_t* engine = mde_engine_create_json(json.data(), json.size());
        MDE_CHECK(engine == nullptr);
        if (engine != nullptr) {
            mde_engine_destroy(engine);
        }
    }
    const char* accepted[] = {"0", "null", "4294967295"};
    for (const char* raw : accepted) {
        const std::string json = std::string(prefix) + raw + "}";
        mde_engine_t* engine = mde_engine_create_json(json.data(), json.size());
        MDE_CHECK(engine != nullptr);
        if (engine != nullptr) {
            mde_engine_destroy(engine);
        }
    }
    const char omitted[] = "{\"env\":\"prod\",\"app_id\":\"app.mde\",\"platform\":\"ios\"}";
    mde_engine_t* engine = mde_engine_create_json(omitted, sizeof(omitted) - 1);
    MDE_CHECK(engine != nullptr);
    if (engine != nullptr) {
        mde_engine_destroy(engine);
    }
    MDE_CHECK(mde_engine_create_json(nullptr, 0) == nullptr);
    MDE_CHECK(mde_engine_create_json("{\"default_timeout_ms\":", 22) == nullptr);
    MDE_CHECK(mde_test_live_engines() == 0);
}

// ---- Phase 2C0: runtime-agnostic ability envelope + zero silent runtime fallback ----

// Recording proxy around the default Test VM: sees exactly what the engine hands to its port and counts what
// reaches the inner VM, so a silent fallback (a second runtime evaluating the module) would show up as a
// mismatch between the two sides. Each proxy owns its state; the engine frees it through destroy.
struct Probe;
struct ProbeState {
    Probe* probe;
    mde_js_runtime_port_t inner;
};

struct Probe {
    std::mutex mu;
    std::vector<std::pair<std::string, std::string>> evals;  // (module_key, script) in call order
    int inner_evals = 0;
    int inner_invokes = 0;
    int resets = 0;
    bool fail_eval = false;
    bool fail_invoke = false;
    std::vector<std::string> snapshot_keys() {
        std::lock_guard<std::mutex> lock(mu);
        std::vector<std::string> keys;
        for (const auto& item : evals) {
            keys.push_back(item.first);
        }
        return keys;
    }
};

mde_status_t probe_reset(void* ctx) {
    auto* st = static_cast<ProbeState*>(ctx);
    {
        std::lock_guard<std::mutex> lock(st->probe->mu);
        ++st->probe->resets;
    }
    return st->inner.reset_context(st->inner.ctx);
}

mde_status_t probe_eval(void* ctx, const char* module_key, const char* script, size_t len, mde_buffer_t* out_error) {
    auto* st = static_cast<ProbeState*>(ctx);
    {
        std::lock_guard<std::mutex> lock(st->probe->mu);
        st->probe->evals.emplace_back(module_key != nullptr ? module_key : "", std::string(script != nullptr ? script : "", len));
        if (st->probe->fail_eval && module_key != nullptr && std::strncmp(module_key, "ability:", 8) == 0) {
            const std::string detail = "{\"code\":10,\"message\":\"probe eval failure\"}";
            if (mde::write_buffer(detail, out_error) != MDE_OK) {
                return MDE_ERR_INTERNAL;
            }
            return MDE_ERR_JS_EXCEPTION;
        }
        ++st->probe->inner_evals;
    }
    return st->inner.eval_script(st->inner.ctx, module_key, script, len, out_error);
}

mde_status_t probe_invoke(void* ctx, const char* call_id, const char* ability, const char* api, const char* params,
                          size_t len, const char* const* events, size_t count, mde_call_emit_fn emit, void* user) {
    auto* st = static_cast<ProbeState*>(ctx);
    bool fail = false;
    {
        std::lock_guard<std::mutex> lock(st->probe->mu);
        fail = st->probe->fail_invoke;
        if (!fail) {
            ++st->probe->inner_invokes;
        }
    }
    if (fail) {
        return MDE_ERR_HOST_BRIDGE;  // deterministic, distinguishable from every test-vm status
    }
    return st->inner.invoke_ability(st->inner.ctx, call_id, ability, api, params, len, events, count, emit, user);
}

void probe_bridge(void* ctx, mde_reverse_sync_fn sync_fn, mde_reverse_async_fn async_fn, void* user) {
    auto* st = static_cast<ProbeState*>(ctx);
    st->inner.set_host_bridge(st->inner.ctx, sync_fn, async_fn, user);
}

void probe_drain(void* ctx) {
    auto* st = static_cast<ProbeState*>(ctx);
    st->inner.drain_microtasks(st->inner.ctx);
}

size_t probe_live(void* ctx) {
    auto* st = static_cast<ProbeState*>(ctx);
    return st->inner.live_callbacks(st->inner.ctx);
}

void probe_destroy(void* ctx) {
    auto* st = static_cast<ProbeState*>(ctx);
    st->inner.destroy(st->inner.ctx);
    delete st;
}

mde_js_runtime_port_t probe_port(Probe& probe) {
    auto* st = new ProbeState{&probe, mde::make_default_test_vm_port()};
    mde_js_runtime_port_t port{};
    port.ctx = st;
    port.reset_context = &probe_reset;
    port.eval_script = &probe_eval;
    port.evict_module = nullptr;
    port.invoke_ability = &probe_invoke;
    port.set_host_bridge = &probe_bridge;
    port.drain_microtasks = &probe_drain;
    port.live_callbacks = &probe_live;
    port.destroy = &probe_destroy;
    return port;
}

std::string wrapped(const std::string& script) {
    return "(function(module,exports){" + script + "\n})({exports:{}},{});";
}

const char* kEchoAbility =
    "{\"kind\":\"ability\",\"ability\":\"demo\",\"handlers\":{"
    "\"echo\":{\"mode\":\"sync_result\",\"result\":{\"pong\":true}}}}";
const char* kBaseScript = "{\"kind\":\"base\",\"version\":\"1.0.0\"}";

bool probe_evals_contain(Probe& probe, const std::string& key, const std::string& script) {
    std::lock_guard<std::mutex> lock(probe.mu);
    for (const auto& item : probe.evals) {
        if (item.first == key && item.second == script) {
            return true;
        }
    }
    return false;
}

// The engine wraps "ability:*" scripts for the bound port (both lazy ensure_modules and eval_script) and hands
// "base:*" over verbatim; a delegating proxy around the Test VM keeps evaluating the JSON DSL cleanly.
void check_uniform_ability_envelope() {
    Probe probe;
    mde_js_runtime_port_t js = probe_port(probe);
    mde_engine_config_t raw = simple_config(&js, nullptr);
    mde_engine_t* engine = mde_engine_create(&raw);
    MDE_CHECK(engine != nullptr);
    if (engine == nullptr) {
        return;
    }
    const std::string catalog = make_catalog("1.0.0", "0123456789abcdef0123456789abcdef", "demo", kEchoAbility, "echo");
    MDE_CHECK(mde_engine_apply_catalog_json(engine, catalog.data(), catalog.size()) == MDE_OK);
    const std::string request = "{\"call_id\":\"env-1\",\"ability\":\"demo\",\"api\":\"echo\",\"params\":{\"k\":\"v\"}}";
    mde_buffer_t response{};
    mde_status_t status = mde_engine_invoke_sync(engine, request.data(), request.size(), kCallTimeoutMs, &response);
    MDE_CHECK(status == MDE_OK);  // no MALFORMED_JSON through the proxy
    mde_replay::free_buf(response);
    const std::vector<std::string> keys = probe.snapshot_keys();
    MDE_CHECK(keys.size() == 2 && keys[0].rfind("base:", 0) == 0 && keys[1] == "ability:demo");  // lazy, once, in order
    MDE_CHECK(probe_evals_contain(probe, keys[0], kBaseScript));  // base stays unwrapped
    MDE_CHECK(probe_evals_contain(probe, "ability:demo", wrapped(kEchoAbility)));  // ensure_modules path
    MDE_CHECK(!probe_evals_contain(probe, "ability:demo", kEchoAbility));
    const char* handle_config = "{\"env\":\"prod\",\"app_id\":\"app.mde\",\"platform\":\"ios\"}";
    const uint64_t handle = mde_engine_handle_create_json(handle_config, std::strlen(handle_config));
    MDE_CHECK(handle != 0);
    if (handle != 0) {
        Probe handle_probe;  // a port of its own: both engines destroy the port they bound
        mde_js_runtime_port_t handle_js = probe_port(handle_probe);
        MDE_CHECK(mde_engine_handle_set_js_runtime_port(handle, &handle_js) == MDE_OK);
        mde_buffer_t error{};
        MDE_CHECK(mde_engine_handle_eval_script(handle, "base:direct", kBaseScript, std::strlen(kBaseScript), kCallTimeoutMs, &error) == MDE_OK);
        mde_replay::free_buf(error);
        MDE_CHECK(probe_evals_contain(handle_probe, "base:direct", kBaseScript));  // base: verbatim
        const mde_status_t first = mde_engine_handle_eval_script(handle, "ability:direct", kEchoAbility, std::strlen(kEchoAbility), kCallTimeoutMs, &error);
        MDE_CHECK(first == MDE_OK);
        mde_replay::free_buf(error);
        MDE_CHECK(probe_evals_contain(handle_probe, "ability:direct", wrapped(kEchoAbility)));  // eval_script path
        MDE_CHECK(!probe_evals_contain(handle_probe, "ability:direct", kEchoAbility));
        mde_engine_handle_destroy(handle);
    }
    mde_engine_destroy(engine);
    MDE_CHECK(mde_test_live_engines() == 0);
    std::lock_guard<std::mutex> lock(probe.mu);
    MDE_CHECK(probe.inner_evals > 0);
}

// Confirmed Invariant #1: the engine never swaps its runtime. An unknown "runtime" is rejected at creation and a
// bound port that fails reset_context / eval_script / invoke_ability surfaces that failure on the very same
// port (the inner VM is never consulted behind the port's back).
void check_no_silent_runtime_fallback() {
    const char* prefix = "{\"env\":\"prod\",\"app_id\":\"app.mde\",\"platform\":\"ios\",\"runtime\":";
    const char* rejected[] = {"\"qjs\"", "\"test_vm \"", "\"\"", "\"QUICKJS\"", "1", "true", "[\"quickjs\"]"};
    for (const char* raw : rejected) {
        const std::string json = std::string(prefix) + raw + "}";
        mde_engine_t* engine = mde_engine_create_json(json.data(), json.size());
        MDE_CHECK(engine == nullptr);
        if (engine != nullptr) {
            mde_engine_destroy(engine);
        }
    }
    const char* accepted[] = {"\"test_vm\"", "null"};
    for (const char* raw : accepted) {
        const std::string json = std::string(prefix) + raw + "}";
        mde_engine_t* engine = mde_engine_create_json(json.data(), json.size());
        MDE_CHECK(engine != nullptr);
        if (engine != nullptr) {
            mde_engine_destroy(engine);
        }
    }

    struct Variant {
        const char* label;
        bool fail_eval;
        bool fail_invoke;
        mde_status_t expected;
    };
    const Variant variants[] = {{"eval", true, false, MDE_ERR_JS_EXCEPTION}, {"invoke", false, true, MDE_ERR_HOST_BRIDGE}};
    for (const Variant& variant : variants) {
        Probe probe;
        probe.fail_eval = variant.fail_eval;
        probe.fail_invoke = variant.fail_invoke;
        mde_js_runtime_port_t js = probe_port(probe);
        mde_engine_config_t raw = simple_config(&js, nullptr);
        mde_engine_t* engine = mde_engine_create(&raw);
        MDE_CHECK(engine != nullptr);
        if (engine == nullptr) {
            continue;
        }
        const std::string catalog = make_catalog("1.0.0", "0123456789abcdef0123456789abcdef", "demo", kEchoAbility, "echo");
        MDE_CHECK(mde_engine_apply_catalog_json(engine, catalog.data(), catalog.size()) == MDE_OK);
        const std::string request = "{\"call_id\":\"fb-1\",\"ability\":\"demo\",\"api\":\"echo\",\"params\":{}}";
        for (int attempt = 0; attempt < 2; ++attempt) {  // a repeat is not retried on another runtime either
            mde_buffer_t response{};
            Value env;
            const mde_status_t status = mde_engine_invoke_sync(engine, request.data(), request.size(), kCallTimeoutMs, &response);
                MDE_CHECK(status == variant.expected);
            MDE_CHECK(response.data != nullptr && mde_replay::parse_json(std::string(response.data, response.len), env));
            MDE_CHECK(int_or_zero(env.find("code")) == static_cast<int64_t>(variant.expected));
            mde_replay::free_buf(response);
        }
        mde_buffer_t version{};
        const mde_status_t loaded = mde_engine_loaded_version(engine, "demo", &version);
        MDE_CHECK(variant.fail_invoke ? loaded == MDE_OK : loaded != MDE_OK);  // a failed eval never counts as loaded
        mde_replay::free_buf(version);
        mde_engine_destroy(engine);
        MDE_CHECK(mde_test_live_engines() == 0);
        std::lock_guard<std::mutex> lock(probe.mu);
        MDE_CHECK(probe.inner_evals == (variant.fail_eval ? 1 : 2));  // base always goes through this very port
        MDE_CHECK(probe.inner_invokes == (variant.fail_eval || variant.fail_invoke ? 0 : 1));  // never behind the port's back
        MDE_CHECK(probe.resets == 0);  // the base succeeded on this very port: nothing to reset
    }
}

}  // namespace

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    MDE_SET_VECTOR_FILE("spec/vectors/phase2a_engine_vectors.json");
    Value vectors;
    MDE_CHECK(mde_replay::parse_json(mde_replay::read_file_all("spec/vectors/phase2a_engine_vectors.json"), vectors));
    if (vectors.is_array()) {
        for (const Value& vector : vectors.as_array()) {
            run_vector(vector, false);
            MDE_RECORD_VECTOR();
        }
        /* async entry point: streaming routing + reserved-key filtering and exactly-once settlement */
        run_vector(vectors.as_array()[2], true);
        run_vector(vectors.as_array()[3], true);
    }
    check_host_port_synthesis();
    check_reverse_sync_negative_status_code();
    check_create_json_timeout_validation();
    check_uniform_ability_envelope();
    check_no_silent_runtime_fallback();
    MDE_CHECK(mde_test_live_buffers() == 0);
    MDE_CHECK(mde_test_live_engines() == 0);
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
