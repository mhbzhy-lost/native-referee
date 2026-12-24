// Core Duplex Pump acceptance (Phase 2B Task 1): a host that cannot reply inline drives every reverse channel
// through mde_engine_handle_pump_* -- async call events, reverse sync / async host calls, catalog fetch and
// ability script load -- plus bounded backpressure, late-reply drop and the destroy-while-blocked pre-join
// wakeup. Golden vectors: spec/vectors/chassis_smoke_vectors.json (one pump round-trip per entry).
#include "mde_check.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "mde/mde_c_api.h"
#include "mini_json.hpp"

#include "../shims/phase2a_replay.hpp"
#include "../../core/src/engine_internal.hpp"

namespace {

using mde_replay::bool_or_false;
using mde_replay::int_or_zero;
using mde_replay::str_or_empty;
using mini_json::Value;

constexpr const char* kBaseMd5 = "0123456789abcdef0123456789abcdef";
constexpr const char* kAbilityMd5 = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
constexpr const char* kAbilityUrl = "https://cdn.mde/alpha.js";
constexpr const char* kAlpha =
    "{\"kind\":\"ability\",\"ability\":\"alpha\",\"handlers\":{"
    "\"run\":{\"mode\":\"sync_result\",\"result\":{\"alpha\":true}},"
    "\"ticks\":{\"mode\":\"async_stream\",\"events\":[{\"name\":\"tick\",\"data\":{\"n\":1}}],\"result\":{\"done\":true}},"
    "\"sync\":{\"mode\":\"reverse_sync\",\"target_ability\":\"host\",\"target_api\":\"query\"},"
    "\"watch\":{\"mode\":\"reverse_async\",\"target_ability\":\"host\",\"target_api\":\"watch\"}}}";
constexpr const char* kConfig = "{\"env\":\"prod\",\"app_id\":\"app.mde\",\"platform\":\"ios\","
                                "\"app_version\":\"10.5.0\",\"os_version\":\"17.2\"}";

int g_barrier_seq = 0;
int g_callback_events = 0;

void sleep_ms(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

void count_events(const char*, mde_event_kind_t, const char*, const char*, size_t, mde_status_t, void*) {
    ++g_callback_events;
}

uint64_t make_handle(uint32_t default_timeout_ms) {
    Value config;
    MDE_CHECK(mde_replay::parse_json(std::string(kConfig), config) && config.is_object());
    config.set("default_timeout_ms", Value(static_cast<int64_t>(default_timeout_ms)));
    config.set("runtime", Value(std::string("test_vm")));
    const std::string json = mini_json::dump(config);
    return mde_engine_handle_create_json(json.data(), json.size());
}

std::string request(const char* call_id, const char* api, const char* explicit_event = nullptr) {
    Value req = Value::make_object();
    req.set("call_id", Value(std::string(call_id)));
    req.set("ability", Value(std::string("alpha")));
    req.set("api", Value(std::string(api)));
    req.set("params", Value::make_object());
    if (explicit_event != nullptr) {
        Value events = Value::make_array();
        events.as_array().push_back(Value(std::string(explicit_event)));
        req.set("events", events);
    }
    return mde_replay::build_request(req);
}

// FIFO barrier: a sync call queued after everything posted so far returns once the Actor processed them all.
bool barrier(uint64_t handle, uint32_t timeout_ms = 3000) {
    mde_buffer_t response{};
    const std::string req = request(("barrier-" + std::to_string(++g_barrier_seq)).c_str(), "run");
    const mde_status_t status =
        mde_engine_handle_invoke_sync(handle, req.data(), req.size(), timeout_ms, &response);
    mde_buffer_free(&response);
    return status == MDE_OK;
}

mde_status_t start_call(uint64_t handle, const char* call_id, const char* api, mde_call_emit_fn on_event = nullptr,
                        const char* explicit_event = nullptr) {
    mde_buffer_t call_id_out{};
    const std::string req = request(call_id, api, explicit_event);
    const mde_status_t status =
        mde_engine_handle_invoke_async(handle, req.data(), req.size(), on_event, nullptr, &call_id_out);
    mde_buffer_free(&call_id_out);
    return status;
}

bool apply_catalog(uint64_t handle, const std::string& catalog) {
    return mde_engine_handle_apply_catalog_json(handle, catalog.data(), catalog.size()) == MDE_OK;
}

std::string catalog_with_script() {
    return mde_replay::make_catalog("1.0.0", kBaseMd5, "alpha", kAlpha, "run,ticks,sync,watch");
}

// Non-const lookup along a JSON path (mini_json objects are vectors of pairs).
Value* find_mut(Value* parent, const char* key) {
    if (parent == nullptr || !parent->is_object()) {
        return nullptr;
    }
    for (auto& kv : parent->as_object()) {
        if (kv.first == key) {
            return &kv.second;
        }
    }
    return nullptr;
}

// Same catalog with the ability script stripped from its artifact: the engine must load it through the pump.
std::string catalog_without_script() {
    Value doc;
    MDE_CHECK(mde_replay::parse_json(catalog_with_script(), doc) && doc.is_object());
    Value* pages = find_mut(&doc, "pages");
    MDE_CHECK(pages != nullptr && pages->is_array() && !pages->as_array().empty());
    Value* artifact = nullptr;
    Value* resources = find_mut(&pages->as_array()[0], "resources");
    MDE_CHECK(resources != nullptr && resources->is_array());
    if (resources != nullptr) {
        for (auto& resource : resources->as_array()) {
            if (str_or_empty(resource.find("resource_id")) == "alpha") {
                Value* entries = find_mut(&resource, "entries");
                if (entries != nullptr && !entries->as_array().empty()) {
                    artifact = find_mut(&entries->as_array()[0], "artifact");
                }
            }
        }
    }
    MDE_CHECK(artifact != nullptr && artifact->is_object());
    if (artifact != nullptr) {
        auto& object = artifact->as_object();
        for (auto it = object.begin(); it != object.end(); ++it) {
            if (it->first == "script") {
                object.erase(it);
                break;
            }
        }
    }
    return mini_json::dump(doc);
}

struct Polled {
    mde_pump_message_kind_t kind = MDE_PUMP_NONE;
    uint64_t req_id = 0;
    mde_buffer_t payload{};
    Value body;
    bool parsed = false;
    mde_status_t status = MDE_ERR_INTERNAL;

    Polled() = default;
    Polled(const Polled&) = delete;
    Polled& operator=(const Polled&) = delete;
    ~Polled() { mde_buffer_free(&payload); }

    bool is(mde_pump_message_kind_t expected) const { return status == MDE_OK && kind == expected; }
    std::string call_id() const { return parsed ? str_or_empty(body.find("call_id")) : std::string(); }
    std::string event_kind() const { return parsed ? str_or_empty(body.find("kind")) : std::string(); }
    int64_t status_code() const { return parsed ? int_or_zero(body.find("status")) : -1; }
    const Value* data() const { return parsed ? body.find("data") : nullptr; }
};

// Re-polling into the same Polled frees the previous payload first (one live buffer per Polled at most).
mde_status_t poll(uint64_t handle, uint32_t timeout_ms, Polled* out) {
    mde_buffer_free(&out->payload);
    out->body = Value(nullptr);
    out->status = mde_engine_handle_pump_poll(handle, timeout_ms, &out->kind, &out->req_id, &out->payload);
    out->parsed = out->payload.data != nullptr &&
                  mde_replay::parse_json(std::string(out->payload.data, out->payload.len), out->body) &&
                  out->body.is_object();
    return out->status;
}

bool poll_is(uint64_t handle, uint32_t timeout_ms, mde_pump_message_kind_t expected, Polled* out) {
    return poll(handle, timeout_ms, out) == MDE_OK && out->is(expected) && out->parsed;
}

const char* envelope(const char* status_code, const char* type, const char* data) {
    static std::string buffer;
    buffer = std::string("{\"status_code\":") + status_code + ",\"type\":\"" + type + "\",\"data\":" + data + "}";
    return buffer.c_str();
}

// One engine round-trip per golden vector entry: enable, deliver a call event, idle, destroy.
void case_vector_entry(size_t index) {
    const uint64_t h = make_handle(500);
    MDE_CHECK(h != 0);
    MDE_CHECK(mde_engine_handle_pump_enable(h, 1, 1) == MDE_OK);
    MDE_CHECK(apply_catalog(h, catalog_with_script()));
    const std::string call_id = "vector-" + std::to_string(index);
    MDE_CHECK(start_call(h, call_id.c_str(), "run") == MDE_OK);
    Polled m;
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_CALL_EVENT, &m));
    MDE_CHECK(m.req_id == 0 && m.call_id() == call_id);
    MDE_CHECK(m.event_kind() == "result" && m.status_code() == 0);
    MDE_CHECK(m.data() != nullptr && bool_or_false(m.data()->find("alpha")));
    MDE_CHECK(mde_engine_handle_pump_enable(h, 1, 1) == MDE_OK);   /* idempotent */
    Polled idle;
    MDE_CHECK(poll(h, 0, &idle) == MDE_OK && idle.kind == MDE_PUMP_NONE && idle.req_id == 0);
    MDE_CHECK(idle.payload.data == nullptr && idle.payload.len == 0);
    mde_engine_handle_destroy(h);
    MDE_CHECK(mde_test_live_engines() == 0);
    MDE_RECORD_VECTOR();
}

