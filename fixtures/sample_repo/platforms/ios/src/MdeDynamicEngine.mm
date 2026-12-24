// Objective-C implementation of the iOS host facade (platforms/ios/include/MdeDynamicEngine.h).
// Thread-safety model: the handle lives in an std::atomic<uint64_t>; -close swaps it to 0 exactly
// once, and every mde_engine_handle_* entry point retains the engine under the core's handle-table
// lock for the duration of the call, so a call racing -close sees a live engine or INVALID_ARG.
// Phase 2B: async handlers, the host bridge and the catalog provider are guarded by a std::mutex
// because -invokeAsync:onEvent:error: runs on the caller's thread while -pumpPollTimeoutMs:serviced:
// runs on the pump thread.
#import "MdeDynamicEngine.h"

#include <atomic>
#include <cstdint>
#include <mutex>

#include "mde/mde_c_api.h"
#include "../../adapters/ios/mde_ios_handle_ffi.h"

namespace {

const char *StatusName(mde_status_t status) {
  switch (status) {
    case MDE_OK: return "OK";
    case MDE_ERR_INVALID_ARG: return "INVALID_ARG";
    case MDE_ERR_MALFORMED_JSON: return "MALFORMED_JSON";
    case MDE_ERR_INTERNAL: return "INTERNAL";
    case MDE_ERR_NOT_READY: return "NOT_READY";
    case MDE_ERR_NOT_FOUND: return "NOT_FOUND";
    case MDE_ERR_TIMEOUT: return "TIMEOUT";
    case MDE_ERR_REENTRANT: return "REENTRANT";
    case MDE_ERR_CANCELLED: return "CANCELLED";
    case MDE_ERR_SUPERSEDED: return "SUPERSEDED";
    case MDE_ERR_JS_EXCEPTION: return "JS_EXCEPTION";
    case MDE_ERR_ENGINE_STOPPED: return "ENGINE_STOPPED";
    case MDE_ERR_HOST_BRIDGE: return "HOST_BRIDGE";
  }
  return "UNKNOWN";
}

// nil when `obj` is not a JSON object graph; never raises an NSException.
NSData *JsonData(id obj) {
  if (obj == nil || ![NSJSONSerialization isValidJSONObject:obj]) {
    return nil;
  }
  return [NSJSONSerialization dataWithJSONObject:obj options:0 error:nullptr];
}

// Parses the core's reply into a dictionary without throwing on malformed output.
NSDictionary *ParseReply(const mde_buffer_t &out) {
  if (out.data == nullptr || out.len == 0) {
    return @{};
  }
  // Fragments are allowed so a legal top-level scalar reply is wrapped as {"value": ...} by
  // mde_ios_normalize_result, exactly like adapters/ios/mde_ios_handle_ffi.mm does.
  id parsed = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:out.data length:out.len]
                                               options:NSJSONReadingAllowFragments
                                                 error:nullptr];
  return mde_ios_normalize_result(parsed);
}

// Pump payloads and JS error objects are JSON objects; nil when `text` is not one.
NSDictionary *ParseJsonObject(NSString *text) {
  if (text == nil || text.length == 0) {
    return nil;
  }
  id parsed = [NSJSONSerialization JSONObjectWithData:[text dataUsingEncoding:NSUTF8StringEncoding]
                                               options:NSJSONReadingAllowFragments
                                                 error:nullptr];
  return [parsed isKindOfClass:NSDictionary.class] ? parsed : nil;
}

NSString *StringOf(id value) {
  return [value isKindOfClass:NSString.class] ? value : @"";
}

int32_t Int32Of(id value) {
  return [value isKindOfClass:NSNumber.class] ? [value intValue] : 0;
}

// Ids the facade announces for async calls whose request carries no usable `call_id`.
std::atomic<uint64_t> g_facade_call_sequence{0};

NSString *AnnouncedCallId() {
  const uint64_t next = g_facade_call_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
  return [NSString stringWithFormat:@"mde-facade-%llu", static_cast<unsigned long long>(next)];
}

NSError *MakeError(NSString *operation, int32_t status, NSDictionary *envelope) {
  NSMutableDictionary<NSString *, id> *info = [NSMutableDictionary dictionary];
  info[NSLocalizedDescriptionKey] =
      [NSString stringWithFormat:@"mde %@ failed: %s (%d)", operation, StatusName(static_cast<mde_status_t>(status)), status];
  if (envelope.count > 0) {
    info[MdeErrorEnvelopeKey] = envelope;
  }
  return [NSError errorWithDomain:MdeErrorDomain code:status userInfo:info];
}

}  // namespace

