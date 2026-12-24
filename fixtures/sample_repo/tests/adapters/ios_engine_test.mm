// Phase 2A Task 5: iOS ObjC++ engine glue. Replays the 12 frozen engine vectors through
// mde_ios_handle_* twice (NSString path and NSDictionary path) and pins Review Focus #5.
// Phase 2C0: everything goes through uint64 handles; no raw mde_engine_t* exists on this side.
#import <Foundation/Foundation.h>

#include "../shims/phase2a_ffi_replay.hpp"

#include <cstdint>
#include <string>

#include "../../adapters/ios/mde_ios_handle_ffi.h"

namespace {

NSString* to_ns(const std::string& utf8) {
    return [[NSString alloc] initWithBytes:utf8.data() length:utf8.size() encoding:NSUTF8StringEncoding];
}

std::string to_utf8(NSString* s) {
    if (s == nil) return std::string();
    NSData* data = [s dataUsingEncoding:NSUTF8StringEncoding];
    return (data != nil) ? std::string(static_cast<const char*>(data.bytes), data.length) : std::string();
}

NSDictionary* to_dict(const std::string& utf8) {
    NSData* data = [to_ns(utf8) dataUsingEncoding:NSUTF8StringEncoding];
    id obj = (data != nil) ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
    return [obj isKindOfClass:[NSDictionary class]] ? obj : nil;
}

std::string to_json(NSDictionary* dict) {
    if (dict == nil) return std::string();
    NSData* data = [NSJSONSerialization dataWithJSONObject:dict options:0 error:nil];
    return (data != nil) ? std::string(static_cast<const char*>(data.bytes), data.length) : std::string();
}

// NSString request path.
struct Transport {
    bool create(const std::string& config_json, uint64_t& h) {
        h = mde_ios_handle_create_dict(to_dict(config_json));
        return h != 0;
    }
    int32_t set_host_port(uint64_t h, const mde_host_capability_port_t* port) {
        return mde_engine_handle_set_host_port(h, port);
    }
    int32_t apply(uint64_t h, const std::string& catalog) {
        return mde_ios_handle_apply_catalog_json(h, to_ns(catalog));
    }
    int32_t clear(uint64_t h) { return mde_ios_handle_clear_catalog(h); }
    int32_t is_ready(uint64_t h) { return mde_ios_handle_is_ready(h); }
    int32_t has_ability(uint64_t h, const std::string& ability) {
        return mde_ios_handle_has_ability(h, to_ns(ability));
    }
    int32_t invoke(uint64_t h, const std::string& request, uint32_t timeout, std::string* out) {
        int32_t st = -1;
        NSString* resp = mde_ios_handle_invoke_sync_json(h, to_ns(request), timeout, &st);
        MDE_CHECK(resp != nil);
        if (resp != nil) *out = to_utf8(resp);
        return st;
    }
    void destroy(uint64_t h) { mde_ios_handle_destroy(h); }
};

// NSDictionary request path: the reply is normalized to NSDictionary* and re-serialized for the oracle.
struct DictTransport : Transport {
    int32_t invoke(uint64_t h, const std::string& request, uint32_t timeout, std::string* out) {
        int32_t st = -1;
        NSDictionary* resp = mde_ios_handle_invoke_sync_dict(h, to_dict(request), timeout, &st);
        MDE_CHECK(resp != nil);
        if (resp != nil) *out = to_json(resp);
        return st;
    }
};

} // namespace

