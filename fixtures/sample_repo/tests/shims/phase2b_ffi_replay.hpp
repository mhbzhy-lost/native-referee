// Phase 2B Task 4: replays the 12 QuickJS vectors through any stateless FFI transport that exposes
// the Task 1 handle wrappers plus the Core Duplex Pump entries. Host and catalog traffic is serviced
// by the test thread through pump_poll, mirroring tests/core/quickjs_runtime_test.cpp.
//
// Transport contract (Handle must convert to the uint64 engine id through static_cast<uint64_t>):
//   bool     create(const std::string& config_json, Handle& out);
//   int32_t  apply(Handle, const std::string& catalog_json);
//   int32_t  clear(Handle);
//   int32_t  is_ready(Handle);                                                  // 0 / 1
//   int32_t  has_ability(Handle, const std::string& ability);                   // 0 / 1
//   int32_t  is_ability_callable(Handle, const std::string& ability, const std::string& api);
//   int32_t  last_fallback_code(Handle);
//   int32_t  loaded_version(Handle, const std::string& ability, std::string* out_version);   // status
//   int32_t  eval_script(Handle, const std::string& module_key, const std::string& source,
//                        uint32_t timeout_ms, std::string* out_error);                       // status
//   int32_t  invoke_sync(Handle, const std::string& request_json, uint32_t timeout_ms, std::string* out);
//   int32_t  invoke_async(Handle, const std::string& request_json, std::string* out_call_id);
//   int32_t  cancel_call(Handle, const std::string& call_id);
//   int32_t  sync_catalog(Handle, uint32_t timeout_ms, int32_t* out_outcome, int32_t* out_fallback);
//   int32_t  pump_enable(Handle, bool host, bool catalog);
//   Message  pump_poll(Handle, uint32_t timeout_ms);
//   int32_t  pump_reply_host(Handle, uint64_t req_id, int32_t status, const std::string& envelope_json);
//   int32_t  pump_reply_catalog(Handle, uint64_t req_id, int32_t outcome, int32_t fallback_code,
//                               const std::string& catalog_json);
//   int32_t  pump_reply_artifact(Handle, uint64_t req_id, int32_t status, const std::string& script);
//   int32_t  destroy(Handle);   // MDE_OK once, MDE_ERR_INVALID_ARG for an unknown / stale handle
#pragma once

#include "phase2a_ffi_replay.hpp"  // mde_check.h, mde_c_api.h, phase2a_replay.hpp
#include "phase2b_replay.hpp"      // mde_replay::make_quickjs_port, ThreadSafeHost reply defaults

#include <chrono>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace mde_pump_ffi {

using mde_ffi::Value;

constexpr int32_t kOk = MDE_OK;
constexpr int32_t kInvalid = MDE_ERR_INVALID_ARG;
constexpr int32_t kNotFound = MDE_ERR_NOT_FOUND;
constexpr int32_t kCallTimeoutMs = 200;
constexpr int32_t kSyncTimeoutMs = 2000;
constexpr int32_t kJsException = MDE_ERR_JS_EXCEPTION;
constexpr int kSettleSpins = 2000;
constexpr const char* kLateReply =
    "{\"status_code\":99,\"type\":\"ok\",\"error_code\":0,\"message\":\"\",\"data\":{\"late\":true}}";

inline void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
inline std::string str(const Value* v) { return mde_replay::str_or_empty(v); }
inline int32_t i32(const Value* v) { return static_cast<int32_t>(mde_replay::int_or_zero(v)); }

struct Message {
    int32_t status = kOk;
    int32_t kind = MDE_PUMP_NONE;
    uint64_t req_id = 0;
    std::string payload;
};

struct Collected {
    mde_event_kind_t kind = MDE_EVENT_NAMED;
    std::string name;
    Value data;
    int32_t status = kOk;
};

// Virtual host state mirrored from a vector's `mock_host` block; the defaults equal the
// mde_replay::ThreadSafeHost defaults so vectors without a mock host behave identically.
struct VirtualHost {
    std::string sync_reply = mde_replay::ThreadSafeHost::kDefaultSyncReply;
    std::vector<std::string> async_replies{mde_replay::ThreadSafeHost::kDefaultAsyncReply};
    bool hold_async = false;
    int32_t sync_calls = 0;
    int32_t async_calls = 0;
    std::string last_ability;
    std::string last_api;
    Value last_params;
    std::vector<uint64_t> pending;  // held HOST_ASYNC request ids, newest last

    void apply(const Value& mock) {
        if (const Value* reply = mock.find("sync_reply")) {
            if (reply->is_object()) sync_reply = mini_json::dump(*reply);
        }
        if (const Value* async = mock.find("async_replies")) {
            if (!async->is_array()) return;
            async_replies.clear();
            for (const Value& item : async->as_array()) async_replies.push_back(mini_json::dump(item));
        }
        if (const Value* hold = mock.find("hold_async")) hold_async = mde_replay::bool_or_false(hold);
    }
};