NSErrorDomain const MdeErrorDomain = @"com.mde.engine";
NSErrorUserInfoKey const MdeErrorEnvelopeKey = @"MdeErrorEnvelope";

@implementation MdeDynamicEngine {
  std::atomic<uint64_t> _handle;
  std::mutex _pumpMutex;
  NSMutableDictionary<NSString *, NSMutableArray<MdeCallEventHandler> *> *_handlers;  // per id, oldest first
  NSMutableDictionary<NSString *, NSNumber *> *_liveCalls;  // live calls per id (same-id twins stack)
  id<MdeHostBridge> _hostBridge;
  id<MdeCatalogProvider> _catalogProvider;
  MdeObservabilityEventHandler _observabilityHandler;
  dispatch_queue_t _pumpLoopQueue;
  dispatch_group_t _pumpLoopGroup;
  std::atomic<bool> _pumpLoopStop;
  std::atomic<bool> _pumpLoopRunning;
  BOOL _eventChannel;    // CALL_EVENT publishing (async invoke) needs the pump host channel
  BOOL _bridgeChannel;   // a host bridge is installed
  BOOL _catalogChannel;  // a catalog provider is installed
}

static const void *const kPumpQueueKey = &kPumpQueueKey;

- (nullable instancetype)initWithConfig:(NSDictionary<NSString *, id> *)config
                                  error:(NSError * _Nullable * _Nullable)error {
  self = [super init];
  if (self) {
    _handlers = [NSMutableDictionary dictionary];
    _liveCalls = [NSMutableDictionary dictionary];
    _handle.store(0, std::memory_order_relaxed);
    _pumpLoopStop.store(false, std::memory_order_relaxed);
    _pumpLoopRunning.store(false, std::memory_order_relaxed);
    _pumpLoopGroup = dispatch_group_create();
    NSData *payload = JsonData(config);
    if (payload == nil) {
      return [self failInit:@"initWithConfig" status:MDE_ERR_INVALID_ARG error:error];
    }
    const uint64_t handle =
        mde_engine_handle_create_json(static_cast<const char *>(payload.bytes), payload.length);
    if (handle == 0) {
      return [self failInit:@"initWithConfig" status:MDE_ERR_MALFORMED_JSON error:error];
    }
    _handle.store(handle, std::memory_order_release);
  }
  return self;
}

- (void)dealloc {
  [self close];
}

- (uint64_t)liveHandle {
  return _handle.load(std::memory_order_acquire);
}

- (BOOL)isReady {
  const uint64_t handle = [self liveHandle];
  return handle != 0 && mde_engine_handle_is_ready(handle) == 1;
}

- (BOOL)isClosed {
  return [self liveHandle] == 0;
}

- (uint64_t)rawHandle {
  return [self liveHandle];
}

- (uint64_t)nativeHandle {
  return [self liveHandle];
}

- (MdeObservabilityEventHandler)onObservabilityEvent {
  std::lock_guard<std::mutex> lock(_pumpMutex);
  return _observabilityHandler;
}

- (void)setOnObservabilityEvent:(MdeObservabilityEventHandler)onObservabilityEvent {
  std::lock_guard<std::mutex> lock(_pumpMutex);
  _observabilityHandler = [onObservabilityEvent copy];
}

- (BOOL)enableObservabilityPump:(BOOL)enable error:(NSError * _Nullable * _Nullable)error {
  const uint64_t handle = [self liveHandle];
  if (handle == 0) {
    return [self fail:@"enableObservabilityPump" status:MDE_ERR_INVALID_ARG envelope:nil error:error];
  }
  return [self succeed:mde_ios_pump_enable_observability(handle, enable)
                orFail:@"enableObservabilityPump"
                 error:error];
}

