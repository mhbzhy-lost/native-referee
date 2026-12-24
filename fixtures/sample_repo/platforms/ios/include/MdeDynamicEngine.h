// Pure Objective-C host facade over the compat C99 ABI (include/mde/mde_c_api.h).
// No C++ type crosses this header: the Swift layer (platforms/ios/swift) imports it verbatim.
#ifndef MDE_DYNAMIC_ENGINE_H
#define MDE_DYNAMIC_ENGINE_H

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

@class MdeDynamicEngine;

/// Domain of every NSError raised by MdeDynamicEngine; the code is the mde_status_t value.
extern NSErrorDomain const MdeErrorDomain;

/// userInfo key holding the engine's error envelope (NSDictionary) when the core produced one.
extern NSErrorUserInfoKey const MdeErrorEnvelopeKey;

/// Host capabilities the engine reaches through the Core Duplex Pump (reverse sync / async calls). Installed
/// with -[MdeDynamicEngine setHostBridge:error:]; the engine calls it from whichever thread runs
/// -pumpPollTimeoutMs:serviced:.
@protocol MdeHostBridge <NSObject>

/// Synchronous reverse call.
/// @return The reply envelope as a JSON-serializable dictionary, or nil to fail the call with MDE_ERR_HOST_BRIDGE.
- (nullable NSDictionary<NSString *, id> *)invokeSyncAbility:(NSString *)ability
                                                         api:(NSString *)api
                                                      params:(NSDictionary<NSString *, id> *)params;

/// Asynchronous reverse call; the host answers later with
/// -[MdeDynamicEngine replyHostReqId:status:envelopeJson:error:] on `engine`.
- (void)invokeAsyncAbility:(NSString *)ability
                       api:(NSString *)api
                    params:(NSDictionary<NSString *, id> *)params
                     reqId:(uint64_t)reqId
                   engine:(MdeDynamicEngine *)engine;

@end

/// Catalog delivery through the pump (CATALOG_FETCH / ARTIFACT_LOAD). Installed with
/// -[MdeDynamicEngine setCatalogProvider:error:].
@protocol MdeCatalogProvider <NSObject>

/// @return The catalog JSON, or nil when the download failed (MDE_SYNC_DOWNLOAD_FAILED).
- (nullable NSString *)fetchCatalog;

@optional
/// @return The artifact script, or nil to fail the load with MDE_ERR_NOT_FOUND. Absent = not supported.
- (nullable NSString *)loadArtifactUrl:(NSString *)url md5:(nullable NSString *)md5;

@end

/// One CALL_EVENT of an -invokeAsync:onEvent:error: call. `kind` is a mde_event_kind_t (0 named, 1 result,
/// 2 error); `event`, `data` (the parsed JSON value or NSNull) and `status` come from the pump payload.
typedef void (^MdeCallEventHandler)(NSString *callId, NSInteger kind, NSString *event, id data, int32_t status);

/// Receives structured observability events/metrics forwarded through MDE_PUMP_OBSERVABILITY (kind 7).
typedef void (^MdeObservabilityEventHandler)(NSString *payloadJson);

/// Objective-C facade over the mde_engine_handle_* API. Instances are thread-safe: every operation
/// reads an atomic handle and -close is idempotent, so a -close racing -invokeSync:timeoutMs:error:
/// yields MDE_ERR_INVALID_ARG (1) or MDE_ERR_ENGINE_STOPPED (11) instead of a use-after-free.
@interface MdeDynamicEngine : NSObject

- (instancetype)init NS_UNAVAILABLE;

/// Creates an engine from a JSON-serializable config dictionary.
/// @param config Dictionary matching the core's config schema.
/// @param error MdeErrorDomain error: MDE_ERR_INVALID_ARG when `config` cannot be serialized,
///              MDE_ERR_MALFORMED_JSON when the core rejects it.
/// @return An engine, or nil on failure.
- (nullable instancetype)initWithConfig:(NSDictionary<NSString *, id> *)config
                                  error:(NSError * _Nullable * _Nullable)error NS_DESIGNATED_INITIALIZER;

/// YES once a catalog has been applied and the engine finished loading it; NO after -close.
@property (nonatomic, readonly, getter=isReady) BOOL ready;
/// YES once -close ran; every other operation then fails with MDE_ERR_INVALID_ARG.
@property (nonatomic, readonly, getter=isClosed) BOOL closed;
/// Opaque core handle, 0 once closed. Exposed for tests and native debugging only.
@property (nonatomic, readonly) uint64_t rawHandle;
/// Native uint64 handle for host C/C++ glue (e.g. mde_engine_handle_set_js_runtime_port), 0 once closed.
@property (nonatomic, readonly) uint64_t nativeHandle;
/// Listener for structured observability payloads forwarded through MDE_PUMP_OBSERVABILITY (kind 7).
@property (nonatomic, copy, nullable) MdeObservabilityEventHandler onObservabilityEvent;
/// Fallback code of the last catalog commit (0 = no fallback); 0 once closed.
@property (nonatomic, readonly) int32_t lastFallbackCode;
/// Human-readable reason of the last catalog fallback ("" when none); "" once closed.
@property (nonatomic, readonly) NSString *lastFallbackReason;

/// YES when the loaded catalog declares `ability`; NO when closed or unknown.
- (BOOL)hasAbility:(NSString *)ability;

/// Applies (or hot-reloads) a catalog; a catalog with the same identity replaces the loaded one.
- (BOOL)applyCatalogJson:(NSString *)catalogJson error:(NSError * _Nullable * _Nullable)error;

