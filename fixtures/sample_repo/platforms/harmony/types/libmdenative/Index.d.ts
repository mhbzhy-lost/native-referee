// Ambient declarations of the HarmonyOS native module 'libmdenative.so' (Spec §2.3).
// Names and parameter counts mirror adapters/harmony/mde_harmony_module.cpp exactly; the ArkTS facade
// platforms/harmony/ets/MdeDynamicEngine.ets calls the handle-based exports through these signatures.
export interface MdeInvokeResult {
  status: number;
  response?: string;
}

/** Result of syncCatalog(): status is the mde_status_t, outcome a mde_sync_outcome_t (0 OK, 1 NO_DELIVERY, 2 NOT_READY, 3 DOWNLOAD_FAILED). */
export interface MdeSyncResult {
  status: number;
  outcome: number;
  fallback: number;
}

/** One Core Duplex Pump message: kind 0 none, 1 call event, 2 host sync, 3 host async, 4 catalog fetch, 5 artifact load, 6 shutdown, 7 observability. */
export interface MdePumpMessage {
  status: number;
  kind: number;
  reqId: number;
  payload?: string;
}

export function envelopeEcho(requestJson: string): MdeInvokeResult;
export function createEngine(configJson: string): number;
export function destroyEngine(handle: number): number;
export function applyCatalogJson(handle: number, catalogJson: string): number;
export function clearCatalog(handle: number): number;
export function isReady(handle: number): number;
export function hasAbility(handle: number, ability: string): number;
export function invokeSync(handle: number, requestJson: string, timeoutMs?: number): MdeInvokeResult;
// Phase 2B: handle-based Task 1 wrappers + Core Duplex Pump entries (mde_harmony_handle_napi.cpp / mde_harmony_pump_napi.cpp).
export function createEngineHandle(configJson: string): number;
export function destroyEngineHandle(handle: number): number;
export function applyCatalogJsonHandle(handle: number, catalogJson: string): number;
export function clearCatalogHandle(handle: number): number;
export function isReadyHandle(handle: number): number;
export function hasAbilityHandle(handle: number, ability: string): number;
export function invokeSyncHandle(handle: number, requestJson: string, timeoutMs?: number): MdeInvokeResult;
export function isAbilityCallable(handle: number, ability: string, api: string): number;
export function loadedVersion(handle: number, ability: string): MdeInvokeResult;
export function lastFallbackCode(handle: number): number;
export function lastFallbackReason(handle: number): MdeInvokeResult;
export function triggerBackgroundRefresh(handle: number, force: number): number;
export function invokeAsync(handle: number, requestJson: string): MdeInvokeResult;
export function cancelCall(handle: number, callId: string): number;
export function evalScript(handle: number, moduleKey: string, source: string, timeoutMs?: number): MdeInvokeResult;
export function syncCatalog(handle: number, timeoutMs: number): MdeSyncResult;
export function pumpEnable(handle: number, host: number, catalog: number): number;
export function pumpEnableObservability(handle: number, enable: number): number;
export function pumpPoll(handle: number, timeoutMs: number): MdePumpMessage;
export function pumpReplyHost(handle: number, reqId: number, status: number, envelopeJson: string): number;
export function pumpReplyCatalog(handle: number, reqId: number, outcome: number, fallbackCode: number, catalogJson: string): number;
export function pumpReplyArtifact(handle: number, reqId: number, status: number, script: string): number;