/* Phase 2B: the built-in QuickJS port -- fully populated on ON builds, MDE_ERR_NOT_READY + zero-filled on OFF builds. */
void case_quickjs_builtin() {
    mde_quickjs_options_t opts{};
    opts.memory_limit_bytes = 1024 * 1024;
    mde_js_runtime_port_t port{};
    port.ctx = &opts;
    MDE_CHECK(mde_make_quickjs_runtime_port(nullptr, nullptr) == MDE_ERR_INVALID_ARG);
    if (mde_has_builtin_quickjs()) {
        MDE_CHECK(mde_make_quickjs_runtime_port(&opts, &port) == MDE_OK);
        MDE_CHECK(port.ctx != nullptr && port.ctx != &opts && port.invoke_ability != nullptr && port.destroy != nullptr);
        MDE_CHECK(port.live_callbacks(port.ctx) == 0u);
        port.destroy(port.ctx);
    } else {
        MDE_CHECK(mde_make_quickjs_runtime_port(&opts, &port) == MDE_ERR_NOT_READY);
        MDE_CHECK(port.ctx == nullptr && port.invoke_ability == nullptr);   /* zero-filled on failure */
    }
}

void case_handle_wrappers() {
    mde_buffer_t out{};
    mde_sync_outcome_t outcome = MDE_SYNC_OK;
    mde_pump_message_kind_t kind = MDE_PUMP_SHUTDOWN;
    uint64_t req_id = 99;
    /* Forged ids: every entry answers without touching anything else. */
    MDE_CHECK(mde_engine_handle_is_ability_callable(0, "alpha", "run") == 0);
    MDE_CHECK(mde_engine_handle_last_fallback_code(0) == 0);
    MDE_CHECK(mde_engine_handle_loaded_version(0, "alpha", &out) == MDE_ERR_INVALID_ARG && out.data == nullptr);
    MDE_CHECK(mde_engine_handle_invoke_async(0, "{}", 2, nullptr, nullptr, &out) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(mde_engine_handle_cancel_call(0, "c") == MDE_ERR_INVALID_ARG);
    MDE_CHECK(mde_engine_handle_eval_script(0, "k", "{}", 2, 100, &out) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(mde_engine_handle_sync_catalog(0, 100, &outcome) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(mde_engine_handle_set_js_runtime_port(0, nullptr) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(mde_engine_handle_set_catalog_port(0, nullptr) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(mde_engine_handle_set_host_port(0, nullptr) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(mde_engine_handle_pump_enable(0, 1, 1) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(mde_engine_handle_pump_poll(0, 0, &kind, &req_id, &out) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(kind == MDE_PUMP_NONE && req_id == 0 && out.data == nullptr);
    MDE_CHECK(mde_engine_handle_pump_reply_host(0, 1, MDE_OK, "{}", 2) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(mde_engine_handle_pump_reply_catalog(0, 1, MDE_SYNC_OK, 0, "{}", 2) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(mde_engine_handle_pump_reply_artifact(0, 1, MDE_OK, "{}", 2) == MDE_ERR_INVALID_ARG);

    const uint64_t h = make_handle(500);
    MDE_CHECK(h != 0);
    MDE_CHECK(mde_engine_handle_is_ability_callable(h, "alpha", "run") == 0);   /* no catalog yet */
    MDE_CHECK(mde_engine_handle_last_fallback_code(h) == 0);
    MDE_CHECK(mde_engine_handle_loaded_version(h, "alpha", &out) == MDE_ERR_NOT_FOUND && out.data == nullptr);   /* not in any catalog */
    MDE_CHECK(mde_engine_handle_sync_catalog(h, 100, &outcome) == MDE_ERR_NOT_READY);
    MDE_CHECK(outcome == MDE_SYNC_NOT_READY && mde_engine_handle_last_fallback_code(h) == MDE_ERR_NOT_READY);
    MDE_CHECK(mde_engine_handle_set_host_port(h, nullptr) == MDE_OK);
    MDE_CHECK(mde_engine_handle_set_catalog_port(h, nullptr) == MDE_OK);
    MDE_CHECK(mde_engine_handle_set_js_runtime_port(h, nullptr) == MDE_OK);   /* NULL = default port (or unbound in QUICKJS=0) */
    const char* bad_script = "not json";
    const mde_status_t eval_expected = mde_has_builtin_quickjs() != 0 ? MDE_ERR_MALFORMED_JSON : MDE_ERR_NOT_READY;
    MDE_CHECK(mde_engine_handle_eval_script(h, "probe", bad_script, std::strlen(bad_script), 1000, &out) ==
              eval_expected);
    mde_buffer_free(&out);
    MDE_CHECK(mde_engine_handle_apply_catalog_json(h, "[]", 2) == MDE_ERR_MALFORMED_JSON);
    MDE_CHECK(mde_engine_handle_is_ready(h) == 0);
    mde_engine_handle_destroy(h);
    MDE_CHECK(mde_test_live_engines() == 0);
}

void case_call_events() {
    const uint64_t h = make_handle(500);
    MDE_CHECK(apply_catalog(h, catalog_with_script()));
    /* Without the host channel a callback-less call has nowhere to deliver its events. */
    MDE_CHECK(start_call(h, "e0", "run") == MDE_ERR_NOT_READY);
    MDE_CHECK(mde_engine_handle_pump_enable(h, 1, 0) == MDE_OK);
    MDE_CHECK(start_call(h, "e1", "ticks", nullptr, "tick") == MDE_OK);   /* explicit "tick" channel */
    Polled m;
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_CALL_EVENT, &m));
    MDE_CHECK(m.req_id == 0 && m.call_id() == "e1" && m.event_kind() == "named");
    MDE_CHECK(str_or_empty(m.body.find("event")) == "tick" && m.status_code() == 0);
    MDE_CHECK(m.data() != nullptr && int_or_zero(m.data()->find("n")) == 1);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_CALL_EVENT, &m));
    MDE_CHECK(m.call_id() == "e1" && m.event_kind() == "result" && bool_or_false(m.data()->find("done")));
    /* An on_event callback keeps receiving on the Actor thread; nothing is queued for it. */
    g_callback_events = 0;
    MDE_CHECK(start_call(h, "e2", "ticks", &count_events, "tick") == MDE_OK);
    MDE_CHECK(barrier(h));
    MDE_CHECK(g_callback_events == 2);
    Polled idle;
    MDE_CHECK(poll(h, 0, &idle) == MDE_OK && idle.kind == MDE_PUMP_NONE);
    /* Disabling the host channel drops what is queued and later events vanish. */
    MDE_CHECK(start_call(h, "e3", "run") == MDE_OK);
    MDE_CHECK(barrier(h));
    MDE_CHECK(mde_engine_handle_pump_enable(h, 0, 0) == MDE_OK);
    MDE_CHECK(poll(h, 100, &idle) == MDE_OK && idle.kind == MDE_PUMP_NONE);
    MDE_CHECK(start_call(h, "e4", "run") == MDE_ERR_NOT_READY);   /* callback-less calls need the channel */
    /* Error events carry the failing status. */
    MDE_CHECK(mde_engine_handle_pump_enable(h, 1, 0) == MDE_OK);
    MDE_CHECK(start_call(h, "e5", "nope") == MDE_OK);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_CALL_EVENT, &m));
    MDE_CHECK(m.call_id() == "e5" && m.event_kind() == "error" && m.status_code() != 0);
    mde_engine_handle_destroy(h);
    MDE_CHECK(mde_test_live_engines() == 0);
}

void case_reverse_sync_roundtrip() {
    const uint64_t h = make_handle(1000);
    MDE_CHECK(mde_engine_handle_pump_enable(h, 1, 1) == MDE_OK);
    MDE_CHECK(apply_catalog(h, catalog_with_script()));
    /* Business data: the envelope maps to {"host":{"ok":true,"data":...}}. */
    MDE_CHECK(start_call(h, "s1", "sync") == MDE_OK);
    Polled m;
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_HOST_SYNC, &m));
    MDE_CHECK(m.req_id != 0 && str_or_empty(m.body.find("ability")) == "host");
    MDE_CHECK(str_or_empty(m.body.find("api")) == "query" && m.body.find("params") != nullptr);
    const std::string finish = envelope("1", "finish", "{\"echo\":7}");
    MDE_CHECK(mde_engine_handle_pump_reply_host(h, m.req_id, MDE_OK, finish.c_str(), finish.size()) == MDE_OK);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_CALL_EVENT, &m));
    MDE_CHECK(m.call_id() == "s1" && m.event_kind() == "result" && m.status_code() == 0);
    const Value* host = m.data()->find("host");
    MDE_CHECK(host != nullptr && bool_or_false(host->find("ok")) && int_or_zero(host->find("data")->find("echo")) == 7);
    /* >= 100 keeps error_code + message; a host failure status and NONE without data map to ok:false. */
    MDE_CHECK(start_call(h, "s2", "sync") == MDE_OK);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_HOST_SYNC, &m));
    const std::string error = envelope("112", "error", "null");
    MDE_CHECK(mde_engine_handle_pump_reply_host(h, m.req_id, MDE_ERR_HOST_BRIDGE, error.c_str(), error.size()) == MDE_OK);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_CALL_EVENT, &m));
    MDE_CHECK(m.call_id() == "s2" && m.event_kind() == "result");
    host = m.data()->find("host");
    MDE_CHECK(host != nullptr && !bool_or_false(host->find("ok")) && int_or_zero(host->find("code")) == MDE_ERR_HOST_BRIDGE);
    MDE_CHECK(start_call(h, "s3", "sync") == MDE_OK);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_HOST_SYNC, &m));
    const std::string none = envelope("0", "none", "null");
    MDE_CHECK(mde_engine_handle_pump_reply_host(h, m.req_id, MDE_OK, none.c_str(), none.size()) == MDE_OK);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_CALL_EVENT, &m));
    host = m.data()->find("host");
    MDE_CHECK(m.call_id() == "s3" && host != nullptr && !bool_or_false(host->find("ok")));
    MDE_CHECK(int_or_zero(host->find("original_status_code")) == 0);
    /* Unknown ids are dropped; a HOST_SYNC id is one-shot. */
    MDE_CHECK(mde_engine_handle_pump_reply_host(h, 987654321u, MDE_OK, none.c_str(), none.size()) == MDE_ERR_NOT_FOUND);
    MDE_CHECK(mde_engine_handle_pump_reply_host(h, 0, MDE_OK, none.c_str(), none.size()) == MDE_ERR_INVALID_ARG);
    mde_engine_handle_destroy(h);
    MDE_CHECK(mde_test_live_engines() == 0);
}

