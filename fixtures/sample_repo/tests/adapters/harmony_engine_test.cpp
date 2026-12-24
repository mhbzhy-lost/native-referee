// Phase 2A Task 5: HarmonyOS NAPI engine glue. Replays the 12 frozen engine vectors through the
// mde_napi_engine_* exports (balanced handle scopes, core-managed int64 handles) and pins Review Focus #5.
#include <napi/native_api.h>

#include "../shims/phase2a_ffi_replay.hpp"

#include <cstdint>
#include <string>

extern "C" {
napi_value mde_napi_engine_create(napi_env env, napi_callback_info info);
napi_value mde_napi_engine_destroy(napi_env env, napi_callback_info info);
napi_value mde_napi_engine_apply_catalog_json(napi_env env, napi_callback_info info);
napi_value mde_napi_engine_clear_catalog(napi_env env, napi_callback_info info);
napi_value mde_napi_engine_is_ready(napi_env env, napi_callback_info info);
napi_value mde_napi_engine_has_ability(napi_env env, napi_callback_info info);
napi_value mde_napi_engine_invoke_sync(napi_env env, napi_callback_info info);
// Phase 2D exports under test.
napi_value mde_napi_handle_last_fallback_reason(napi_env env, napi_callback_info info);
napi_value mde_napi_handle_trigger_background_refresh(napi_env env, napi_callback_info info);
napi_value mde_napi_pump_enable_observability(napi_env env, napi_callback_info info);
napi_value mde_napi_module_init(napi_env env, napi_value exports);
}

namespace {

napi_value make_str(napi_env env, const std::string& s) {
    napi_value v = nullptr;
    if (napi_create_string_utf8(env, s.data(), s.size(), &v) != napi_ok) return nullptr;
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
    int32_t x = -1;
    return napi_get_value_int32(env, v, &x) == napi_ok ? x : -1;
}
int64_t get_i64(napi_env env, napi_value v) {
    int64_t x = 0;
    return napi_get_value_int64(env, v, &x) == napi_ok ? x : 0;
}
std::string get_str(napi_env env, napi_value v) {
    size_t len = 0;
    if (napi_get_value_string_utf8(env, v, nullptr, 0, &len) != napi_ok) return std::string();
    std::string out(len, '\0');
    size_t copied = 0;
    if (len > 0) napi_get_value_string_utf8(env, v, &out[0], len + 1, &copied);
    out.resize(len > 0 ? copied : 0);
    return out;
}

// Calls an export with explicit argv; handle-scope bookkeeping is entirely the export's responsibility.
template <size_t N>
napi_value call(napi_env env, napi_value (*fn)(napi_env, napi_callback_info), napi_value (&args)[N]) {
    napi_callback_info info = mde_napi_test_make_cb_info(env, args, N);
    napi_value r = fn(env, info);
    mde_napi_test_free_cb_info(info);
    return r;
}
napi_value call0(napi_env env, napi_value (*fn)(napi_env, napi_callback_info)) {
    napi_callback_info info = mde_napi_test_make_cb_info(env, nullptr, 0);
    napi_value r = fn(env, info);
    mde_napi_test_free_cb_info(info);
    return r;
}

// Stage ③ #1: a value returned by an export must still be live (never allocated in a scope the export
// already closed) and must belong to the scope that was open when the export was called.
bool check_live(napi_env env, napi_value v, int owner_scope_id) {
    (void)env;
    return v != nullptr && !v->escaped_invalid && (owner_scope_id < 0 || v->scope_id == owner_scope_id);
}

// Drives the vector replay through the NAPI exports only.
struct Transport {
    napi_env env;

    bool create(const std::string& config_json, int64_t& h) {
        napi_value args[1] = {make_str(env, config_json)};
        napi_value r = call(env, mde_napi_engine_create, args);
        h = (r != nullptr) ? get_i64(env, r) : 0;
        return h > 0;
    }
    int32_t set_host_port(int64_t h, const mde_host_capability_port_t* port) {
        return mde_engine_handle_set_host_port(static_cast<uint64_t>(h), port);
    }
    int32_t apply(int64_t h, const std::string& catalog) {
        napi_value args[2] = {make_i64(env, h), make_str(env, catalog)};
        return get_i32(env, call(env, mde_napi_engine_apply_catalog_json, args));
    }
    int32_t clear(int64_t h) {
        napi_value args[1] = {make_i64(env, h)};
        return get_i32(env, call(env, mde_napi_engine_clear_catalog, args));
    }
    int32_t is_ready(int64_t h) {
        napi_value args[1] = {make_i64(env, h)};
        return get_i32(env, call(env, mde_napi_engine_is_ready, args));
    }
    int32_t has_ability(int64_t h, const std::string& ability) {
        napi_value args[2] = {make_i64(env, h), make_str(env, ability)};
        return get_i32(env, call(env, mde_napi_engine_has_ability, args));
    }
    int32_t invoke(int64_t h, const std::string& request, uint32_t timeout, std::string* out) {
        napi_value args[3] = {make_i64(env, h), make_str(env, request), make_i32(env, static_cast<int32_t>(timeout))};
        napi_value r = call(env, mde_napi_engine_invoke_sync, args);
        if (r == nullptr) return MDE_ERR_INTERNAL;
        napi_value status = nullptr;
        napi_value resp = nullptr;
        int32_t st = MDE_ERR_INTERNAL;
        if (napi_get_named_property(env, r, "status", &status) == napi_ok) st = get_i32(env, status);
        if (napi_get_named_property(env, r, "response", &resp) == napi_ok) *out = get_str(env, resp);
        return st;
    }
    void destroy(int64_t h) {
        napi_value args[1] = {make_i64(env, h)};
        call(env, mde_napi_engine_destroy, args);
    }
};

} // namespace

