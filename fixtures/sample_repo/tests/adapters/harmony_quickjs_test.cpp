// Phase 2B Task 4: replays the 12 QuickJS vectors through the stateless HarmonyOS handle + pump NAPI
// (adapters/harmony/mde_harmony_handle_napi.cpp, mde_harmony_pump_napi.cpp) on the sysroot NAPI shim.
#include <napi/native_api.h>

#include <cstdint>
#include <string>

#include "../shims/phase2b_ffi_replay.hpp"

extern "C" {
napi_value mde_napi_handle_create(napi_env, napi_callback_info);
napi_value mde_napi_handle_destroy(napi_env, napi_callback_info);
napi_value mde_napi_handle_apply_catalog_json(napi_env, napi_callback_info);
napi_value mde_napi_handle_clear_catalog(napi_env, napi_callback_info);
napi_value mde_napi_handle_is_ready(napi_env, napi_callback_info);
napi_value mde_napi_handle_has_ability(napi_env, napi_callback_info);
napi_value mde_napi_handle_invoke_sync(napi_env, napi_callback_info);
napi_value mde_napi_handle_is_ability_callable(napi_env, napi_callback_info);
napi_value mde_napi_handle_loaded_version(napi_env, napi_callback_info);
napi_value mde_napi_handle_last_fallback_code(napi_env, napi_callback_info);
napi_value mde_napi_async_invoke_async(napi_env, napi_callback_info);
napi_value mde_napi_async_cancel_call(napi_env, napi_callback_info);
napi_value mde_napi_async_eval_script(napi_env, napi_callback_info);
napi_value mde_napi_async_sync_catalog(napi_env, napi_callback_info);
napi_value mde_napi_pump_enable(napi_env, napi_callback_info);
napi_value mde_napi_pump_poll(napi_env, napi_callback_info);
napi_value mde_napi_pump_reply_host(napi_env, napi_callback_info);
napi_value mde_napi_pump_reply_catalog(napi_env, napi_callback_info);
napi_value mde_napi_pump_reply_artifact(napi_env, napi_callback_info);
}

namespace {

using mde_pump_ffi::Message;
using Fn = napi_value (*)(napi_env, napi_callback_info);

napi_value make_str(napi_env env, const std::string& s) {
    napi_value v = nullptr;
    napi_create_string_utf8(env, s.data(), s.size(), &v);
    return v;
}
napi_value make_i32(napi_env env, int32_t x) {
    napi_value v = nullptr;
    napi_create_int32(env, x, &v);
    return v;
}
napi_value make_i64(napi_env env, int64_t x) {
    napi_value v = nullptr;
    napi_create_int64(env, x, &v);
    return v;
}
int32_t get_i32(napi_env env, napi_value v) {
    int32_t out = -1;
    if (v == nullptr || napi_get_value_int32(env, v, &out) != napi_ok) return -1;
    return out;
}
int64_t get_i64(napi_env env, napi_value v) {
    int64_t out = -1;
    if (v == nullptr || napi_get_value_int64(env, v, &out) != napi_ok) return -1;
    return out;
}
std::string get_str(napi_env env, napi_value v) {
    size_t len = 0;
    if (v == nullptr || napi_get_value_string_utf8(env, v, nullptr, 0, &len) != napi_ok) return std::string();
    std::string s(len, '\0');
    size_t copied = 0;
    if (napi_get_value_string_utf8(env, v, s.data(), len + 1, &copied) != napi_ok) return std::string();
    return s;
}
napi_value prop(napi_env env, napi_value obj, const char* name) {
    napi_value v = nullptr;
    if (obj == nullptr || napi_get_named_property(env, obj, name, &v) != napi_ok) return nullptr;
    return v;
}
std::string response(napi_env env, napi_value r) { return get_str(env, prop(env, r, "response")); }
int32_t status_of(napi_env env, napi_value r) { return get_i32(env, prop(env, r, "status")); }

template <size_t N>
napi_value call(napi_env env, Fn fn, napi_value (&args)[N]) {
    napi_callback_info info = mde_napi_test_make_cb_info(env, args, N);
    napi_value out = fn(env, info);
    mde_napi_test_free_cb_info(info);
    return out;
}

struct Transport {
    napi_env env = nullptr;

    napi_value i64(int64_t v) const { return make_i64(env, v); }
    napi_value i32(int32_t v) const { return make_i32(env, v); }
    napi_value str(const std::string& s) const { return make_str(env, s); }