void case_reverse_async_roundtrip() {
    const uint64_t h = make_handle(1000);
    MDE_CHECK(mde_engine_handle_pump_enable(h, 1, 1) == MDE_OK);
    MDE_CHECK(apply_catalog(h, catalog_with_script()));
    MDE_CHECK(start_call(h, "w1", "watch") == MDE_OK);
    Polled m;
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_HOST_ASYNC, &m));
    MDE_CHECK(m.req_id != 0 && m.call_id() == "w1" && str_or_empty(m.body.find("api")) == "watch");
    const uint64_t stream_req = m.req_id;
    const std::string chunk = envelope("1", "chunk", "{\"n\":1}");
    MDE_CHECK(mde_engine_handle_pump_reply_host(h, stream_req, MDE_OK, chunk.c_str(), chunk.size()) == MDE_OK);
    const std::string finish = envelope("99", "finish", "{\"n\":2}");
    MDE_CHECK(mde_engine_handle_pump_reply_host(h, stream_req, MDE_OK, finish.c_str(), finish.size()) == MDE_OK);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_CALL_EVENT, &m));
    MDE_CHECK(m.call_id() == "w1" && m.event_kind() == "result" && m.status_code() == 0);
    const Value* received = m.data()->find("received");
    MDE_CHECK(received != nullptr && received->is_array() && received->as_array().size() == 2);
    MDE_CHECK(bool_or_false(m.data()->find("finished")));
    MDE_CHECK(mde_engine_handle_pump_reply_host(h, stream_req, MDE_OK, chunk.c_str(), chunk.size()) == MDE_ERR_NOT_FOUND);
    /* A host failure status finishes the callback with an error event. */
    MDE_CHECK(start_call(h, "w2", "watch") == MDE_OK);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_HOST_ASYNC, &m));
    MDE_CHECK(mde_engine_handle_pump_reply_host(h, m.req_id, MDE_ERR_HOST_BRIDGE, nullptr, 0) == MDE_OK);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_CALL_EVENT, &m));
    MDE_CHECK(m.call_id() == "w2" && m.event_kind() == "error" && m.status_code() == MDE_ERR_HOST_BRIDGE);
    MDE_CHECK(int_or_zero(m.data()->find("code")) == MDE_ERR_HOST_BRIDGE);
    /* >= 100 carries error_code into the error event. */
    MDE_CHECK(start_call(h, "w3", "watch") == MDE_OK);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_HOST_ASYNC, &m));
    const std::string boom = envelope("500", "error", "null");
    MDE_CHECK(mde_engine_handle_pump_reply_host(h, m.req_id, MDE_OK, boom.c_str(), boom.size()) == MDE_OK);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_CALL_EVENT, &m));
    MDE_CHECK(m.call_id() == "w3" && m.event_kind() == "error" && int_or_zero(m.data()->find("code")) == 500);
    /* Cross-kind ids do not match. */
    MDE_CHECK(start_call(h, "w4", "watch") == MDE_OK);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_HOST_ASYNC, &m));
    MDE_CHECK(mde_engine_handle_pump_reply_artifact(h, m.req_id, MDE_OK, "{}", 2) == MDE_ERR_NOT_FOUND);
    MDE_CHECK(mde_engine_handle_cancel_call(h, "w4") == MDE_OK);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_CALL_EVENT, &m));
    MDE_CHECK(m.call_id() == "w4" && m.event_kind() == "error" && m.status_code() == MDE_ERR_CANCELLED);
    mde_engine_handle_destroy(h);
    MDE_CHECK(mde_test_live_engines() == 0);
}

