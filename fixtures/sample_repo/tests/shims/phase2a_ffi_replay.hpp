// Phase 2A Task 5: replays the 12 frozen engine vectors through any platform FFI transport
// (iOS ObjC++, Android JNI, HarmonyOS NAPI) so every adapter must agree with the core oracle.
#pragma once

#include "phase2a_replay.hpp"

#include "mde/mde_c_api.h"
#include "mde_check.h"

#include <cstdint>
#include <string>

// Test-only allocator counters (core/src/mde_alloc.cpp, core/src/version_probe.cpp).
extern "C" size_t mde_test_live_engines(void);
extern "C" size_t mde_test_live_buffers(void);

namespace mde_ffi {

using mini_json::Value;

// Envelope-level assertions (prefix selects expected_* / post_expected_* / evict_expected_*).
inline void check_envelope(const Value& env, const Value& vector, const std::string& prefix) {
    const int64_t status = mde_replay::int_or_zero(vector.find(prefix + "status"));
    MDE_CHECK(mde_replay::int_or_zero(env.find("code")) == status);
    MDE_CHECK(mde_replay::bool_or_false(env.find("ok")) == (status == 0));
    if (const Value* code = vector.find(prefix + "code")) {
        MDE_CHECK(mde_replay::int_or_zero(env.find("code")) == mde_replay::int_or_zero(code));
    }
    if (const Value* expected = vector.find(prefix + "call_id_prefix")) {
        MDE_CHECK(mde_replay::str_or_empty(env.find("call_id")).rfind(mde_replay::str_or_empty(expected), 0) == 0);
    }
    if (const Value* data = vector.find(prefix + "data")) {
        MDE_CHECK(env.find("data") != nullptr && mde_replay::json_equal(*env.find("data"), *data));
    }
    if (const Value* detail = vector.find(prefix + "error_detail")) {
        const Value* error = env.find("error");
        MDE_CHECK(error != nullptr && error->find("detail") != nullptr &&
                  mde_replay::json_equal(*error->find("detail"), *detail));
    }
    if (const Value* events = vector.find(prefix + "events")) {
        MDE_CHECK(env.find("events") != nullptr && mde_replay::json_equal(*env.find("events"), *events));
    }
}

// Transport contract (every member is stateless glue over the platform exports):
//   bool           create(const std::string& config_json, Handle& out)
//   int32_t        set_host_port(Handle, const mde_host_capability_port_t*) -- MDE_OK once attached (no raw mde_engine_t*)
//   int32_t        apply(Handle, const std::string& catalog_json)
//   int32_t        clear(Handle)
//   int32_t        is_ready(Handle)                    -- 0 / 1
//   int32_t        has_ability(Handle, const std::string& ability) -- 0 / 1
//   int32_t        invoke(Handle, const std::string& request_json, uint32_t timeout_ms, std::string* out_response)
//   void           destroy(Handle)

// Abilities declared by any setup catalog of the vector (role "ability" entries), regardless of targeting.
inline bool declares_ability(const Value& vector, const std::string& ability) {
    for (const Value& catalog : vector.find("setup_catalogs")->as_array()) {
        Value doc;
        if (!mde_replay::parse_json(catalog.as_string(), doc)) continue;
        for (const Value& page : doc.find("pages")->as_array()) {
            for (const Value& resource : page.find("resources")->as_array()) {
                for (const Value& entry : resource.find("entries")->as_array()) {
                    const Value* meta = entry.find("meta");
                    if (meta != nullptr && mde_replay::str_or_empty(meta->find("ability_name")) == ability) return true;
                }
            }
        }
    }
    return false;
}

template <class Transport, class Handle>
void invoke_and_check(Transport& t, Handle h, const Value& request, const Value& vector, const std::string& prefix,
                      uint32_t timeout) {
    const std::string json = mde_replay::build_request(request);
    std::string response;
    const int32_t status = t.invoke(h, json, timeout, &response);
    MDE_CHECK(status == static_cast<int32_t>(mde_replay::int_or_zero(vector.find(prefix + "status"))));
    Value env;
    MDE_CHECK(mde_replay::parse_json(response, env));
    if (env.is_object()) {
        check_envelope(env, vector, prefix);
    }
}

template <class Transport, class Handle>
void replay_vector(const Value& vector, Transport& t, bool record) {
    if (record) {
        MDE_RECORD_VECTOR();
    }
    mde_replay::MockHost host;
    const Value* mock = vector.find("mock_host");
    if (mock != nullptr) {
        host.sync_reply = mde_replay::str_or_empty(mock->find("sync_reply"));
        if (const Value* replies = mock->find("async_replies")) {
            for (const Value& reply : replies->as_array()) {
                host.async_replies.push_back(reply.as_string());
            }
        }
        host.throw_on_invoke = mde_replay::bool_or_false(mock->find("throw_exc"));
    }
    Handle h{};
    MDE_CHECK(t.create(mini_json::dump(*vector.find("config")), h));
    MDE_CHECK(static_cast<uint64_t>(h) != 0u);
    mde_host_capability_port_t host_port = host.port();
    if (mock != nullptr) {
        MDE_CHECK(t.set_host_port(h, &host_port) == MDE_OK);
    }
    uint32_t timeout = static_cast<uint32_t>(mde_replay::int_or_zero(vector.find("config")->find("default_timeout_ms")));
    if (timeout == 0 || timeout > 1000) {
        timeout = 200;
    }
    MDE_CHECK(t.is_ready(h) == 0);
    for (const Value& catalog : vector.find("setup_catalogs")->as_array()) {
        MDE_CHECK(t.apply(h, catalog.as_string()) == static_cast<int32_t>(MDE_OK));
    }
    MDE_CHECK(t.is_ready(h) == 1);
    const std::string ability = mde_replay::str_or_empty(vector.find("request")->find("ability"));
    MDE_CHECK(t.has_ability(h, ability) == (declares_ability(vector, ability) ? 1 : 0));
    MDE_CHECK(t.has_ability(h, "__missing__") == 0);
    invoke_and_check(t, h, *vector.find("request"), vector, "expected_", timeout);
    if (const Value* post = vector.find("post_catalog")) {
        MDE_CHECK(t.apply(h, post->as_string()) == static_cast<int32_t>(MDE_OK));
        invoke_and_check(t, h, *vector.find("post_request"), vector, "post_expected_", timeout);
    }
    if (const Value* evict = vector.find("evict_catalog")) {
        MDE_CHECK(t.apply(h, evict->as_string()) == static_cast<int32_t>(MDE_OK));
        invoke_and_check(t, h, *vector.find("evict_request"), vector, "evict_expected_", timeout);
    }
    t.destroy(h);
    MDE_CHECK(mde_test_live_engines() == 0u);
}

template <class Transport, class Handle>
void replay_file(const std::string& path, Transport& t, bool record = true) {
    const std::string raw = mde_replay::read_file_all(path);
    Value root;
    MDE_CHECK(mde_replay::parse_json(raw, root));
    if (!root.is_array()) {
        return;
    }
    for (const Value& vector : root.as_array()) {
        replay_vector<Transport, Handle>(vector, t, record);
    }
    MDE_CHECK(mde_test_live_buffers() == 0u);
}

} // namespace mde_ffi