int main(int, char** argv) {
    (void)argv;
    MDE_SET_VECTOR_FILE("spec/vectors/phase2a_engine_vectors.json");
    napi_env env = mde_napi_test_create_env();
    Transport t{env};
    const int32_t k_invalid = static_cast<int32_t>(MDE_ERR_INVALID_ARG);

    // Review Focus #5: forged / stale / zero int64 handles → INVALID_ARG / 0 without crashing.
    MDE_CHECK(t.is_ready(0) == 0);
    MDE_CHECK(t.is_ready(999999) == 0);
    MDE_CHECK(t.is_ready(-7) == 0);
    MDE_CHECK(t.has_ability(999999, "demo") == 0);
    MDE_CHECK(t.apply(0, "{}") == k_invalid);
    MDE_CHECK(t.clear(999999) == k_invalid);
    {
        napi_value args[1] = {make_i64(env, 999999)};
        MDE_CHECK(get_i32(env, call(env, mde_napi_engine_destroy, args)) == k_invalid);
        std::string response = "untouched";
        MDE_CHECK(t.invoke(999999, "{\"call_id\":\"forged\",\"ability\":\"demo\",\"api\":\"echo\",\"params\":{}}", 200,
                           &response) == k_invalid);
        MDE_CHECK(response == "untouched");
    }
    // Missing arguments: every export still answers with a status value and balanced scopes / refs.
    napi_value no_arg = call0(env, mde_napi_engine_create);
    MDE_CHECK(no_arg != nullptr && get_i64(env, no_arg) == 0);
    MDE_CHECK(get_i32(env, call0(env, mde_napi_engine_is_ready)) == 0);
    MDE_CHECK(get_i32(env, call0(env, mde_napi_engine_apply_catalog_json)) == k_invalid);
    napi_value forged = call0(env, mde_napi_engine_invoke_sync);
    napi_value status = nullptr;
    MDE_CHECK(forged != nullptr && napi_get_named_property(env, forged, "status", &status) == napi_ok &&
              get_i32(env, status) == k_invalid);
    MDE_CHECK(mde_napi_test_open_scopes(env) == 0);
    MDE_CHECK(mde_napi_test_live_refs(env) == 0);
    MDE_CHECK(mde_test_live_engines() == 0u);

    // Stage ③ #1: every export allocates its return value in the CALLER's scope (never inside the scope it
    // closes on return), so nothing escapes a closed handle scope and every early-exit path stays balanced.
    {
        napi_handle_scope outer = nullptr;
        MDE_CHECK(napi_open_handle_scope(env, &outer) == napi_ok && outer != nullptr);
        const int outer_id = outer->id;
        napi_value forged_h = make_i64(env, 999999);
        napi_value one[1] = {forged_h};
        MDE_CHECK(check_live(env, call(env, mde_napi_engine_is_ready, one), outer_id));
        MDE_CHECK(check_live(env, call(env, mde_napi_engine_destroy, one), outer_id));
        MDE_CHECK(check_live(env, call(env, mde_napi_engine_clear_catalog, one), outer_id));
        napi_value two[2] = {forged_h, make_str(env, "demo")};
        MDE_CHECK(check_live(env, call(env, mde_napi_engine_has_ability, two), outer_id));
        napi_value three[3] = {forged_h, make_str(env, "{}"), make_i32(env, 50)};
        MDE_CHECK(check_live(env, call(env, mde_napi_engine_apply_catalog_json, three), outer_id));
        MDE_CHECK(check_live(env, call0(env, mde_napi_engine_create), outer_id));
        napi_value obj = call0(env, mde_napi_engine_invoke_sync);
        napi_value st = nullptr;
        MDE_CHECK(check_live(env, obj, outer_id));
        MDE_CHECK(obj != nullptr && napi_get_named_property(env, obj, "status", &st) == napi_ok &&
                  check_live(env, st, outer_id));
        MDE_CHECK(mde_napi_test_open_scopes(env) == 1); /* only the caller's own scope remains open */
        napi_close_handle_scope(env, outer);
        MDE_CHECK(mde_napi_test_open_scopes(env) == 0);
    }

    const std::string vectors_path = "spec/vectors/phase2a_engine_vectors.json";
    mini_json::Value vectors;
    MDE_CHECK(mde_replay::parse_json(mde_replay::read_file_all(vectors_path), vectors) && vectors.is_array());
    if (vectors.is_array()) {
        // Review Focus #5: raw 4-byte UTF-8 emoji crosses napi_create_string_utf8 → engine → response intact.
        const std::string catalog = vectors.as_array()[0].find("setup_catalogs")->as_array()[0].as_string();
        int64_t h = 0;
        MDE_CHECK(t.create(mini_json::dump(*vectors.as_array()[0].find("config")), h));
        MDE_CHECK(t.apply(h, catalog) == 0);
        std::string response;
        MDE_CHECK(t.invoke(h, "{\"call_id\":\"emoji\",\"ability\":\"demo\",\"api\":\"echo\",\"params\":{\"text\":\"hello 🚀 引擎\"}}",
                           200, &response) == 0);
        mini_json::Value envelope;
        MDE_CHECK(mde_replay::parse_json(response, envelope));
        const mini_json::Value expected = mde_replay::parse_json("{\"echo\":{\"text\":\"hello 🚀 引擎\"}}");
        MDE_CHECK(envelope.find("data") != nullptr && mde_replay::json_equal(*envelope.find("data"), expected));
        t.destroy(h);
        MDE_CHECK(t.is_ready(h) == 0); /* destroyed handle */
        MDE_CHECK(mde_test_live_engines() == 0u);
    }

    // Phase 2D: lastFallbackReason / triggerBackgroundRefresh -- stale handle → INVALID_ARG, a live
    // handle without a refresh provider → "" / NOT_READY.
    if (vectors.is_array()) {
        int64_t h = 0;
        MDE_CHECK(t.create(mini_json::dump(*vectors.as_array()[0].find("config")), h));
        auto reason_of = [&](int64_t id, int32_t* status) {
            napi_value args[1] = {make_i64(env, id)};
            napi_value r = call(env, mde_napi_handle_last_fallback_reason, args);
            if (r == nullptr) {
                *status = MDE_ERR_INTERNAL;
                return std::string();
            }
            napi_value st = nullptr;
            napi_value resp = nullptr;
            *status = napi_get_named_property(env, r, "status", &st) == napi_ok ? get_i32(env, st) : -1;
            return (napi_get_named_property(env, r, "response", &resp) == napi_ok) ? get_str(env, resp) : std::string();
        };
        int32_t status = -1;
        MDE_CHECK(reason_of(999999, &status).empty() && status == k_invalid);
        MDE_CHECK(reason_of(h, &status).empty() && status == 0);
        napi_value force[2] = {make_i64(env, 999999), make_i32(env, 1)};
        MDE_CHECK(get_i32(env, call(env, mde_napi_handle_trigger_background_refresh, force)) == k_invalid);
        napi_value live[2] = {make_i64(env, h), make_i32(env, 0)};
        MDE_CHECK(get_i32(env, call(env, mde_napi_handle_trigger_background_refresh, live)) == MDE_ERR_NOT_READY);
        napi_value obs_bad[2] = {make_i64(env, 999999), make_i32(env, 1)};
        MDE_CHECK(get_i32(env, call(env, mde_napi_pump_enable_observability, obs_bad)) == k_invalid);
        napi_value obs_on[2] = {make_i64(env, h), make_i32(env, 1)};
        MDE_CHECK(get_i32(env, call(env, mde_napi_pump_enable_observability, obs_on)) == MDE_OK);
        napi_value obs_off[2] = {make_i64(env, h), make_i32(env, 0)};
        MDE_CHECK(get_i32(env, call(env, mde_napi_pump_enable_observability, obs_off)) == MDE_OK);
        t.destroy(h);
        MDE_CHECK(get_i32(env, call(env, mde_napi_pump_enable_observability, obs_on)) == k_invalid);
        MDE_CHECK(mde_test_live_engines() == 0u);
    }

    mde_ffi::replay_file<Transport, int64_t>(vectors_path, t);
    MDE_CHECK(mde_napi_test_open_scopes(env) == 0);
    MDE_CHECK(mde_napi_test_live_refs(env) == 0);
    mde_napi_test_destroy_env(env);
    MDE_CHECK(mde_test_live_buffers() == 0u);
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