void case_catalog_and_artifact_roundtrip() {
    const uint64_t h = make_handle(1000);
    MDE_CHECK(mde_engine_handle_pump_enable(h, 1, 1) == MDE_OK);
    const std::string remote = catalog_without_script();
    mde_sync_outcome_t outcome = MDE_SYNC_NO_DELIVERY;
    mde_status_t fetch_status = MDE_ERR_INTERNAL;
    std::thread fetcher([&] { fetch_status = mde_engine_handle_sync_catalog(h, 2000, &outcome); });
    Polled m;
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_CATALOG_FETCH, &m));
    MDE_CHECK(m.req_id != 0);
    MDE_CHECK(mde_engine_handle_pump_reply_catalog(h, m.req_id, MDE_SYNC_OK, 0, remote.c_str(), remote.size()) == MDE_OK);
    fetcher.join();
    MDE_CHECK(fetch_status == MDE_OK && outcome == MDE_SYNC_OK);
    MDE_CHECK(mde_engine_handle_is_ready(h) == 1 && mde_engine_handle_has_ability(h, "alpha") == 1);
    MDE_CHECK(mde_engine_handle_is_ability_callable(h, "alpha", "run") == 1);
    mde_buffer_t version{};
    MDE_CHECK(mde_engine_handle_loaded_version(h, "alpha", &version) == MDE_ERR_NOT_READY && version.data == nullptr);   /* catalogued, not loaded yet */
    /* First call: the missing script is requested as ARTIFACT_LOAD and the call completes with it. */
    MDE_CHECK(start_call(h, "a1", "run") == MDE_OK);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_ARTIFACT_LOAD, &m));
    MDE_CHECK(m.req_id != 0 && str_or_empty(m.body.find("url")) == kAbilityUrl);
    MDE_CHECK(str_or_empty(m.body.find("md5")) == kAbilityMd5);
    const uint64_t artifact_req = m.req_id;
    MDE_CHECK(mde_engine_handle_pump_reply_artifact(h, artifact_req, MDE_OK, kAlpha, std::strlen(kAlpha)) == MDE_OK);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_CALL_EVENT, &m));
    MDE_CHECK(m.call_id() == "a1" && m.event_kind() == "result" && bool_or_false(m.data()->find("alpha")));
    MDE_CHECK(mde_engine_handle_loaded_version(h, "alpha", &version) == MDE_OK && version.data != nullptr);
    MDE_CHECK(std::string(version.data, version.len) == "1.0.0");
    mde_buffer_free(&version);
    /* Both ids are one-shot: late / duplicate replies are dropped. */
    MDE_CHECK(mde_engine_handle_pump_reply_artifact(h, artifact_req, MDE_OK, kAlpha, std::strlen(kAlpha)) == MDE_ERR_NOT_FOUND);
    MDE_CHECK(mde_engine_handle_pump_reply_catalog(h, 1, MDE_SYNC_OK, 0, remote.c_str(), remote.size()) == MDE_ERR_NOT_FOUND);
    MDE_CHECK(mde_engine_handle_pump_reply_catalog(h, 2, static_cast<mde_sync_outcome_t>(77), 0, nullptr, 0) ==
              MDE_ERR_INVALID_ARG);
    /* A failed artifact load fails the call. */
    MDE_CHECK(mde_engine_handle_clear_catalog(h) == MDE_OK);
    MDE_CHECK(apply_catalog(h, remote));
    MDE_CHECK(start_call(h, "a2", "run") == MDE_OK);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_ARTIFACT_LOAD, &m));
    MDE_CHECK(mde_engine_handle_pump_reply_artifact(h, m.req_id, MDE_ERR_NOT_FOUND, nullptr, 0) == MDE_OK);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_CALL_EVENT, &m));
    MDE_CHECK(m.call_id() == "a2" && m.event_kind() == "error" && m.status_code() == MDE_ERR_NOT_FOUND);
    mde_engine_handle_destroy(h);
    MDE_CHECK(mde_test_live_engines() == 0);
}