- (void)startPumpLoopWithPollTimeoutMs:(uint32_t)timeoutMs {
  if ([self liveHandle] == 0) {
    return;
  }
  bool expected = false;
  if (!_pumpLoopRunning.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return;
  }
  _pumpLoopStop.store(false, std::memory_order_release);
  dispatch_queue_t queue;
  {
    std::lock_guard<std::mutex> lock(_pumpMutex);
    if (_pumpLoopQueue == nil) {
      _pumpLoopQueue = dispatch_queue_create("com.mde.engine.pump", DISPATCH_QUEUE_SERIAL);
      dispatch_queue_set_specific(_pumpLoopQueue, kPumpQueueKey, (__bridge void *)self, nullptr);
    }
    queue = _pumpLoopQueue;
  }
  const uint32_t effectiveTimeout = timeoutMs > 0 ? timeoutMs : 50;
  __weak MdeDynamicEngine *weakSelf = self;
  dispatch_group_async(_pumpLoopGroup, queue, ^{
    for (;;) {
      __strong MdeDynamicEngine *strongSelf = weakSelf;
      if (strongSelf == nil || strongSelf->_pumpLoopStop.load(std::memory_order_acquire) ||
          [strongSelf liveHandle] == 0) {
        if (strongSelf != nil) {
          strongSelf->_pumpLoopRunning.store(false, std::memory_order_release);
        }
        break;
      }
      @autoreleasepool {
        BOOL serviced = NO;
        int32_t kind = MDE_PUMP_NONE;
        const int32_t status = [strongSelf pollOnceTimeoutMs:effectiveTimeout serviced:&serviced outKind:&kind];
        if (status != MDE_OK || kind == MDE_PUMP_SHUTDOWN) {
          strongSelf->_pumpLoopRunning.store(false, std::memory_order_release);
          break;
        }
      }
    }
  });
}

- (void)stopPumpLoop {
  _pumpLoopStop.store(true, std::memory_order_release);
  if (dispatch_get_specific(kPumpQueueKey) != (__bridge void *)self) {
    dispatch_group_wait(_pumpLoopGroup, DISPATCH_TIME_FOREVER);
  }
  _pumpLoopRunning.store(false, std::memory_order_release);
}

- (int32_t)lastFallbackCode {
  const uint64_t handle = [self liveHandle];
  return handle == 0 ? 0 : mde_ios_handle_last_fallback_code(handle);
}

- (NSString *)lastFallbackReason {
  const uint64_t handle = [self liveHandle];
  if (handle == 0) return @"";
  int32_t status = MDE_ERR_INVALID_ARG;
  return mde_ios_handle_last_fallback_reason(handle, &status) ?: @"";
}

- (BOOL)triggerBackgroundRefresh:(BOOL)force error:(NSError * _Nullable * _Nullable)error {
  const uint64_t handle = [self liveHandle];
  if (handle == 0) {
    return [self fail:@"triggerBackgroundRefresh" status:MDE_ERR_INVALID_ARG envelope:nil error:error];
  }
  return [self succeed:mde_ios_handle_trigger_background_refresh(handle, force)
              orFail:@"triggerBackgroundRefresh"
               error:error];
}

- (BOOL)hasAbility:(NSString *)ability {
  const uint64_t handle = [self liveHandle];
  if (handle == 0 || ability == nil) {
    return NO;
  }
  return mde_engine_handle_has_ability(handle, ability.UTF8String) == 1;
}

- (BOOL)applyCatalogJson:(NSString *)catalogJson error:(NSError * _Nullable * _Nullable)error {
  const uint64_t handle = [self liveHandle];
  NSData *payload = catalogJson == nil ? nil : [catalogJson dataUsingEncoding:NSUTF8StringEncoding];
  if (handle == 0 || payload == nil) {
    return [self fail:@"applyCatalogJson" status:MDE_ERR_INVALID_ARG envelope:nil error:error];
  }
  const mde_status_t status = mde_engine_handle_apply_catalog_json(
      handle, static_cast<const char *>(payload.bytes), payload.length);
  return [self succeed:status orFail:@"applyCatalogJson" error:error];
}

- (BOOL)clearCatalogWithError:(NSError * _Nullable * _Nullable)error {
  const uint64_t handle = [self liveHandle];
  if (handle == 0) {
    return [self fail:@"clearCatalog" status:MDE_ERR_INVALID_ARG envelope:nil error:error];
  }
  return [self succeed:mde_engine_handle_clear_catalog(handle) orFail:@"clearCatalog" error:error];
}