// Every key of `expected` must exist in `actual` with an equal value (objects recurse).
inline bool json_contains(const Value& expected, const Value& actual) {
    if (!expected.is_object() || !actual.is_object()) return mde_replay::json_equal(expected, actual);
    for (const auto& kv : expected.as_object()) {
        const Value* found = actual.find(kv.first);
        if (found == nullptr || !json_contains(kv.second, *found)) return false;
    }
    return true;
}

inline Value envelope_from_events(const std::vector<Collected>& events, const std::string& call_id) {
    Value env = Value::make_object();
    env.set("call_id", Value(call_id));
    Value::Array named;
    for (const Collected& event : events) {
        if (event.kind == MDE_EVENT_NAMED) {
            Value item = Value::make_object();
            item.set("name", Value(event.name));
            item.set("data", event.data);
            named.push_back(std::move(item));
        } else if (event.kind == MDE_EVENT_RESULT) {
            env.set("data", event.data);
            env.set("ok", Value(true));
            env.set("code", Value(static_cast<int64_t>(MDE_OK)));
        } else {
            env.set("error", event.data);
            env.set("ok", Value(false));
            env.set("code", Value(static_cast<int64_t>(event.status)));
        }
    }
    env.set("events", Value(std::move(named)));
    return env;
}

inline void check_envelope(const Value& env, const Value& spec, const std::string& prefix) {
    if (const Value* ok = spec.find(prefix + "ok")) {
        const Value* actual = env.find("ok");
        MDE_CHECK(actual != nullptr && actual->is_bool() && actual->as_bool() == ok->as_bool());
    }
    if (const Value* code = spec.find(prefix + "code")) {
        const Value* actual = env.find("code");
        MDE_CHECK(actual != nullptr && actual->is_int() && actual->as_int() == code->as_int());
    }
    if (const Value* data = spec.find(prefix + "data")) {
        const Value* actual = env.find("data");
        MDE_CHECK(actual != nullptr && mde_replay::json_equal(*actual, *data));
    }
    if (const Value* error = spec.find(prefix + "error")) {
        const Value* actual = env.find("error");
        MDE_CHECK(actual != nullptr && mde_replay::json_equal(*actual, *error));
    }
    if (const Value* error_detail = spec.find(prefix + "error_detail")) {
        const Value* actual_error = env.find("error");
        const Value* detail = actual_error != nullptr ? actual_error->find("detail") : nullptr;
        // envelope-level failures carry detail == null; the vector may pin the whole error object instead
        MDE_CHECK(actual_error != nullptr && detail != nullptr);
        if (actual_error != nullptr && detail != nullptr) {
            MDE_CHECK(mde_replay::json_equal(*detail, *error_detail) ||
                      mde_replay::json_equal(*actual_error, *error_detail));
        }
    }
    if (const Value* partial = spec.find(prefix + "error_detail_partial")) {
        const Value* actual_error = env.find("error");
        const Value* detail = actual_error != nullptr ? actual_error->find("detail") : nullptr;
        MDE_CHECK(detail != nullptr && json_contains(*partial, *detail));
    }
    if (const Value* stack_contains = spec.find(prefix + "error_detail_stack_contains")) {
        const Value* actual_error = env.find("error");
        const Value* detail = actual_error != nullptr ? actual_error->find("detail") : nullptr;
        const Value* stack = detail != nullptr ? detail->find("stack") : nullptr;
        const std::string text = stack != nullptr && stack->is_string() ? stack->as_string() : "";
        for (const Value& needle : stack_contains->as_array()) {
            MDE_CHECK(text.find(needle.as_string()) != std::string::npos);
        }
    }
    if (const Value* events = spec.find(prefix + "events")) {
        const Value* actual = env.find("events");
        MDE_CHECK(actual != nullptr && mde_replay::json_equal(*actual, *events));
    }
}

inline void check_host_calls(const VirtualHost& host, const Value& spec, const std::string& prefix) {
    const Value* expected = spec.find(prefix + "host_calls");
    if (expected == nullptr) return;
    const Value* alt_async = spec.find("pump_alt_async");
    const Value* alt_params = spec.find("pump_alt_params");
    MDE_CHECK(host.sync_calls == i32(expected->find("sync")));
    MDE_CHECK(host.async_calls == i32(expected->find("async")) ||
              (alt_async != nullptr && host.async_calls == i32(alt_async)));
    MDE_CHECK(host.last_ability == str(expected->find("ability")));
    MDE_CHECK(host.last_api == str(expected->find("api")));
    if (const Value* params = expected->find("params")) {
        MDE_CHECK(mde_replay::json_equal(*params, host.last_params) ||
                  (alt_params != nullptr && mde_replay::json_equal(*alt_params, host.last_params)));
    }
}