void case_timeout_and_late_replies() {
    const uint64_t h = make_handle(200);
    MDE_CHECK(mde_engine_handle_pump_enable(h, 1, 1) == MDE_OK);
    MDE_CHECK(apply_catalog(h, catalog_with_script()));
    /* Reverse sync: no reply within the engine default timeout -> host failure, late reply dropped. */
    MDE_CHECK(start_call(h, "t1", "sync") == MDE_OK);
    Polled m;
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_HOST_SYNC, &m));
    const uint64_t sync_req = m.req_id;
    MDE_CHECK(poll_is(h, 1500, MDE_PUMP_CALL_EVENT, &m));
    MDE_CHECK(m.call_id() == "t1" && m.event_kind() == "result");
    const Value* host = m.data()->find("host");
    MDE_CHECK(host != nullptr && !bool_or_false(host->find("ok")) && int_or_zero(host->find("code")) == MDE_ERR_TIMEOUT);
    const std::string late = envelope("1", "finish", "{}");
    MDE_CHECK(mde_engine_handle_pump_reply_host(h, sync_req, MDE_OK, late.c_str(), late.size()) == MDE_ERR_NOT_FOUND);
    /* Reverse async: cancel settles the call; the stream id is gone. */
    MDE_CHECK(start_call(h, "t2", "watch") == MDE_OK);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_HOST_ASYNC, &m));
    const uint64_t async_req = m.req_id;
    MDE_CHECK(mde_engine_handle_cancel_call(h, "t2") == MDE_OK);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_CALL_EVENT, &m));
    MDE_CHECK(m.call_id() == "t2" && m.event_kind() == "error" && m.status_code() == MDE_ERR_CANCELLED);
    MDE_CHECK(mde_engine_handle_pump_reply_host(h, async_req, MDE_OK, late.c_str(), late.size()) == MDE_ERR_NOT_FOUND);
    /* Catalog fetch: sync_catalog times out, cancels the request and reports TIMEOUT. */
    mde_sync_outcome_t outcome = MDE_SYNC_OK;
    mde_status_t fetch_status = MDE_ERR_INTERNAL;
    std::thread fetcher([&] { fetch_status = mde_engine_handle_sync_catalog(h, 300, &outcome); });
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_CATALOG_FETCH, &m));
    const uint64_t fetch_req = m.req_id;
    fetcher.join();
    MDE_CHECK(fetch_status == MDE_ERR_TIMEOUT && outcome == MDE_SYNC_DOWNLOAD_FAILED);
    MDE_CHECK(mde_engine_handle_last_fallback_code(h) == MDE_ERR_TIMEOUT);
    const std::string catalog = catalog_with_script();
    MDE_CHECK(mde_engine_handle_pump_reply_catalog(h, fetch_req, MDE_SYNC_OK, 0, catalog.c_str(), catalog.size()) ==
              MDE_ERR_NOT_FOUND);
    /* Artifact load: no script within the timeout -> call error, late script dropped. */
    MDE_CHECK(mde_engine_handle_clear_catalog(h) == MDE_OK);
    MDE_CHECK(apply_catalog(h, catalog_without_script()));
    MDE_CHECK(start_call(h, "t3", "run") == MDE_OK);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_ARTIFACT_LOAD, &m));
    const uint64_t artifact_req = m.req_id;
    MDE_CHECK(poll_is(h, 1500, MDE_PUMP_CALL_EVENT, &m));
    MDE_CHECK(m.call_id() == "t3" && m.event_kind() == "error" && m.status_code() == MDE_ERR_TIMEOUT);
    MDE_CHECK(mde_engine_handle_pump_reply_artifact(h, artifact_req, MDE_OK, kAlpha, std::strlen(kAlpha)) ==
              MDE_ERR_NOT_FOUND);
    Polled idle;
    MDE_CHECK(poll(h, 0, &idle) == MDE_OK && idle.kind == MDE_PUMP_NONE);
    mde_engine_handle_destroy(h);
    MDE_CHECK(mde_test_live_engines() == 0);
}

void case_event_backpressure() {
    const uint64_t h = make_handle(500);
    MDE_CHECK(mde_engine_handle_pump_enable(h, 1, 0) == MDE_OK);
    MDE_CHECK(apply_catalog(h, catalog_with_script()));
    for (int i = 1; i <= 300; ++i) {
        MDE_CHECK(start_call(h, ("b" + std::to_string(i)).c_str(), "run") == MDE_OK);
    }
    MDE_CHECK(barrier(h));   /* the Actor never blocked: events are dropped oldest-first, not back-pressured */
    std::vector<std::string> ids;
    Polled m;
    while (poll(h, 0, &m) == MDE_OK && m.kind == MDE_PUMP_CALL_EVENT) {
        ids.push_back(m.call_id());
    }
    MDE_CHECK(m.status == MDE_OK && m.kind == MDE_PUMP_NONE);
    MDE_CHECK(ids.size() == 256);
    MDE_CHECK(!ids.empty() && ids.front() == "b45");
    MDE_CHECK(!ids.empty() && ids.back() == "b300");
    mde_engine_handle_destroy(h);
    MDE_CHECK(mde_test_live_engines() == 0);
}

