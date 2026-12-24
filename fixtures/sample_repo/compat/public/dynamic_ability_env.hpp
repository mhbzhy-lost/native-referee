//
//  dynamic_ability_env.hpp
//  compat
//
//  动态能力桥接层（JS → mega 通道）使用的 AbilityEnv 身份。三端 PlatformEngineDelegator 统一从这里取值，
//  避免各平台各自硬编码导致命名空间漂移。
//
//  本头文件只依赖前置声明，可在 macOS 上独立编译；make_dynamic_ability_env() 在调用点
//  （已包含完整 legacy_core 头文件的适配层 .cpp）实例化。
//

#ifdef __cplusplus

#pragma once

#include <memory>
#include <string>

namespace mega {
class AbilityEnv;
}  // namespace mega

namespace compat {

/// 业务线标识
inline constexpr char kDynamicAbilityBizCode[] = "MegaDynamic";

/// 命名空间：必须与 iOS 的 `mgNamespace: "legacy"` 对齐。
/// 命名空间写错（例如 "dynamic"）会让通道层在 mega 命名空间下查不到能力而返回 404。
inline constexpr char kDynamicAbilityNamespace[] = "legacy";

/// 构造动态能力桥接使用的 AbilityEnv（三端唯一入口）
template <typename Env = ::mega::AbilityEnv>
std::shared_ptr<Env> make_dynamic_ability_env() {
    return std::make_shared<Env>(kDynamicAbilityBizCode, kDynamicAbilityNamespace);
}

}  // namespace compat

#endif  // __cplusplus
