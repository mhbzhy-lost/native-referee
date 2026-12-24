//
//  execute_result_json.hpp
//  compat
//
//  通道层 ExecuteResult → JSON 的统一转换（引擎核心层职责，三端适配层必须复用，不得各自实现）。
//  纯头文件模板实现：只要求结果类型提供 isSuccess() / getStatusCode() / getType() /
//  data.getAnyMapData() / code / msg，因而既能以 mega::ExecuteResult 实例化，也能用同构的
//  FakeResult 在 macOS 上实跑单测。
//
//  与 @ali/uniapi-bridge/esm/bridge.js 的桥接协议对齐（信封工具与状态码语义见 bridge_result_json.hpp）：
//    - 三参 syncCall(ability, api, params) 读取返回值：statusCode < 99 视为成功并取 data，
//      statusCode >= 100 触发失败；
//    - 四参 asyncCall(ability, api, params, callback) 每次回调都收到信封
//      {statusCode, type, data, code, msg}：statusCode 2（NONE）resolve Promise 且不派发事件，
//      0 + type 派发事件，>= 100 触发 onError / reject，99（FINISH）只用于释放 JS 回调。
//

#ifdef __cplusplus

#pragma once

#include <string>

#include <pie/json.hpp>

#include <legacy_core/result/execute_result.hpp>
#include <legacy_core/result/status_code.hpp>

#include <bridge_result_json.hpp>

namespace compat {

namespace detail {

template <typename Result>
std::string result_type(const Result& result) {
    return result.getType().empty() ? std::string(kDefaultResultType) : result.getType();
}

template <typename Result>
bool is_sync_no_payload(const Result& result) {
    return is_sync_no_payload(result.getStatusCode());
}

}  // namespace detail

/// 同步调用是否存在应返回给 JS 的业务载荷：成功且非 NONE(2)。
/// NONE(2) 表示能力同步返回 null（异步能力被同步调用等），isSuccess() 对其为真，
/// 误判会把 NONE 当成功返回空 JSON，让 @ali/uniapi-bridge 以空结果 resolve。
template <typename Result>
bool sync_result_has_payload(const Result& result) {
    return result.isSuccess() && result.getStatusCode() != ::mega::MegaStatusCode::NONE;
}

/// 同步调用结果 → 回给 JS 的 JSON（@ali/uniapi-bridge 三参 syncCall 的返回值）：
///   - 有业务载荷：{statusCode, type, data: result.data.getAnyMapData()}（非空 code / msg 一并带上）；
///   - 同步无载荷（NONE(2) / FINISH(99)）：{error: true, statusCode: 499, originStatusCode, code, msg}
///     —— 原始 statusCode < 99 直接透传会被 bridge.js 误判为成功；
///   - 失败：{error: true, statusCode, code, msg}。
template <typename Result>
pie::JSON execute_result_to_json(const Result& result) {
    const auto status = result.getStatusCode();
    const int status_code = static_cast<int>(status);
    if (sync_result_has_payload(result)) {
        pie::JSON envelope = pie::JSON::object({
            {"statusCode", status_code},
            {"type", detail::result_type(result)},
            {"data", result.data.getAnyMapData()},
        });
        if (!result.code.empty()) {
            envelope["code"] = result.code;
        }
        if (!result.msg.empty()) {
            envelope["msg"] = result.msg;
        }
        return envelope;
    }
    pie::JSON error =
        make_execute_error_json(status_code, result.code, detail::sync_reject_message(status_code, result.msg));
    if (detail::is_sync_no_payload(result)) {
        error["statusCode"] = static_cast<int>(::mega::MegaStatusCode::BIZ_EXP);
        error["originStatusCode"] = status_code;
    }
    return error;
}

/// 异步调用每次回传 → 交给 JS 的信封，始终输出 {statusCode, type, data, code, msg}：
///   - SUCCESS(0) / EXECUTING(1)：statusCode 原样保留，type 为事件名，data 为业务载荷；
///   - NONE(2)：statusCode 保留 2，data 为 null（bridge.js 据 2 resolve 且不派发事件）；
///   - FINISH(99)：statusCode 保留 99，data 为 null（引擎据此释放 JS 回调，bridge.js 忽略）；
///   - 失败（>= 100）：额外带 error: true，statusCode / code / msg 原样保留供 onError / reject。
template <typename Result>
pie::JSON execute_result_to_async_json(const Result& result) {
    const auto status = result.getStatusCode();
    pie::JSON envelope = pie::JSON::object({
        {"statusCode", static_cast<int>(status)},
        {"type", detail::result_type(result)},
        {"data", nullptr},
        {"code", result.code},
        {"msg", result.msg},
    });
    if (!result.isSuccess()) {
        envelope["error"] = true;
    } else if (status != ::mega::MegaStatusCode::NONE) {
        envelope["data"] = result.data.getAnyMapData();
    }
    return envelope;
}

}  // namespace compat

#endif  // __cplusplus
