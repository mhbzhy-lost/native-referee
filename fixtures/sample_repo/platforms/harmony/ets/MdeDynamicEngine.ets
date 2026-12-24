// ArkTS facade over the 'libmdenative.so' NAPI module (Spec §2.3). The native side is stateless: this class
// owns the numeric engine handle and guards every call with the closed flag, so close() is idempotent and a
// closed engine answers with an Error instead of reaching the native module.
// Phase 2B adds the QuickJS diagnostics (isAbilityCallable / loadedVersion / lastFallbackCode / evalScript),
// async invoke + cancel and HostBridge / CatalogProvider injection driven by the Core Duplex Pump: the host
// calls pumpPoll() from its own thread and the facade dispatches every message to the installed bridge,
// provider or event handler.
import native from 'libmdenative.so';
import { MdeInvokeResult, MdePumpMessage, MdeSyncResult } from 'libmdenative.so';

/** Pump message kinds (mde_pump_message_kind_t). */
const PUMP_NONE: number = 0;
const PUMP_CALL_EVENT: number = 1;
const PUMP_HOST_SYNC: number = 2;
const PUMP_HOST_ASYNC: number = 3;
const PUMP_CATALOG_FETCH: number = 4;
const PUMP_ARTIFACT_LOAD: number = 5;
const PUMP_SHUTDOWN: number = 6;
const PUMP_OBSERVABILITY: number = 7;

const STATUS_OK: number = 0;
const STATUS_INTERNAL: number = 3;
const STATUS_NOT_FOUND: number = 5;
const STATUS_TIMEOUT: number = 6;
const STATUS_HOST_BRIDGE: number = 12;
const SYNC_OK: number = 0;
const SYNC_DOWNLOAD_FAILED: number = 3;

/** Host capabilities the engine reaches through the pump (reverse sync / async calls). */
export interface HostBridge {
  /** @return the reply envelope as a JSON string, or null to fail the call with MDE_ERR_HOST_BRIDGE (12) */
  invokeSync(ability: string, api: string, paramsJson: string): string | null;

  /** Reverse async call; answer later through MdeDynamicEngine.replyHost() with `reqId`. */
  invokeAsync(ability: string, api: string, paramsJson: string, reqId: number): void;
}

/** Catalog delivery through the pump; installed with setCatalogProvider(). */
export interface CatalogProvider {
  /** @return the catalog JSON, or null when the download failed (outcome DOWNLOAD_FAILED = 3) */
  fetchCatalog(): string | null;

  /** @return the artifact script for `url`, or null to fail the load with MDE_ERR_NOT_FOUND (5) */
  loadArtifact(url: string, md5: string): string | null;
}

/** Receives the named / result / error events of one invokeAsync() call. */
export interface CallEventHandler {
  /** kind: 0 named, 1 result, 2 error (mde_event_kind_t); result / error are terminal. dataJson is the serialized payload. */
  onEvent(callId: string, kind: number, name: string, dataJson: string, status: number): void;
}

/** Receives structured engine observability events/metrics forwarded through MDE_PUMP_OBSERVABILITY (kind 7). */
export interface ObservabilityEventHandler {
  onObservabilityEvent(payloadJson: string): void;
}

export class MdeDynamicEngine {
  private readonly handle: number;
  private readonly owned: boolean;
  private closed: boolean = false;
  private hostBridge: HostBridge | null = null;
  private catalogProvider: CatalogProvider | null = null;
  private observabilityHandler: ObservabilityEventHandler | null = null;
  /** The pump flags are absolute, so every change re-asserts the full pair. */
  private eventChannel: boolean = false;
  /** Async handlers per call id, oldest first: a call and the twin that supersedes it share the id. */
  private readonly handlers: Map<string, CallEventHandler[]> = new Map<string, CallEventHandler[]>();
  /** Live async calls per announced id (same-id invokes stack); the event channel closes with the last one. */
  private readonly liveCalls: Map<string, number> = new Map<string, number>();
  private facadeCallSequence: number = 0;

