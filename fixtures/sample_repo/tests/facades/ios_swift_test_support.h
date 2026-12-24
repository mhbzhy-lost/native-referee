// Test-only C bridge for the Swift facade E2E executable (tests/facades/ios_swift_facade_main.swift).
// It attaches the deterministic mock host port to a live core engine handle and exposes the allocator
// counters; swiftc sees it through `-Xcc -include` while the public bridging header stays
// platforms/ios/include/MdeDynamicEngine.h.
#ifndef MDE_IOS_SWIFT_TEST_SUPPORT_H
#define MDE_IOS_SWIFT_TEST_SUPPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Attaches a mock mde_host_capability_port_t (same semantics as mde_replay::MockHost) to the engine behind
 * `handle`. `async_replies_json_array` is a JSON array of reply envelope strings. Returns false when the
 * handle is unknown (0 or already destroyed). The mock lives until the process exits.
 */
bool mde_swift_test_attach_mock_host(uint64_t handle, const char* sync_reply_json,
                                     const char* async_replies_json_array, bool throw_on_invoke);

/* core/src allocator counters (built with MDE_TEST_ALLOC_COUNTERS=1). */
size_t mde_test_live_engines(void);
size_t mde_test_live_buffers(void);

#ifdef __cplusplus
}
#endif

#endif /* MDE_IOS_SWIFT_TEST_SUPPORT_H */
