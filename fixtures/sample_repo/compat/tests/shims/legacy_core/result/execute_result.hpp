#pragma once

#include <legacy_core/result/status_code.hpp>
#include <pie/json.hpp>
#include <string>

namespace mega {

struct ResultData {
    pie::JSON map = pie::JSON::object();
    const pie::JSON& getAnyMapData() const { return map; }
};

class ExecuteResult {
public:
    MegaStatusCode status = MegaStatusCode::SUCCESS;
    std::string type = "result";
    ResultData data;
    std::string code;
    std::string msg;

    bool isSuccess() const { return static_cast<int>(status) < 100; }
    MegaStatusCode getStatusCode() const { return status; }
    const std::string& getType() const { return type; }
};

} // namespace mega
