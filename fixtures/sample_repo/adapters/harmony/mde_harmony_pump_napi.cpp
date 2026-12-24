// Stateless NAPI for the Core Duplex Pump plus the async handle wrappers (Phase 2B). The ArkTS side
// owns the engine; the pump thread answers HOST_* / CATALOG_FETCH / ARTIFACT_LOAD requests it polls.
#include <napi/native_api.h>

#include "mde/mde_c_api.h"
#include "mde_harmony_args.hpp"

#include <cstdint>
#include <string>

namespace {

using namespace mde_harmony_args;

}  // namespace

extern "C" napi_value mde_napi_async_invoke_async(napi_env env, napi_callback_info info) {
    auto args = read_args<2>(env, info);
    if (args.argc < 2 || !args.argv[1].is_str) return result_text(env, k_invalid, nullptr, 0);
    const std::string& text = args.argv[1].str;
    mde_buffer_t call_id{};
    // No emit callback: events are published as MDE_PUMP_CALL_EVENT for the pump thread.
    const mde_status_t status =
        mde_engine_handle_invoke_async(id_arg(args.argv[0]), text.data(), text.size(), nullptr, nullptr, &call_id);
    return result_from_buffer(env, status_of(status), &call_id);
}

extern "C" napi_value mde_napi_async_cancel_call(napi_env env, napi_callback_info info) {
    auto args = read_args<2>(env, info);
    if (args.argc < 2 || !args.argv[1].is_str) return make_i32(env, k_invalid);
    return make_i32(env, mde_engine_handle_cancel_call(id_arg(args.argv[0]), args.argv[1].str.c_str()));
}

extern "C" napi_value mde_napi_async_eval_script(napi_env env, napi_callback_info info) {
    auto args = read_args<4>(env, info);
    uint32_t timeout_ms = 0;
    if (args.argc < 3 || !args.argv[1].is_str || !args.argv[2].is_str ||
        !timeout_arg(args.argv[3], args.argc >= 4, &timeout_ms))
        return result_text(env, k_invalid, nullptr, 0);
    const std::string& key = args.argv[1].str;
    const std::string& script = args.argv[2].str;
    mde_buffer_t error{};
    const mde_status_t status =
        mde_engine_handle_eval_script(id_arg(args.argv[0]), key.c_str(), script.data(), script.size(), timeout_ms, &error);
    return result_from_buffer(env, status_of(status), &error);
}

extern "C" napi_value mde_napi_async_sync_catalog(napi_env env, napi_callback_info info) {
    auto args = read_args<2>(env, info);
    uint32_t timeout_ms = 0;
    mde_sync_outcome_t outcome = MDE_SYNC_NOT_READY;
    int32_t fallback = 0;
    // Per-call fallback: captured under the same engine reference, never a racy last_fallback_code() re-read.
    const mde_status_t status = timeout_arg(args.argv[1], args.argc >= 2, &timeout_ms)
                                    ? mde_engine_handle_sync_catalog_ex(id_arg(args.argv[0]), timeout_ms, &outcome,
                                                                        &fallback)
                                    : MDE_ERR_INVALID_ARG;
    napi_value out = nullptr;
    if (napi_create_object(env, &out) != napi_ok || out == nullptr) return nullptr;
    set_i32(env, out, "status", status_of(status));
    set_i32(env, out, "outcome", static_cast<int32_t>(outcome));
    set_i32(env, out, "fallback", fallback);
    return out;
}

extern "C" napi_value mde_napi_pump_enable(napi_env env, napi_callback_info info) {
    auto args = read_args<3>(env, info);
    if (args.argc < 3) return make_i32(env, k_invalid);
    return make_i32(env, mde_engine_handle_pump_enable(id_arg(args.argv[0]), as_i32(args.argv[1]) != 0 ? 1 : 0,
                                                        as_i32(args.argv[2]) != 0 ? 1 : 0));
}

extern "C" napi_value mde_napi_pump_enable_observability(napi_env env, napi_callback_info info) {
    auto args = read_args<2>(env, info);
    if (args.argc < 2) return make_i32(env, k_invalid);
    return make_i32(env, mde_engine_handle_pump_enable_observability(id_arg(args.argv[0]),
                                                                      as_i32(args.argv[1]) != 0 ? 1 : 0));
}

extern "C" napi_value mde_napi_pump_poll(napi_env env, napi_callback_info info) {
    auto args = read_args<2>(env, info);
    mde_pump_message_kind_t kind = MDE_PUMP_NONE;
    uint64_t req_id = 0;
    mde_buffer_t payload{};
    uint32_t timeout_ms = 0;
    const bool timeout_ok = timeout_arg(args.argv[1], args.argc >= 2, &timeout_ms);
    const mde_status_t status = timeout_ok
                                    ? mde_engine_handle_pump_poll(id_arg(args.argv[0]), timeout_ms, &kind, &req_id,
                                                                  &payload)
                                    : MDE_ERR_INVALID_ARG;
    napi_value out = nullptr;
    if (napi_create_object(env, &out) != napi_ok || out == nullptr) {
        mde_buffer_free(&payload);
        return nullptr;
    }
    set_i32(env, out, "status", status_of(status));
    set_i32(env, out, "kind", kind);
    set_i64(env, out, "reqId", static_cast<int64_t>(req_id));
    if (payload.data != nullptr && payload.len > 0) {
        napi_set_named_property(env, out, "payload", make_string(env, payload.data, payload.len));
    }
    mde_buffer_free(&payload);
    return out;
}

extern "C" napi_value mde_napi_pump_reply_host(napi_env env, napi_callback_info info) {
    auto args = read_args<4>(env, info);
    if (args.argc < 4) return make_i32(env, k_invalid);
    const int32_t status = as_i32(args.argv[2]);
    const bool ok = status == MDE_OK;
    if (id_arg(args.argv[1]) == 0 || (ok && !args.argv[3].is_str)) return make_i32(env, k_invalid);
    const std::string& text = args.argv[3].str;
    return make_i32(env, mde_engine_handle_pump_reply_host(id_arg(args.argv[0]), id_arg(args.argv[1]),
                                                           static_cast<mde_status_t>(status), ok ? text.data() : nullptr,
                                                           ok ? text.size() : 0));
}

extern "C" napi_value mde_napi_pump_reply_catalog(napi_env env, napi_callback_info info) {
    auto args = read_args<5>(env, info);
    if (args.argc < 5 || !args.argv[4].is_str) return make_i32(env, k_invalid);
    const std::string& text = args.argv[4].str;
    return make_i32(env, mde_engine_handle_pump_reply_catalog(
                              id_arg(args.argv[0]), id_arg(args.argv[1]),
                              static_cast<mde_sync_outcome_t>(as_i32(args.argv[2])), as_i32(args.argv[3]), text.data(),
                              text.size()));
}

extern "C" napi_value mde_napi_pump_reply_artifact(napi_env env, napi_callback_info info) {
    auto args = read_args<4>(env, info);
    if (args.argc < 4) return make_i32(env, k_invalid);
    const int32_t status = as_i32(args.argv[2]);
    const bool ok = status == MDE_OK;
    if (ok && !args.argv[3].is_str) return make_i32(env, k_invalid);
    const std::string& text = args.argv[3].str;
    return make_i32(env, mde_engine_handle_pump_reply_artifact(id_arg(args.argv[0]), id_arg(args.argv[1]),
                                                               static_cast<mde_status_t>(status),
                                                               ok ? text.data() : nullptr, ok ? text.size() : 0));
}