  constructor(configJson: string, existingHandle?: number) {
    if (existingHandle !== undefined) {
      if (existingHandle <= 0) {
        throw new Error('[mde] attachHandle failed: invalid handle');
      }
      this.handle = existingHandle;
      this.owned = false;
      return;
    }
    const handle: number = native.createEngineHandle(configJson);
    if (handle <= 0) {
      throw new Error('[mde] createEngineHandle failed: invalid config');
    }
    this.handle = handle;
    this.owned = true;
  }

  /**
   * Attaches a non-owning facade to an existing native handle (for example inside an ArkTS Worker).
   * Calling close() clears local JS listeners only and NEVER destroys the parent engine handle.
   *
   * Worker-exclusive pump contract: when a Worker drives pumpEnable/pumpPoll for this handle, the
   * parent thread MUST NOT call pumpEnable/pumpPoll concurrently.
   */
  static attachHandle(handle: number): MdeDynamicEngine {
    return new MdeDynamicEngine('', handle);
  }

  get isClosed(): boolean {
    return this.closed;
  }

  /** Native uint64 handle for host C/C++ glue (for example dlsym("mde_engine_handle_set_js_runtime_port")). */
  nativeHandle(): number {
    return this.handle;
  }

  /** The live engine handle. Exposed for tests and native debugging only. */
  get rawHandle(): number {
    return this.handle;
  }

  applyCatalogJson(catalogJson: string): number {
    this.ensureOpen();
    return native.applyCatalogJsonHandle(this.handle, catalogJson);
  }

  clearCatalog(): number {
    this.ensureOpen();
    return native.clearCatalogHandle(this.handle);
  }

  /** true once a catalog has been applied and loaded. */
  isReady(): boolean {
    this.ensureOpen();
    return native.isReadyHandle(this.handle) !== 0;
  }

  /** true when the loaded catalog declares `ability`. */
  hasAbility(ability: string): boolean {
    this.ensureOpen();
    return native.hasAbilityHandle(this.handle, ability) !== 0;
  }

  /** true when the loaded catalog exposes `api` on `ability`. */
  isAbilityCallable(ability: string, api: string): boolean {
    this.ensureOpen();
    return native.isAbilityCallable(this.handle, ability, api) !== 0;
  }

  /** The fallback code of the last catalog commit (0 = no fallback). */
  lastFallbackCode(): number {
    this.ensureOpen();
    return native.lastFallbackCode(this.handle);
  }

  /** The semver of the loaded `ability`; NOT_FOUND / NOT_READY surface as an Error. */
  loadedVersion(ability: string): string {
    this.ensureOpen();
    const result: MdeInvokeResult = native.loadedVersion(this.handle, ability);
    if (result.status !== STATUS_OK) {
      throw new Error(`[mde] loadedVersion failed: status ${result.status}`);
    }
    return result.response ?? '';
  }

  /** The human-readable reason of the last catalog fallback ('' when none); a stale handle surfaces as an Error. */
  lastFallbackReason(): string {
    this.ensureOpen();
    const result: MdeInvokeResult = native.lastFallbackReason(this.handle);
    if (result.status !== STATUS_OK) {
      throw new Error(`[mde] lastFallbackReason failed: status ${result.status}`);
    }
    return result.response ?? '';
  }

  /** Asks the engine to re-validate its catalog off the JS thread; returns the mde status code. */
  triggerBackgroundRefresh(force: boolean = false): number {
    this.ensureOpen();
    return native.triggerBackgroundRefresh(this.handle, force ? 1 : 0);
  }

  // 2-argument call: timeoutMs is omitted, so the engine applies its configured default_timeout_ms.
  invokeSync(requestJson: string, timeoutMs?: number): MdeInvokeResult {
    this.ensureOpen();
    if (timeoutMs === undefined) {
      return native.invokeSync(this.handle, requestJson);
    }
    return native.invokeSync(this.handle, requestJson, timeoutMs);
  }

  /** Installs (or clears) the host bridge; the pump host channel follows the installation. */
  setHostBridge(bridge: HostBridge | null): void {
    this.ensureOpen();
    this.hostBridge = bridge;
    this.syncChannels();
  }

  /** Installs (or clears) the catalog provider; the pump catalog channel follows the installation. */
  setCatalogProvider(provider: CatalogProvider | null): void {
    this.ensureOpen();
    this.catalogProvider = provider;
    this.syncChannels();
  }

