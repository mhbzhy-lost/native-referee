package mde;

/**
 * Stateless JNI surface over core-managed {@code uint64_t} handles (Spec §4.6): forged, stale or zero handles
 * resolve to {@code MDE_ERR_INVALID_ARG} / {@code false} instead of dereferencing raw pointers.
 *
 * <p>Every {@code static native} declaration here is the single source of truth for the matching
 * {@code Java_mde_NativeEngine_*} export in {@code adapters/android/*.cpp}; the {@code javac -h} parity test
 * proves both sets stay identical. The Phase 2B block (handle-based Task 1 wrappers plus the Core Duplex Pump
 * entries) is implemented by {@code adapters/android/mde_android_handle_jni.cpp} and
 * {@code adapters/android/mde_android_pump_jni.cpp}; text is UTF-8 JSON in and out.
 */
public final class NativeEngine {

    private NativeEngine() {}

    /**
     * Loads {@code libmdenative.so} into the host JVM. Call once during application startup before invoking
     * any {@code NativeEngine} or {@code MdeDynamicEngine} entry (omitted from a static initializer so host
     * unit tests using {@code MockBackend} run without loading a native library).
     */
    public static void loadNativeLibrary() {
        System.loadLibrary("mdenative");
    }

    // ---- Phase 2A sync surface (adapters/android/mde_android_engine_jni.cpp) ----

    /** @return a positive engine handle, or {@code 0} when the config was rejected */
    public static native long create(String configJson);

    /** Destroys the engine behind {@code handle}; invalid or stale handles are ignored. */
    public static native void destroy(long handle);

    /** @return the {@code mde_status_t} of the catalog apply */
    public static native int applyCatalogJson(long handle, String catalogJson);

    /** @return the {@code mde_status_t} of the catalog clear */
    public static native int clearCatalog(long handle);

    public static native boolean isReady(long handle);

    public static native boolean hasAbility(long handle, String ability);

    /**
     * @param outStatus when non-empty, receives the {@code mde_status_t} of the call in {@code outStatus[0]}
     * @return the response envelope, or {@code null} when the call did not produce a response
     */
    public static native String invokeSync(long handle, String requestJson, int timeoutMs, int[] outStatus);

    // ---- Phase 2B handle surface (uint64 handles only; adapters/android/mde_android_handle_jni.cpp) ----

    /** @return a positive engine handle, or {@code 0} when the config was rejected */
    public static native long createEngineHandle(String configJson);

    /** @return the {@code mde_status_t} of the destroy; invalid or stale handles yield {@code MDE_ERR_INVALID_ARG} */
    public static native int destroyEngineHandle(long handle);

    public static native int applyCatalogJsonHandle(long handle, String catalogJson);

    public static native int clearCatalogHandle(long handle);

    public static native boolean isReadyHandle(long handle);

    public static native boolean hasAbilityHandle(long handle, String ability);

    /** @param outStatus receives the {@code mde_status_t} in {@code outStatus[0]}; @return the response envelope or {@code null} */
    public static native String invokeSyncHandle(long handle, String requestJson, int timeoutMs, int[] outStatus);

    /** @return {@code true} when the loaded catalog exposes {@code api} on {@code ability} */
    public static native boolean isAbilityCallable(long handle, String ability, String api);

    /** @param outStatus receives the {@code mde_status_t}; @return the semver of the loaded ability, or {@code null} */
    public static native String loadedVersion(long handle, String ability, int[] outStatus);

    /** @return the fallback code of the last catalog commit (0 = no fallback) */
    public static native int lastFallbackCode(long handle);

    /**
     * @param outStatus receives the {@code mde_status_t}; @return the reason of the last catalog fallback
     *        ({@code ""} when none), or {@code null} for a stale handle
     */
    public static native String lastFallbackReason(long handle, int[] outStatus);

    /**
     * Asks the background worker to re-sync the catalog; {@code force} bypasses the refresh throttle.
     * @return the {@code mde_status_t}; {@code MDE_ERR_NOT_READY} (4) without a catalog provider
     */
    public static native int triggerBackgroundRefresh(long handle, boolean force);

    /**
     * Null-callback async invoke: events are published as CALL_EVENT on the pump (host channel required).
     * @param outStatus receives the {@code mde_status_t}; @return the call id, or {@code null} when rejected
     */
    public static native String invokeAsync(long handle, String requestJson, int[] outStatus);

    /** @return the {@code mde_status_t}; {@code MDE_ERR_NOT_FOUND} for unknown / finished calls */
    public static native int cancelCall(long handle, String callId);

    /**
     * Evaluates {@code source} as the QuickJS module {@code moduleKey}.
     * @param outStatus receives the {@code mde_status_t}; @return the JS error object as JSON, or {@code null} when it ran
     */
    public static native String evalScript(long handle, String moduleKey, String source, int timeoutMs, int[] outStatus);

    /**
     * Blocks until the catalog commits; answer CATALOG_FETCH from another thread through {@link #pumpPoll}.
     * @param outOutcome receives {@code {mde_sync_outcome_t, fallback_code}}
     * @return the {@code mde_status_t} of the request
     */
    public static native int syncCatalog(long handle, int timeoutMs, int[] outOutcome);

    /** @return the {@code mde_status_t}; the flags are absolute (a cleared channel fails its pending requests) */
    public static native int pumpEnable(long handle, boolean host, boolean catalog);

    /** Enables or disables non-blocking forwarding of structured observability events/metrics via the pump. */
    public static native int pumpEnableObservability(long handle, boolean enable);

    /**
     * @param outInfo receives {@code {mde_status_t, mde_pump_message_kind_t, req_id}} (req_id is 0 when idle)
     * @return the payload JSON of the message, or {@code null} when idle or on error
     */
    public static native String pumpPoll(long handle, int timeoutMs, long[] outInfo);

    /** @return the {@code mde_status_t}; {@code MDE_ERR_NOT_FOUND} for late, duplicate or cancelled requests */
    public static native int pumpReplyHost(long handle, long reqId, int status, String envelopeJson);

    public static native int pumpReplyCatalog(long handle, long reqId, int outcome, int fallbackCode, String catalogJson);

    public static native int pumpReplyArtifact(long handle, long reqId, int status, String script);
}
