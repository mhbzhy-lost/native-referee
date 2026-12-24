#pragma once

#ifdef __cplusplus

#include <functional>
#include <optional>
#include <string>
#include <unordered_map>

#include <interface/i_dynamic_engine_impl.hpp>
#include <pie/json.hpp>

namespace compat {

// 统一组装 AbilityEntryProps，确保三端回调路径一致。
// 适配层只负责提供平台类型转换后的 C++ 回调，不做回调路由决策。
//
// uuid：调用方（如通道层）已为调用生成唯一 ID 时透传，引擎以它路由 JS 回传的结果与错误；
//       留空则沿用 DynamicAbilityCall 默认生成的进程级唯一 uuid。
// on_event：可选的命名事件回调，JS 侧 events 上未显式注册的事件名都会转发到这里。
inline AbilityEntryProps build_entry_props(
    std::string ability,
    std::string api,
    pie::JSON params,
    std::unordered_map<std::string, std::function<void(pie::JSON)>> events,
    std::optional<std::function<void(pie::JSON)>> on_error,
    std::optional<ResultCallback> on_result,
    std::optional<AbilityGenericEventCallback> on_event = std::nullopt,
    std::string uuid = {}) {

    AbilityEntryProps props;
    if (!uuid.empty()) {
        props.uuid = std::move(uuid);
    }
    props.ability = std::move(ability);
    props.api = std::move(api);
    props.params = std::move(params);
    props.events = std::make_shared<AbilityEvents>(std::move(events));

    if (on_error) {
        props.on_error = std::make_shared<AbilityErrorCallback>(std::move(on_error.value()));
    }
    if (on_result) {
        props.on_result = std::make_shared<ResultCallback>(std::move(on_result.value()));
    }
    if (on_event) {
        props.on_event = std::make_shared<AbilityGenericEventCallback>(std::move(on_event.value()));
    }

    return props;
}

}  // namespace compat

#endif  // __cplusplus
