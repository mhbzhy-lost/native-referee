#pragma once

#include <legacy_core/result/execute_result.hpp>
#include <pie/json.hpp>

#include <functional>
#include <memory>
#include <string>

namespace mega {

class AbilityContext {};

class AbilityData {
public:
    explicit AbilityData(pie::JSON p = pie::JSON::object()) : payload(std::move(p)) {}
    pie::JSON payload;
};

using AbilityCallbackFunction = std::function<void(ExecuteResult&&)>;

class AbilityCallback {
public:
    explicit AbilityCallback(AbilityCallbackFunction f) : fn_(std::move(f)) {}
    void operator()(ExecuteResult&& r) {
        if (fn_) fn_(std::move(r));
    }

private:
    AbilityCallbackFunction fn_;
};

class AbilityAdapter {
public:
    virtual ~AbilityAdapter() = default;
    virtual ExecuteResult syncCall(const std::string& ability, const std::string& api,
                                   std::shared_ptr<AbilityContext> ctx,
                                   std::shared_ptr<AbilityData> data) = 0;
    virtual void asyncCall(const std::string& ability, const std::string& api,
                           std::shared_ptr<AbilityContext> ctx,
                           std::shared_ptr<AbilityData> data,
                           std::shared_ptr<AbilityCallback> cb) = 0;
};

} // namespace mega