/// Drops the loaded catalog; the engine stays usable for later -applyCatalogJson:error: calls.
- (BOOL)clearCatalogWithError:(NSError * _Nullable * _Nullable)error;

/// Invokes an ability synchronously. `request` must be JSON-serializable (MDE_ERR_MALFORMED_JSON
/// otherwise); the reply is always a dictionary: `{}` when the core produced nothing and
/// `{"value": <scalar|array>}` when it produced a non-object JSON value.
- (nullable NSDictionary<NSString *, id> *)invokeSync:(NSDictionary<NSString *, id> *)request
                                            timeoutMs:(uint32_t)timeoutMs
                                               error:(NSError * _Nullable * _Nullable)error;

/// YES when the loaded catalog exposes `api` on `ability`; NO when closed or unknown.
- (BOOL)isAbilityCallable:(NSString *)ability api:(NSString *)api;

/// Semver of the loaded `ability` (MDE_ERR_NOT_FOUND when the catalog lacks it, MDE_ERR_NOT_READY until it
/// has been evaluated).
- (nullable NSString *)loadedVersion:(NSString *)ability error:(NSError * _Nullable * _Nullable)error;

/// Asks the background worker to re-sync the catalog (MDE_ERR_INVALID_ARG once closed, MDE_ERR_NOT_READY
/// without a catalog provider). `force` bypasses the `catalog_refresh_min_interval_ms` throttle.
- (BOOL)triggerBackgroundRefresh:(BOOL)force error:(NSError * _Nullable * _Nullable)error;

/// Installs (or clears) the host bridge; the pump host channel follows the installation.
- (BOOL)setHostBridge:(nullable id<MdeHostBridge>)hostBridge error:(NSError * _Nullable * _Nullable)error;

/// Installs (or clears) the catalog provider; the pump catalog channel follows the installation.
- (BOOL)setCatalogProvider:(nullable id<MdeCatalogProvider>)catalogProvider
                     error:(NSError * _Nullable * _Nullable)error;

/// Null-callback async invoke: the call runs on the engine while its events surface on the pump. `request`
/// must be JSON-serializable. `onEvent` is registered before the call is dispatched: a non-empty `call_id`
/// string in `request` is kept, otherwise the facade announces a generated id (written into `request`).
/// @return The call id.
- (nullable NSString *)invokeAsync:(NSDictionary<NSString *, id> *)request
                           onEvent:(nullable MdeCallEventHandler)onEvent
                             error:(NSError * _Nullable * _Nullable)error;

/// Enables or disables non-blocking forwarding of structured observability events/metrics via the pump.
- (BOOL)enableObservabilityPump:(BOOL)enable error:(NSError * _Nullable * _Nullable)error;

/// Starts a background serial DispatchQueue pump loop (captures weak self to avoid retain cycles).
/// While running, manual -pumpPollTimeoutMs:serviced: calls are rejected with MDE_ERR_REENTRANT (7).
- (void)startPumpLoopWithPollTimeoutMs:(uint32_t)timeoutMs;

/// Stops the background pump loop started by -startPumpLoopWithPollTimeoutMs: (safe from any thread).
- (void)stopPumpLoop;

/// Services at most one pump message on the calling thread: CALL_EVENT goes to the call's handler, HOST_SYNC
/// to the host bridge (replied immediately), HOST_ASYNC to the host bridge (answered with
/// -replyHostReqId:status:envelopeJson:error:), CATALOG_FETCH / ARTIFACT_LOAD to the catalog provider.
/// @return The mde_status_t of the poll (MDE_OK when a message was serviced or the pump was idle; `serviced`
///         tells which). A status-returning signature keeps the BOOL visible to Swift, which imports
///         `error:`-style BOOL methods as throwing Void.
- (int32_t)pumpPollTimeoutMs:(uint32_t)timeoutMs serviced:(nullable BOOL *)serviced;

/// Answers a -[MdeHostBridge invokeAsyncAbility:...] request; terminal envelopes retire `reqId`.
- (BOOL)replyHostReqId:(uint64_t)reqId
                status:(int32_t)status
          envelopeJson:(nullable NSString *)envelopeJson
                 error:(NSError * _Nullable * _Nullable)error;

/// Cancels an async call; its handler (if any) stays registered until the terminal event (a queued RESULT
/// or the CANCELLED error) arrives on a later pump poll, so a call that already finished is still delivered.
- (BOOL)cancelCall:(NSString *)callId error:(NSError * _Nullable * _Nullable)error;

/// Evaluates `source` as the QuickJS module `moduleKey`. A failing script yields MDE_ERR_JS_EXCEPTION with
/// the JS error object as the error envelope.
- (BOOL)evalScriptModule:(NSString *)moduleKey
                  source:(NSString *)source
               timeoutMs:(uint32_t)timeoutMs
                  error:(NSError * _Nullable * _Nullable)error;

/// Blocks until the catalog commits (never call on the pump thread: CATALOG_FETCH needs the pump).
/// `outcome` receives the mde_sync_outcome_t and `fallback` the fallback code this very call committed
/// (0 = none), independent of later catalog changes visible through -lastFallbackCode.
- (BOOL)syncCatalogTimeoutMs:(uint32_t)timeoutMs
                     outcome:(nullable int32_t *)outcome
                    fallback:(nullable int32_t *)fallback
                       error:(NSError * _Nullable * _Nullable)error;

/// Releases the engine. Idempotent and thread-safe; also invoked from dealloc.
- (void)close;

@end

NS_ASSUME_NONNULL_END

#endif /* MDE_DYNAMIC_ENGINE_H */