  /** Installs (or clears) the listener for MDE_PUMP_OBSERVABILITY messages. */
  setObservabilityHandler(handler: ObservabilityEventHandler | null): void {
    this.ensureOpen();
    this.observabilityHandler = handler;
  }

  /** Enables or disables non-blocking forwarding of structured observability events/metrics via the pump. */
  enableObservabilityPump(enable: boolean): void {
    this.ensureOpen();
    const status: number = native.pumpEnableObservability(this.handle, enable ? 1 : 0);
    if (status !== STATUS_OK) {
      throw new Error(`[mde] pumpEnableObservability failed: status ${status}`);
    }
  }

  /**
   * Null-callback async invoke: the call runs on the engine while its events surface on the pump.
   * @return the call id; `handler` (when given) receives every event of the call
   */
  invokeAsync(requestJson: string, handler: CallEventHandler | null = null): string {
    this.ensureOpen();
    // The handler must be registered before the call is dispatched, so the id it will be known by is fixed
    // here: a non-empty `call_id` is honoured, anything else gets a facade id written into the request.
    let outgoing: string = requestJson;
    let announced: string = '';
    let request: Record<string, Object> | null = null;
    try {
      const parsed: Object = JSON.parse(requestJson) as Object;
      if (typeof parsed === 'object' && parsed !== null && !Array.isArray(parsed)) {
        request = parsed as Record<string, Object>;
      }
    } catch (error) {
      request = null;  // not JSON: the engine reports the malformed request itself
    }
    if (request !== null) {
      const requested: Object | undefined = request['call_id'];
      const requestedId: string = typeof requested === 'string' ? requested as string : '';
      if (requestedId !== '') {
        announced = requestedId;
      } else {
        this.facadeCallSequence += 1;
        announced = `mde-facade-${this.facadeCallSequence}`;
        request['call_id'] = announced;
        outgoing = JSON.stringify(request);
      }
    }
    if (announced !== '') {
      if (handler !== null) {
        this.pushHandler(announced, handler);
      }
      this.bumpLive(announced);
      this.eventChannel = true;
    }
    let result: MdeInvokeResult;
    try {
      if (announced !== '') {
        // F-62f88a68cb9f: only an announced call latches the event channel; a malformed request is
        // dispatched untouched (the engine reports it) and leaves the channel state alone.
        this.syncChannels();
      }
      result = native.invokeAsync(this.handle, outgoing);
    } catch (error) {
      if (announced !== '') {
        this.retireCall(announced);
      }
      throw error as Error;
    }
    if (result.status !== STATUS_OK || result.response === undefined) {
      if (announced !== '') {
        this.retireCall(announced);
      }
      throw new Error(`[mde] invokeAsync failed: status ${result.status}`);
    }
    if (announced !== '' && result.response !== announced) {
      // The engine renamed the call just dispatched: its handler and live marker follow the real id, while
      // a twin announced under the same id earlier stays behind.
      const moved: CallEventHandler | undefined =
        handler !== null ? this.popNewestHandler(announced) : undefined;
      this.dropLiveCall(announced);
      if (moved !== undefined) {
        this.pushHandler(result.response, moved);
      }
      this.bumpLive(result.response);
    }
    return result.response;
  }

