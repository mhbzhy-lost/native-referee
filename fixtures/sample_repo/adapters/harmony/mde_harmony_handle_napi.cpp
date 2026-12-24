// Stateless NAPI over the uint64 engine handle (Task 1 wrappers). Exported through
// mde_harmony_module.cpp; platforms/harmony/types/libmdenative/Index.d.ts mirrors those names.
#include <napi/native_api.h>

#include "mde/mde_c_api.h"
#include "mde_harmony_args.hpp"

#include <cstdint>
#include <string>

namespace {

using namespace mde_harmony_args;

}  // namespace

extern "C" napi_value mde_napi_handle_create(napi_env env, napi_callback_info info) {
    auto args = read_args<1>(env, info);
    if (!args.scope_ok || args.argc < 1 || !args.argv[0].is_str) return make_i64(env, 0);
    const std::string& text = args.argv[0].str;
    return make_i64(env, static_cast<int64_t>(mde_engine_handle_create_json(text.data(), text.size())));
}

extern "C" napi_value mde_napi_handle_destroy(napi_env env, napi_callback_info info) {
    auto args = read_args<1>(env, info);
    // try_destroy reports a stale / unknown handle instead of silently reporting success.
    return make_i32(env, mde_engine_handle_try_destroy(id_arg(args.argv[0])));
}

extern "C" napi_value mde_napi_handle_apply_catalog_json(napi_env env, napi_callback_info info) {
    auto args = read_args<2>(env, info);
    if (args.argc < 2 || !args.argv[1].is_str) return make_i32(env, k_invalid);
    const std::string& text = args.argv[1].str;
    return make_i32(env, mde_engine_handle_apply_catalog_json(id_arg(args.argv[0]), text.data(), text.size()));
}

extern "C" napi_value mde_napi_handle_clear_catalog(napi_env env, napi_callback_info info) {
    auto args = read_args<1>(env, info);
    return make_i32(env, mde_engine_handle_clear_catalog(id_arg(args.argv[0])));
}

extern "C" napi_value mde_napi_handle_is_ready(napi_env env, napi_callback_info info) {
    auto args = read_args<1>(env, info);
    return make_i32(env, mde_engine_handle_is_ready(id_arg(args.argv[0])) == 1 ? 1 : 0);
}

extern "C" napi_value mde_napi_handle_has_ability(napi_env env, napi_callback_info info) {
    auto args = read_args<2>(env, info);
    if (args.argc < 2 || !args.argv[1].is_str) return make_i32(env, 0);
    return make_i32(env, mde_engine_handle_has_ability(id_arg(args.argv[0]), args.argv[1].str.c_str()) == 1 ? 1 : 0);
}

extern "C" napi_value mde_napi_handle_invoke_sync(napi_env env, napi_callback_info info) {
    auto args = read_args<3>(env, info);
    uint32_t timeout_ms = 0;
    if (args.argc < 2 || !args.argv[1].is_str || !timeout_arg(args.argv[2], args.argc >= 3, &timeout_ms))
        return result_text(env, k_invalid, nullptr, 0);
    const std::string& text = args.argv[1].str;
    mde_buffer_t response{};
    const mde_status_t status =
        mde_engine_handle_invoke_sync(id_arg(args.argv[0]), text.data(), text.size(), timeout_ms, &response);
    return result_from_buffer(env, status_of(status), &response);
}

extern "C" napi_value mde_napi_handle_is_ability_callable(napi_env env, napi_callback_info info) {
    auto args = read_args<3>(env, info);
    if (args.argc < 3 || !args.argv[1].is_str || !args.argv[2].is_str) return make_i32(env, 0);
    return make_i32(env, mde_engine_handle_is_ability_callable(id_arg(args.argv[0]), args.argv[1].str.c_str(),
                                                               args.argv[2].str.c_str()) == 1
                           ? 1
                           : 0);
}

extern "C" napi_value mde_napi_handle_loaded_version(napi_env env, napi_callback_info info) {
    auto args = read_args<2>(env, info);
    if (args.argc < 2 || !args.argv[1].is_str) return result_text(env, k_invalid, nullptr, 0);
    mde_buffer_t version{};
    const mde_status_t status =
        mde_engine_handle_loaded_version(id_arg(args.argv[0]), args.argv[1].str.c_str(), &version);
    return result_from_buffer(env, status_of(status), &version);
}

extern "C" napi_value mde_napi_handle_last_fallback_code(napi_env env, napi_callback_info info) {
    auto args = read_args<1>(env, info);
    return make_i32(env, mde_engine_handle_last_fallback_code(id_arg(args.argv[0])));
}

// Phase 2D: `{status, response}` -- the human-readable reason of the last catalog commit ("" when none).
extern "C" napi_value mde_napi_handle_last_fallback_reason(napi_env env, napi_callback_info info) {
    auto args = read_args<1>(env, info);
    mde_buffer_t reason{};
    const mde_status_t status = mde_engine_handle_last_fallback_reason(id_arg(args.argv[0]), &reason);
    return result_from_buffer(env, status_of(status), &reason);
}

// Phase 2D: asks the core to refresh the catalog off the JS thread; returns the mde_status_t directly.
extern "C" napi_value mde_napi_handle_trigger_background_refresh(napi_env env, napi_callback_info info) {
    auto args = read_args<2>(env, info);
    int32_t force = 0;
    if (args.argv[1].is_i32) force = args.argv[1].i32;
    return make_i32(env, mde_engine_handle_trigger_background_refresh(id_arg(args.argv[0]), force));
}
