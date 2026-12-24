//
//  i_dynamic_engine_delegator.hpp
//  compat
//
//  Created by dev on 2026/2/3.
//

#ifdef __cplusplus

#pragma once

#include <string>
#include <functional>

#include <pie/json.hpp>

namespace compat {

// 代理方法，用于注入和动态能力的交互接口
class IDynamicEngineDelegator {
public:
    ~IDynamicEngineDelegator() = default;
    // 接受动态能力的同步调用
    virtual void sync_call(std::string ability,
                           std::string api,
                           pie::JSON params,
                           std::function<void (pie::JSON)> callback) const = 0;
    // 接受动态能力的异步调用
    virtual void async_call(std::string ability,
                            std::string api,
                            pie::JSON params,
                            std::function<void (pie::JSON)> callback) const = 0;
};

}

#endif
