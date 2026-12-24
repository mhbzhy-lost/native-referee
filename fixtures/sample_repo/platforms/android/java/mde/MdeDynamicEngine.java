package mde;

import java.util.Map;
import java.util.ArrayDeque;
import java.util.HashMap;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Java host facade over the stateless {@link NativeEngine} JNI surface (Spec §2.2). Owns exactly one engine
 * handle, routes every call through an injectable {@link Backend} and turns closed engines, rejected
 * arguments and non-OK statuses into {@link MdeException}. {@link #close()} is idempotent and safe to race.
 *
 * <p>Phase 2B adds the QuickJS diagnostics ({@link #isAbilityCallable}, {@link #loadedVersion},
 * {@link #lastFallbackCode}, {@link #evalScript}), async invoke + cancel and {@link HostBridge} /
 * {@link CatalogProvider} injection driven by the Core Duplex Pump: the host calls {@link #pumpPoll(int)}
 * from its own thread and the facade dispatches every message to the installed bridge / provider / handler.
 * The pump event channel follows the set of async calls that have not terminated yet, so {@link #setHostBridge(null)}
 * really disables the host channel once the last call delivered its terminal event; a host component that throws
 * is answered with a fallback {@code pumpReply*} instead of orphaning its request id.
 */
public final class MdeDynamicEngine implements AutoCloseable {

    /** Host capabilities the engine reaches through the pump (reverse sync / async calls). */
    public interface HostBridge {
        /**
         * Synchronous reverse call.
         * @return the reply envelope as a JSON object string, or {@code null} to fail the call with MDE_ERR_HOST_BRIDGE
         */
        String invokeSync(String ability, String api, String paramsJson);

        /** Reverse async call; answer later through {@link MdeDynamicEngine#replyHost(long, int, String)}. */
        void invokeAsync(String ability, String api, String paramsJson, long reqId);
    }

    /** Catalog delivery through the pump; installed with {@link #setCatalogProvider(CatalogProvider)}. */
    public interface CatalogProvider {
        /** @return the catalog JSON, or {@code null} when the download failed (outcome {@code DOWNLOAD_FAILED} = 3) */
        String fetchCatalog();

        /** @return the artifact script for {@code url}, or {@code null} to fail the load with MDE_ERR_NOT_FOUND (5) */
        default String loadArtifact(String url, String md5) {
            return null;
        }
    }

    /** Receives the named / result / error events of one {@link #invokeAsync(String, CallEventHandler)} call. */
    public interface CallEventHandler {
        /**
         * @param kind 0 named, 1 result, 2 error ({@code mde_event_kind_t}); result / error are terminal
         * @param dataJson the serialized event payload
         */
        void onEvent(String callId, int kind, String name, String dataJson, int status);
    }

    /** Receives structured observability events/metrics forwarded through {@code MDE_PUMP_OBSERVABILITY} (7). */
    public interface ObservabilityListener {
        void onObservabilityEvent(String payloadJson);
    }

    /** Pump message kinds, mirroring {@code mde_pump_message_kind_t}. */
    public static final int PUMP_NONE = 0;
    public static final int PUMP_CALL_EVENT = 1;
    public static final int PUMP_HOST_SYNC = 2;
    public static final int PUMP_HOST_ASYNC = 3;
    public static final int PUMP_CATALOG_FETCH = 4;
    public static final int PUMP_ARTIFACT_LOAD = 5;
    public static final int PUMP_SHUTDOWN = 6;
    public static final int PUMP_OBSERVABILITY = 7;
    /** Catalog outcomes, mirroring {@code mde_sync_outcome_t}. */
    public static final int SYNC_OK = 0;
    public static final int SYNC_NO_DELIVERY = 1;
    public static final int SYNC_NOT_READY = 2;
    public static final int SYNC_DOWNLOAD_FAILED = 3;

    /** Seam to the native layer; the default forwards to {@link NativeEngine}, tests inject a scripted one. */
    public interface Backend {
        // Phase 2A sync surface
        long create(String configJson);
        void destroy(long handle);
        int applyCatalogJson(long handle, String catalogJson);
        int clearCatalog(long handle);
        boolean isReady(long handle);
        boolean hasAbility(long handle, String ability);
        String invokeSync(long handle, String requestJson, int timeoutMs, int[] outStatus);
        // Phase 2B handle surface (Task 1 wrappers + Core Duplex Pump entries)
        long createEngineHandle(String configJson);
        int destroyEngineHandle(long handle);
        int applyCatalogJsonHandle(long handle, String catalogJson);
        int clearCatalogHandle(long handle);
        boolean isReadyHandle(long handle);
        boolean hasAbilityHandle(long handle, String ability);
        String invokeSyncHandle(long handle, String requestJson, int timeoutMs, int[] outStatus);
        boolean isAbilityCallable(long handle, String ability, String api);
        String loadedVersion(long handle, String ability, int[] outStatus);
        int lastFallbackCode(long handle);
        String lastFallbackReason(long handle, int[] outStatus);
        int triggerBackgroundRefresh(long handle, boolean force);
        String invokeAsync(long handle, String requestJson, int[] outStatus);
        int cancelCall(long handle, String callId);
        String evalScript(long handle, String moduleKey, String source, int timeoutMs, int[] outStatus);
        int syncCatalog(long handle, int timeoutMs, int[] outOutcome);
        int pumpEnable(long handle, boolean host, boolean catalog);
        int pumpEnableObservability(long handle, boolean enable);
        String pumpPoll(long handle, int timeoutMs, long[] outInfo);
        int pumpReplyHost(long handle, long reqId, int status, String envelopeJson);
        int pumpReplyCatalog(long handle, long reqId, int outcome, int fallbackCode, String catalogJson);
        int pumpReplyArtifact(long handle, long reqId, int status, String script);
    }

    private static final Backend NATIVE = new Backend() {
        @Override public long create(String configJson) { return NativeEngine.create(configJson); }
        @Override public void destroy(long handle) { NativeEngine.destroy(handle); }
        @Override public int applyCatalogJson(long handle, String catalogJson) {
            return NativeEngine.applyCatalogJson(handle, catalogJson);
        }
        @Override public int clearCatalog(long handle) { return NativeEngine.clearCatalog(handle); }
        @Override public boolean isReady(long handle) { return NativeEngine.isReady(handle); }
        @Override public boolean hasAbility(long handle, String ability) {
            return NativeEngine.hasAbility(handle, ability);
        }
        @Override public String invokeSync(long handle, String requestJson, int timeoutMs, int[] outStatus) {
            return NativeEngine.invokeSync(handle, requestJson, timeoutMs, outStatus);
        }
        @Override public long createEngineHandle(String configJson) { return NativeEngine.createEngineHandle(configJson); }
        @Override public int destroyEngineHandle(long handle) { return NativeEngine.destroyEngineHandle(handle); }
        @Override public int applyCatalogJsonHandle(long handle, String catalogJson) {
            return NativeEngine.applyCatalogJsonHandle(handle, catalogJson);
        }
        @Override public int clearCatalogHandle(long handle) { return NativeEngine.clearCatalogHandle(handle); }
        @Override public boolean isReadyHandle(long handle) { return NativeEngine.isReadyHandle(handle); }
        @Override public boolean hasAbilityHandle(long handle, String ability) {
            return NativeEngine.hasAbilityHandle(handle, ability);
        }
        @Override public String invokeSyncHandle(long handle, String requestJson, int timeoutMs, int[] outStatus) {
            return NativeEngine.invokeSyncHandle(handle, requestJson, timeoutMs, outStatus);
        }
        @Override public boolean isAbilityCallable(long handle, String ability, String api) {
            return NativeEngine.isAbilityCallable(handle, ability, api);
        }
        @Override public String loadedVersion(long handle, String ability, int[] outStatus) {
            return NativeEngine.loadedVersion(handle, ability, outStatus);
        }
        @Override public int lastFallbackCode(long handle) { return NativeEngine.lastFallbackCode(handle); }
        @Override public String lastFallbackReason(long handle, int[] outStatus) {
            return NativeEngine.lastFallbackReason(handle, outStatus);
        }
        @Override public int triggerBackgroundRefresh(long handle, boolean force) {
            return NativeEngine.triggerBackgroundRefresh(handle, force);
        }
        @Override public String invokeAsync(long handle, String requestJson, int[] outStatus) {
            return NativeEngine.invokeAsync(handle, requestJson, outStatus);
        }
        @Override public int cancelCall(long handle, String callId) { return NativeEngine.cancelCall(handle, callId); }
        @Override public String evalScript(long handle, String moduleKey, String source, int timeoutMs, int[] outStatus) {
            return NativeEngine.evalScript(handle, moduleKey, source, timeoutMs, outStatus);
        }
        @Override public int syncCatalog(long handle, int timeoutMs, int[] outOutcome) {
            return NativeEngine.syncCatalog(handle, timeoutMs, outOutcome);
        }
        @Override public int pumpEnable(long handle, boolean host, boolean catalog) {
            return NativeEngine.pumpEnable(handle, host, catalog);
        }
        @Override public int pumpEnableObservability(long handle, boolean enable) {
            return NativeEngine.pumpEnableObservability(handle, enable);
        }
        @Override public String pumpPoll(long handle, int timeoutMs, long[] outInfo) {
            return NativeEngine.pumpPoll(handle, timeoutMs, outInfo);
        }
        @Override public int pumpReplyHost(long handle, long reqId, int status, String envelopeJson) {
            return NativeEngine.pumpReplyHost(handle, reqId, status, envelopeJson);
        }
        @Override public int pumpReplyCatalog(long handle, long reqId, int outcome, int fallbackCode, String catalogJson) {
            return NativeEngine.pumpReplyCatalog(handle, reqId, outcome, fallbackCode, catalogJson);
        }
        @Override public int pumpReplyArtifact(long handle, long reqId, int status, String script) {
            return NativeEngine.pumpReplyArtifact(handle, reqId, status, script);
        }
    };

    private final Backend backend;
    /** 0 == closed; {@code getAndSet(0)} in close() makes destroy happen exactly once even under races. */
    private final AtomicLong handle;
    /**
     * Serialises every handler / live-call / channel-flag mutation together with the {@code pumpEnable} call
     * that publishes it (the iOS facade holds {@code _pumpMutex} over the same window): a terminal event racing
     * an announce or a bridge swap on another thread must not retire the wrong handler or drop the host
     * channel while a call is still live.
     */
    private final Object channelLock = new Object();
    /** Async handlers per call id, oldest first: a call and the twin that supersedes it share the id. */
    private final HashMap<String, ArrayDeque<CallEventHandler>> handlers = new HashMap<>();
    /** Live calls per announced call id: same-id invokes stack, so this is a count, not a flag. */
    private final HashMap<String, Integer> liveCalls = new HashMap<>();
    private static final AtomicLong FACADE_CALL_SEQUENCE = new AtomicLong();
    private HostBridge hostBridge;  // guarded by channelLock; dispatch copies it out under the lock
    private CatalogProvider catalogProvider;
    private ObservabilityListener observabilityListener;
    private final AtomicBoolean pumpLoopStop = new AtomicBoolean(false);
    private final AtomicBoolean pumpLoopRunning = new AtomicBoolean(false);
    private volatile Thread pumpLoopThread;
    /**
     * Pump channel state; the flags are absolute, so every change re-asserts the full pair.
     * Guarded by {@link #channelLock}.
     */
    private boolean eventChannel;  // mirrors !liveCalls.isEmpty()
    private boolean bridgeChannel;
    private boolean catalogChannel;

    public MdeDynamicEngine(String configJson) throws MdeException {
        this(NATIVE, configJson);
    }

    public MdeDynamicEngine(Backend backend, String configJson) throws MdeException {
        if (backend == null) throw new MdeException(MdeException.INVALID_ARG, "backend == null");
        if (configJson == null) throw new MdeException(MdeException.INVALID_ARG, "configJson == null");
        long created = backend.create(configJson);
        if (created <= 0) {
            throw new MdeException(MdeException.INVALID_ARG, "engine create failed: config rejected");
        }
        this.backend = backend;
        this.handle = new AtomicLong(created);
    }

    public boolean isClosed() {
        return handle.get() == 0L;
    }

    /** @return the live engine handle, or {@code 0} once closed */
    public long rawHandle() {
        return handle.get();
    }

    /** @return the native uint64 handle for host C/C++ glue, or {@code 0} once closed */
    public long nativeHandle() {
        return handle.get();
    }

    public boolean isReady() throws MdeException {
        return backend.isReady(ensureOpen("isReady"));
    }

    public boolean hasAbility(String ability) throws MdeException {
        long current = ensureOpen("hasAbility");
        if (ability == null) throw new MdeException(MdeException.INVALID_ARG, "ability == null");
        return backend.hasAbility(current, ability);
    }

    /** @throws MdeException with the engine status when the catalog was rejected */
    public void applyCatalogJson(String catalogJson) throws MdeException {
        long current = ensureOpen("applyCatalogJson");
        if (catalogJson == null) throw new MdeException(MdeException.INVALID_ARG, "catalogJson == null");
        int status = backend.applyCatalogJson(current, catalogJson);
        if (status != MdeException.OK) {
            throw new MdeException(status, "applyCatalogJson failed: status " + status);
        }
    }

    /** @throws MdeException with the engine status when the catalog could not be cleared */
    public void clearCatalog() throws MdeException {
        long current = ensureOpen("clearCatalog");
        int status = backend.clearCatalog(current);
        if (status != MdeException.OK) {
            throw new MdeException(status, "clearCatalog failed: status " + status);
        }
    }

    /**
     * @param timeoutMs {@code 0} lets the engine apply its configured default timeout
     * @return the response envelope
     * @throws MdeException with the engine status (message carries the error envelope when present)
     */
    public String invokeSync(String requestJson, int timeoutMs) throws MdeException {
        long current = ensureOpen("invokeSync");
        if (requestJson == null) throw new MdeException(MdeException.INVALID_ARG, "requestJson == null");
        int[] outStatus = new int[1];
        String response = backend.invokeSync(current, requestJson, timeoutMs, outStatus);
        int status = outStatus[0];
        if (status != MdeException.OK) {
            String detail = (response != null) ? response : ("status " + status);
            throw new MdeException(status, "invokeSync failed: " + detail);
        }
        return response;
    }

    // ---- Phase 2B: QuickJS diagnostics ----

    /** @return the fallback code of the last catalog commit (0 = no fallback) */
    public int lastFallbackCode() throws MdeException {
        return backend.lastFallbackCode(ensureOpen("lastFallbackCode"));
    }

    /** @return the reason of the last catalog fallback ({@code ""} when none) */
    public String lastFallbackReason() throws MdeException {
        long current = ensureOpen("lastFallbackReason");
        int[] outStatus = new int[1];
        String reason = backend.lastFallbackReason(current, outStatus);
        if (outStatus[0] != MdeException.OK) {
            throw new MdeException(outStatus[0], "lastFallbackReason failed: status " + outStatus[0]);
        }
        return reason;
    }

    /**
     * Asks the background worker to re-sync the catalog; {@code force} bypasses the refresh throttle.
     * @return the {@code mde_status_t}; {@code MDE_ERR_NOT_READY} (4) without a catalog provider
     */
    public int triggerBackgroundRefresh(boolean force) throws MdeException {
        long current = ensureOpen("triggerBackgroundRefresh");
        return backend.triggerBackgroundRefresh(current, force);
    }

    /** @return {@code true} when the loaded catalog exposes {@code api} on {@code ability} */
    public boolean isAbilityCallable(String ability, String api) throws MdeException {
        long current = ensureOpen("isAbilityCallable");
        if (ability == null) throw new MdeException(MdeException.INVALID_ARG, "ability == null");
        if (api == null) throw new MdeException(MdeException.INVALID_ARG, "api == null");
        return backend.isAbilityCallable(current, ability, api);
    }

    /**
     * @return the semver of the loaded {@code ability}
     * @throws MdeException NOT_FOUND (5) when the catalog lacks the ability, NOT_READY (4) until it has been evaluated
     */
    public String loadedVersion(String ability) throws MdeException {
        long current = ensureOpen("loadedVersion");
        if (ability == null) throw new MdeException(MdeException.INVALID_ARG, "ability == null");
        int[] outStatus = new int[1];
        String version = backend.loadedVersion(current, ability, outStatus);
        if (outStatus[0] != MdeException.OK) {
            throw new MdeException(outStatus[0], "loadedVersion failed: status " + outStatus[0]);
        }
        return version;
    }

    /**
     * Evaluates {@code source} as the QuickJS module {@code moduleKey}.
     * @param outError when non-empty, receives the JS error object as JSON (or {@code null} when the script ran)
     * @return the {@code mde_status_t}; {@code MDE_ERR_JS_EXCEPTION} (10) is the script's own failure, not an
     *         engine failure, so it is returned instead of thrown
     */
    public int evalScript(String moduleKey, String source, int timeoutMs, String[] outError) throws MdeException {
        long current = ensureOpen("evalScript");
        if (moduleKey == null) throw new MdeException(MdeException.INVALID_ARG, "moduleKey == null");
        if (source == null) throw new MdeException(MdeException.INVALID_ARG, "source == null");
        int[] outStatus = new int[1];
        String error = backend.evalScript(current, moduleKey, source, timeoutMs, outStatus);
        if (outError != null && outError.length > 0) outError[0] = error;
        int status = outStatus[0];
        if (status != MdeException.OK && status != MdeException.JS_EXCEPTION) {
            throw new MdeException(status, "evalScript failed: status " + status);
        }
        return status;
    }

    // ---- Phase 2B: Core Duplex Pump ----

    /** Installs (or clears) the host bridge; the pump host channel follows the installation. */
    public void setHostBridge(HostBridge bridge) throws MdeException {
        synchronized (channelLock) {
            hostBridge = bridge;
            bridgeChannel = bridge != null;
            syncChannels("setHostBridge");
        }
    }

    /** Installs (or clears) the catalog provider; the pump catalog channel follows the installation. */
    public void setCatalogProvider(CatalogProvider provider) throws MdeException {
        synchronized (channelLock) {
            catalogProvider = provider;
            catalogChannel = provider != null;
            syncChannels("setCatalogProvider");
        }
    }

    /** Installs (or clears) the listener for {@link #PUMP_OBSERVABILITY} messages. */
    public void setObservabilityListener(ObservabilityListener listener) {
        synchronized (channelLock) {
            observabilityListener = listener;
        }
    }

    /** Enables or disables non-blocking forwarding of structured observability events/metrics via the pump. */
    public void enableObservabilityPump(boolean enable) throws MdeException {
        long current = ensureOpen("enableObservabilityPump");
        int status = backend.pumpEnableObservability(current, enable);
        if (status != MdeException.OK) {
            throw new MdeException(status, "enableObservabilityPump failed: status " + status);
        }
    }

    /**
     * Starts a named daemon pump thread servicing messages until {@link #stopPumpLoop()}, {@link #close()}, or
     * {@link #PUMP_SHUTDOWN}. While running, manual {@link #pumpPoll(int)} throws {@code MDE_ERR_REENTRANT} (7).
     */
    public void startPumpLoop(final int pollTimeoutMs) {
        if (handle.get() == 0L) {
            return;
        }
        if (!pumpLoopRunning.compareAndSet(false, true)) {
            return;
        }
        pumpLoopStop.set(false);
        // Clamped to 1..1000ms so stopPumpLoop's 5s join always sees the loop leave pollOnce in time.
        final int effectiveTimeout = pollTimeoutMs > 0 ? Math.min(pollTimeoutMs, 1000) : 50;
        final long id = handle.get();
        Thread thread = new Thread(new Runnable() {
            @Override public void run() {
                try {
                    while (!pumpLoopStop.get() && handle.get() != 0L) {
                        int kind = pollOnce(effectiveTimeout);
                        if (kind == PUMP_SHUTDOWN) {
                            break;
                        }
                    }
                } catch (MdeException ignored) {
                    // Engine stopped or closed underneath the loop: exit cleanly.
                } finally {
                    pumpLoopRunning.set(false);
                }
            }
        }, "mde-pump-" + id);
        thread.setDaemon(true);
        pumpLoopThread = thread;
        thread.start();
    }

    /** Stops the background pump loop, skipping self-join if called from the pump thread itself. */
    public void stopPumpLoop() {
        pumpLoopStop.set(true);
        Thread thread = pumpLoopThread;
        pumpLoopThread = null;
        if (thread != null && thread != Thread.currentThread()) {
            try {
                thread.join(5000L);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            }
        }
        if (thread != null && thread.isAlive()) {
            return;   // still inside pollOnce: keep pumpLoopRunning=true so a second loop cannot start
        }
        pumpLoopRunning.set(false);
    }

    /**
     * Null-callback async invoke: the call runs on the engine while its events surface on the pump.
     * @param handler when non-null, receives every event of the call. The facade announces the call id itself
     *        (a generated one when the request carries none or an empty one), so the handler is registered and
     *        the event channel enabled before the engine sees the request
     * @return the call id the events are published under
     */
    public String invokeAsync(String requestJson, CallEventHandler handler) throws MdeException {
        long current = ensureOpen("invokeAsync");
        if (requestJson == null) throw new MdeException(MdeException.INVALID_ARG, "requestJson == null");
        String requested = requestedCallId(requestJson);
        String callId = requested;
        String dispatch = requestJson;
        if (requested == null || requested.isEmpty()) {
            Map<String, Object> request;
            try {
                request = MdeJson.parseObject(requestJson);
            } catch (MdeException malformed) {
                // F-c8a121d7d3ad: a request that is not a JSON object can never be announced, so report it
                // here instead of dispatching an unannounced call whose rejection surfaces as NOT_READY.
                throw new MdeException(MdeException.MALFORMED_JSON,
                        "invokeAsync failed: request is not a JSON object: " + malformed.getMessage());
            }
            callId = facadeCallId();
            request.put("call_id", callId);
            dispatch = MdeJson.write(request);
        }
        synchronized (channelLock) {
            announce(callId, handler);
            try {
                syncChannels("invokeAsync");
            } catch (MdeException | RuntimeException failure) {
                retireLocked(callId, false);
                throw failure;
            }
        }
        int[] outStatus = new int[1];
        String returned;
        try {
            returned = backend.invokeAsync(current, dispatch, outStatus);
        } catch (RuntimeException failure) {
            retire(callId, true);
            throw failure;
        }
        int status = outStatus[0];
        if (status != MdeException.OK) {
            retire(callId, true);
            throw new MdeException(status, "invokeAsync failed: status " + status);
        }
        if (returned != null && !returned.isEmpty() && !returned.equals(callId)) {
            synchronized (channelLock) {
                rename(callId, returned, handler != null);
            }
            callId = returned;
        }
        return callId;
    }

    /**
     * Services at most one pump message on the calling thread: CALL_EVENT goes to the call's handler, HOST_SYNC
     * to {@link HostBridge#invokeSync} (replied immediately), HOST_ASYNC to {@link HostBridge#invokeAsync} (the
     * host answers through {@link #replyHost}), CATALOG_FETCH / ARTIFACT_LOAD to the {@link CatalogProvider}.
     * @return {@code true} when a message was serviced, {@code false} when the pump was idle
     */
    public boolean pumpPoll(int timeoutMs) throws MdeException {
        if (pumpLoopRunning.get() && Thread.currentThread() != pumpLoopThread) {
            throw new MdeException(MdeException.REENTRANT, "pumpPoll rejected: background pump loop is running");
        }
        return pollOnce(timeoutMs) != PUMP_NONE;
    }

    private int pollOnce(int timeoutMs) throws MdeException {
        long current = ensureOpen("pumpPoll");
        long[] info = new long[3];
        String payload = backend.pumpPoll(current, timeoutMs, info);
        int status = (int) info[0];
        if (status != MdeException.OK) throw new MdeException(status, "pumpPoll failed: status " + status);
        int kind = (int) info[1];
        long reqId = info[2];
        switch (kind) {
            case PUMP_NONE:
                return PUMP_NONE;
            case PUMP_CALL_EVENT:
                dispatchCallEvent(payload);
                return kind;
            case PUMP_HOST_SYNC:
                dispatchHostSync(current, reqId, payload);
                return kind;
            case PUMP_HOST_ASYNC:
                dispatchHostAsync(current, reqId, payload);
                return kind;
            case PUMP_CATALOG_FETCH:
                dispatchCatalogFetch(current, reqId);
                return kind;
            case PUMP_ARTIFACT_LOAD:
                dispatchArtifactLoad(current, reqId, payload);
                return kind;
            case PUMP_OBSERVABILITY:
                dispatchObservability(payload);
                return kind;
            default:
                return kind;  // SHUTDOWN: the engine stopped on its own; close() finishes the job
        }
    }

    private void dispatchObservability(String payload) {
        ObservabilityListener listener;
        synchronized (channelLock) {
            listener = observabilityListener;
        }
        if (listener == null) {
            return;
        }
        try {
            listener.onObservabilityEvent(payload == null ? "{}" : payload);
        } catch (RuntimeException ignored) {
            // Listener failures must never kill the pump loop.
        }
    }

    /** Answers a {@link HostBridge#invokeAsync} request; terminal envelopes retire {@code reqId}. */
    public int replyHost(long reqId, int status, String envelopeJson) throws MdeException {
        long current = ensureOpen("replyHost");
        int replied = backend.pumpReplyHost(current, reqId, status, envelopeJson == null ? "" : envelopeJson);
        repliedOrThrow(replied, "replyHost");
        return replied;  // OK here: every other status threw
    }

    /**
     * Cancels an async call; its handler (if any) receives the terminal error event on the next pumpPoll. The
     * handler stays registered until that event is delivered: a terminal result may already be queued when the
     * engine answers {@code MDE_ERR_NOT_FOUND}, and that event must still reach the handler.
     * @return the {@code mde_status_t}; {@code MDE_ERR_NOT_FOUND} (5) for unknown / finished calls
     */
    public int cancelCall(String callId) throws MdeException {
        long current = ensureOpen("cancelCall");
        if (callId == null) throw new MdeException(MdeException.INVALID_ARG, "callId == null");
        int status = backend.cancelCall(current, callId);
        if (status != MdeException.OK && status != MdeException.NOT_FOUND) {
            throw new MdeException(status, "cancelCall failed: status " + status);
        }
        return status;
    }

    /**
     * Blocks until the catalog commits (never call on the pump thread: CATALOG_FETCH needs the pump).
     * @param outOutcome receives {@code {mde_sync_outcome_t, fallback_code}}
     * @return the {@code mde_sync_outcome_t}
     */
    public int syncCatalog(int timeoutMs, int[] outOutcome) throws MdeException {
        long current = ensureOpen("syncCatalog");
        int status = backend.syncCatalog(current, timeoutMs, outOutcome);
        if (status != MdeException.OK) throw new MdeException(status, "syncCatalog failed: status " + status);
        return (outOutcome == null || outOutcome.length == 0) ? SYNC_NOT_READY : outOutcome[0];
    }

    @Override public void close() {
        pumpLoopStop.set(true);
        long current = handle.getAndSet(0L);
        if (current != 0L) backend.destroy(current);
        stopPumpLoop();
        synchronized (channelLock) {
            handlers.clear();
            liveCalls.clear();
            observabilityListener = null;
            eventChannel = false;
        }
    }

    private static String facadeCallId() {
        return "mde-facade-" + Long.toUnsignedString(FACADE_CALL_SEQUENCE.incrementAndGet());
    }

    /**
     * Registers {@code handler} behind the calls already announced under {@code callId} and opens the event
     * channel (the caller holds {@link #channelLock}).
     */
    private void announce(String callId, CallEventHandler handler) {
        if (handler != null) handlers.computeIfAbsent(callId, id -> new ArrayDeque<>()).addLast(handler);
        liveCalls.merge(callId, 1, Integer::sum);
        eventChannel = true;
    }

    /**
     * The engine renamed the call announced as {@code from} to {@code to}: its registration (the newest one
     * under the id, present only when it had a handler) follows, while an earlier twin stays behind
     * (the caller holds {@link #channelLock}).
     */
    private void rename(String from, String to, boolean hadHandler) {
        if (hadHandler) {
            ArrayDeque<CallEventHandler> queue = handlers.get(from);
            if (queue != null) {
                CallEventHandler moved = queue.pollLast();  // the call just dispatched announced last
                if (queue.isEmpty()) handlers.remove(from);
                if (moved != null) handlers.computeIfAbsent(to, id -> new ArrayDeque<>()).addLast(moved);
            }
        }
        dropLive(from);
        liveCalls.merge(to, 1, Integer::sum);
    }

    /** Retires the oldest live call of {@code callId}; see {@link #retireLocked(String, boolean)}. */
    private void retire(String callId, boolean resync) {
        synchronized (channelLock) {
            retireLocked(callId, resync);
        }
    }

    /**
     * Retires the oldest live call of {@code callId} (the caller holds {@link #channelLock}): a terminal event
     * belongs to exactly one call, so a superseded call's error never takes the handler of the twin that
     * superseded it. With {@code resync} the pump channel flags are re-asserted (best effort) when no live
     * call remains, so the host channel drops with the last one.
     */
    private void retireLocked(String callId, boolean resync) {
        ArrayDeque<CallEventHandler> queue = handlers.get(callId);
        if (queue != null) {
            queue.pollFirst();
            if (queue.isEmpty()) handlers.remove(callId);
        }
        dropLive(callId);
        eventChannel = !liveCalls.isEmpty();
        if (resync && liveCalls.isEmpty()) resyncChannels();
    }

    private void dropLive(String callId) {
        Integer live = liveCalls.get(callId);
        if (live == null || live <= 1) liveCalls.remove(callId);
        else liveCalls.put(callId, live - 1);
    }

    /**
     * Best-effort channel re-assertion for teardown paths; the next explicit sync reports a failure
     * (the caller holds {@link #channelLock}).
     */
    private void resyncChannels() {
        long current = handle.get();
        if (current == 0L) return;
        try {
            backend.pumpEnable(current, eventChannel || bridgeChannel, catalogChannel);
        } catch (RuntimeException ignored) {
            // teardown never masks the outcome that preceded it
        }
    }

    private boolean repliedOrThrow(int status, String operation) throws MdeException {
        if (status != MdeException.OK) throw new MdeException(status, operation + " failed: status " + status);
        return true;
    }

    /** Re-asserts the absolute channel pair; the caller holds {@link #channelLock} so the flags cannot move under the call. */
    private void syncChannels(String operation) throws MdeException {
        long current = ensureOpen(operation);
        int status = backend.pumpEnable(current, eventChannel || bridgeChannel, catalogChannel);
        if (status != MdeException.OK) {
            throw new MdeException(status, operation + " failed: pumpEnable status " + status);
        }
    }

    /** The call id a request announces, so the handler can be registered before the call starts. */
    private static String requestedCallId(String requestJson) {
        try {
            return MdeJson.getString(MdeJson.parseObject(requestJson), "call_id");
        } catch (MdeException malformed) {
            return null;  // absent or malformed: invokeAsync decides between generating an id and rejecting
        }
    }

    private void dispatchCallEvent(String payload) throws MdeException {
        Map<String, Object> event = MdeJson.parseObject(payload);
        String callId = MdeJson.getString(event, "call_id");
        String kind = MdeJson.getString(event, "kind");
        boolean terminal = "result".equals(kind) || "error".equals(kind);
        CallEventHandler handler;
        synchronized (channelLock) {
            // the oldest live call under the id owns the event; a terminal one retires exactly that call
            ArrayDeque<CallEventHandler> queue = callId == null ? null : handlers.get(callId);
            handler = queue == null ? null : queue.peekFirst();
            if (callId != null && terminal) retireLocked(callId, true);
        }
        if (handler == null) return;
        int kindIndex = "result".equals(kind) ? 1 : ("error".equals(kind) ? 2 : 0);
        String name = MdeJson.getString(event, "event");
        handler.onEvent(callId, kindIndex, name == null ? "" : name, MdeJson.write(event.get("data")),
                (int) MdeJson.getLong(event, "status"));
    }

    private boolean dispatchCatalogFetch(long current, long reqId) throws MdeException {
        CatalogProvider provider;
        synchronized (channelLock) {
            provider = catalogProvider;
        }
        String json = null;
        int fallback = 0;
        if (provider != null) {
            try {
                json = provider.fetchCatalog();
            } catch (RuntimeException failure) {
                fallback = MdeException.INTERNAL;
            }
        }
        int replied = backend.pumpReplyCatalog(current, reqId, json == null ? SYNC_DOWNLOAD_FAILED : SYNC_OK, fallback,
                json == null ? "" : json);
        return repliedOrThrow(replied, "pumpReplyCatalog");
    }

    private boolean dispatchArtifactLoad(long current, long reqId, String payload) throws MdeException {
        Map<String, Object> request = MdeJson.parseObject(payload);
        String url = MdeJson.getString(request, "url");
        String md5 = MdeJson.getString(request, "md5");
        CatalogProvider provider;
        synchronized (channelLock) {
            provider = catalogProvider;
        }
        String script = null;
        int status = MdeException.NOT_FOUND;
        if (provider != null && url != null) {
            try {
                script = provider.loadArtifact(url, md5);
            } catch (RuntimeException failure) {
                status = MdeException.INTERNAL;
            }
        }
        int replied = backend.pumpReplyArtifact(current, reqId, script == null ? status : MdeException.OK,
                script == null ? "" : script);
        return repliedOrThrow(replied, "pumpReplyArtifact");
    }

    private void dispatchHostSync(long current, long reqId, String payload) throws MdeException {
        Map<String, Object> request = MdeJson.parseObject(payload);
        String ability = MdeJson.getString(request, "ability");
        String api = MdeJson.getString(request, "api");
        HostBridge bridge;
        synchronized (channelLock) {
            bridge = hostBridge;
        }
        String reply = null;
        int status = MdeException.HOST_BRIDGE;
        if (bridge != null) {
            try {
                reply = bridge.invokeSync(ability, api, MdeJson.write(request.get("params")));
                status = reply == null ? MdeException.HOST_BRIDGE : MdeException.OK;
            } catch (RuntimeException failure) {
                status = MdeException.HOST_BRIDGE;  // answered below instead of orphaning reqId
            }
        }
        int replied = backend.pumpReplyHost(current, reqId, status, reply == null ? "" : reply);
        repliedOrThrow(replied, "pumpReplyHost");
    }

    private void dispatchHostAsync(long current, long reqId, String payload) throws MdeException {
        Map<String, Object> request = MdeJson.parseObject(payload);
        HostBridge bridge;
        synchronized (channelLock) {
            bridge = hostBridge;
        }
        if (bridge == null) {
            repliedOrThrow(backend.pumpReplyHost(current, reqId, MdeException.HOST_BRIDGE, ""), "pumpReplyHost");
            return;
        }
        try {
            bridge.invokeAsync(MdeJson.getString(request, "ability"), MdeJson.getString(request, "api"),
                    MdeJson.write(request.get("params")), reqId);
        } catch (RuntimeException failure) {
            // the bridge never took the request: answer now instead of leaving reqId to time out
            repliedOrThrow(backend.pumpReplyHost(current, reqId, MdeException.HOST_BRIDGE, ""), "pumpReplyHost");
        }
    }

    private long ensureOpen(String operation) throws MdeException {
        long current = handle.get();
        if (current == 0L) throw new MdeException(MdeException.INVALID_ARG, operation + " rejected: engine is closed");
        return current;
    }
}
