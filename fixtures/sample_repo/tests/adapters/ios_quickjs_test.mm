// Phase 2B Task 4: replays the 12 QuickJS vectors through the stateless iOS handle + pump FFI
// (adapters/ios/mde_ios_handle_ffi.mm, mde_ios_pump_ffi.mm) and covers the catalog channel + cancel.
#import <Foundation/Foundation.h>

#include <cstdint>
#include <string>

#include "../shims/phase2b_ffi_replay.hpp"
#include "../../adapters/ios/mde_ios_handle_ffi.h"

namespace {

using mde_pump_ffi::Message;

NSString* to_ns(const std::string& text) {
    return [[NSString alloc] initWithBytes:text.data() length:text.size() encoding:NSUTF8StringEncoding];
}

std::string to_utf8(NSString* text) { return text == nil ? std::string() : std::string(text.UTF8String); }

// ARC owns every NSString: +1 inputs are released at scope end, +0 adapter results ride the pool.
struct Transport {
    bool create(const std::string& config, uint64_t& out) {
        out = mde_ios_handle_create(to_ns(config));
        return out != 0;
    }
    int32_t apply(uint64_t h, const std::string& catalog) { return mde_ios_handle_apply_catalog_json(h, to_ns(catalog)); }
    int32_t clear(uint64_t h) { return mde_ios_handle_clear_catalog(h); }
    int32_t is_ready(uint64_t h) { return mde_ios_handle_is_ready(h); }
    int32_t has_ability(uint64_t h, const std::string& ability) { return mde_ios_handle_has_ability(h, to_ns(ability)); }
    int32_t is_ability_callable(uint64_t h, const std::string& ability, const std::string& api) {
        return mde_ios_handle_is_ability_callable(h, to_ns(ability), to_ns(api));
    }
    int32_t last_fallback_code(uint64_t h) { return mde_ios_handle_last_fallback_code(h); }
    int32_t loaded_version(uint64_t h, const std::string& ability, std::string* out) {
        NSString* version = nil;
        const int32_t status = mde_ios_handle_loaded_version(h, to_ns(ability), &version);
        *out = to_utf8(version);
        return status;
    }
    int32_t eval_script(uint64_t h, const std::string& key, const std::string& source, uint32_t timeout, std::string* out) {
        int32_t status = MDE_ERR_INVALID_ARG;
        NSString* error = mde_ios_handle_eval_script(h, to_ns(key), to_ns(source), timeout, &status);
        *out = to_utf8(error);
        return status;
    }
    int32_t invoke_sync(uint64_t h, const std::string& request, uint32_t timeout, std::string* out) {
        int32_t status = MDE_ERR_INVALID_ARG;
        NSString* response = mde_ios_handle_invoke_sync_json(h, to_ns(request), timeout, &status);
        *out = to_utf8(response);
        return status;
    }
    int32_t invoke_async(uint64_t h, const std::string& request, std::string* out) {
        int32_t status = MDE_ERR_INVALID_ARG;
        NSString* call_id = mde_ios_handle_invoke_async(h, to_ns(request), &status);
        *out = to_utf8(call_id);
        return status;
    }
    int32_t cancel_call(uint64_t h, const std::string& call_id) { return mde_ios_handle_cancel_call(h, to_ns(call_id)); }
    int32_t sync_catalog(uint64_t h, uint32_t timeout, int32_t* outcome, int32_t* fallback) {
        return mde_ios_handle_sync_catalog(h, timeout, outcome, fallback);
    }
    int32_t pump_enable(uint64_t h, bool host, bool catalog) {
        return mde_ios_pump_enable(h, host ? YES : NO, catalog ? YES : NO);
    }
    Message pump_poll(uint64_t h, uint32_t timeout) {
        Message m;
        int32_t status = MDE_ERR_INVALID_ARG;
        int32_t kind = MDE_PUMP_NONE;
        uint64_t req_id = 0;
        NSString* payload = mde_ios_pump_poll_json(h, timeout, &status, &kind, &req_id);
        m.status = status;
        m.kind = kind;
        m.req_id = req_id;
        m.payload = to_utf8(payload);
        return m;
    }
    int32_t pump_reply_host(uint64_t h, uint64_t req_id, int32_t status, const std::string& envelope) {
        return mde_ios_pump_reply_host(h, req_id, status, to_ns(envelope));
    }
    int32_t pump_reply_catalog(uint64_t h, uint64_t req_id, int32_t outcome, int32_t fallback, const std::string& json) {
        return mde_ios_pump_reply_catalog(h, req_id, outcome, fallback, to_ns(json));
    }
    int32_t pump_reply_artifact(uint64_t h, uint64_t req_id, int32_t status, const std::string& script) {
        return mde_ios_pump_reply_artifact(h, req_id, status, to_ns(script));
    }
    int32_t destroy(uint64_t h) { return mde_ios_handle_destroy(h); }
};

}  // namespace

int main(int, char** argv) {
    (void)argv;
    MDE_SET_VECTOR_FILE("spec/vectors/phase2b_quickjs_vectors.json");
    const std::string vectors_path = "spec/vectors/phase2b_quickjs_vectors.json";
    @autoreleasepool {
        Transport t;
        mde_pump_ffi::replay_file<Transport, uint64_t>(vectors_path, t);
        mde_pump_ffi::check_extras<Transport, uint64_t>(vectors_path, t, t);
        mde_pump_ffi::check_destroy_reports_stale<Transport, uint64_t>(vectors_path, t);
    }
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