inline void check_live_callbacks(const mde_js_runtime_port_t* vm, const Value& spec, const std::string& prefix) {
    const Value* expected = spec.find(prefix + "live_callbacks");
    if (expected == nullptr || vm == nullptr) return;
    MDE_CHECK(vm->live_callbacks(vm->ctx) == static_cast<size_t>(mde_replay::int_or_zero(expected)));
}

// Waits for the next pump request of `kind`; nothing else may be in flight meanwhile.
template <class Transport, class Handle>
bool poll_kind(Transport& t, Handle h, int32_t kind, Message* out) {
    for (int spin = 0; spin < kSettleSpins; ++spin) {
        const Message m = t.pump_poll(h, 2);
        MDE_CHECK(m.status == kOk);
        if (m.kind == kind) {
            *out = m;
            return true;
        }
        MDE_CHECK(m.kind == MDE_PUMP_NONE);
    }
    return false;
}

// Core Duplex Pump semantics differ from the in-process host port in exactly the places the frozen vectors
// exercise through the direct port; the adapter tests assert the pump outcome explicitly instead:
//  1. qjs-defer-2 / qjs-rasync-2 issue a reverse async call without events.defer(). The direct port answered
//     inside the same JS turn (callback observed, host_calls + 1); through the pump the script always returns
//     first ({from:"return"} / {finished:true}) and the call withdraws its pending HOST_ASYNC. Whether that
//     request still surfaces before being withdrawn is a race between the actor and the pump thread, so the
//     host call count / last params are asserted as either alternative and any surfaced request must be dead
//     (reply -> MDE_ERR_NOT_FOUND) once the call has settled. The cumulative counts of qjs-defer-3 and
//     qjs-rasync-3 inherit the same alternative.
//  2. qjs-rsync-4: an out-of-protocol envelope (negative status_code) is rejected at the reply boundary
//     (HOST_BRIDGE), so the generic bridge message replaces the port-path protocol message.
// Internal keys (`pump_*`) are read back by check_host_calls / Driver::run only.
inline void set_host_calls(const std::string& prefix, Value& spec, int64_t sync, int64_t async, int64_t alt_async,
                           const std::string& ability, const std::string& api, const std::string& params_key,
                           const std::string& not_surfaced, const std::string& surfaced, bool racy) {
    Value calls = Value::make_object();
    calls.set("sync", Value(sync));
    calls.set("async", Value(async));
    calls.set("ability", Value(ability));
    calls.set("api", Value(api));
    Value params = Value::make_object();
    params.set(params_key, Value(not_surfaced));
    calls.set("params", params);
    spec.set(prefix + "host_calls", calls);
    if (alt_async != async) spec.set("pump_alt_async", Value(alt_async));
    if (!surfaced.empty()) {
        Value alt_params = Value::make_object();
        alt_params.set(params_key, Value(surfaced));
        spec.set("pump_alt_params", alt_params);
    }
    if (racy) spec.set("pump_racy", Value(true));
}

inline void apply_pump_overrides(const std::string& call_id, const std::string& prefix, Value& spec) {
    if (call_id == "qjs-defer-2") {
        Value data = Value::make_object();
        data.set("from", Value(std::string("return")));
        spec.set(prefix + "data", data);
        set_host_calls(prefix, spec, 0, 1, 2, "net", "fetch", "url", "https://cdn.mde/a.bin",
                       "https://cdn.mde/b.bin", true);
        return;
    }
    if (call_id == "qjs-defer-3") {
        set_host_calls(prefix, spec, 0, 2, 3, "net", "fetch", "url", "https://cdn.mde/c.bin", "", false);
        return;
    }
    if (call_id == "qjs-rasync-2") {
        set_host_calls(prefix, spec, 0, 1, 2, "files", "read", "path", "a.bin", "b.bin", true);
        return;
    }
    if (call_id == "qjs-rasync-3") {
        set_host_calls(prefix, spec, 0, 1, 2, "files", "read", "path", "a.bin", "b.bin", false);
        return;
    }
    if (call_id == "qjs-rsync-4") {
        Value data = Value::make_object();
        data.set("ok", Value(false));
        data.set("code", Value(int64_t{MDE_ERR_HOST_BRIDGE}));
        data.set("message", Value(std::string("reverse sync: host invoke_sync failed")));
        Value event = Value::make_object();
        event.set("event", Value(std::string("bridgeError")));
        event.set("data", data);
        Value emitted = Value::make_object();
        emitted.set("name", Value(std::string("onEvent")));
        emitted.set("data", event);
        Value::Array events;
        events.push_back(emitted);
        spec.set(prefix + "events", Value(std::move(events)));
    }
}

// Drives one engine handle: pumps events / host requests, answers host calls with the virtual host
// and builds the same envelope the core oracle checks.
template <class Transport, class Handle>
struct Driver {
    Transport& t;
    Handle h;
    const mde_js_runtime_port_t* vm = nullptr;
    bool via_async = false;
    VirtualHost host;
    std::string call_id;
    std::vector<Collected> events;
    bool racy_async = false; /* non-deferred reverse call: its host request may or may not surface */

