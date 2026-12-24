#ifdef __cplusplus

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <utility>

#include <legacy_core/inject/i_dynamic_ability_registry.hpp>
#include <interface/i_dynamic_engine_delegator.hpp>

namespace compat {

using AbilityEntryProps = mega::DynamicAbilityCall;
using AbilityEvent = mega::DynamicAbilityEvent;
using AbilityEvents = mega::DynamicAbilityEvents;
using AbilityErrorCallback = mega::DynamicAbilityErrorCallback;
using ResultCallback = mega::DynamicAbilityResultCallback;
/// 命名事件回调（如 onProgress）：event_name 即 JS 侧 events 的键
using AbilityGenericEventCallback = mega::DynamicAbilityGenericEventCallback;

/// 动态引擎实现的双核抽象：Legacy（QuickJS）与后续的 Native JS Engine 均实现本接口，
/// DynamicAbilityManager 只依赖本接口，不感知具体引擎类。
class IDynamicEngineImpl : public mega::IDynamicAbilityDispatcher {
public:
    ~IDynamicEngineImpl() override = default;

    virtual void set_delegator(std::shared_ptr<IDynamicEngineDelegator> delegator) = 0;
    virtual const IDynamicEngineDelegator* get_delegator() const = 0;
    virtual void ability_call(AbilityEntryProps props) = 0;

    void dispatch(mega::DynamicAbilityCall call) override {
        ability_call(std::move(call));
    }

    // ---- JS 引擎生命周期（双核均须实现）----

    /// 在引擎的 JS 执行上下文中同步执行 task（已在该上下文则内联执行，绝不自死锁）。
    /// 返回 false 表示引擎不可用（JS 队列已停止 / 上下文已释放），task 未执行。
    /// 管理器用它把「引擎变更 + 自身状态标记」做成原子单元，并保证内部锁绝不跨本调用持有等待该上下文。
    virtual bool run_on_js_thread(std::function<void()> task) = 0;

    /// 在当前上下文评估一段 JS（如能力包）；filename 用于异常堆栈定位。
    /// 引擎不可用或 JS 执行抛错时返回 false。
    virtual bool evaluate_js(const std::string& js_content, const std::string& filename = "eval.js") = 0;

    /// 以 js_content 整包重载引擎上下文（底座首次加载 / 底座热更新）：旧上下文的模块表随重载清空。
    /// 引擎不可用或 JS 执行抛错时返回 false。
    virtual bool reload_with_js_content(const std::string& js_content) = 0;

    /// 从引擎的模块表中驱逐单个能力模块（权威 NO_DELIVERY / 下线）；底座未加载时安全判空。
    /// 引擎不可用或 JS 执行抛错时返回 false。
    virtual bool evict_ability_module(const std::string& ability_name) = 0;
};

}  // namespace compat

#endif  // __cplusplus