    bool create(const std::string& config, int64_t& out) {
        napi_value args[1] = {str(config)};
        out = get_i64(env, call(env, mde_napi_handle_create, args));
        return out > 0;
    }
    int32_t apply(int64_t h, const std::string& catalog) {
        napi_value args[2] = {i64(h), str(catalog)};
        return get_i32(env, call(env, mde_napi_handle_apply_catalog_json, args));
    }
    int32_t clear(int64_t h) {
        napi_value args[1] = {i64(h)};
        return get_i32(env, call(env, mde_napi_handle_clear_catalog, args));
    }
    int32_t is_ready(int64_t h) {
        napi_value args[1] = {i64(h)};
        return get_i32(env, call(env, mde_napi_handle_is_ready, args));
    }
    int32_t has_ability(int64_t h, const std::string& ability) {
        napi_value args[2] = {i64(h), str(ability)};
        return get_i32(env, call(env, mde_napi_handle_has_ability, args));
    }
    int32_t is_ability_callable(int64_t h, const std::string& ability, const std::string& api) {
        napi_value args[3] = {i64(h), str(ability), str(api)};
        return get_i32(env, call(env, mde_napi_handle_is_ability_callable, args));
    }
    int32_t last_fallback_code(int64_t h) {
        napi_value args[1] = {i64(h)};
        return get_i32(env, call(env, mde_napi_handle_last_fallback_code, args));
    }
    int32_t loaded_version(int64_t h, const std::string& ability, std::string* out) {
        napi_value args[2] = {i64(h), str(ability)};
        napi_value r = call(env, mde_napi_handle_loaded_version, args);
        *out = response(env, r);
        return status_of(env, r);
    }
    int32_t eval_script(int64_t h, const std::string& key, const std::string& source, uint32_t timeout, std::string* out) {
        napi_value args[4] = {i64(h), str(key), str(source), i32(static_cast<int32_t>(timeout))};
        napi_value r = call(env, mde_napi_async_eval_script, args);
        *out = response(env, r);
        return status_of(env, r);
    }
    int32_t invoke_sync(int64_t h, const std::string& request, uint32_t timeout, std::string* out) {
        napi_value args[3] = {i64(h), str(request), i32(static_cast<int32_t>(timeout))};
        napi_value r = call(env, mde_napi_handle_invoke_sync, args);
        *out = response(env, r);
        return status_of(env, r);
    }
    int32_t invoke_async(int64_t h, const std::string& request, std::string* out) {
        napi_value args[2] = {i64(h), str(request)};
        napi_value r = call(env, mde_napi_async_invoke_async, args);
        *out = response(env, r);
        return status_of(env, r);
    }
    int32_t cancel_call(int64_t h, const std::string& call_id) {
        napi_value args[2] = {i64(h), str(call_id)};
        return get_i32(env, call(env, mde_napi_async_cancel_call, args));
    }
    int32_t sync_catalog(int64_t h, uint32_t timeout, int32_t* outcome, int32_t* fallback) {
        napi_value args[2] = {i64(h), i32(static_cast<int32_t>(timeout))};
        napi_value r = call(env, mde_napi_async_sync_catalog, args);
        *outcome = get_i32(env, prop(env, r, "outcome"));
        *fallback = get_i32(env, prop(env, r, "fallback"));
        return status_of(env, r);
    }
    int32_t pump_enable(int64_t h, bool host, bool catalog) {
        napi_value args[3] = {i64(h), i32(host ? 1 : 0), i32(catalog ? 1 : 0)};
        return get_i32(env, call(env, mde_napi_pump_enable, args));
    }
    Message pump_poll(int64_t h, uint32_t timeout) {
        napi_value args[2] = {i64(h), i32(static_cast<int32_t>(timeout))};
        napi_value r = call(env, mde_napi_pump_poll, args);
        Message m;
        m.status = status_of(env, r);
        m.kind = get_i32(env, prop(env, r, "kind"));
        m.req_id = static_cast<uint64_t>(get_i64(env, prop(env, r, "reqId")));
        m.payload = get_str(env, prop(env, r, "payload"));
        return m;
    }
    int32_t pump_reply_host(int64_t h, uint64_t req_id, int32_t status, const std::string& envelope) {
        napi_value args[4] = {i64(h), i64(static_cast<int64_t>(req_id)), i32(status), str(envelope)};
        return get_i32(env, call(env, mde_napi_pump_reply_host, args));
    }
    int32_t pump_reply_catalog(int64_t h, uint64_t req_id, int32_t outcome, int32_t fallback, const std::string& json) {
        napi_value args[5] = {i64(h), i64(static_cast<int64_t>(req_id)), i32(outcome), i32(fallback), str(json)};
        return get_i32(env, call(env, mde_napi_pump_reply_catalog, args));
    }
    int32_t pump_reply_artifact(int64_t h, uint64_t req_id, int32_t status, const std::string& script) {
        napi_value args[4] = {i64(h), i64(static_cast<int64_t>(req_id)), i32(status), str(script)};
        return get_i32(env, call(env, mde_napi_pump_reply_artifact, args));
    }
    int32_t destroy(int64_t h) {
        napi_value args[1] = {i64(h)};
        return get_i32(env, call(env, mde_napi_handle_destroy, args));
    }
};

}  // namespace

int main(int, char** argv) {
    (void)argv;
    MDE_SET_VECTOR_FILE("spec/vectors/phase2b_quickjs_vectors.json");
    const std::string vectors_path = "spec/vectors/phase2b_quickjs_vectors.json";
    napi_env env = mde_napi_test_create_env();
    napi_env worker_env = mde_napi_test_create_env();
    Transport t{env};
    Transport worker{worker_env};
    mde_pump_ffi::replay_file<Transport, int64_t>(vectors_path, t);
    mde_pump_ffi::check_extras<Transport, int64_t>(vectors_path, t, worker);
    mde_pump_ffi::check_destroy_reports_stale<Transport, int64_t>(vectors_path, t);
    mde_pump_ffi::check_negative_timeouts<Transport, int64_t>(vectors_path, t);
    MDE_CHECK(mde_napi_test_open_scopes(env) == 0);
    MDE_CHECK(mde_napi_test_live_refs(env) == 0);
    MDE_CHECK(mde_napi_test_open_scopes(worker_env) == 0);
    mde_napi_test_destroy_env(worker_env);
    mde_napi_test_destroy_env(env);
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
