//
//  platform_injection.hpp
//  compat
//
//  Created by dev on 2026/2/3.
//

#ifdef __cplusplus

#pragma once

#include <pie/singleton.hpp>

#include <interface/i_dynamic_engine_impl.hpp>

namespace compat {

// 用于注入来自native的对象
class PlatformInjection : public pie::Singleton<PlatformInjection> {
public:
    // 获取js引擎实现
    std::shared_ptr<IDynamicEngineImpl> getEngine() const { return engine_; }
    void set_engine(const std::shared_ptr<IDynamicEngineImpl>& value) { engine_ = value; }
    
private:
    std::shared_ptr<IDynamicEngineImpl> engine_;
};

}

#endif
