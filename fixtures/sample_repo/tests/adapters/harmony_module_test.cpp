// Phase 2A-2 Task 1 + Phase 2B Task 4 + Phase 2D Task 3 + Phase 3A Task 3: HarmonyOS NAPI module export table. Registers the 30 'libmdenative.so' exports through
// mde_napi_register_exports onto a fresh exports object and drives every call by JS property name, so the 12
// frozen engine vectors, envelopeEcho and the 2-/3-argument invokeSync forms are proven via the real
// registration path (platforms/harmony/types/libmdenative/Index.d.ts mirrors these names).
#include <napi/native_api.h>

#include "../shims/phase2a_ffi_replay.hpp"

#include <cstdint>
#include <string>

extern "C" napi_status mde_napi_register_exports(napi_env env, napi_value exports);
extern "C" napi_value mde_napi_module_init(napi_env env, napi_value exports);

namespace {

// The exact export names of Index.d.ts, in declaration order (Phase 2A 8 + Phase 2B 19).
const char* const k_export_names[] = {
    "envelopeEcho", "createEngine", "destroyEngine", "applyCatalogJson",
    "clearCatalog",  "isReady",     "hasAbility",     "invokeSync",
    "createEngineHandle", "destroyEngineHandle", "applyCatalogJsonHandle", "clearCatalogHandle",
    "isReadyHandle", "hasAbilityHandle", "invokeSyncHandle", "isAbilityCallable",
    "loadedVersion", "lastFallbackCode", "lastFallbackReason", "triggerBackgroundRefresh",
    "invokeAsync", "cancelCall",
    "evalScript", "syncCatalog", "pumpEnable", "pumpEnableObservability", "pumpPoll",
    "pumpReplyHost", "pumpReplyCatalog", "pumpReplyArtifact",
};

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

// Reads the { status, response? } envelope every status-returning export hands back to JS.
bool read_result(napi_env env, napi_value r, int32_t* status, std::string* response) {
    napi_value st = nullptr;
    napi_value resp = nullptr;
    if (r == nullptr || napi_get_named_property(env, r, "status", &st) != napi_ok) return false;
    *status = get_i32(env, st);
    if (napi_get_named_property(env, r, "response", &resp) == napi_ok) *response = get_str(env, resp);
    return true;
}

// The module's `exports` object plus the property table registered on it.
struct Module {
    napi_env env = nullptr;
    napi_value exports = nullptr;

    bool register_exports() {
        if (napi_create_object(env, &exports) != napi_ok) return false;
        return mde_napi_register_exports(env, exports) == napi_ok;
    }
    bool has(const char* name) const { return mde_napi_test_is_function_property(env, exports, name); }
    template <size_t N>
    napi_value call(const char* name, napi_value (&args)[N]) {
        return mde_napi_test_call_property(env, exports, name, args, N);
    }
    napi_value call0(const char* name) { return mde_napi_test_call_property(env, exports, name, nullptr, 0); }
};

// Drives the vector replay through the registered property table only (never through the C symbols).
struct Transport {
    Module& m;