- (nullable NSDictionary<NSString *, id> *)invokeSync:(NSDictionary<NSString *, id> *)request
                                            timeoutMs:(uint32_t)timeoutMs
                                               error:(NSError * _Nullable * _Nullable)error {
  const uint64_t handle = [self liveHandle];
  NSData *payload = JsonData(request);
  if (handle == 0 || payload == nil) {
    // Non-serializable requests are MALFORMED_JSON, mirroring adapters/ios/mde_ios_handle_invoke_sync_dict.
    [self fail:@"invokeSync" status:(handle == 0 ? MDE_ERR_INVALID_ARG : MDE_ERR_MALFORMED_JSON)
        envelope:nil error:error];
    return nil;
  }
  mde_buffer_t out = {nullptr, 0};
  const mde_status_t status = mde_engine_handle_invoke_sync(
      handle, static_cast<const char *>(payload.bytes), payload.length, timeoutMs, &out);
  NSDictionary *reply = ParseReply(out);
  if (out.data != nullptr) {
    mde_buffer_free(&out);
  }
  if (status != MDE_OK) {
    [self fail:@"invokeSync" status:status envelope:reply error:error];
    return nil;
  }
  return reply;
}

#pragma mark - Phase 2B: QuickJS diagnostics

- (BOOL)isAbilityCallable:(NSString *)ability api:(NSString *)api {
  const uint64_t handle = [self liveHandle];
  if (handle == 0 || ability == nil || api == nil) {
    return NO;
  }
  return mde_ios_handle_is_ability_callable(handle, ability, api) == 1;
}

- (nullable NSString *)loadedVersion:(NSString *)ability error:(NSError * _Nullable * _Nullable)error {
  const uint64_t handle = [self liveHandle];
  if (handle == 0 || ability == nil) {
    [self fail:@"loadedVersion" status:MDE_ERR_INVALID_ARG envelope:nil error:error];
    return nil;
  }
  NSString *version = nil;
  const mde_status_t status = static_cast<mde_status_t>(mde_ios_handle_loaded_version(handle, ability, &version));
  if (status != MDE_OK) {
    [self fail:@"loadedVersion" status:status envelope:nil error:error];
    return nil;
  }
  return version ?: @"";
}

- (BOOL)evalScriptModule:(NSString *)moduleKey
                  source:(NSString *)source
               timeoutMs:(uint32_t)timeoutMs
                  error:(NSError * _Nullable * _Nullable)error {
  const uint64_t handle = [self liveHandle];
  if (handle == 0 || moduleKey == nil || source == nil) {
    return [self fail:@"evalScript" status:MDE_ERR_INVALID_ARG envelope:nil error:error];
  }
  int32_t status = MDE_ERR_INTERNAL;
  NSString *errorJson = mde_ios_handle_eval_script(handle, moduleKey, source, timeoutMs, &status);
  if (status == MDE_OK) {
    return YES;
  }
  return [self fail:@"evalScript" status:status envelope:ParseJsonObject(errorJson) error:error];
}

#pragma mark - Phase 2B: Core Duplex Pump

// The pump flags are absolute, so every change re-asserts the full pair.
- (BOOL)syncChannels:(NSString *)operation error:(NSError * _Nullable * _Nullable)error {
  const uint64_t handle = [self liveHandle];
  if (handle == 0) {
    return [self fail:operation status:MDE_ERR_INVALID_ARG envelope:nil error:error];
  }
  std::lock_guard<std::mutex> lock(_pumpMutex);
  return [self succeed:mde_ios_pump_enable(handle, _eventChannel || _bridgeChannel, _catalogChannel)
          orFail:operation error:error];
}

- (BOOL)setHostBridge:(id<MdeHostBridge>)hostBridge error:(NSError * _Nullable * _Nullable)error {
  {
    std::lock_guard<std::mutex> lock(_pumpMutex);
    _hostBridge = hostBridge;
    _bridgeChannel = hostBridge != nil;
  }
  return [self syncChannels:@"setHostBridge" error:error];
}

- (BOOL)setCatalogProvider:(id<MdeCatalogProvider>)catalogProvider
                     error:(NSError * _Nullable * _Nullable)error {
  {
    std::lock_guard<std::mutex> lock(_pumpMutex);
    _catalogProvider = catalogProvider;
    _catalogChannel = catalogProvider != nil;
  }
  return [self syncChannels:@"setCatalogProvider" error:error];
}