  /**
   * Services at most one pump message on the calling thread: CALL_EVENT goes to the call's handler, HOST_SYNC
   * to hostBridge.invokeSync (replied immediately), HOST_ASYNC to hostBridge.invokeAsync (the host answers
   * through replyHost()), CATALOG_FETCH / ARTIFACT_LOAD to the catalog provider.
   * @return true when a message was serviced, false when the pump was idle
   */
  pumpPoll(timeoutMs: number): boolean {
    this.ensureOpen();
    const message: MdePumpMessage = native.pumpPoll(this.handle, timeoutMs);
    if (message.status !== STATUS_OK) {
      throw new Error(`[mde] pumpPoll failed: status ${message.status}`);
    }
    if (message.kind === PUMP_NONE) {
      return false;
    }
    if (message.kind === PUMP_CALL_EVENT) {
      this.dispatchCallEvent(message.payload ?? '{}');
      return true;
    }
    if (message.kind === PUMP_HOST_SYNC) {
      this.dispatchHostSync(message.reqId, message.payload ?? '{}');
      return true;
    }
    if (message.kind === PUMP_HOST_ASYNC) {
      this.dispatchHostAsync(message.reqId, message.payload ?? '{}');
      return true;
    }
    if (message.kind === PUMP_CATALOG_FETCH) {
      let json: string | null = null;
      let fallback: number = 0;
      try {
        json = this.catalogProvider !== null ? this.catalogProvider.fetchCatalog() : null;
      } catch (error) {
        fallback = STATUS_INTERNAL;  // an uncaught provider error still answers the request
      }
      native.pumpReplyCatalog(this.handle, message.reqId, json === null ? SYNC_DOWNLOAD_FAILED : SYNC_OK, fallback, json ?? '');
      return true;
    }
    if (message.kind === PUMP_ARTIFACT_LOAD) {
      let status: number = STATUS_OK;
      let script: string = '';
      try {
        const request: Record<string, Object> = JSON.parse(message.payload ?? '{}') as Record<string, Object>;
        const url: string = String(request['url'] ?? '');
        const md5: string = String(request['md5'] ?? '');
        const loaded: string | null =
          this.catalogProvider !== null ? this.catalogProvider.loadArtifact(url, md5) : null;
        if (loaded === null) {
          status = STATUS_NOT_FOUND;
        } else {
          script = loaded;
        }
      } catch (error) {
        status = STATUS_INTERNAL;  // an uncaught provider error still answers the request
      }
      native.pumpReplyArtifact(this.handle, message.reqId, status, script);
      return true;
    }
    if (message.kind === PUMP_OBSERVABILITY) {
      if (this.observabilityHandler !== null) {
        try {
          this.observabilityHandler.onObservabilityEvent(message.payload ?? '{}');
        } catch (error) {
          // Listener errors must never tear down the pump loop.
        }
      }
      return true;
    }
    if (message.kind === PUMP_SHUTDOWN) {
      return false;  // engine stopped on its own; caller loop exits cleanly
    }
    return true;
  }

  /**
   * Services one pump step on the calling thread (recommended inside an ArkTS Worker with attachHandle).
   * Returns true when a message was dispatched, false on idle timeout or PUMP_SHUTDOWN.
   */
  runPumpStep(timeoutMs: number): boolean {
    return this.pumpPoll(timeoutMs);
  }

  /**
   * Reference Worker-exclusive pump loop: repeatedly polls until shouldStop() returns true, the engine
   * closes, or PUMP_SHUTDOWN is observed.
   */
  runPumpLoop(timeoutMs: number, shouldStop: () => boolean): void {
    this.ensureOpen();
    while (!this.closed && !shouldStop()) {
      const message: MdePumpMessage = native.pumpPoll(this.handle, timeoutMs);
      if (message.status !== STATUS_OK) {
        break;
      }
      if (message.kind === PUMP_NONE) {
        continue;
      }
      if (message.kind === PUMP_SHUTDOWN) {
        break;
      }
      this.dispatchMessage(message);
    }
  }

  /** Answers a hostBridge.invokeAsync request; terminal envelopes retire `reqId`. */
  replyHost(reqId: number, status: number, envelopeJson: string): number {
    this.ensureOpen();
    return native.pumpReplyHost(this.handle, reqId, status, envelopeJson);
  }

  /**
   * Cancels an async call; MDE_ERR_NOT_FOUND (5) for unknown / finished calls. The handler stays registered:
   * the terminal event (a queued result, or the cancelled error) retires it in dispatchCallEvent().
   */
  cancelCall(callId: string): number {
    this.ensureOpen();
    return native.cancelCall(this.handle, callId);
  }

  /** Evaluates `source` as the QuickJS module `moduleKey`; a failing script throws its JS error as an Error. */
  evalScript(moduleKey: string, source: string, timeoutMs?: number): void {
    this.ensureOpen();
    let result: MdeInvokeResult;
    if (timeoutMs === undefined) {
      result = native.evalScript(this.handle, moduleKey, source);
    } else {
      result = native.evalScript(this.handle, moduleKey, source, timeoutMs);
    }
    if (result.status !== STATUS_OK) {
      throw new Error(`[mde] evalScript failed (${result.status}): ${result.response ?? ''}`);
    }
  }

