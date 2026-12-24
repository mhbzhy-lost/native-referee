#ifndef MDE_JSC_RUNTIME_H
#define MDE_JSC_RUNTIME_H

#include "mde/mde_c_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Creates a real Apple JavaScriptCore-backed mde_js_runtime_port_t.
 * - All JSC operations execute serially on the engine's Actor thread.
 * - set_deadline is NULL because public JavaScriptCore exposes no execution-interrupt API;
 *   callers should configure destroy_join_timeout_ms > 0 (recommended: 2000 on mobile).
 * - drain_microtasks is a documented no-op: JSC drains microtasks before returning from
 *   outermost API calls, settling Promises through .then callbacks bridged to emit().
 */
mde_status_t mde_make_jsc_runtime_port(mde_js_runtime_port_t* out_port);

#ifdef __cplusplus
}
#endif

#endif /* MDE_JSC_RUNTIME_H */