    bool create(const std::string& config_json, int64_t& h) {
        napi_value args[1] = {make_str(m.env, config_json)};
        napi_value r = m.call("createEngine", args);
        h = (r != nullptr) ? get_i64(m.env, r) : 0;
        return h > 0;
    }
    int32_t set_host_port(int64_t h, const mde_host_capability_port_t* port) {
        return mde_engine_handle_set_host_port(static_cast<uint64_t>(h), port);
    }
    int32_t apply(int64_t h, const std::string& catalog) {
        napi_value args[2] = {make_i64(m.env, h), make_str(m.env, catalog)};
        return get_i32(m.env, m.call("applyCatalogJson", args));
    }
    int32_t clear(int64_t h) {
        napi_value args[1] = {make_i64(m.env, h)};
        return get_i32(m.env, m.call("clearCatalog", args));
    }
    int32_t is_ready(int64_t h) {
        napi_value args[1] = {make_i64(m.env, h)};
        return get_i32(m.env, m.call("isReady", args));
    }
    int32_t has_ability(int64_t h, const std::string& ability) {
        napi_value args[2] = {make_i64(m.env, h), make_str(m.env, ability)};
        return get_i32(m.env, m.call("hasAbility", args));
    }
    // 3-argument form: invokeSync(handle, requestJson, timeoutMs) with an explicit budget.
    int32_t invoke(int64_t h, const std::string& request, uint32_t timeout, std::string* out) {
        napi_value args[3] = {make_i64(m.env, h), make_str(m.env, request), make_i32(m.env, static_cast<int32_t>(timeout))};
        int32_t status = MDE_ERR_INTERNAL;
        return read_result(m.env, m.call("invokeSync", args), &status, out) ? status : MDE_ERR_INTERNAL;
    }
    // 2-argument form: invokeSync(handle, requestJson) -- timeout_ms stays 0, so the engine applies its own
    // default_timeout_ms instead of a caller-supplied budget.
    int32_t invoke_default_timeout(int64_t h, const std::string& request, std::string* out) {
        napi_value args[2] = {make_i64(m.env, h), make_str(m.env, request)};
        int32_t status = MDE_ERR_INTERNAL;
        return read_result(m.env, m.call("invokeSync", args), &status, out) ? status : MDE_ERR_INTERNAL;
    }
    void destroy(int64_t h) {
        napi_value args[1] = {make_i64(m.env, h)};
        m.call("destroyEngine", args);
    }
};

} // namespace