- (nullable NSString *)invokeAsync:(NSDictionary<NSString *, id> *)request
                           onEvent:(MdeCallEventHandler)onEvent
                             error:(NSError * _Nullable * _Nullable)error {
  const uint64_t handle = [self liveHandle];
  if (handle == 0) {
    [self fail:@"invokeAsync" status:MDE_ERR_INVALID_ARG envelope:nil error:error];
    return nil;
  }
  // The handler must be registered before the call is dispatched, so the id the call will be known by is
  // fixed here: a non-empty `call_id` string is honoured, anything else gets a facade-generated id written
  // into the request.
  NSString *requested = [request[@"call_id"] isKindOfClass:NSString.class] ? request[@"call_id"] : nil;
  NSMutableDictionary<NSString *, id> *outgoing = [request mutableCopy];
  NSString *announced = requested.length > 0 ? requested : AnnouncedCallId();
  outgoing[@"call_id"] = announced;
  NSData *payload = JsonData(outgoing);
  if (payload == nil) {
    [self fail:@"invokeAsync" status:MDE_ERR_MALFORMED_JSON envelope:nil error:error];
    return nil;
  }
  [self announceCall:announced handler:onEvent];
  {
    std::lock_guard<std::mutex> lock(_pumpMutex);
    _eventChannel = YES;
  }
  if (![self syncChannels:@"invokeAsync" error:error]) {
    [self retireCall:announced resync:NO];  // nothing was dispatched: just undo the registration
    return nil;
  }
  int32_t status = MDE_ERR_INTERNAL;
  NSString *callId = mde_ios_handle_invoke_async(
      handle, [[NSString alloc] initWithData:payload encoding:NSUTF8StringEncoding], &status);
  if (status != MDE_OK || callId == nil) {
    [self retireCall:announced resync:YES];
    [self fail:@"invokeAsync" status:status envelope:nil error:error];
    return nil;
  }
  if (![callId isEqualToString:announced]) {
    // The engine renamed the call just dispatched: its handler and live marker follow the real id, while
    // a twin announced under the same id earlier stays behind.
    std::lock_guard<std::mutex> lock(_pumpMutex);
    if (onEvent != nil) {
      [self pushHandler:[self popNewestHandler:announced] under:callId];
    }
    [self dropLiveCall:announced];
    _liveCalls[callId] = @(_liveCalls[callId].integerValue + 1);
  }
  return callId;
}

// Registers `handler` behind the calls already announced under `callId` and opens the call-event channel
// before the call is dispatched.
- (void)announceCall:(NSString *)callId handler:(nullable MdeCallEventHandler)handler {
  std::lock_guard<std::mutex> lock(_pumpMutex);
  if (handler != nil) {
    [self pushHandler:handler under:callId];
  }
  _liveCalls[callId] = @(_liveCalls[callId].integerValue + 1);
  _eventChannel = YES;
}

// Appends `handler` to `callId`'s queue (the caller holds _pumpMutex).
- (void)pushHandler:(MdeCallEventHandler)handler under:(NSString *)callId {
  NSMutableArray<MdeCallEventHandler> *queue = _handlers[callId];
  if (queue == nil) {
    queue = [NSMutableArray array];
    _handlers[callId] = queue;
  }
  [queue addObject:handler];
}

// Pops the oldest / newest handler queued under `callId` (the caller holds _pumpMutex).
- (MdeCallEventHandler)popHandler:(NSString *)callId newest:(BOOL)newest {
  NSMutableArray<MdeCallEventHandler> *queue = _handlers[callId];
  if (queue == nil || queue.count == 0) {
    return nil;
  }
  MdeCallEventHandler handler = newest ? queue.lastObject : queue.firstObject;
  if (newest) {
    [queue removeLastObject];
  } else {
    [queue removeObjectAtIndex:0];
  }
  if (queue.count == 0) {
    [_handlers removeObjectForKey:callId];
  }
  return handler;
}

- (MdeCallEventHandler)popOldestHandler:(NSString *)callId {
  return [self popHandler:callId newest:NO];
}

- (MdeCallEventHandler)popNewestHandler:(NSString *)callId {
  return [self popHandler:callId newest:YES];
}

// Drops one live call of `callId` (the caller holds _pumpMutex).
- (void)dropLiveCall:(NSString *)callId {
  NSInteger live = _liveCalls[callId].integerValue;
  if (live <= 1) {
    [_liveCalls removeObjectForKey:callId];
  } else {
    _liveCalls[callId] = @(live - 1);
  }
}

