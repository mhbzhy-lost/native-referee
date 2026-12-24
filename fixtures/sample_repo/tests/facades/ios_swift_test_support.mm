// Test-only ObjC++ helper linked into the Swift facade E2E executable (Spec §2.1 verification, stage 1).
// Bridges the Swift world to the deterministic mde_replay::MockHost port so the reverse-host vectors
// (mock_host.sync_reply / async_replies / throw_exc) replay identically to the C++ adapter tests.
#include "ios_swift_test_support.h"

#include "../shims/phase2a_replay.hpp"

#include "mde/mde_c_api.h"

#include <string>
#include <unordered_map>

namespace {

// One mock host per engine handle; node-stable storage keeps the port's ctx pointer valid.
std::unordered_map<uint64_t, mde_replay::MockHost>& hosts() {
    static std::unordered_map<uint64_t, mde_replay::MockHost> table;
    return table;
}

}  // namespace

bool mde_swift_test_attach_mock_host(uint64_t handle, const char* sync_reply_json,
                                     const char* async_replies_json_array, bool throw_on_invoke) {
    mde_replay::MockHost& host = hosts()[handle];
    host.reset();
    host.sync_reply = sync_reply_json != nullptr ? std::string(sync_reply_json) : std::string();
    host.throw_on_invoke = throw_on_invoke;
    if (async_replies_json_array != nullptr) {
        mini_json::Value replies;
        std::string err;
        if (mini_json::parse(std::string(async_replies_json_array), replies, err) && replies.is_array()) {
            for (const mini_json::Value& reply : replies.as_array()) {
                if (reply.is_string()) {
                    host.async_replies.push_back(reply.as_string());
                }
            }
        }
    }
    mde_host_capability_port_t port = host.port();
    // A stale / unknown handle answers MDE_ERR_INVALID_ARG: no raw mde_engine_t* ever leaves the table.
    return mde_engine_handle_set_host_port(handle, &port) == MDE_OK;
}
