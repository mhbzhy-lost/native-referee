//
//  bridge_result_json.hpp
//  compat
//
//  JS 桥接协议（@ali/uniapi-bridge/esm/bridge.js）的结果 JSON 工具，纯 pie::JSON、不依赖通道层的
//  ExecuteResult 定义（LegacyEngineWrapper 只需要这一层；由 ExecuteResult 出发的统一转换见
//  execute_result_json.hpp）。
//
//  syncCall(ability, api, params)            三参，读取返回值：statusCode < 99 成功并取 data，>= 100 失败
//  syncCall(ability, api, params, callback)  四参，结果经 callback 回传，返回值忽略
//  asyncCall(ability, api, params, callback) 每次回调收到信封 {statusCode, type, data, code, msg}：
//                                              2（NONE）resolve 且不派发事件，0 + type 派发事件，
//                                              >= 100 触发 onError / reject，99（FINISH）只用于释放 JS 回调
//

#ifdef __cplusplus

#pragma once

#include <functional>
#include <string>
#include <utility>

#include <pie/json.hpp>

#include <legacy_core/result/status_code.hpp>

namespace compat {

/// 通道层结果未带事件类型（type 为空）时信封里的默认 type
inline constexpr const char* kDefaultResultType = "result";

/// 回给 JS 的标准错误 JSON：{error: true, statusCode, code, msg}
inline pie::JSON make_execute_error_json(int status_code, const std::string& code, const std::string& msg) {
    return pie::JSON::object({
        {"error", true},
        {"statusCode", status_code},
        {"code", code},
        {"msg", msg},
    });
}

/// 异步调用失败信封：{statusCode >= 100, type, data: null, code, msg, error: true}
inline pie::JSON make_async_error_json(int status_code, const std::string& code, const std::string& msg) {
    pie::JSON envelope = pie::JSON::object({
        {"statusCode", status_code},
        {"type", kDefaultResultType},
        {"data", nullptr},
        {"code", code},
        {"msg", msg},
    });
    envelope["error"] = true;
    return envelope;
}

/// 异步调用收尾信封 {statusCode: 99, ...}：引擎据 is_finish_envelope() 释放挂起的 JS 回调
inline pie::JSON make_async_finish_json() {
    return pie::JSON::object({
        {"statusCode", static_cast<int>(::mega::MegaStatusCode::FINISH)},
        {"type", kDefaultResultType},
        {"data", nullptr},
        {"code", ""},
        {"msg", ""},
    });
}

/// asyncCall 回传的 JSON 是否为 FINISH(99) 收尾信封：只看信封层 statusCode，且不得携带业务 data
/// （业务数据自身带 statusCode 字段的结果绝不能被误判为收尾，否则回调被提前释放、结果丢失）
inline bool is_finish_envelope(const pie::JSON& envelope) {
    if (!envelope.is_object()) {
        return false;
    }
    const auto status_code = envelope.find("statusCode");
    if (status_code == envelope.end() || !status_code->is_number_integer() ||
        status_code->template get<int>() != static_cast<int>(::mega::MegaStatusCode::FINISH)) {
        return false;
    }
    const auto data = envelope.find("data");
    return data == envelope.end() || data->is_null();
}

/// async_call 未能进入通道层（adapter 不可用、调用抛异常等）时的统一收尾：
/// 先回错误信封，紧接着补一条 FINISH(99)，让 JS 侧据此释放挂起的 asyncCall 回调（零泄漏）。
/// 只回错误不回 FINISH 会让 legacy_engine_wrapper 永久持有该 JS 回调。
inline void emit_async_call_failure(int status_code,
                                    const std::string& code,
                                    const std::string& msg,
                                    const std::function<void(pie::JSON)>& callback) {
    if (!callback) {
        return;
    }
    callback(make_async_error_json(status_code, code, msg));
    callback(make_async_finish_json());
}

/// 通道层适配器（AbilityAdapter）已释放、delegator 无法进入通道层时的同步错误信封
inline pie::JSON make_engine_adapter_unavailable_error() {
    return make_execute_error_json(static_cast<int>(::mega::MegaStatusCode::ADAPTER_NOT_FOUND),
                                   "ENGINE_ADAPTER_UNAVAILABLE",
                                   "dynamic ability adapter is unavailable");
}

/// 通道层调用（delegator / 平台桥接）抛出 C++ 异常时的同步错误信封。
/// 异常绝不能穿透 QuickJS 的 C 栈帧（未定义行为），也不能让调用方悬挂。
inline pie::JSON make_engine_delegator_threw_error() {
    return make_execute_error_json(static_cast<int>(::mega::MegaStatusCode::MEGA_EXP),
                                   "ENGINE_DELEGATOR_THREW",
                                   "dynamic engine delegator threw an exception");
}

/// 在异常守卫下执行一次同步通道调用：call 抛出的任何 C++ 异常都转成 MEGA_EXP 错误信封
/// （返回值即回给 JS / 回调的结果 JSON）。
template <typename Call>
pie::JSON sync_channel_call_guarded(Call&& call) {
    try {
        return std::forward<Call>(call)();
    } catch (...) {
        return make_engine_delegator_threw_error();
    }
}

/// 在异常守卫下执行一次异步通道调用：call 抛异常时按 emit_async_call_failure 收尾
/// （错误信封 + FINISH(99)），让已登记的 JS 回调得到释放。
template <typename Call>
void async_channel_call_guarded(const std::function<void(pie::JSON)>& callback, Call&& call) {
    try {
        std::forward<Call>(call)();
    } catch (...) {
        emit_async_call_failure(static_cast<int>(::mega::MegaStatusCode::MEGA_EXP), "ENGINE_DELEGATOR_THREW",
                                "dynamic engine delegator threw an exception", callback);
    }
}

namespace detail {

/// 同步调用失败且通道层未给出消息时的兜底文案
inline std::string sync_reject_message(int status_code, const std::string& msg) {
    if (!msg.empty()) {
        return msg;
    }
    const auto status = static_cast<::mega::MegaStatusCode>(status_code);
    switch (status) {
        case ::mega::MegaStatusCode::NONE:
            return "sync call returned NONE without a result payload";
        case ::mega::MegaStatusCode::FINISH:
            return "sync call finished without a result payload";
        default:
            return "sync call failed";
    }
}

/// NONE(2) / FINISH(99)：同步调用没有业务载荷，但 isSuccess() 为真且 statusCode < 99
inline bool is_sync_no_payload(::mega::MegaStatusCode status) {
    return status == ::mega::MegaStatusCode::NONE || status == ::mega::MegaStatusCode::FINISH;
}

}  // namespace detail

/// 把 delegator 回传的同步结果归一成桥接协议格式（三端一致）。
/// Android/OHOS 的 delegator 已经经 execute_result_to_json() 转换，这里是无感的幂等处理；
/// iOS 的 delegator 直接透传宿主的 toFormattedData 信封，NONE(2)/FINISH(99) 会原样带着
/// statusCode < 99 到达 JS —— bridge.js 会把它误判成成功。这里统一映射为
/// {error: true, statusCode: 499, originStatusCode, code, msg}；携带业务 data 的结果不动。
inline pie::JSON normalize_sync_bridge_result(pie::JSON reply) {
    if (!reply.is_object()) {
        return reply;
    }
    const auto status_code = reply.find("statusCode");
    if (status_code == reply.end() || !status_code->is_number_integer()) {
        return reply;
    }
    const int origin = status_code->template get<int>();
    if (!detail::is_sync_no_payload(static_cast<::mega::MegaStatusCode>(origin))) {
        return reply;
    }
    const auto data = reply.find("data");
    if (data != reply.end() && !data->is_null()) {
        return reply;
    }
    std::string code;
    std::string msg;
    if (const auto it = reply.find("code"); it != reply.end() && it->is_string()) {
        code = it->template get<std::string>();
    }
    if (const auto it = reply.find("msg"); it != reply.end() && it->is_string()) {
        msg = it->template get<std::string>();
    }
    pie::JSON error = make_execute_error_json(
        static_cast<int>(::mega::MegaStatusCode::BIZ_EXP), code,
        detail::sync_reject_message(static_cast<int>(::mega::MegaStatusCode::BIZ_EXP), msg));
    error["originStatusCode"] = origin;
    return error;
}

}  // namespace compat

#endif  // __cplusplus