// Retires the oldest live call of `callId`: a terminal event belongs to exactly one call, so a superseded
// call's error never takes the handler of the twin that superseded it. The call-event channel closes with
// the last live call.
- (void)retireCall:(NSString *)callId resync:(BOOL)resync {
  BOOL idle = NO;
  {
    std::lock_guard<std::mutex> lock(_pumpMutex);
    [self popOldestHandler:callId];
    [self dropLiveCall:callId];
    if (_liveCalls.count == 0) {
      _eventChannel = NO;
      idle = YES;
    }
  }
  if (resync && idle && [self liveHandle] != 0) {
    NSError *ignored = nil;
    (void)[self syncChannels:@"retireCall" error:&ignored];  // best effort: the next change re-asserts
  }
}

- (int32_t)pumpPollTimeoutMs:(uint32_t)timeoutMs serviced:(BOOL *)serviced {
  if (_pumpLoopRunning.load(std::memory_order_acquire) &&
      dispatch_get_specific(kPumpQueueKey) != (__bridge void *)self) {
    if (serviced != nullptr) {
      *serviced = NO;
    }
    return MDE_ERR_REENTRANT;
  }
  return [self pollOnceTimeoutMs:timeoutMs serviced:serviced outKind:nullptr];
}

- (int32_t)pollOnceTimeoutMs:(uint32_t)timeoutMs serviced:(BOOL *)serviced outKind:(int32_t *)outKind {
  if (serviced != nullptr) {
    *serviced = NO;
  }
  if (outKind != nullptr) {
    *outKind = MDE_PUMP_NONE;
  }
  const uint64_t handle = [self liveHandle];
  if (handle == 0) {
    return MDE_ERR_INVALID_ARG;
  }
  int32_t status = MDE_ERR_INTERNAL;
  int32_t kind = MDE_PUMP_NONE;
  uint64_t reqId = 0;
  NSString *payload = mde_ios_pump_poll_json(handle, timeoutMs, &status, &kind, &reqId);
  if (outKind != nullptr) {
    *outKind = kind;
  }
  if (status != MDE_OK) {
    return status;
  }
  if (kind == MDE_PUMP_NONE) {
    return MDE_OK;  // idle: nothing serviced, no error
  }
  if (kind == MDE_PUMP_OBSERVABILITY) {
    MdeObservabilityEventHandler obsHandler;
    {
      std::lock_guard<std::mutex> lock(_pumpMutex);
      obsHandler = _observabilityHandler;
    }
    if (obsHandler != nil) {
      obsHandler(payload ?: @"{}");
    }
    if (serviced != nullptr) {
      *serviced = YES;
    }
    return MDE_OK;
  }
  NSDictionary *message = ParseJsonObject(payload);
  switch (kind) {
    case MDE_PUMP_CALL_EVENT:
      [self dispatchCallEvent:message];
      break;
    case MDE_PUMP_HOST_SYNC:
      [self dispatchHostSync:handle reqId:reqId message:message];
      break;
    case MDE_PUMP_HOST_ASYNC:
      [self dispatchHostAsync:handle reqId:reqId message:message];
      break;
    case MDE_PUMP_CATALOG_FETCH:
      [self dispatchCatalogFetch:handle reqId:reqId];
      break;
    case MDE_PUMP_ARTIFACT_LOAD:
      [self dispatchArtifactLoad:handle reqId:reqId message:message];
      break;
    default:
      break;  // SHUTDOWN: the engine stopped on its own; -close finishes the job
  }
  if (serviced != nullptr) {
    *serviced = YES;
  }
  return MDE_OK;
}