    bool settled() const {
        for (const Collected& event : events) {
            if (event.kind == MDE_EVENT_RESULT || event.kind == MDE_EVENT_ERROR) return true;
        }
        return false;
    }

    void dispatch(const Message& m) {
        Value payload;
        MDE_CHECK(mde_replay::parse_json(m.payload, payload) && payload.is_object());
        if (m.kind == MDE_PUMP_CALL_EVENT) {
            Collected event;
            const std::string kind = str(payload.find("kind"));
            event.kind = kind == "result" ? MDE_EVENT_RESULT : kind == "error" ? MDE_EVENT_ERROR : MDE_EVENT_NAMED;
            event.name = str(payload.find("event"));
            if (const Value* data = payload.find("data")) event.data = *data;
            event.status = i32(payload.find("status"));
            MDE_CHECK(str(payload.find("call_id")) == call_id);
            events.push_back(std::move(event));
            return;
        }
        MDE_CHECK(m.kind == MDE_PUMP_HOST_SYNC || m.kind == MDE_PUMP_HOST_ASYNC);
        const bool async = m.kind == MDE_PUMP_HOST_ASYNC;
        if (async) {
            host.async_calls += 1;
        } else {
            host.sync_calls += 1;
        }
        host.last_ability = str(payload.find("ability"));
        host.last_api = str(payload.find("api"));
        if (const Value* params = payload.find("params")) host.last_params = *params;
        if (async) {
            // Reverse async requests are answered by the wait loop (or by an explicit held batch), never
            // here: whether the call is still alive is only known once the terminal event is in sight.
            host.pending.push_back(m.req_id);
            return;
        }
        MDE_CHECK(t.pump_reply_host(h, m.req_id, kOk, host.sync_reply) == kOk);
    }

    // Answers a surfaced reverse async request with the configured envelopes (or the default terminal one).
    void reply_async(uint64_t req_id) {
        for (const std::string& reply : host.async_replies) {
            const int32_t ret = t.pump_reply_host(h, req_id, kOk, reply);
            MDE_CHECK(ret == kOk || (racy_async && ret == kNotFound));
        }
    }

    template <class Pred>
    bool pump_until(Pred done) {
        for (int spin = 0; spin < kSettleSpins; ++spin) {
            const Message m = t.pump_poll(h, 2);
            MDE_CHECK(m.status == kOk);
            if (m.kind != MDE_PUMP_NONE) { dispatch(m); }
            if (done()) return true;
        }
        return false;
    }

    // Services every reverse async request that surfaces while the call is alive; a racy (non-deferred)
    // call may already have withdrawn it, which reply_async tolerates.
    bool wait_terminal() {
        for (;;) {
            if (!pump_until([this] { return settled() || !host.pending.empty(); })) return false;
            if (settled()) return true;
            const uint64_t req_id = host.pending.back();
            host.pending.pop_back();
            reply_async(req_id);
        }
    }

    // Exactly-once: after a 5 ms grace period the pump must stay idle.
    void drain_idle() {
        sleep_ms(5);
        for (int i = 0; i < 64; ++i) {
            const Message m = t.pump_poll(h, 0);
            MDE_CHECK(m.status == kOk && m.kind == MDE_PUMP_NONE);
        }
    }

    // Sync path: the call must not touch the host bridge, otherwise the test thread could not
    // service the pump while invoke_sync blocks it (the oracle runs those vectors asynchronously).
    void run_sync(const Value& request, const Value& spec, const std::string& prefix) {
        std::string response;
        call_id = str(request.find("call_id"));
        const int32_t status = t.invoke_sync(h, mde_replay::build_request(request), kCallTimeoutMs, &response);
        MDE_CHECK(status == i32(spec.find(prefix + "status")));
        Value envelope;
        MDE_CHECK(mde_replay::parse_json(response, envelope) && envelope.is_object());
        const Value* code = envelope.find("code");
        MDE_CHECK(code != nullptr && code->is_int());
        MDE_CHECK(envelope.find("error") != nullptr || envelope.find("ok") != nullptr);
        check_envelope(envelope, spec, prefix);
        check_host_calls(host, spec, prefix);
        check_live_callbacks(vm, spec, prefix);
    }

