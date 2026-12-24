#ifdef __cplusplus

#pragma once

#include <mde/mde_c_api.h>

#include <cstdint>
#include <stddef.h>

namespace compat {

struct LegacyRuntimeOptions {
    size_t memory_limit_bytes = 32u << 20;
    size_t max_stack_size_bytes = 512u << 10;
    size_t gc_threshold_bytes = 4u << 20;
    uint32_t max_microtasks = 4096;
};

/// Creates a mde_js_runtime_port_t backed by host Legacy/QuickJS C API.
/// Injects the legacy dual-contract JS shim on every context initialization:
///   - globalThis.__dynamicAbilityModules
///   - globalThis.AbilityEntry ({ call, onResult, onError })
///   - window.__legacy_bridge__ -> globalThis.__mdeHost
/// Never uses JS_GetModuleNamespace (absent in Legacy headers).
mde_status_t make_legacy_runtime_port(const LegacyRuntimeOptions* opts, mde_js_runtime_port_t* out_port);

/// Number of leaked GC objects observed during the last JS_FreeRuntime call (0 == clean).
uint32_t legacy_last_runtime_leaked_objects();

} // namespace compat

#endif // __cplusplus
