#pragma once

#include <pie/json.hpp>

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>

namespace mega {

using DynamicAbilityEvent = std::function<void(pie::JSON)>;
using DynamicAbilityEvents = std::unordered_map<std::string, DynamicAbilityEvent>;
using DynamicAbilityErrorCallback = std::function<void(pie::JSON)>;
using DynamicAbilityResultCallback = std::function<void(pie::JSON)>;
using DynamicAbilityGenericEventCallback = std::function<void(std::string, pie::JSON)>;

struct DynamicAbilityCall {
    std::string uuid;
    std::string ability;
    std::string api;
    pie::JSON params = pie::JSON::object();
    std::shared_ptr<DynamicAbilityEvents> events;
    std::shared_ptr<DynamicAbilityErrorCallback> on_error;
    std::shared_ptr<DynamicAbilityResultCallback> on_result;
    std::shared_ptr<DynamicAbilityGenericEventCallback> on_event;
};

class IDynamicAbilityDispatcher {
public:
    virtual ~IDynamicAbilityDispatcher() = default;
    virtual void dispatch(DynamicAbilityCall call) = 0;
};

class IDynamicAbilityRegistry {
public:
    virtual ~IDynamicAbilityRegistry() = default;
    virtual bool is_ready() const = 0;
    virtual bool has_ability(const std::string& ability_name) const = 0;
    virtual bool can_i_use(const std::string& ability_name, const std::string& api_name) const = 0;
    virtual std::shared_ptr<IDynamicAbilityDispatcher> get_dispatcher() const = 0;
    virtual bool ensure_loaded(const std::string& ability_name) = 0;
};

} // namespace mega
