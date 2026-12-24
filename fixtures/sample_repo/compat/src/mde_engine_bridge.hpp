#ifdef __cplusplus

#pragma once

#include <mde/mde_c_api.h>

#include <cstdint>
#include <memory>
#include <string>

#include <interface/i_dynamic_engine_delegator.hpp>

namespace compat {

struct EngineBridgeContext {
    std::string env = "prod";
    std::string app_id = "example";
    std::string platform =
#if defined(HOST_OS_IOS) || (defined(__APPLE__) && defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE)
        "ios";
#elif defined(HOST_OS_ANDROID) || defined(__ANDROID__)
        "android";
#elif defined(HOST_OS_OHOS)
        "ohos";
#else
        "host";
#endif
    std::string app_version = "10.70.20";
    std::string os_version = "16";
    uint32_t default_timeout_ms = 3000;
    uint32_t destroy_join_timeout_ms = 2000;
};

/// Creates a MDE engine handle configured with LegacyRuntimePort and safe defaults.
uint64_t create_compat_engine_handle(const EngineBridgeContext& ctx = EngineBridgeContext{});

/// Builds a MDE host capability port delegating to IDynamicEngineDelegator.
/// Tracks actor reverse-callback thread-local guard and synchronously captures callback-based sync_call.
void fill_delegator_host_port(std::weak_ptr<IDynamicEngineDelegator> weak_delegator,
                              mde_host_capability_port_t* out_port);

/// Returns true if the current thread is executing inside an Actor reverse host callback.
bool is_current_thread_in_actor_callback();

/// Helper to safely copy std::string into a mde_buffer_t.
mde_status_t copy_string_to_mde_buffer(const std::string& src, mde_buffer_t* out);

/// Helper to safely move a mde_buffer_t into std::string and free the buffer.
std::string take_mde_buffer(mde_buffer_t* buf);

} // namespace compat

#endif // __cplusplus