- (void)dispatchCallEvent:(NSDictionary *)message {
  NSString *callId = [message[@"call_id"] isKindOfClass:NSString.class] ? message[@"call_id"] : nil;
  NSString *kind = StringOf(message[@"kind"]);
  const BOOL terminal = [kind isEqualToString:@"result"] || [kind isEqualToString:@"error"];
  MdeCallEventHandler handler = nil;
  BOOL idle = NO;
  if (callId != nil) {
    std::lock_guard<std::mutex> lock(_pumpMutex);
    NSMutableArray<MdeCallEventHandler> *queue = _handlers[callId];  // the oldest live call owns the event
    handler = queue.firstObject;
    if (terminal) {
      [self popOldestHandler:callId];  // result / error are terminal for exactly one call
      [self dropLiveCall:callId];
      if (_liveCalls.count == 0) {
        _eventChannel = NO;  // the host channel follows the bridge alone again
        idle = YES;
      }
    }
  }
  if (idle && [self liveHandle] != 0) {
    NSError *ignored = nil;
    (void)[self syncChannels:@"dispatchCallEvent" error:&ignored];  // best effort
  }
  if (handler == nil) {
    return;
  }
  handler(callId, [kind isEqualToString:@"result"] ? 1 : ([kind isEqualToString:@"error"] ? 2 : 0),
          StringOf(message[@"event"]), message[@"data"] ?: NSNull.null, Int32Of(message[@"status"]));
}

