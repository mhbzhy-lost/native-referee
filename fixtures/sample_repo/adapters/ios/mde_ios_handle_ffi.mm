// Stateless iOS FFI over uint64 engine handles: the Task 1 wrappers declared in mde_ios_handle_ffi.h.
#import <Foundation/Foundation.h>

#include "mde/mde_c_api.h"
#include "mde_ios_ffi_text.hpp"

#include <cstdint>
#include <cstdlib>
#include <string>

namespace {

void set(int32_t* out, int32_t value) {
    if (out != nullptr) *out = value;
}

}  // namespace

uint64_t mde_ios_handle_create(NSString* configJson) {
    if (configJson == nil) return 0;
    const std::string text = mde_ios_text::utf8(configJson);
    return mde_engine_handle_create_json(text.data(), text.size());
}

int32_t mde_ios_handle_destroy(uint64_t handle) {
    // try_destroy reports a stale / unknown handle instead of silently reporting success.
    return mde_engine_handle_try_destroy(handle);
}

uint64_t mde_ios_handle_create_dict(NSDictionary* configDict) {
    if (configDict == nil || ![NSJSONSerialization isValidJSONObject:configDict]) return 0;
    NSData* data = [NSJSONSerialization dataWithJSONObject:configDict options:0 error:nil];
    if (data == nil) return 0;
    return mde_engine_handle_create_json(static_cast<const char*>(data.bytes), static_cast<size_t>(data.length));
}

int32_t mde_ios_handle_apply_catalog_json(uint64_t handle, NSString* catalogJson) {
    if (catalogJson == nil) return MDE_ERR_INVALID_ARG;
    const std::string text = mde_ios_text::utf8(catalogJson);
    return mde_engine_handle_apply_catalog_json(handle, text.data(), text.size());
}

int32_t mde_ios_handle_clear_catalog(uint64_t handle) { return mde_engine_handle_clear_catalog(handle); }

int32_t mde_ios_handle_is_ready(uint64_t handle) { return mde_engine_handle_is_ready(handle) == 1 ? 1 : 0; }

int32_t mde_ios_handle_has_ability(uint64_t handle, NSString* ability) {
    if (ability == nil) return 0;
    return mde_engine_handle_has_ability(handle, mde_ios_text::utf8(ability).c_str()) == 1 ? 1 : 0;
}

int32_t mde_ios_handle_is_ability_callable(uint64_t handle, NSString* ability, NSString* api) {
    if (ability == nil || api == nil) return 0;
    return mde_engine_handle_is_ability_callable(handle, mde_ios_text::utf8(ability).c_str(),
                                                 mde_ios_text::utf8(api).c_str()) == 1
               ? 1
               : 0;
}

int32_t mde_ios_handle_last_fallback_code(uint64_t handle) { return mde_engine_handle_last_fallback_code(handle); }

NSString* mde_ios_handle_last_fallback_reason(uint64_t handle, int32_t* outStatus) {
    if (outStatus == nullptr) return nil;
    *outStatus = MDE_ERR_INVALID_ARG;
    mde_buffer_t reason{};
    const mde_status_t status = mde_engine_handle_last_fallback_reason(handle, &reason);
    *outStatus = status;
    // An empty reason (len == 0) surfaces as @"" so nil uniquely means "stale handle".
    return status == MDE_OK ? (mde_ios_text::take_text(&reason) ?: @"") : nil;
}

int32_t mde_ios_handle_trigger_background_refresh(uint64_t handle, BOOL force) {
    return mde_engine_handle_trigger_background_refresh(handle, force == YES ? 1 : 0);
}

int32_t mde_ios_handle_loaded_version(uint64_t handle, NSString* ability, NSString** outVersion) {
    if (outVersion == nullptr) return MDE_ERR_INVALID_ARG;
    *outVersion = nil;
    if (ability == nil) return MDE_ERR_INVALID_ARG;
    mde_buffer_t version{};
    const mde_status_t status =
        mde_engine_handle_loaded_version(handle, mde_ios_text::utf8(ability).c_str(), &version);
    *outVersion = mde_ios_text::take_text(&version);
    return status;
}

int32_t mde_ios_handle_sync_catalog(uint64_t handle, uint32_t timeoutMs, int32_t* outOutcome, int32_t* outFallback) {
    mde_sync_outcome_t outcome = MDE_SYNC_NOT_READY;
    int32_t fallback = 0;
    // Per-call fallback: captured under the same engine reference, never a racy last_fallback_code() re-read.
    const mde_status_t status = mde_engine_handle_sync_catalog_ex(handle, timeoutMs, &outcome, &fallback);
    set(outOutcome, static_cast<int32_t>(outcome));
    set(outFallback, status == MDE_OK ? fallback : 0);
    return status;
}

NSString* mde_ios_handle_invoke_sync_json(uint64_t handle, NSString* requestJson, uint32_t timeoutMs, int32_t* outStatus) {
    if (outStatus == nullptr) return nil;
    *outStatus = MDE_ERR_INVALID_ARG;
    if (requestJson == nil) return nil;
    const std::string text = mde_ios_text::utf8(requestJson);
    mde_buffer_t response{};
    const mde_status_t status =
        mde_engine_handle_invoke_sync(handle, text.data(), text.size(), timeoutMs, &response);
    *outStatus = status;
    return mde_ios_text::take_text(&response);
}

NSDictionary* mde_ios_normalize_result(id obj) {
    if (obj == nil || [obj isKindOfClass:[NSNull class]]) return @{};
    if ([obj isKindOfClass:[NSDictionary class]]) return obj;
    return @{ @"value": obj };
}

NSDictionary* mde_ios_handle_invoke_sync_dict(uint64_t handle, NSDictionary* requestDict, uint32_t timeoutMs,
                                              int32_t* outStatus) {
    if (outStatus == nullptr) return nil;
    *outStatus = MDE_ERR_INVALID_ARG;
    if (requestDict == nil) return nil;
    if (![NSJSONSerialization isValidJSONObject:requestDict]) {
        *outStatus = MDE_ERR_MALFORMED_JSON;
        return nil;
    }
    NSData* data = [NSJSONSerialization dataWithJSONObject:requestDict options:0 error:nil];
    if (data == nil) {
        *outStatus = MDE_ERR_MALFORMED_JSON;
        return nil;
    }
    NSString* request = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    int32_t status = MDE_ERR_INTERNAL;
    NSString* response = mde_ios_handle_invoke_sync_json(handle, request, timeoutMs, &status);
    *outStatus = status;
    if (response == nil) return nil;
    id parsed = [NSJSONSerialization JSONObjectWithData:[response dataUsingEncoding:NSUTF8StringEncoding]
                                                options:NSJSONReadingAllowFragments
                                                  error:nil];
    if (parsed == nil) {
        *outStatus = MDE_ERR_MALFORMED_JSON;
        return nil;
    }
    return mde_ios_normalize_result(parsed);
}

NSString* mde_ios_handle_eval_script(uint64_t handle, NSString* moduleKey, NSString* source, uint32_t timeoutMs,
                                     int32_t* outStatus) {
    if (outStatus == nullptr) return nil;
    *outStatus = MDE_ERR_INVALID_ARG;
    if (moduleKey == nil || source == nil) return nil;
    const std::string key = mde_ios_text::utf8(moduleKey);
    const std::string script = mde_ios_text::utf8(source);
    mde_buffer_t error{};
    const mde_status_t status = mde_engine_handle_eval_script(handle, key.c_str(), script.data(), script.size(),
                                                              timeoutMs, &error);
    *outStatus = status;
    return mde_ios_text::take_text(&error);
}
