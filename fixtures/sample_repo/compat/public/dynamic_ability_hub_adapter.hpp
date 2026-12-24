//
//  dynamic_ability_hub_adapter.hpp
//  MegaDynamicAbilitiesEngine
//
//  Created by dev on 2026/1/22.
//

#ifdef __cplusplus

#pragma once

#include <string>
#include <optional>
#include <memory>

#include <pie/json.hpp>
#include <legacy_core/legacy_core.h>
#include <legacy_core/hub/ability_adapter.hpp>
#include <interface/i_dynamic_engine_impl.hpp>

#include <protocols.hpp>
#include <interface/i_dynamic_engine_delegator.hpp>
#include <serial_queue.hpp>

using json = pie::JSON;

namespace compat {

class LegacyEngineWrapper;

class DynamicAbilityEngineDelegator : public IDynamicEngineDelegator {
public:
    explicit DynamicAbilityEngineDelegator(
        std::shared_ptr<mega::AbilityAdapter> adapter,
        std::shared_ptr<SerialQueue> js_queue)
        : adapter_(adapter), js_queue_(js_queue) {}

    void sync_call(std::string ability,
                   std::string api,
                   json params,
                   std::function<void(json)> callback) const override;

    void async_call(std::string ability,
                    std::string api,
                    json params,
                    std::function<void(json)> callback) const override;

private:
    std::shared_ptr<mega::AbilityAdapter> adapter_;
    std::shared_ptr<SerialQueue> js_queue_;
};

class DynamicAbilityHubAdapter {
public:
    DynamicAbilityHubAdapter(std::shared_ptr<mega::AbilityAdapter> mega_adapter,
                              std::shared_ptr<IDynamicEngineImpl> impl = nullptr);
    ~DynamicAbilityHubAdapter();

    void async_call(std::string ability,
                    std::string api,
                    json params,
                    AbilityEvents events,
                    std::optional<AbilityErrorCallback> on_error,
                    std::optional<ResultCallback> on_result,
                    std::optional<AbilityGenericEventCallback> on_event = std::nullopt,
                    std::string uuid = {});

private:
    std::shared_ptr<IDynamicEngineImpl> impl_;
    /// 默认构造的通道层 delegator：引擎只持有它的 weak_ptr，必须由本类持久持有，
    /// 否则出构造作用域即析构，引擎侧 weak_delegator_ 悬空、所有桥接调用落空
    std::shared_ptr<IDynamicEngineDelegator> delegator_;
    std::shared_ptr<mega::AbilityAdapter> mega_adapter_;
    std::shared_ptr<SerialQueue> js_queue_;
};

}

#endif