  /** Blocks until the catalog commits; answer CATALOG_FETCH from another thread through pumpPoll(). */
  syncCatalog(timeoutMs: number): number {
    this.ensureOpen();
    const result: MdeSyncResult = native.syncCatalog(this.handle, timeoutMs);
    if (result.status !== STATUS_OK) {
      throw new Error(`[mde] syncCatalog failed: status ${result.status}`);
    }
    return result.outcome;
  }

  close(): void {
    if (this.closed) {
      return;
    }
    this.closed = true;
    this.handlers.clear();
    this.liveCalls.clear();
    this.observabilityHandler = null;
    this.eventChannel = false;
    if (!this.owned) {
      return;  // Non-owning handle attached in a Worker: parent owns destruction.
    }
    const status: number = native.destroyEngineHandle(this.handle);
    if (status === STATUS_TIMEOUT) {
      console.warn(`[mde] destroyEngineHandle(${this.handle}) timed out; wedged Actor detached`);
    }
  }

  private dispatchMessage(message: MdePumpMessage): void {
    if (message.kind === PUMP_CALL_EVENT) {
      this.dispatchCallEvent(message.payload ?? '{}');
      return;
    }
    if (message.kind === PUMP_HOST_SYNC) {
      this.dispatchHostSync(message.reqId, message.payload ?? '{}');
      return;
    }
    if (message.kind === PUMP_HOST_ASYNC) {
      this.dispatchHostAsync(message.reqId, message.payload ?? '{}');
      return;
    }
    if (message.kind === PUMP_CATALOG_FETCH) {
      let json: string | null = null;
      let fallback: number = 0;
      try {
        json = this.catalogProvider !== null ? this.catalogProvider.fetchCatalog() : null;
      } catch (error) {
        fallback = STATUS_INTERNAL;
      }
      native.pumpReplyCatalog(this.handle, message.reqId, json === null ? SYNC_DOWNLOAD_FAILED : SYNC_OK, fallback, json ?? '');
      return;
    }
    if (message.kind === PUMP_ARTIFACT_LOAD) {
      let status: number = STATUS_OK;
      let script: string = '';
      try {
        const request: Record<string, Object> = JSON.parse(message.payload ?? '{}') as Record<string, Object>;
        const url: string = String(request['url'] ?? '');
        const md5: string = String(request['md5'] ?? '');
        const loaded: string | null =
          this.catalogProvider !== null ? this.catalogProvider.loadArtifact(url, md5) : null;
        if (loaded === null) {
          status = STATUS_NOT_FOUND;
        } else {
          script = loaded;
        }
      } catch (error) {
        status = STATUS_INTERNAL;
      }
      native.pumpReplyArtifact(this.handle, message.reqId, status, script);
      return;
    }
    if (message.kind === PUMP_OBSERVABILITY && this.observabilityHandler !== null) {
      try {
        this.observabilityHandler.onObservabilityEvent(message.payload ?? '{}');
      } catch (error) {
        // Listener errors must never tear down the pump loop.
      }
    }
  }

  private syncChannels(): void {
    const host: number = this.eventChannel || this.hostBridge !== null ? 1 : 0;
    const catalog: number = this.catalogProvider !== null ? 1 : 0;
    const status: number = native.pumpEnable(this.handle, host, catalog);
    if (status !== STATUS_OK) {
      throw new Error(`[mde] pumpEnable failed: status ${status}`);
    }
  }

  /** Appends `handler` behind the calls already announced under `callId` (FIFO). */
  private pushHandler(callId: string, handler: CallEventHandler): void {
    const queue: CallEventHandler[] | undefined = this.handlers.get(callId);
    if (queue === undefined) {
      this.handlers.set(callId, [handler]);
    } else {
      queue.push(handler);
    }
  }

  /** The oldest live handler under `callId`: it owns the id's events until its call terminates. */
  private peekHandler(callId: string): CallEventHandler | undefined {
    const queue: CallEventHandler[] | undefined = this.handlers.get(callId);
    return queue === undefined || queue.length === 0 ? undefined : queue[0];
  }