int main(int, char** argv) {
    (void)argv;
    MDE_SET_VECTOR_FILE("spec/vectors/phase2a_engine_vectors.json");
    @autoreleasepool {
        const int32_t k_invalid = static_cast<int32_t>(MDE_ERR_INVALID_ARG);
        int32_t st = 0;

        // Review Focus #5: non-serializable NSDictionary → nil + MALFORMED_JSON, zero NSException.
        const uint64_t engine = mde_ios_handle_create_dict(
            @{@"env": @"prod", @"app_id": @"app.mde", @"platform": @"ios", @"default_timeout_ms": @200});
        MDE_CHECK(engine != 0);
        MDE_CHECK(mde_ios_handle_create_dict(nil) == 0);
        MDE_CHECK(mde_ios_handle_create_dict(@{@"bad": [NSObject new]}) == 0);
        // Phase 2C-1 snake_case config keys flow through initWithConfig: without the shim.
        const uint64_t tuned = mde_ios_handle_create_dict(@{
            @"env": @"prod", @"app_id": @"app.mde", @"platform": @"ios", @"default_timeout_ms": @200,
            @"compat_bundle_shim": @NO, @"verify_artifact_md5": @YES, @"max_concurrent_downloads": @2,
            @"artifact_download_timeout_ms": @1500, @"artifact_max_retries": @1,
            @"catalog_refresh_min_interval_ms": @200
        });
        MDE_CHECK(tuned != 0);
        MDE_CHECK(mde_ios_handle_destroy(tuned) == 0);
        NSDictionary* bad = nil;
        NSUInteger exceptions = 0;
        @try {
            bad = mde_ios_handle_invoke_sync_dict(engine, @{@"bad": [NSObject new]}, 200, &st);
        } @catch (NSException* exception) {
            (void)exception;
            ++exceptions;
        }
        MDE_CHECK(exceptions == 0);
        MDE_CHECK(bad == nil);
        MDE_CHECK(st == MDE_ERR_MALFORMED_JSON);

        // Scalar / array / nil payloads normalize to NSDictionary*.
        NSDictionary* array_wrapped = mde_ios_normalize_result(@[@1, @2]);
        MDE_CHECK([array_wrapped isKindOfClass:[NSDictionary class]] && [array_wrapped[@"value"] count] == 2 &&
                  array_wrapped[@"result"] == nil);
        NSDictionary* scalar_wrapped = mde_ios_normalize_result(@"scalar");
        MDE_CHECK([scalar_wrapped isKindOfClass:[NSDictionary class]] && [scalar_wrapped[@"value"] isEqual:@"scalar"]);
        MDE_CHECK([mde_ios_normalize_result(nil) count] == 0); /* Spec §2.3: nil / NSNull -> @{} */
        MDE_CHECK([mde_ios_normalize_result([NSNull null]) count] == 0);
        MDE_CHECK([mde_ios_normalize_result(@{@"a": @1}) isEqual:(@{@"a": @1})]);

        // Stale / unknown handle (0) and nil input guards.
        MDE_CHECK(mde_ios_handle_is_ready(0) == 0);
        MDE_CHECK(mde_ios_handle_has_ability(0, @"demo") == 0);
        MDE_CHECK(mde_ios_handle_apply_catalog_json(0, @"{}") == k_invalid);
        MDE_CHECK(mde_ios_handle_apply_catalog_json(engine, nil) == k_invalid);
        MDE_CHECK(mde_ios_handle_clear_catalog(0) == k_invalid);
        MDE_CHECK(mde_ios_handle_invoke_sync_json(0, @"{}", 0, &st) == nil && st == k_invalid);
        MDE_CHECK(mde_ios_handle_invoke_sync_json(engine, nil, 0, &st) == nil && st == k_invalid);
        MDE_CHECK(mde_ios_handle_invoke_sync_dict(0, @{@"a": @1}, 0, &st) == nil && st == k_invalid);
        MDE_CHECK(mde_ios_handle_invoke_sync_dict(engine, nil, 0, &st) == nil && st == k_invalid);
        // Phase 2C-1 parity: reason + background refresh through the handle only.
        MDE_CHECK(mde_ios_handle_last_fallback_reason(0, &st) == nil && st == k_invalid);
        MDE_CHECK(mde_ios_handle_last_fallback_reason(engine, nullptr) == nil);
        MDE_CHECK(mde_ios_handle_trigger_background_refresh(0, NO) == k_invalid);
        st = -1;
        NSString* reason = mde_ios_handle_last_fallback_reason(engine, &st);
        MDE_CHECK(st == 0 && [reason isKindOfClass:[NSString class]] && reason.length == 0u);
        MDE_CHECK(mde_ios_handle_trigger_background_refresh(engine, YES) == MDE_ERR_NOT_READY); /* no provider */
        MDE_CHECK(mde_ios_handle_destroy(0) == k_invalid); /* stale / unknown handle */
        MDE_CHECK(mde_ios_handle_destroy(engine) == 0);
        MDE_CHECK(mde_test_live_engines() == 0u);

        const std::string vectors_path = "spec/vectors/phase2a_engine_vectors.json";
        mini_json::Value vectors;
        MDE_CHECK(mde_replay::parse_json(mde_replay::read_file_all(vectors_path), vectors) && vectors.is_array());
        if (vectors.is_array()) {
            // Review Focus #5: raw 4-byte UTF-8 emoji survives NSString → UTF-8 → engine → NSString.
            const std::string catalog = vectors.as_array()[0].find("setup_catalogs")->as_array()[0].as_string();
            Transport t;
            uint64_t emoji_engine = 0;
            MDE_CHECK(t.create(mini_json::dump(*vectors.as_array()[0].find("config")), emoji_engine));
            MDE_CHECK(t.apply(emoji_engine, catalog) == 0);
            std::string response;
            MDE_CHECK(t.invoke(emoji_engine,
                               "{\"call_id\":\"emoji\",\"ability\":\"demo\",\"api\":\"echo\",\"params\":{\"text\":\"hello 🚀 引擎\"}}",
                               200, &response) == 0);
            mini_json::Value envelope;
            MDE_CHECK(mde_replay::parse_json(response, envelope));
            const mini_json::Value expected = mde_replay::parse_json("{\"echo\":{\"text\":\"hello 🚀 引擎\"}}");
            MDE_CHECK(envelope.find("data") != nullptr && mde_replay::json_equal(*envelope.find("data"), expected));
            t.destroy(emoji_engine);
            MDE_CHECK(mde_test_live_engines() == 0u);
        }

        Transport json_transport;
        mde_ffi::replay_file<Transport, uint64_t>(vectors_path, json_transport);
        DictTransport dict_transport;
        mde_ffi::replay_file<DictTransport, uint64_t>(vectors_path, dict_transport, /*record=*/false);

        // Phase 3A: observability pump toggle on stale and live handle.
        MDE_CHECK(mde_ios_pump_enable_observability(999999, YES) == MDE_ERR_INVALID_ARG);
        uint64_t obs_engine = 0;
        Transport obs_t;
        MDE_CHECK(obs_t.create(mini_json::dump(*vectors.as_array()[0].find("config")), obs_engine));
        MDE_CHECK(mde_ios_pump_enable_observability(obs_engine, YES) == MDE_OK);
        MDE_CHECK(mde_ios_pump_enable_observability(obs_engine, NO) == MDE_OK);
        obs_t.destroy(obs_engine);
        MDE_CHECK(mde_ios_pump_enable_observability(obs_engine, YES) == MDE_ERR_INVALID_ARG);
        MDE_CHECK(mde_test_live_engines() == 0u);
        MDE_CHECK(mde_test_live_buffers() == 0u);
    }
    MDE_PRINT_STATS();
    return MDE_TEST_EXIT_CODE();
}
