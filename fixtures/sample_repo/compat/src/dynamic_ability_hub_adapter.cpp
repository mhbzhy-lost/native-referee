//
//  dynamic_ability_hub_adapter.cpp
//  MegaDynamicAbilitiesEngine
//
//  Created by dev on 2026/1/22.
//

#include <dynamic_ability_hub_adapter.hpp>
#include <execute_result_json.hpp>
#include <ability_entry_props_builder.hpp>
#include <bridge_result_json.hpp>
#include "../private/legacy_engine_wrapper.hpp"

using namespace compat;
using namespace std;

// MARK: - delegator
void DynamicAbilityEngineDelegator::sync_call(string ability,
                                               string api,
                                               json params,
                                               function<void(json)> callback) const {
    if (!callback) {
        return;
    }
    // 通道层适配器已释放：回标准错误信封（statusCode >= 100），bridge.js 据此 reject，调用不会悬挂
    if (!adapter_) {
        callback(make_engine_adapter_unavailable_error());
        return;
    }
    // 通道层抛出的 C++ 异常由 sync_channel_call_guarded 兜成 MEGA_EXP 错误信封：
    // 引擎正在 QuickJS 的 C 栈帧内调用这里，异常穿透是未定义行为
    callback(sync_channel_call_guarded([&] {
        auto context = make_shared<::mega::AbilityContext>();
        auto data = make_shared<::mega::AbilityData>(params);
        auto result = adapter_->syncCall(ability, api, context, data);

        // ExecuteResult → JSON 统一由核心层转换：NONE(2) 不再被误判为成功返回空 JSON
        return execute_result_to_json(result);
    }));
}

void DynamicAbilityEngineDelegator::async_call(string ability,
                                                string api,
                                                json params,
                                                function<void(json)> callback) const {
    if (!callback) {
        return;
    }
    if (!adapter_) {
        // 未能进入通道层：错误信封 + FINISH(99)，让引擎释放这条已登记的 JS 回调（零泄漏）
        emit_async_call_failure(static_cast<int>(::mega::MegaStatusCode::ADAPTER_NOT_FOUND),
                                "ENGINE_ADAPTER_UNAVAILABLE", "dynamic ability adapter is unavailable",
                                callback);
        return;
    }
    if (!js_queue_) {
        emit_async_call_failure(static_cast<int>(::mega::MegaStatusCode::MEGA_EXP),
                                "ENGINE_JS_QUEUE_UNAVAILABLE", "dynamic engine js queue is unavailable",
                                callback);
        return;
    }
    auto queue = js_queue_;

    auto ability_callback = make_shared<::mega::AbilityCallback>(
        ::mega::AbilityCallbackFunction([queue, callback](::mega::ExecuteResult&& result) {
            // 队列已停止（引擎析构中）：结果无处送达，直接丢弃；此时 JS 上下文已不再接受回调
            (void)queue->dispatch([result = std::move(result), callback]() mutable {
                // 统一信封 {statusCode, type, data, code, msg}：NONE(2) / FINISH(99) / 成功 / 失败一视同仁，
                // 不得按 isSuccess() 剥离信封（会把 NONE(2) 变成空对象、丢掉 statusCode 2 / 99 的语义）
                callback(execute_result_to_async_json(result));
            });
        })
    );

    // 通道层 asyncCall 在登记回调前抛异常：同样走「错误信封 + FINISH(99)」，不得把异常穿透进 QuickJS 栈帧
    async_channel_call_guarded(callback, [&] {
        auto context = make_shared<::mega::AbilityContext>();
        auto data = make_shared<::mega::AbilityData>(params);
        adapter_->asyncCall(ability, api, context, data, ability_callback);
    });
}

// MARK: - hub adapter
DynamicAbilityHubAdapter::DynamicAbilityHubAdapter(
    shared_ptr<::mega::AbilityAdapter> mega_adapter,
    shared_ptr<IDynamicEngineImpl> impl)
    : mega_adapter_(mega_adapter),
      js_queue_(make_shared<SerialQueue>("com.example.legacy.dynamic_engine.js")) {
    if (impl) {
        impl_ = std::move(impl);
    } else {
        impl_ = make_shared<LegacyEngineWrapper>();
        // 引擎默认不绑定线程：把通道层自己的 JS 队列交给它，dispatch / evaluate / 重载统一回到该队列线程
        // （与 Android/OHOS nativeInit 的接线一致），避免在调用线程上与队列线程并发操作同一 JSRuntime
        if (const auto engine = std::dynamic_pointer_cast<LegacyEngineWrapper>(impl_)) {
            engine->set_js_queue(js_queue_);
        }
        auto delegator = make_shared<DynamicAbilityEngineDelegator>(mega_adapter_, js_queue_);
        // 引擎只存 weak_ptr，delegator 必须在这里被持久持有
        delegator_ = delegator;
        impl_->set_delegator(delegator);
    }
}

DynamicAbilityHubAdapter::~DynamicAbilityHubAdapter() = default;

void DynamicAbilityHubAdapter::async_call(string ability,
                                          string api,
                                          json params,
                                          AbilityEvents events,
                                          optional<AbilityErrorCallback> on_error,
                                          optional<ResultCallback> on_result,
                                          optional<AbilityGenericEventCallback> on_event,
                                          string uuid) {
    // 回调路由统一由核心层 build_entry_props 组装：透传通道层 uuid 与命名事件回调
    auto props = build_entry_props(
        std::move(ability), std::move(api), std::move(params),
        std::move(events), std::move(on_error), std::move(on_result),
        std::move(on_event), std::move(uuid));

    auto queue = js_queue_;
    auto impl = impl_;
    // 队列已停止：调用不会执行，JS 侧回调随引擎析构一并释放
    (void)queue->dispatch([impl, props = std::move(props)]() mutable {
        impl->ability_call(std::move(props));
    });
}