  private popOldestHandler(callId: string): CallEventHandler | undefined {
    const queue: CallEventHandler[] | undefined = this.handlers.get(callId);
    if (queue === undefined || queue.length === 0) {
      return undefined;
    }
    const handler: CallEventHandler = queue[0];
    queue.shift();
    if (queue.length === 0) {
      this.handlers.delete(callId);
    }
    return handler;
  }

  private popNewestHandler(callId: string): CallEventHandler | undefined {
    const queue: CallEventHandler[] | undefined = this.handlers.get(callId);
    if (queue === undefined || queue.length === 0) {
      return undefined;
    }
    const handler: CallEventHandler = queue[queue.length - 1];
    queue.pop();
    if (queue.length === 0) {
      this.handlers.delete(callId);
    }
    return handler;
  }

  private bumpLive(callId: string): void {
    this.liveCalls.set(callId, (this.liveCalls.get(callId) ?? 0) + 1);
  }

  /** Drops one live call of `callId` (the oldest); the event channel closes with the last live call. */
  private retireCall(callId: string): void {
    this.popOldestHandler(callId);
    this.dropLiveCall(callId);
    this.syncEventChannel();
  }

  private dropLiveCall(callId: string): void {
    const live: number = this.liveCalls.get(callId) ?? 0;
    if (live <= 1) {
      this.liveCalls.delete(callId);
    } else {
      this.liveCalls.set(callId, live - 1);
    }
  }

  /** The call-event channel is needed only while an announced call awaits its terminal event. */
  private syncEventChannel(): void {
    const needed: boolean = this.liveCalls.size > 0;
    if (this.eventChannel === needed) {
      return;
    }
    this.eventChannel = needed;
    try {
      this.syncChannels();
    } catch (error) {
      // Best effort: the next setHostBridge / invokeAsync re-asserts the full pair.
    }
  }

  private dispatchCallEvent(payload: string): void {
    const event: Record<string, Object> = JSON.parse(payload) as Record<string, Object>;
    const callId: string = String(event['call_id'] ?? '');
    const kind: string = String(event['kind'] ?? 'named');
    // The oldest live call under the id owns the event; a terminal one retires exactly that call, so a
    // superseded call's error never takes the handler of the twin that superseded it.
    const handler: CallEventHandler | undefined = this.peekHandler(callId);
    if (kind === 'result' || kind === 'error') {
      this.retireCall(callId);
    }
    if (handler === undefined) {
      return;
    }
    const kindIndex: number = kind === 'result' ? 1 : (kind === 'error' ? 2 : 0);
    handler.onEvent(callId, kindIndex, String(event['event'] ?? ''), JSON.stringify(event['data']),
      Number(event['status'] ?? 0));
  }

  private dispatchHostSync(reqId: number, payload: string): void {
    const request: Record<string, Object> = JSON.parse(payload) as Record<string, Object>;
    const paramsJson: string = JSON.stringify(request['params'] ?? {});
    let reply: string | null = null;
    try {
      reply = this.hostBridge !== null
        ? this.hostBridge.invokeSync(String(request['ability'] ?? ''), String(request['api'] ?? ''), paramsJson)
        : null;
    } catch (error) {
      reply = null;  // an uncaught bridge error still answers the request (HOST_BRIDGE)
    }
    native.pumpReplyHost(this.handle, reqId, reply === null ? STATUS_HOST_BRIDGE : STATUS_OK, reply ?? '');
  }

  private dispatchHostAsync(reqId: number, payload: string): void {
    const request: Record<string, Object> = JSON.parse(payload) as Record<string, Object>;
    if (this.hostBridge === null) {
      native.pumpReplyHost(this.handle, reqId, STATUS_HOST_BRIDGE, '');
      return;
    }
    try {
      this.hostBridge.invokeAsync(String(request['ability'] ?? ''), String(request['api'] ?? ''),
        JSON.stringify(request['params'] ?? {}), reqId);
    } catch (error) {
      native.pumpReplyHost(this.handle, reqId, STATUS_HOST_BRIDGE, '');
    }
  }

  private ensureOpen(): void {
    if (this.closed) {
      throw new Error('[mde] engine already closed');
    }
  }
}
