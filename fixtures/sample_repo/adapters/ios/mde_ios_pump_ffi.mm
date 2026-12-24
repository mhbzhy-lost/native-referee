// Stateless iOS Core Duplex Pump FFI (plus the two async handle wrappers); see mde_ios_handle_ffi.h.
#import <Foundation/Foundation.h>

#include "mde/mde_c_api.h"
#include "mde_ios_ffi_text.hpp"

#include <cstdint>
#include <string>

NSString* mde_ios_handle_invoke_async(uint64_t handle, NSString* requestJson, int32_t* outStatus) {
    if (outStatus == nullptr) return nil;
    *outStatus = MDE_ERR_INVALID_ARG;
    if (requestJson == nil) return nil;
    const std::string text = mde_ios_text::utf8(requestJson);
    mde_buffer_t callId{};
    // on_event == nil: events are published as MDE_PUMP_CALL_EVENT for the host's pump thread.
    const mde_status_t status =
        mde_engine_handle_invoke_async(handle, text.data(), text.size(), nullptr, nullptr, &callId);
    *outStatus = status;
    return mde_ios_text::take_text(&callId);
}

int32_t mde_ios_handle_cancel_call(uint64_t handle, NSString* callId) {
    if (callId == nil) return MDE_ERR_INVALID_ARG;
    return mde_engine_handle_cancel_call(handle, mde_ios_text::utf8(callId).c_str());
}

int32_t mde_ios_pump_enable(uint64_t handle, BOOL host, BOOL catalog) {
    return mde_engine_handle_pump_enable(handle, host == YES ? 1 : 0, catalog == YES ? 1 : 0);
}

int32_t mde_ios_pump_enable_observability(uint64_t handle, BOOL enable) {
    return mde_engine_handle_pump_enable_observability(handle, enable == YES ? 1 : 0);
}

NSString* mde_ios_pump_poll_json(uint64_t handle, uint32_t timeoutMs, int32_t* outStatus, int32_t* outKind,
                                 uint64_t* outReqId) {
    if (outStatus == nullptr || outKind == nullptr || outReqId == nullptr) return nil;
    *outStatus = MDE_ERR_INVALID_ARG;
    *outKind = MDE_PUMP_NONE;
    *outReqId = 0;
    mde_pump_message_kind_t kind = MDE_PUMP_NONE;
    uint64_t reqId = 0;
    mde_buffer_t payload{};
    const mde_status_t status = mde_engine_handle_pump_poll(handle, timeoutMs, &kind, &reqId, &payload);
    *outStatus = status;
    *outKind = kind;
    *outReqId = reqId;
    return mde_ios_text::take_text(&payload);
}

int32_t mde_ios_pump_reply_host(uint64_t handle, uint64_t reqId, int32_t status, NSString* envelopeJson) {
    if (reqId == 0) return MDE_ERR_INVALID_ARG;
    const bool ok = status == MDE_OK;
    if (ok && envelopeJson == nil) return MDE_ERR_INVALID_ARG;
    const std::string text = ok ? mde_ios_text::utf8(envelopeJson) : std::string();
    return mde_engine_handle_pump_reply_host(handle, reqId, static_cast<mde_status_t>(status),
                                             ok ? text.data() : nullptr, ok ? text.size() : 0);
}

int32_t mde_ios_pump_reply_catalog(uint64_t handle, uint64_t reqId, int32_t outcome, int32_t fallbackCode,
                                   NSString* catalogJson) {
    const std::string text = mde_ios_text::utf8(catalogJson);
    return mde_engine_handle_pump_reply_catalog(handle, reqId, static_cast<mde_sync_outcome_t>(outcome), fallbackCode,
                                                text.data(), text.size());
}

int32_t mde_ios_pump_reply_artifact(uint64_t handle, uint64_t reqId, int32_t status, NSString* script) {
    const bool ok = status == MDE_OK;
    const std::string text = ok ? mde_ios_text::utf8(script) : std::string();
    return mde_engine_handle_pump_reply_artifact(handle, reqId, static_cast<mde_status_t>(status),
                                                 ok ? text.data() : nullptr, ok ? text.size() : 0);
}