void case_request_backpressure() {
    const uint64_t h = make_handle(300);
    MDE_CHECK(mde_engine_handle_pump_enable(h, 1, 0) == MDE_OK);
    MDE_CHECK(apply_catalog(h, catalog_with_script()));
    for (int i = 1; i <= 257; ++i) {
        MDE_CHECK(start_call(h, ("r" + std::to_string(i)).c_str(), "watch") == MDE_OK);
    }
    MDE_CHECK(barrier(h, 3000));   /* the 257th request waited 300ms for room, then failed with TIMEOUT */
    int host_async = 0;
    std::string failed_call;
    int64_t failed_status = -1;
    Polled m;
    while (host_async < 256 || failed_call.empty()) {
        MDE_CHECK(poll(h, 2000, &m) == MDE_OK && m.kind != MDE_PUMP_NONE);
        if (m.kind == MDE_PUMP_HOST_ASYNC) {
            ++host_async;
        } else if (m.kind == MDE_PUMP_CALL_EVENT) {
            failed_call = m.call_id();
            failed_status = m.status_code();
        }
    }
    MDE_CHECK(poll(h, 0, &m) == MDE_OK && m.kind == MDE_PUMP_NONE);
    MDE_CHECK(failed_call == "r257" && failed_status == MDE_ERR_HOST_BRIDGE);
    mde_engine_handle_destroy(h);
    MDE_CHECK(mde_test_live_engines() == 0);
}

void case_destroy_while_blocked() {
    const uint64_t h = make_handle(10000);
    MDE_CHECK(mde_engine_handle_pump_enable(h, 1, 1) == MDE_OK);
    MDE_CHECK(apply_catalog(h, catalog_with_script()));
    MDE_CHECK(start_call(h, "d1", "sync") == MDE_OK);
    Polled req;
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_HOST_SYNC, &req));   /* the Actor now waits up to 10s for a reply */
    std::atomic<bool> poller_in{false};
    mde_status_t poller_status = MDE_ERR_INTERNAL;
    Polled seen;
    std::thread poller([&] {
        poller_in.store(true);
        poller_status = poll(h, 5000, &seen);
    });
    for (int i = 0; i < 500 && !poller_in.load(); ++i) {
        sleep_ms(1);
    }
    MDE_CHECK(poller_in.load());
    sleep_ms(50);   /* let the poller block on the empty pump */
    const auto t0 = std::chrono::steady_clock::now();
    mde_engine_handle_destroy(h);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
    MDE_CHECK(elapsed.count() < 2000);   /* pre-join wakeup: destroy never waits for the 10s reply timeout */
    poller.join();
    MDE_CHECK(poller_status == MDE_OK);
    MDE_CHECK(seen.status == MDE_OK && seen.kind == MDE_PUMP_SHUTDOWN && seen.req_id == 0);
    MDE_CHECK(mde_test_live_engines() == 0);
    mde_pump_message_kind_t kind = MDE_PUMP_NONE;
    uint64_t req_id = 0;
    mde_buffer_t payload{};
    MDE_CHECK(mde_engine_handle_pump_poll(h, 0, &kind, &req_id, &payload) == MDE_ERR_INVALID_ARG);
    MDE_CHECK(mde_engine_handle_pump_enable(h, 1, 1) == MDE_ERR_INVALID_ARG);
    const std::string late = envelope("1", "finish", "{}");
    MDE_CHECK(mde_engine_handle_pump_reply_host(h, req.req_id, MDE_OK, late.c_str(), late.size()) == MDE_ERR_INVALID_ARG);
    mde_buffer_free(&payload);
}

struct Probe {
    bool had_call = false;
    std::string call_id;
};

void probe_on_reply(const char*, size_t, void* user_data) {
    auto* probe = static_cast<Probe*>(user_data);
    mde_engine* engine = mde::current_actor_engine();
    probe->had_call = engine != nullptr && engine->current_call != nullptr;
    probe->call_id = probe->had_call ? engine->current_call->call_id : std::string();
}

// A mailbox-dispatched reverse reply runs outside invoke_ability: the ticket's call must be current again so
// nested host calls issued from the continuation keep their attribution.
void case_current_call_restored() {
    const uint64_t h = make_handle(1000);
    MDE_CHECK(mde_engine_handle_pump_enable(h, 1, 1) == MDE_OK);
    MDE_CHECK(apply_catalog(h, catalog_with_script()));
    MDE_CHECK(start_call(h, "cc1", "watch") == MDE_OK);
    Polled m;
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_HOST_ASYNC, &m));
    mde_engine* engine = mde_engine_handle_get(h);
    MDE_CHECK(engine != nullptr);
    Probe probe;
    MDE_CHECK(engine->mbox->post([engine, &probe] {
        std::shared_ptr<mde::ReverseTicket> ticket;
        for (const auto& entry : engine->reverse_tickets) {
            if (entry.second->call_id == "cc1") {
                ticket = entry.second;
            }
        }
        if (ticket == nullptr) {
            return;
        }
        const mde_host_reply_fn saved_fn = ticket->vm_on_reply;
        void* saved_ud = ticket->reply_user_data;
        ticket->vm_on_reply = &probe_on_reply;
        ticket->reply_user_data = &probe;
        engine->dispatch_reverse_reply(ticket, "{\"status_code\":1,\"type\":\"chunk\",\"data\":{\"n\":1}}");
        ticket->vm_on_reply = saved_fn;
        ticket->reply_user_data = saved_ud;
    }));
    MDE_CHECK(barrier(h));
    MDE_CHECK(probe.had_call && probe.call_id == "cc1");
    /* The stream stayed open: finish it through the pump. */
    const std::string finish = envelope("99", "finish", "{\"n\":2}");
    MDE_CHECK(mde_engine_handle_pump_reply_host(h, m.req_id, MDE_OK, finish.c_str(), finish.size()) == MDE_OK);
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_CALL_EVENT, &m));
    MDE_CHECK(m.call_id() == "cc1" && m.event_kind() == "result" && bool_or_false(m.data()->find("finished")));
    mde_engine_handle_destroy(h);
    MDE_CHECK(mde_test_live_engines() == 0);
}

std::string ability_request(const char* ability, const char* call_id, const char* api, int64_t count) {
    Value req = Value::make_object();
    req.set("call_id", Value(std::string(call_id)));
    req.set("ability", Value(std::string(ability)));
    req.set("api", Value(std::string(api)));
    Value params = Value::make_object();
    params.set("count", Value(count));
    req.set("params", params);
    Value events = Value::make_array();
    events.as_array().push_back(Value(std::string("tick")));
    req.set("events", events);
    return mde_replay::build_request(req);
}