int main() {
    MDE_SET_VECTOR_FILE("spec/vectors/phase2a_engine_vectors.json");
    napi_env env = mde_napi_test_create_env();
    Module m{env, nullptr};
    Transport t{m};
    const int32_t k_invalid = static_cast<int32_t>(MDE_ERR_INVALID_ARG);
    const std::string vectors_path = "spec/vectors/phase2a_engine_vectors.json";

    // Phase 2D: the module constructor registered the 'mdenative' loadable-module descriptor once.
    MDE_CHECK(mde_napi_test_registered_module != nullptr);
    MDE_CHECK(std::string(mde_napi_test_registered_module->nm_modname) == "mdenative");
    MDE_CHECK(mde_napi_test_registered_module->nm_version == NAPI_MODULE_VERSION);
    MDE_CHECK(mde_napi_test_registered_module->nm_register_func == mde_napi_module_init);

    // Registration: bad env / exports rejected, then exactly the 30 Index.d.ts exports, each callable by name.
    MDE_CHECK(mde_napi_module_init(env, nullptr) == nullptr);
    MDE_CHECK(mde_napi_module_init(nullptr, nullptr) == nullptr);
    MDE_CHECK(mde_napi_register_exports(env, nullptr) == napi_invalid_arg);
    MDE_CHECK(mde_napi_register_exports(nullptr, nullptr) == napi_invalid_arg);
    MDE_CHECK(m.register_exports());
    MDE_CHECK(m.exports != nullptr && m.exports->props.size() == 30);
    MDE_CHECK(mde_napi_module_init(env, m.exports) == m.exports && m.exports->props.size() == 30);
    for (const char* name : k_export_names) MDE_CHECK(m.has(name));
    MDE_CHECK(!m.has("missingExport"));
    MDE_CHECK(m.call0("missingExport") == nullptr);
    // Re-registration onto the same object is idempotent (same 30 names; the table holds no state).
    MDE_CHECK(mde_napi_register_exports(env, m.exports) == napi_ok && m.exports->props.size() == 30);
    MDE_CHECK(mde_napi_test_open_scopes(env) == 0);

    // envelopeEcho through the property table.
    {
        napi_value args[1] = {make_str(env, "{\"op\":\"ping\",\"payload\":{\"n\":7},\"trace_id\":\"t-1\"}")};
        int32_t status = -1;
        std::string response;
        MDE_CHECK(read_result(env, m.call("envelopeEcho", args), &status, &response));
        MDE_CHECK(status == 0);
        mini_json::Value echoed;
        MDE_CHECK(mde_replay::parse_json(response, echoed));
        const mini_json::Value expected = mde_replay::parse_json(
            "{\"ok\":true,\"code\":0,\"op\":\"ping\",\"payload\":{\"n\":7},\"trace_id\":\"t-1\"}");
        MDE_CHECK(mde_replay::json_equal(echoed, expected));
        // Malformed envelope (empty op) -> MALFORMED_JSON; the error envelope still crosses as a string.
        napi_value bad[1] = {make_str(env, "{\"op\":\"\"}")};
        int32_t bad_status = -1;
        std::string bad_response;
        MDE_CHECK(read_result(env, m.call("envelopeEcho", bad), &bad_status, &bad_response));
        MDE_CHECK(bad_status == static_cast<int32_t>(MDE_ERR_MALFORMED_JSON));
        MDE_CHECK(!bad_response.empty());
        // No argument -> nullptr: the export returns before allocating anything, so scopes stay balanced.
        MDE_CHECK(m.call0("envelopeEcho") == nullptr);
    }
    MDE_CHECK(mde_napi_test_open_scopes(env) == 0);
    MDE_CHECK(mde_napi_test_live_refs(env) == 0);
    MDE_CHECK(mde_test_live_engines() == 0u);

    // invokeSync arity: Index.d.ts declares invokeSync(handle, requestJson, timeoutMs?) -> 2..3 arguments.
    {
        mini_json::Value vectors;
        MDE_CHECK(mde_replay::parse_json(mde_replay::read_file_all(vectors_path), vectors) && vectors.is_array());
        if (vectors.is_array()) {
            const mini_json::Value& v0 = vectors.as_array()[0];
            int64_t h = 0;
            MDE_CHECK(t.create(mini_json::dump(*v0.find("config")), h));
            MDE_CHECK(t.apply(h, v0.find("setup_catalogs")->as_array()[0].as_string()) == 0);
            const std::string request =
                "{\"call_id\":\"arity\",\"ability\":\"demo\",\"api\":\"echo\",\"params\":{\"text\":\"hi 🚀\"}}";
            std::string r2, r3;
            MDE_CHECK(t.invoke(h, request, 200, &r3) == 0);  // explicit budget
            MDE_CHECK(t.invoke_default_timeout(h, request, &r2) == 0);  // engine default budget
            mini_json::Value e2, e3;
            MDE_CHECK(mde_replay::parse_json(r2, e2) && mde_replay::parse_json(r3, e3));
            const mini_json::Value expected_data = mde_replay::parse_json("{\"echo\":{\"text\":\"hi 🚀\"}}");
            MDE_CHECK(e2.find("data") != nullptr && mde_replay::json_equal(*e2.find("data"), expected_data));
            MDE_CHECK(e3.find("data") != nullptr && mde_replay::json_equal(*e3.find("data"), expected_data));
            // Forged handle: both forms answer INVALID_ARG and leave the caller's buffer untouched.
            std::string untouched = "untouched";
            MDE_CHECK(t.invoke(999999, request, 200, &untouched) == k_invalid);
            MDE_CHECK(t.invoke_default_timeout(999999, request, &untouched) == k_invalid);
            MDE_CHECK(untouched == "untouched");
            // 1 argument (below the declared range): no request text -> INVALID_ARG, no crash, no scope leak.
            napi_value one[1] = {make_i64(env, h)};
            int32_t status = -1;
            std::string none;
            MDE_CHECK(read_result(env, m.call("invokeSync", one), &status, &none));
            MDE_CHECK(status == k_invalid);
            t.destroy(h);
            MDE_CHECK(t.is_ready(h) == 0);
            MDE_CHECK(mde_test_live_engines() == 0u);
        }
    }
    MDE_CHECK(mde_napi_test_open_scopes(env) == 0);

    // The 12 frozen engine vectors, replayed through the property table only.
    mde_ffi::replay_file<Transport, int64_t>(vectors_path, t);
    MDE_CHECK(mde_napi_test_open_scopes(env) == 0);
    MDE_CHECK(mde_napi_test_live_refs(env) == 0);
    MDE_CHECK(mde_test_live_engines() == 0u);
    mde_napi_test_destroy_env(env);
    MDE_CHECK(mde_test_live_buffers() == 0u);
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
