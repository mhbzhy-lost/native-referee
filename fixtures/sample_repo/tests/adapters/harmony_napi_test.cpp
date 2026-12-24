#include <napi/native_api.h>

#include "mde_check.h"
#include "mini_json.hpp"

#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

extern "C" size_t mde_test_live_buffers(void);
extern napi_value mde_napi_envelope_echo_cb(napi_env env, napi_callback_info info);
extern napi_value mde_napi_envelope_echo(napi_env env, napi_value request_val, int32_t* out_status);

static std::string read_file_all(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

static std::string read_napi_string(napi_env env, napi_value val) {
    size_t len = 0;
    napi_get_value_string_utf8(env, val, nullptr, 0, &len);
    std::string out(len, '\0');
    size_t copied = 0;
    napi_get_value_string_utf8(env, val, out.data(), len + 1, &copied);
    out.resize(copied);
    return out;
}

int main(int argc, char** argv) {
    napi_env env = mde_napi_test_create_env();

    // Negative self-check: unclosed handle scope raises open_handle_scopes to 1.
    napi_handle_scope scope = nullptr;
    MDE_CHECK(napi_open_handle_scope(env, &scope) == napi_ok);
    MDE_CHECK(mde_napi_test_open_scopes(env) == 1);
    MDE_CHECK(napi_close_handle_scope(env, scope) == napi_ok);
    MDE_CHECK(mde_napi_test_open_scopes(env) == 0);

    // 2-call string + truncation check
    napi_value trunc_val = nullptr;
    MDE_CHECK(napi_create_string_utf8(env, "abcdef", 6, &trunc_val) == napi_ok);
    size_t needed = 0;
    MDE_CHECK(napi_get_value_string_utf8(env, trunc_val, nullptr, 0, &needed) == napi_ok);
    MDE_CHECK(needed == 6u);
    char small_buf[4] = {};
    size_t copied = 0;
    MDE_CHECK(napi_get_value_string_utf8(env, trunc_val, small_buf, sizeof(small_buf), &copied) == napi_ok);
    MDE_CHECK(copied == 3u);
    MDE_CHECK(std::string(small_buf) == "abc");

    std::string vectors_path = "spec/vectors/chassis_smoke_vectors.json";
    if (argc > 1) vectors_path = argv[1];

    std::string raw = read_file_all(vectors_path);
    mini_json::Value root;
    std::string err;
    MDE_CHECK(mini_json::parse(raw, root, err));
    MDE_CHECK(root.is_array());

    for (const auto& item : root.as_array()) {
        MDE_RECORD_VECTOR();
        const std::string& req = item.find("request_raw")->as_string();
        const int32_t expected_status = static_cast<int32_t>(item.find("expected_status")->as_int());
        const std::string& expected_resp = item.find("expected_response_raw")->as_string();

        napi_value req_val = nullptr;
        MDE_CHECK(napi_create_string_utf8(env, req.data(), req.size(), &req_val) == napi_ok);

        int32_t status = -1;
        napi_value resp_val = mde_napi_envelope_echo(env, req_val, &status);
        MDE_CHECK(status == expected_status);
        MDE_CHECK(resp_val != nullptr);
        if (resp_val != nullptr) {
            MDE_CHECK(read_napi_string(env, resp_val) == expected_resp);
        }

        // Also invoke callback entrypoint
        napi_callback_info info = mde_napi_test_make_cb_info(env, &req_val, 1);
        napi_value cb_res = mde_napi_envelope_echo_cb(env, info);
        mde_napi_test_free_cb_info(info);
        MDE_CHECK(cb_res != nullptr);
        if (cb_res != nullptr) {
            napi_value st_val = nullptr;
            napi_value rs_val = nullptr;
            MDE_CHECK(napi_get_named_property(env, cb_res, "status", &st_val) == napi_ok);
            MDE_CHECK(napi_get_named_property(env, cb_res, "response", &rs_val) == napi_ok);
            int32_t cb_status = -1;
            MDE_CHECK(napi_get_value_int32(env, st_val, &cb_status) == napi_ok);
            MDE_CHECK(cb_status == expected_status);
            MDE_CHECK(read_napi_string(env, rs_val) == expected_resp);
        }

        MDE_CHECK(mde_napi_test_live_refs(env) == 0);
        MDE_CHECK(mde_napi_test_open_scopes(env) == 0);
        MDE_CHECK(mde_test_live_buffers() == 0u);
    }

    mde_napi_test_destroy_env(env);
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
