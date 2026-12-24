#include <napi/native_api.h>

#include "mde/mde_c_api.h"

#include <cstdint>
#include <string>

napi_value mde_napi_envelope_echo(napi_env env, napi_value request_val, int32_t* out_status) {
    if (env == nullptr || request_val == nullptr) {
        if (out_status != nullptr) *out_status = static_cast<int32_t>(MDE_ERR_INVALID_ARG);
        return nullptr;
    }

    napi_handle_scope scope = nullptr;
    if (napi_open_handle_scope(env, &scope) != napi_ok) {
        if (out_status != nullptr) *out_status = static_cast<int32_t>(MDE_ERR_INTERNAL);
        return nullptr;
    }

    size_t req_len = 0;
    if (napi_get_value_string_utf8(env, request_val, nullptr, 0, &req_len) != napi_ok) {
        napi_close_handle_scope(env, scope);
        if (out_status != nullptr) *out_status = static_cast<int32_t>(MDE_ERR_INVALID_ARG);
        return nullptr;
    }

    std::string req_utf8(req_len, '\0');
    size_t copied = 0;
    if (napi_get_value_string_utf8(env, request_val, req_utf8.data(), req_len + 1, &copied) != napi_ok) {
        napi_close_handle_scope(env, scope);
        if (out_status != nullptr) *out_status = static_cast<int32_t>(MDE_ERR_INTERNAL);
        return nullptr;
    }
    req_utf8.resize(copied);
    napi_close_handle_scope(env, scope);

    mde_buffer_t out{};
    mde_status_t st = mde_envelope_echo(req_utf8.data(), req_utf8.size(), &out);
    if (out_status != nullptr) {
        *out_status = static_cast<int32_t>(st);
    }

    napi_value result = nullptr;
    if (out.data != nullptr) {
        napi_create_string_utf8(env, out.data, out.len, &result);
        mde_buffer_free(&out);
    }
    return result;
}

napi_value mde_napi_envelope_echo_cb(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1] = {nullptr};
    if (napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr) != napi_ok || argc < 1) {
        return nullptr;
    }

    int32_t status = static_cast<int32_t>(MDE_ERR_INTERNAL);
    napi_value resp_val = mde_napi_envelope_echo(env, argv[0], &status);

    napi_value obj = nullptr;
    if (napi_create_object(env, &obj) != napi_ok) {
        return nullptr;
    }
    napi_value st_val = nullptr;
    if (napi_create_int32(env, status, &st_val) == napi_ok) {
        napi_set_named_property(env, obj, "status", st_val);
    }
    if (resp_val != nullptr) {
        napi_set_named_property(env, obj, "response", resp_val);
    }
    return obj;
}