    void run_async(const Value& request, const Value& spec, const Value& whole, const std::string& prefix) {
        events.clear();
        call_id = str(request.find("call_id"));
        std::string issued;
        MDE_CHECK(t.invoke_async(h, mde_replay::build_request(request), &issued) == kOk && issued == call_id);
        if (const Value* held = whole.find("held_replies")) {
            for (const Value& batch : held->as_array()) {
                const Value* replies = batch.find("replies");
                MDE_CHECK(replies != nullptr && replies->is_array() && !replies->as_array().empty());
                MDE_CHECK(pump_until([this] { return !host.pending.empty() || (racy_async && settled()); }));
                if (host.pending.empty()) break; /* racy: the call settled before its request surfaced */
                const uint64_t req_id = host.pending.back();
                const Value::Array& list = replies->as_array();
                for (size_t i = 0; i < list.size(); ++i) {
                    const int32_t ret = t.pump_reply_host(h, req_id, kOk, mini_json::dump(list[i]));
                    MDE_CHECK(ret == kOk || (racy_async && ret == kNotFound));
                }
                if (mde_replay::bool_or_false(batch.find("settle"))) {
                    host.pending.pop_back();
                    MDE_CHECK(wait_terminal());
                }
            }
        }
        MDE_CHECK(wait_terminal());
        drain_idle();
        check_envelope(envelope_from_events(events, call_id), spec, prefix);
        check_host_calls(host, spec, prefix);
        check_live_callbacks(vm, spec, prefix);
    }

    // Async iff the vector says so, holds replies, or expects host calls (cumulative per vector).
    void run(const Value& request, const Value& vector_spec, const Value& vector_whole, const std::string& prefix) {
        Value spec = vector_spec;
        Value whole = vector_whole;
        apply_pump_overrides(str(request.find("call_id")), prefix, spec);
        racy_async = mde_replay::bool_or_false(spec.find("pump_racy"));
        const bool async = via_async || whole.find("held_replies") != nullptr ||
                           spec.find(prefix + "host_calls") != nullptr;
        if (async) {
            run_async(request, spec, whole, prefix);
        } else {
            run_sync(request, spec, prefix);
        }
    }
};

// Replays one vector end to end on a fresh engine handle (see the plan's Task 4 acceptance table).
template <class Transport, class Handle>
void replay_vector(const Value& vector, Transport& t, bool record) {
    if (record) MDE_RECORD_VECTOR();
    const Value& config = *vector.find("config");
    Handle h{};
    MDE_CHECK(t.create(mini_json::dump(config), h));
    // Same wiring as the core oracle: the replay QuickJS port (for live_callbacks) replaces the
    // config-built one right after create, before any catalog is applied.
    mde_js_runtime_port_t vm{};
    MDE_CHECK(mde_replay::make_quickjs_port(config, &vm));
    MDE_CHECK(mde_engine_handle_set_js_runtime_port(static_cast<uint64_t>(h), &vm) == MDE_OK);
    MDE_CHECK(t.pump_enable(h, true, true) == kOk);
    Driver<Transport, Handle> d{t, h, &vm, str(vector.find("invoke_mode")) == "async", {}, {}, {}};
    if (const Value* mock = vector.find("mock_host")) d.host.apply(*mock);

    MDE_CHECK(t.is_ready(h) == 0);
    for (const Value& catalog : vector.find("setup_catalogs")->as_array()) {
        MDE_CHECK(t.apply(h, catalog.as_string()) == kOk);
    }
    MDE_CHECK(t.is_ready(h) == 1);
    MDE_CHECK(t.last_fallback_code(h) == 0);
    for (const char* ability : {"calc", "files", "__missing__"}) {
        MDE_CHECK(t.has_ability(h, ability) == (mde_ffi::declares_ability(vector, ability) ? 1 : 0));
    }
    if (const Value* scripts = vector.find("eval_scripts")) {
        for (const Value& script : scripts->as_array()) {
            std::string error;
            const int32_t status = t.eval_script(h, str(script.find("module_key")), str(script.find("source")),
                                                 kCallTimeoutMs, &error);
            MDE_CHECK(status == i32(script.find("expected_status")));
            if (const Value* expected = script.find("expected_error")) {
                Value actual;
                MDE_CHECK(mde_replay::parse_json(error, actual) && mde_replay::json_equal(actual, *expected));
            }
        }
    }
    d.run(*vector.find("request"), vector, vector, "expected_");
    if (const Value* post = vector.find("post_catalog")) {
        MDE_CHECK(t.apply(h, post->as_string()) == kOk);
        d.run(*vector.find("post_request"), vector, vector, "post_expected_");
    }
    if (const Value* followups = vector.find("followups")) {
        for (const Value& followup : followups->as_array()) {
            if (const Value* mock = followup.find("mock_host")) d.host.apply(*mock);
            d.run(*followup.find("request"), followup, followup, "expected_");
        }
    }
    if (const Value* evict = vector.find("evict_catalog")) {
        MDE_CHECK(t.apply(h, evict->as_string()) == kOk);
        d.run(*vector.find("evict_request"), vector, vector, "evict_expected_");
    }
    // Late terminal replies for still-held host calls are consumed once (or already forgotten once
    // the ticket was released) and can never be delivered twice.
    for (uint64_t req_id : d.host.pending) {
        const int32_t first = t.pump_reply_host(h, req_id, kOk, kLateReply);
        MDE_CHECK(first == kOk || first == kNotFound);
        MDE_CHECK(t.pump_reply_host(h, req_id, kOk, kLateReply) == kNotFound);
    }
    MDE_CHECK(t.pump_reply_host(h, 1, kOk, kLateReply) == kNotFound);
    MDE_CHECK(vm.live_callbacks(vm.ctx) == 0u);
    sleep_ms(2);
    MDE_CHECK(vm.live_callbacks(vm.ctx) == 0u);
    t.destroy(h);
    MDE_CHECK(mde_test_live_engines() == 0u);
    MDE_CHECK(mde_test_live_buffers() == 0u);
}

