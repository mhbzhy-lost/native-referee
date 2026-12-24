// Stateless iOS FFI over the uint64 engine handle: Task 1 wrappers plus Core Duplex Pump entries.
// Pure C++ declarations shared by mde_ios_handle_ffi.mm / mde_ios_pump_ffi.mm and the ObjC facade.
// Text is UTF-8 JSON in and out; returned NSStrings are autoreleased (+0). Every entry is
// stateless: callers serialize access to one engine (the pump thread owns poll / reply).
#pragma once

#import <Foundation/Foundation.h>

#include <cstdint>

// ---- handle wrappers (mde_ios_handle_ffi.mm) ----
uint64_t mde_ios_handle_create(NSString* configJson);  // 0 on failure
// NSDictionary config: non-serializable input yields 0 instead of an NSException.
uint64_t mde_ios_handle_create_dict(NSDictionary* configDict);
int32_t mde_ios_handle_destroy(uint64_t handle);  // status: MDE_ERR_INVALID_ARG for a stale / unknown handle
int32_t mde_ios_handle_apply_catalog_json(uint64_t handle, NSString* catalogJson);
int32_t mde_ios_handle_clear_catalog(uint64_t handle);
int32_t mde_ios_handle_is_ready(uint64_t handle);  // 0 / 1
int32_t mde_ios_handle_has_ability(uint64_t handle, NSString* ability);  // 0 / 1
int32_t mde_ios_handle_is_ability_callable(uint64_t handle, NSString* ability, NSString* api);  // 0 / 1
int32_t mde_ios_handle_last_fallback_code(uint64_t handle);
// Phase 2C-1: human-readable reason of the last fallback (autoreleased; nil only on a stale handle).
NSString* mde_ios_handle_last_fallback_reason(uint64_t handle, int32_t* outStatus);
// Phase 2C-1: asks the background worker to re-sync the catalog; status (INVALID_ARG when stale).
int32_t mde_ios_handle_trigger_background_refresh(uint64_t handle, BOOL force);
int32_t mde_ios_handle_loaded_version(uint64_t handle, NSString* ability, NSString** outVersion);  // status
// Blocks until the catalog is committed; answer CATALOG_FETCH from another thread. Fallback = this call's code.
int32_t mde_ios_handle_sync_catalog(uint64_t handle, uint32_t timeoutMs, int32_t* outOutcome, int32_t* outFallback);
NSString* mde_ios_handle_invoke_sync_json(uint64_t handle, NSString* requestJson, uint32_t timeoutMs, int32_t* outStatus);
// NSDictionary in / out. Non-serializable requests answer nil + MDE_ERR_MALFORMED_JSON (never NSException).
NSDictionary* mde_ios_handle_invoke_sync_dict(uint64_t handle, NSDictionary* requestDict, uint32_t timeoutMs,
                                              int32_t* outStatus);
// Spec §2.3: dictionaries pass through, scalars / arrays are wrapped under "value", nil / NSNull become @{}.
NSDictionary* mde_ios_normalize_result(id obj);
// Returns the JS error object as JSON (nil on success); *outStatus carries MDE_ERR_JS_EXCEPTION.
NSString* mde_ios_handle_eval_script(uint64_t handle, NSString* moduleKey, NSString* source, uint32_t timeoutMs,
                                     int32_t* outStatus);

// ---- async + pump (mde_ios_pump_ffi.mm) ----
// Null-callback async invoke: events are published as CALL_EVENT on the pump (host channel required).
NSString* mde_ios_handle_invoke_async(uint64_t handle, NSString* requestJson, int32_t* outStatus);  // call id
int32_t mde_ios_handle_cancel_call(uint64_t handle, NSString* callId);
int32_t mde_ios_pump_enable(uint64_t handle, BOOL host, BOOL catalog);
int32_t mde_ios_pump_enable_observability(uint64_t handle, BOOL enable);
// Raw payload JSON of the next message (nil when idle / on error); outs are always written.
NSString* mde_ios_pump_poll_json(uint64_t handle, uint32_t timeoutMs, int32_t* outStatus, int32_t* outKind,
                                 uint64_t* outReqId);
// A nil envelope with a non-OK status reports a host failure; req ids are never reused.
int32_t mde_ios_pump_reply_host(uint64_t handle, uint64_t reqId, int32_t status, NSString* envelopeJson);
int32_t mde_ios_pump_reply_catalog(uint64_t handle, uint64_t reqId, int32_t outcome, int32_t fallbackCode,
                                   NSString* catalogJson);
int32_t mde_ios_pump_reply_artifact(uint64_t handle, uint64_t reqId, int32_t status, NSString* script);