// F-c2b7b6204d77 (publish): a full event queue evicts its oldest non-terminal event, never a terminal one --
// a queued RESULT / ERROR is the host's only proof that the call ended.
void case_terminal_event_preserved() {
    const uint64_t h = make_handle(1000);
    MDE_CHECK(mde_engine_handle_pump_enable(h, 1, 0) == MDE_OK);
    std::string tick_events = "[";
    for (int i = 0; i < 256; ++i) {
        tick_events += (i != 0 ? "," : "") + std::string("{\"name\":\"tick\",\"data\":{\"i\":") + std::to_string(i) + "}}";
    }
    tick_events += "]";
    const std::string script = "{\"kind\":\"ability\",\"ability\":\"noisy\",\"handlers\":{"
                               "\"done\":{\"mode\":\"sync_result\",\"result\":{\"ok\":true}},"
                               "\"burst\":{\"mode\":\"async_stream\",\"events\":" + tick_events + ",\"result\":{\"done\":true}}}}";
    const std::string catalog = mde_replay::make_catalog("1.0.0", kBaseMd5, "noisy", script, "burst,done");
    MDE_CHECK(apply_catalog(h, catalog));
    /* FIFO barrier on the same ability: a sync call publishes nothing to the pump, so the queues stay exact. */
    const auto barrier_on_noisy = [&] {
        mde_buffer_t response{};
        const std::string sync = ability_request("noisy", "tb-barrier", "done", 0);
        const mde_status_t status =
            mde_engine_handle_invoke_sync(h, sync.data(), sync.size(), 3000, &response);
        mde_buffer_free(&response);
        return status == MDE_OK;
    };
    mde_buffer_t call_id_out{};
    const std::string first = ability_request("noisy", "ta", "done", 0);
    MDE_CHECK(mde_engine_handle_invoke_async(h, first.data(), first.size(), nullptr, nullptr, &call_id_out) == MDE_OK);
    mde_buffer_free(&call_id_out);
    const std::string burst = ability_request("noisy", "tb", "burst", 0);
    MDE_CHECK(mde_engine_handle_invoke_async(h, burst.data(), burst.size(), nullptr, nullptr, &call_id_out) == MDE_OK);
    mde_buffer_free(&call_id_out);
    MDE_CHECK(barrier_on_noisy());
    std::vector<std::pair<std::string, std::string>> seen; /* (call_id, kind) */
    std::vector<int64_t> ticks;
    Polled m;
    while (poll(h, 0, &m) == MDE_OK && m.kind == MDE_PUMP_CALL_EVENT) {
        seen.emplace_back(m.call_id(), m.event_kind());
        if (m.event_kind() == "named") {
            ticks.push_back(int_or_zero(m.data()->find("i")));
        }
    }
    MDE_CHECK(m.status == MDE_OK && m.kind == MDE_PUMP_NONE);
    MDE_CHECK(seen.size() == 256);
    MDE_CHECK(!seen.empty() && seen.front() == std::make_pair(std::string("ta"), std::string("result")));
    MDE_CHECK(seen.back() == std::make_pair(std::string("tb"), std::string("result")));
    MDE_CHECK(ticks.size() == 254 && ticks.front() == 2 && ticks.back() == 255);
    mde_engine_handle_destroy(h);
    MDE_CHECK(mde_test_live_engines() == 0);
}

// F-c2b7b6204d77 (poll): with host requests and call events queued at the same time the poll serves them
// round-robin, so a steady stream of events cannot starve reverse host calls (nor the other way round).
void case_poll_round_robin() {
    const uint64_t h = make_handle(1000);
    MDE_CHECK(mde_engine_handle_pump_enable(h, 1, 1) == MDE_OK);
    MDE_CHECK(apply_catalog(h, catalog_with_script()));
    for (int i = 1; i <= 3; ++i) {
        MDE_CHECK(start_call(h, ("rw" + std::to_string(i)).c_str(), "watch") == MDE_OK); /* HOST_ASYNC requests */
        MDE_CHECK(start_call(h, ("re" + std::to_string(i)).c_str(), "run") == MDE_OK);    /* RESULT events */
    }
    MDE_CHECK(barrier(h));
    std::vector<mde_pump_message_kind_t> kinds;
    Polled m;
    for (int i = 0; i < 6; ++i) {
        MDE_CHECK(poll(h, 1000, &m) == MDE_OK);
        kinds.push_back(m.kind);
    }
    MDE_CHECK(poll(h, 0, &m) == MDE_OK && m.kind == MDE_PUMP_NONE); /* sync calls publish nothing: exactly 6 */
    for (int i = 0; i < 6; ++i) {
        MDE_CHECK(kinds[static_cast<size_t>(i)] == (i % 2 == 0 ? MDE_PUMP_HOST_ASYNC : MDE_PUMP_CALL_EVENT));
    }
    mde_engine_handle_destroy(h);
    MDE_CHECK(mde_test_live_engines() == 0);
}

// F-b385953af826: a streaming HOST_ASYNC request stays in the pump's pending table for its whole life. Erasing
// it around every chunk opened a window in which a concurrent reply answered MDE_ERR_NOT_FOUND for a live
// stream and a cancel found nothing to forget (a late re-insert then resurrected the id).
void case_stream_reply_stays_addressable() {
    const uint64_t h = make_handle(10000);
    MDE_CHECK(mde_engine_handle_pump_enable(h, 1, 1) == MDE_OK);
    MDE_CHECK(apply_catalog(h, catalog_with_script()));
    MDE_CHECK(start_call(h, "ws", "watch") == MDE_OK);
    Polled m;
    MDE_CHECK(poll_is(h, 1000, MDE_PUMP_HOST_ASYNC, &m));
    const uint64_t stream = m.req_id;
    mde_engine* engine = mde_engine_handle_get(h);
    MDE_CHECK(engine != nullptr && engine->pump != nullptr);
    std::atomic<bool> stop{false};
    std::atomic<int> absent{0};
    std::thread watcher([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            std::lock_guard<std::mutex> lock(engine->pump->mu);
            if (engine->pump->pending.count(stream) != 1) {
                absent.fetch_add(1);
            }
        }
    });
    const std::string chunk = envelope("1", "chunk", "{\"n\":1}");
    for (int i = 0; i < 1500; ++i) {
        MDE_CHECK(mde_engine_handle_pump_reply_host(h, stream, MDE_OK, chunk.c_str(), chunk.size()) == MDE_OK);
    }
    stop.store(true, std::memory_order_relaxed);
    watcher.join();
    MDE_CHECK(absent.load() == 0);
    const std::string finish = envelope("99", "finish", "{\"n\":2}");
    MDE_CHECK(mde_engine_handle_pump_reply_host(h, stream, MDE_OK, finish.c_str(), finish.size()) == MDE_OK);
    MDE_CHECK(poll_is(h, 5000, MDE_PUMP_CALL_EVENT, &m));
    MDE_CHECK(m.call_id() == "ws" && m.event_kind() == "result");
    {
        std::lock_guard<std::mutex> lock(engine->pump->mu);
        MDE_CHECK(engine->pump->pending.count(stream) == 0);
    }
    MDE_CHECK(mde_engine_handle_pump_reply_host(h, stream, MDE_OK, chunk.c_str(), chunk.size()) == MDE_ERR_NOT_FOUND);
    mde_engine_handle_destroy(h);
    MDE_CHECK(mde_test_live_engines() == 0);
}