template <class Transport, class Handle>
void replay_file(const std::string& path, Transport& t, bool record = true) {
    Value vectors;
    MDE_CHECK(mde_replay::parse_json(mde_replay::read_file_all(path), vectors) && vectors.is_array());
    if (!vectors.is_array()) return;
    for (const Value& vector : vectors.as_array()) replay_vector<Transport, Handle>(vector, t, record);
    MDE_CHECK(mde_test_live_buffers() == 0u);
}

// Returns `catalog_json` with the inline script of `ability` cleared (the artifact must then be
// fetched through the pump); `*out_script` receives the original text.
inline Value* mutable_find(Value& obj, const std::string& key) {
    for (auto& kv : obj.as_object()) {
        if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

inline std::string strip_inline_script(const std::string& catalog_json, const std::string& ability,
                                       std::string* out_script) {
    Value doc = mde_replay::parse_json(catalog_json);
    Value* pages = mutable_find(doc, "pages");
    if (pages == nullptr || !pages->is_array()) return catalog_json;
    for (Value& page : pages->as_array()) {
        Value* resources = mutable_find(page, "resources");
        if (resources == nullptr || !resources->is_array()) continue;
        for (Value& resource : resources->as_array()) {
            Value* entries = mutable_find(resource, "entries");
            if (entries == nullptr || !entries->is_array()) continue;
            for (Value& entry : entries->as_array()) {
                const Value* meta = entry.find("meta");
                if (meta == nullptr || str(meta->find("ability_name")) != ability) continue;
                Value* artifact = mutable_find(entry, "artifact");
                Value* script = artifact != nullptr ? mutable_find(*artifact, "script") : nullptr;
                if (script == nullptr) continue;
                *out_script = script->as_string();
                *script = Value(std::string());
            }
        }
    }
    return mini_json::dump(doc);
}

// Config-built QuickJS runtime (no port injection) driven through the handle wrappers alone.
template <class Transport, class Handle>
void check_config_built_quickjs(const Value& vector0, Transport& t) {
    Handle h{};
    MDE_CHECK(t.create(mini_json::dump(*vector0.find("config")), h));
    MDE_CHECK(t.pump_enable(h, true, true) == kOk);
    MDE_CHECK(t.clear(h) == kOk);
    for (const Value& catalog : vector0.find("setup_catalogs")->as_array()) {
        MDE_CHECK(t.apply(h, catalog.as_string()) == kOk);
    }
    // Loaded versions only exist once an ability has actually been evaluated.
    std::string version;
    MDE_CHECK(t.loaded_version(h, "calc", &version) == MDE_ERR_NOT_READY && version.empty());
    MDE_CHECK(t.loaded_version(h, "__missing__", &version) == MDE_ERR_NOT_FOUND && version.empty());
    MDE_CHECK(t.is_ability_callable(h, "calc", "compute") == 1);
    MDE_CHECK(t.is_ability_callable(h, "calc", "__missing__") == 0);
    MDE_CHECK(t.is_ability_callable(h, "__missing__", "compute") == 0);
    for (const Value& script : vector0.find("eval_scripts")->as_array()) {
        std::string error;
        MDE_CHECK(t.eval_script(h, str(script.find("module_key")), str(script.find("source")), kCallTimeoutMs, &error) ==
                  i32(script.find("expected_status")));
    }
    std::string error;
    MDE_CHECK(t.eval_script(h, "helper:syntax", "function (", kCallTimeoutMs, &error) == kJsException);
    Value syntax;
    MDE_CHECK(mde_replay::parse_json(error, syntax) && syntax.is_object() && syntax.find("name") != nullptr);
    Driver<Transport, Handle> d{t, h, nullptr, false, {}, {}, {}};
    d.run_sync(*vector0.find("request"), vector0, "expected_");
    MDE_CHECK(t.loaded_version(h, "calc", &version) == kOk && version == "1.0.0");
    t.destroy(h);
    MDE_CHECK(mde_test_live_engines() == 0u);
    MDE_CHECK(mde_test_live_buffers() == 0u);
}

// Catalog channel (CATALOG_FETCH / ARTIFACT_LOAD through the pump) and cancel_call, none of which
// the frozen vectors cover. `worker_t` is a second transport instance for the blocking sync_catalog
// call (platform shims are not thread safe); stateless transports pass `t` twice.
template <class Transport, class Handle>
void check_catalog_channel_and_cancel(Transport& t, Transport& worker_t, const Value& vector0, const Value& vector9) {
    const Value& config0 = *vector0.find("config");
    const std::string catalog0 = vector0.find("setup_catalogs")->as_array()[0].as_string();
    const Value& request0 = *vector0.find("request");
    {
        // Before pump_enable the pump is neither the host nor the catalog path.
        Handle h{};
        MDE_CHECK(t.create(mini_json::dump(config0), h));
        std::string issued;
        MDE_CHECK(t.invoke_async(h, mde_replay::build_request(request0), &issued) == MDE_ERR_NOT_READY);
        int32_t outcome = -1;
        int32_t fallback = -1;
        MDE_CHECK(t.sync_catalog(h, 50, &outcome, &fallback) == MDE_ERR_NOT_READY && outcome == MDE_SYNC_NOT_READY);
        const Message idle = t.pump_poll(h, 0);
        MDE_CHECK(idle.status == kOk && idle.kind == MDE_PUMP_NONE);
        t.destroy(h);
    }
    {
        // sync_catalog blocks the worker; the test thread answers the published CATALOG_FETCH.
        Handle h{};
        MDE_CHECK(t.create(mini_json::dump(config0), h));
        MDE_CHECK(t.pump_enable(h, true, true) == kOk);
        int32_t outcome = -1;
        int32_t fallback = -1;
        int32_t status = -1;
        std::thread worker([&] { status = worker_t.sync_catalog(h, kSyncTimeoutMs, &outcome, &fallback); });
        Message m;
        MDE_CHECK(poll_kind(t, h, MDE_PUMP_CATALOG_FETCH, &m));
        if (m.kind == MDE_PUMP_CATALOG_FETCH) {
            MDE_CHECK(t.pump_reply_catalog(h, m.req_id, MDE_SYNC_OK, 0, catalog0) == kOk);
        }
        worker.join();
        MDE_CHECK(status == kOk && outcome == MDE_SYNC_OK && fallback == 0);
        MDE_CHECK(t.is_ready(h) == 1);
        MDE_CHECK(t.pump_reply_catalog(h, m.req_id, MDE_SYNC_OK, 0, catalog0) == kNotFound);
        t.destroy(h);
    }
    {
        // An entry without inline script is fetched through ARTIFACT_LOAD before the call runs.
        Handle h{};
        MDE_CHECK(t.create(mini_json::dump(config0), h));
        MDE_CHECK(t.pump_enable(h, true, true) == kOk);
        std::string script;
        MDE_CHECK(t.apply(h, strip_inline_script(catalog0, "calc", &script)) == kOk);
        MDE_CHECK(t.is_ready(h) == 1);
        for (const Value& script : vector0.find("eval_scripts")->as_array()) {
            std::string error;
            MDE_CHECK(t.eval_script(h, str(script.find("module_key")), str(script.find("source")), kCallTimeoutMs, &error) ==
                      i32(script.find("expected_status")));
        }
        Driver<Transport, Handle> d{t, h, nullptr, true, {}, {}, {}};
        d.call_id = "qjs-artifact-1";
        Value request = request0;
        request.set("call_id", Value(d.call_id));
        std::string issued;
        MDE_CHECK(t.invoke_async(h, mde_replay::build_request(request), &issued) == kOk && issued == d.call_id);
        Message m;
        MDE_CHECK(poll_kind(t, h, MDE_PUMP_ARTIFACT_LOAD, &m));
        Value payload;
        MDE_CHECK(mde_replay::parse_json(m.payload, payload) && str(payload.find("url")) == "https://cdn.mde/calc.js" &&
                  str(payload.find("md5")) == "d04df3967d473003be42af39e1eb0b0b");
        MDE_CHECK(t.pump_reply_artifact(h, m.req_id, kOk, script) == kOk);
        MDE_CHECK(d.wait_terminal());
        d.drain_idle();
        check_envelope(envelope_from_events(d.events, d.call_id), vector0, "expected_");
        t.destroy(h);
    }
    {
        // cancel_call on a held reverse async call: the error event closes the ticket and the late
        // host reply is refused.
        Handle h{};
        MDE_CHECK(t.create(mini_json::dump(*vector9.find("config")), h));
        MDE_CHECK(t.pump_enable(h, true, true) == kOk);
        for (const Value& catalog : vector9.find("setup_catalogs")->as_array()) {
            MDE_CHECK(t.apply(h, catalog.as_string()) == kOk);
        }
        Driver<Transport, Handle> d{t, h, nullptr, true, {}, {}, {}};
        d.host.hold_async = true;
        d.call_id = "qjs-cancel-1";
        Value request = Value::make_object();
        request.set("call_id", Value(d.call_id));
        request.set("ability", Value(std::string("files")));
        request.set("api", Value(std::string("read")));
        Value params = Value::make_object();
        params.set("path", Value(std::string("c.bin")));
        request.set("params", params);
        std::string issued;
        MDE_CHECK(t.invoke_async(h, mde_replay::build_request(request), &issued) == kOk && issued == d.call_id);
        Message m;
        MDE_CHECK(poll_kind(t, h, MDE_PUMP_HOST_ASYNC, &m));
        MDE_CHECK(t.cancel_call(h, d.call_id) == kOk);
        MDE_CHECK(d.wait_terminal());
        d.drain_idle();
        MDE_CHECK(d.events.size() == 1u && d.events[0].kind == MDE_EVENT_ERROR &&
                  d.events[0].status == MDE_ERR_CANCELLED);
        MDE_CHECK(t.pump_reply_host(h, m.req_id, kOk, kLateReply) == kNotFound);
        MDE_CHECK(t.cancel_call(h, d.call_id) == kNotFound);
        t.destroy(h);
    }
    MDE_CHECK(mde_test_live_engines() == 0u);
    MDE_CHECK(mde_test_live_buffers() == 0u);
}

template <class Transport, class Handle>
void check_extras(const std::string& path, Transport& t, Transport& worker_t) {
    const Value vectors = mde_replay::parse_json(mde_replay::read_file_all(path));
    MDE_CHECK(vectors.is_array() && vectors.as_array().size() == 12u);
    if (!vectors.is_array() || vectors.as_array().size() != 12u) return;
    const Value::Array& list = vectors.as_array();
    check_config_built_quickjs<Transport, Handle>(list[0], t);
    check_catalog_channel_and_cancel<Transport, Handle>(t, worker_t, list[0], list[9]);
}

// Phase 2B review F-18afb41f6110: destroy reports MDE_ERR_INVALID_ARG for an unknown / already destroyed
// handle instead of a silent MDE_OK, and MDE_OK exactly once for a live handle.
template <class Transport, class Handle>
void check_destroy_reports_stale(const std::string& path, Transport& t) {
    const Value vectors = mde_replay::parse_json(mde_replay::read_file_all(path));
    MDE_CHECK(vectors.is_array() && !vectors.as_array().empty());
    if (!vectors.is_array() || vectors.as_array().empty()) return;
    Handle h{};
    MDE_CHECK(t.create(mini_json::dump(*vectors.as_array().front().find("config")), h));
    MDE_CHECK(t.destroy(Handle{}) == kInvalid);
    MDE_CHECK(t.destroy(h) == kOk);
    MDE_CHECK(t.destroy(h) == kInvalid);
    MDE_CHECK(mde_test_live_engines() == 0u);
    MDE_CHECK(mde_test_live_buffers() == 0u);
}

// Phase 2B review F-e31c2bd041dc / F-37397babea78: a negative signed timeout (jint / int32_t -1 at the
// boundary) is rejected with MDE_ERR_INVALID_ARG by the JNI / NAPI wrappers instead of being cast into a
// near-infinite uint32 wait. Only for transports whose timeout crosses a signed boundary.
template <class Transport, class Handle>
void check_negative_timeouts(const std::string& path, Transport& t) {
    const Value vectors = mde_replay::parse_json(mde_replay::read_file_all(path));
    MDE_CHECK(vectors.is_array() && !vectors.as_array().empty());
    if (!vectors.is_array() || vectors.as_array().empty()) return;
    Handle h{};
    MDE_CHECK(t.create(mini_json::dump(*vectors.as_array().front().find("config")), h));
    const uint32_t negative = static_cast<uint32_t>(-1);
    // The request is well-formed: only the timeout is wrong.
    const std::string request = mini_json::dump(*vectors.as_array().front().find("request"));
    std::string out;
    MDE_CHECK(t.invoke_sync(h, request, negative, &out) == kInvalid);
    MDE_CHECK(out.empty());
    MDE_CHECK(t.eval_script(h, "negative", "1", negative, &out) == kInvalid);
    int32_t outcome = -1;
    int32_t fallback = -1;
    MDE_CHECK(t.sync_catalog(h, negative, &outcome, &fallback) == kInvalid);
    MDE_CHECK(outcome == MDE_SYNC_NOT_READY && fallback == 0);
    const Message message = t.pump_poll(h, negative);
    MDE_CHECK(message.status == kInvalid && message.kind == MDE_PUMP_NONE && message.req_id == 0u);
    // The rejected calls never reached the engine: a zero-timeout poll still answers normally.
    MDE_CHECK(t.pump_poll(h, 0).kind == MDE_PUMP_NONE);
    MDE_CHECK(t.destroy(h) == kOk);
    MDE_CHECK(mde_test_live_engines() == 0u);
    MDE_CHECK(mde_test_live_buffers() == 0u);
}

}  // namespace mde_pump_ffi