- (void)dispatchHostSync:(uint64_t)handle reqId:(uint64_t)reqId message:(NSDictionary *)message {
  id<MdeHostBridge> bridge;
  {
    std::lock_guard<std::mutex> lock(_pumpMutex);
    bridge = _hostBridge;
  }
  NSDictionary *params = [message[@"params"] isKindOfClass:NSDictionary.class] ? message[@"params"] : @{};
  NSDictionary *reply = nil;
  @try {
    reply = bridge ? [bridge invokeSyncAbility:StringOf(message[@"ability"])
                                            api:StringOf(message[@"api"])
                                         params:params]
                   : nil;
  } @catch (NSException *exception) {
    reply = nil;  // an uncaught host exception still answers the request (HOST_BRIDGE)
  }
  NSData *json = reply ? JsonData(reply) : nil;
  NSString *text = json ? [[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding] : @"";
  (void)mde_ios_pump_reply_host(handle, reqId, reply && json ? MDE_OK : MDE_ERR_HOST_BRIDGE, text);
}

- (void)dispatchHostAsync:(uint64_t)handle reqId:(uint64_t)reqId message:(NSDictionary *)message {
  id<MdeHostBridge> bridge;
  {
    std::lock_guard<std::mutex> lock(_pumpMutex);
    bridge = _hostBridge;
  }
  if (bridge == nil) {
    (void)mde_ios_pump_reply_host(handle, reqId, MDE_ERR_HOST_BRIDGE, @"");
    return;
  }
  NSDictionary *params = [message[@"params"] isKindOfClass:NSDictionary.class] ? message[@"params"] : @{};
  @try {
    [bridge invokeAsyncAbility:StringOf(message[@"ability"])
                            api:StringOf(message[@"api"])
                         params:params
                          reqId:reqId
                        engine:self];
  } @catch (NSException *exception) {
    (void)mde_ios_pump_reply_host(handle, reqId, MDE_ERR_HOST_BRIDGE, @"");
  }
}

- (void)dispatchCatalogFetch:(uint64_t)handle reqId:(uint64_t)reqId {
  id<MdeCatalogProvider> provider;
  {
    std::lock_guard<std::mutex> lock(_pumpMutex);
    provider = _catalogProvider;
  }
  NSString *json = nil;
  BOOL threw = NO;
  @try {
    json = provider ? [provider fetchCatalog] : nil;
  } @catch (NSException *exception) {
    threw = YES;  // an uncaught provider exception still answers the request
  }
  (void)mde_ios_pump_reply_catalog(handle, reqId, json ? MDE_SYNC_OK : MDE_SYNC_DOWNLOAD_FAILED,
                                   threw ? MDE_ERR_INTERNAL : 0, json ?: @"");
}

- (void)dispatchArtifactLoad:(uint64_t)handle reqId:(uint64_t)reqId message:(NSDictionary *)message {
  id<MdeCatalogProvider> provider;
  {
    std::lock_guard<std::mutex> lock(_pumpMutex);
    provider = _catalogProvider;
  }
  NSString *url = StringOf(message[@"url"]);
  NSString *md5 = [message[@"md5"] isKindOfClass:NSString.class] ? message[@"md5"] : nil;
  NSString *script = nil;
  BOOL threw = NO;
  @try {
    script = [provider respondsToSelector:@selector(loadArtifactUrl:md5:)]
                 ? [provider loadArtifactUrl:url md5:md5]
                 : nil;
  } @catch (NSException *exception) {
    threw = YES;  // an uncaught provider exception still answers the request
  }
  (void)mde_ios_pump_reply_artifact(handle, reqId,
                                    script ? MDE_OK : (threw ? MDE_ERR_INTERNAL : MDE_ERR_NOT_FOUND),
                                    script ?: @"");
}

- (BOOL)replyHostReqId:(uint64_t)reqId
                status:(int32_t)status
          envelopeJson:(NSString *)envelopeJson
                 error:(NSError * _Nullable * _Nullable)error {
  const uint64_t handle = [self liveHandle];
  if (handle == 0) {
    return [self fail:@"replyHost" status:MDE_ERR_INVALID_ARG envelope:nil error:error];
  }
  return [self succeed:mde_ios_pump_reply_host(handle, reqId, status, envelopeJson ?: @"")
          orFail:@"replyHost" error:error];
}

- (BOOL)cancelCall:(NSString *)callId error:(NSError * _Nullable * _Nullable)error {
  const uint64_t handle = [self liveHandle];
  if (handle == 0 || callId == nil) {
    return [self fail:@"cancelCall" status:MDE_ERR_INVALID_ARG envelope:nil error:error];
  }
  const int32_t status = mde_ios_handle_cancel_call(handle, callId);
  // The handler stays registered on purpose: a terminal RESULT may already be queued (NOT_FOUND is also
  // the answer for a call that just finished), and the CANCELLED error retires the call just the same in
  // -dispatchCallEvent:. Dropping it here would swallow that queued outcome.
  return [self succeed:status orFail:@"cancelCall" error:error];
}

- (BOOL)syncCatalogTimeoutMs:(uint32_t)timeoutMs
                     outcome:(int32_t *)outcome
                    fallback:(int32_t *)fallback
                       error:(NSError * _Nullable * _Nullable)error {
  const uint64_t handle = [self liveHandle];
  if (handle == 0) {
    return [self fail:@"syncCatalog" status:MDE_ERR_INVALID_ARG envelope:nil error:error];
  }
  int32_t value = MDE_SYNC_NOT_READY;
  int32_t fallbackCode = 0;
  const mde_status_t status = static_cast<mde_status_t>(mde_ios_handle_sync_catalog(handle, timeoutMs, &value, &fallbackCode));
  if (status != MDE_OK) {
    return [self fail:@"syncCatalog" status:status envelope:nil error:error];
  }
  if (outcome != nullptr) {
    *outcome = value;
  }
  if (fallback != nullptr) {
    *fallback = fallbackCode;
  }
  return YES;
}

- (void)close {
  _pumpLoopStop.store(true, std::memory_order_release);
  const uint64_t handle = _handle.exchange(0, std::memory_order_acq_rel);
  if (handle != 0) {
    const mde_status_t status = mde_engine_handle_try_destroy(handle);
    if (status == MDE_ERR_TIMEOUT) {
      NSLog(@"[mde] destroy timed out for handle %llu; wedged Actor detached", static_cast<unsigned long long>(handle));
    }
  }
  if (dispatch_get_specific(kPumpQueueKey) != (__bridge void *)self) {
    dispatch_group_wait(_pumpLoopGroup, DISPATCH_TIME_FOREVER);
  }
  _pumpLoopRunning.store(false, std::memory_order_release);
  std::lock_guard<std::mutex> lock(_pumpMutex);
  [_handlers removeAllObjects];
  [_liveCalls removeAllObjects];
  _eventChannel = NO;
  _hostBridge = nil;
  _catalogProvider = nil;
  _observabilityHandler = nil;
}

#pragma mark - Failure plumbing

// Init-time failure: reports the error and hands back a nil instance (ARC releases `self`).
- (nullable instancetype)failInit:(NSString *)operation
                           status:(mde_status_t)status
                            error:(NSError * _Nullable * _Nullable)error {
  if (error != nullptr) {
    *error = MakeError(operation, status, nil);
  }
  return nil;
}

- (BOOL)fail:(NSString *)operation
       status:(int32_t)status
     envelope:(NSDictionary *)envelope
        error:(NSError * _Nullable * _Nullable)error {
  if (error != nullptr) {
    *error = MakeError(operation, status, envelope);
  }
  return NO;
}

- (BOOL)succeed:(int32_t)status orFail:(NSString *)operation error:(NSError * _Nullable * _Nullable)error {
  return status == MDE_OK ? YES : [self fail:operation status:status envelope:nil error:error];
}

@end