// Two hosts racing the same one-shot HOST_SYNC reply: exactly one lands. The id is claimed under the pump
// lock, so the loser answers MDE_ERR_NOT_FOUND instead of returning MDE_OK again or overwriting the winner's
// reply (F-6d702f6b83ec); the Actor sees one reply and the call settles exactly once with one of the two.
void case_duplicate_sync_reply_race() {
    const uint64_t h = make_handle(1000);
    MDE_CHECK(mde_engine_handle_pump_enable(h, 1, 1) == MDE_OK);
    MDE_CHECK(apply_catalog(h, catalog_with_script()));
    for (int round = 0; round < 8; ++round) {
        const std::string call_id = "dup" + std::to_string(round);
        MDE_CHECK(start_call(h, call_id.c_str(), "sync") == MDE_OK);
        Polled m;
        MDE_CHECK(poll_is(h, 1000, MDE_PUMP_HOST_SYNC, &m));
        const std::string first = envelope("1", "finish", "{\"echo\":7}");
        const std::string second = envelope("1", "finish", "{\"echo\":8}");
        std::vector<mde_status_t> statuses(2, MDE_ERR_INTERNAL);
        std::thread a([&] {
            statuses[0] = mde_engine_handle_pump_reply_host(h, m.req_id, MDE_OK, first.c_str(), first.size());
        });
        std::thread b([&] {
            statuses[1] = mde_engine_handle_pump_reply_host(h, m.req_id, MDE_OK, second.c_str(), second.size());
        });
        a.join();
        b.join();
        const int ok_count = static_cast<int>(std::count(statuses.begin(), statuses.end(), MDE_OK));
        const int not_found_count = static_cast<int>(std::count(statuses.begin(), statuses.end(), MDE_ERR_NOT_FOUND));
        MDE_CHECK(ok_count == 1 && not_found_count == 1);
        MDE_CHECK(poll_is(h, 1000, MDE_PUMP_CALL_EVENT, &m));
        MDE_CHECK(m.call_id() == call_id && m.event_kind() == "result" && m.status_code() == 0);
        const Value* host = m.data()->find("host");
        MDE_CHECK(host != nullptr && bool_or_false(host->find("ok")));
        const int64_t echo = host != nullptr && host->find("data") != nullptr ? int_or_zero(host->find("data")->find("echo")) : -1;
        MDE_CHECK(echo == 7 || echo == 8);
        MDE_CHECK(poll(h, 0, &m) == MDE_OK && m.kind == MDE_PUMP_NONE); /* settled exactly once */
    }
    mde_engine_handle_destroy(h);
    MDE_CHECK(mde_test_live_engines() == 0);
}

// Phase 3A: flooding > 256 MDE_PUMP_OBSERVABILITY events never blocks, never evicts MDE_PUMP_CALL_EVENT,
// and disabling the host channel preserves queued observability events.
void case_observability_isolation_and_disable() {
    const uint64_t h = make_handle(1000);
    MDE_CHECK(mde_engine_handle_pump_enable(h, 1, 0) == MDE_OK);
    MDE_CHECK(mde_engine_handle_pump_enable_observability(h, 1) == MDE_OK);
    MDE_CHECK(apply_catalog(h, catalog_with_script()));

    // Queue one CALL_EVENT (terminal RESULT).
    MDE_CHECK(start_call(h, "obs-keep", "run") == MDE_OK);
    mde_engine* engine = mde_engine_handle_get(h);
    MDE_CHECK(engine != nullptr);
    auto wait_call_event = [&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
        while (std::chrono::steady_clock::now() < deadline) {
            std::lock_guard<std::mutex> lock(engine->pump->mu);
            for (const auto& msg : engine->pump->events) {
                if (msg.kind == MDE_PUMP_CALL_EVENT) {
                    return true;
                }
            }
            std::this_thread::yield();
        }
        return false;
    };
    MDE_CHECK(wait_call_event());

    // Flood 300 observability events without polling: must not block and must not evict CALL_EVENT.
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 300; ++i) {
        engine->emit_obs_event(MDE_OBS_INFO, "flood.event", "{\"i\":" + std::to_string(i) + "}");
    }
    MDE_CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(500));

    int call_events = 0;
    int obs_events = 0;
    {
        std::lock_guard<std::mutex> lock(engine->pump->mu);
        for (const auto& msg : engine->pump->events) {
            if (msg.kind == MDE_PUMP_CALL_EVENT) {
                ++call_events;
            } else if (msg.kind == MDE_PUMP_OBSERVABILITY) {
                ++obs_events;
            }
        }
    }
    MDE_CHECK(call_events >= 1);
    MDE_CHECK(obs_events > 0);

    // Disabling host channel drops CALL_EVENTs while preserving queued MDE_PUMP_OBSERVABILITY messages.
    MDE_CHECK(mde_engine_handle_pump_enable(h, 0, 0) == MDE_OK);
    int call_after = 0;
    int obs_after = 0;
    Polled m;
    while (poll(h, 0, &m) == MDE_OK && m.kind != MDE_PUMP_NONE) {
        if (m.kind == MDE_PUMP_CALL_EVENT) {
            ++call_after;
        } else if (m.kind == MDE_PUMP_OBSERVABILITY) {
            ++obs_after;
        }
    }
    MDE_CHECK(call_after == 0);
    MDE_CHECK(obs_after == obs_events);

    mde_engine_handle_destroy(h);
    MDE_CHECK(mde_test_live_engines() == 0);
}

}  // namespace

int main(int argc, char** argv) {
    const char* vector_path = argc > 1 ? argv[1] : "spec/vectors/chassis_smoke_vectors.json";
    Value vectors;
    MDE_CHECK(mde_replay::parse_json(mde_replay::read_file_all(vector_path), vectors) && vectors.is_array());
    if (vectors.is_array()) {
        size_t index = 0;
        for (const auto& entry : vectors.as_array()) {
            (void)entry;
            case_vector_entry(index++);
        }
    }
    case_quickjs_builtin();
    case_handle_wrappers();
    case_call_events();
    case_reverse_sync_roundtrip();
    case_reverse_async_roundtrip();
    case_catalog_and_artifact_roundtrip();
    case_timeout_and_late_replies();
    case_event_backpressure();
    case_request_backpressure();
    case_destroy_while_blocked();
    case_current_call_restored();
    case_terminal_event_preserved();
    case_poll_round_robin();
    case_stream_reply_stays_addressable();
    case_duplicate_sync_reply_race();
    case_observability_isolation_and_disable();
    MDE_CHECK(mde_test_live_buffers() == 0);
    MDE_CHECK(mde_test_live_engines() == 0);
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
