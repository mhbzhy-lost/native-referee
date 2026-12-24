import mde.MdeDynamicEngine;
import mde.MdeException;
import mde.MdeJson;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * Pure-JVM contract test for the Android host facade (Spec §2.2). Every call is driven through a scripted
 * {@link MdeDynamicEngine.Backend} so no native library has to be loaded into a non-ASan {@code java}.
 * Phase 2B adds the pump scenario: HostBridge / CatalogProvider dispatch, async handlers, cancel, evalScript,
 * the QuickJS diagnostics and the MdeJson reader/writer the dispatch relies on. The review fix pass adds the
 * ordering / lifetime contracts: handlers are registered before the engine sees the call, cancelCall keeps them
 * until the terminal event is delivered, the event channel follows the live calls and throwing host components
 * still get their request answered.
 */
public final class AndroidFacadeTest {

    private static final int STATUS_OK = 0;
    private static final int STATUS_INVALID_ARG = 1;
    private static final int STATUS_MALFORMED_JSON = 2;
    private static final int STATUS_NOT_READY = 4;
    private static final int STATUS_NOT_FOUND = 5;
    private static final int STATUS_REENTRANT = 7;
    private static final int STATUS_JS_EXCEPTION = 10;
    private static final int STATUS_ENGINE_STOPPED = 11;
    private static final int SYNC_NOT_READY = 2;

    private static int checks;

    private AndroidFacadeTest() {}

    /** A facade call that may fail with {@link MdeException}. */
    private interface Action {
        void run() throws MdeException;
    }

    /** Scripted Backend: records every call so the test can assert exactly what crossed the seam. */
    private static final class MockBackend implements MdeDynamicEngine.Backend {
        long nextHandle = 7L;
        int applyStatus = STATUS_OK;
        int clearStatus = STATUS_OK;
        int invokeStatus = STATUS_OK;
        String response = "{}";
        String lastRequest;
        String lastAbility;
        String lastApi;
        String lastCallId;
        String lastEvalSource;
        int lastTimeout = -1;
        int lastEvalTimeout = -1;
        int lastPollTimeout = -1;
        final List<Long> destroyed = new ArrayList<>();
        // Phase 2B script
        boolean callable = true;
        String version = "1.2.3";
        int versionStatus = STATUS_OK;
        String fallbackReason = "";
        int reasonStatus = STATUS_OK;
        int refreshStatus = STATUS_OK;
        boolean lastForce;
        String asyncCallId = "call-1";
        int asyncStatus = STATUS_OK;
        int cancelStatus = STATUS_OK;
        Runnable invokeHook;  // runs inside invokeAsync, after the request was recorded
        String evalError;
        int evalStatus = STATUS_OK;
        int syncCatalogStatus = STATUS_OK;
        int syncFallback = 7;
        int pumpEnableStatus = STATUS_OK;
        boolean enableHost;
        boolean enableCatalog;
        boolean enableObservability;
        int pollStatus = STATUS_OK;
        int replyStatus = STATUS_OK;
        final List<long[]> pumpMessages = new ArrayList<>();  // {kind, reqId}
        final List<String> pumpPayloads = new ArrayList<>();
        final List<String> hostReplies = new ArrayList<>();  // "reqId:status:envelope"
        final List<String> catalogReplies = new ArrayList<>();  // "reqId:outcome:fallback:json"
        final List<String> artifactReplies = new ArrayList<>();  // "reqId:status:script"

        @Override public long create(String configJson) { return nextHandle; }
        @Override public void destroy(long handle) { destroyed.add(handle); }
        @Override public int applyCatalogJson(long handle, String catalogJson) { return applyStatus; }
        @Override public int clearCatalog(long handle) { return clearStatus; }
        @Override public boolean isReady(long handle) { return true; }
        @Override public boolean hasAbility(long handle, String ability) {
            lastAbility = ability;
            return ability != null && !ability.isEmpty();
        }
        @Override public String invokeSync(long handle, String requestJson, int timeoutMs, int[] outStatus) {
            lastRequest = requestJson;
            lastTimeout = timeoutMs;
            if (outStatus != null && outStatus.length > 0) outStatus[0] = invokeStatus;
            return response;
        }
        @Override public long createEngineHandle(String configJson) { return nextHandle; }
        @Override public int destroyEngineHandle(long handle) { destroyed.add(handle); return STATUS_OK; }
        @Override public int applyCatalogJsonHandle(long handle, String catalogJson) { return applyStatus; }
        @Override public int clearCatalogHandle(long handle) { return clearStatus; }
        @Override public boolean isReadyHandle(long handle) { return true; }
        @Override public boolean hasAbilityHandle(long handle, String ability) { return !ability.isEmpty(); }
        @Override public String invokeSyncHandle(long handle, String requestJson, int timeoutMs, int[] outStatus) {
            return invokeSync(handle, requestJson, timeoutMs, outStatus);
        }
        @Override public boolean isAbilityCallable(long handle, String ability, String api) {
            lastAbility = ability;
            lastApi = api;
            return callable;
        }
        @Override public String loadedVersion(long handle, String ability, int[] outStatus) {
            lastAbility = ability;
            outStatus[0] = versionStatus;
            return version;
        }
        @Override public int lastFallbackCode(long handle) { return 0; }
        @Override public String lastFallbackReason(long handle, int[] outStatus) {
            outStatus[0] = reasonStatus;
            return fallbackReason;
        }
        @Override public int triggerBackgroundRefresh(long handle, boolean force) {
            lastForce = force;
            return refreshStatus;
        }
        @Override public String invokeAsync(long handle, String requestJson, int[] outStatus) {
            lastRequest = requestJson;
            if (invokeHook != null) invokeHook.run();
            outStatus[0] = asyncStatus;
            return asyncCallId;
        }
        @Override public int cancelCall(long handle, String callId) {
            lastCallId = callId;
            return cancelStatus;
        }
        @Override public String evalScript(long handle, String moduleKey, String source, int timeoutMs, int[] outStatus) {
            lastEvalSource = source;
            lastEvalTimeout = timeoutMs;
            outStatus[0] = evalStatus;
            return evalError;
        }
        @Override public int syncCatalog(long handle, int timeoutMs, int[] outOutcome) {
            outOutcome[0] = STATUS_OK;
            outOutcome[1] = syncFallback;
            return syncCatalogStatus;
        }
        @Override public int pumpEnable(long handle, boolean host, boolean catalog) {
            enableHost = host;
            enableCatalog = catalog;
            return pumpEnableStatus;
        }
        @Override public int pumpEnableObservability(long handle, boolean enable) {
            enableObservability = enable;
            return pumpEnableStatus;
        }
        @Override public String pumpPoll(long handle, int timeoutMs, long[] outInfo) {
            lastPollTimeout = timeoutMs;
            outInfo[0] = pollStatus;
            outInfo[1] = 0L;
            outInfo[2] = 0L;
            if (pollStatus != STATUS_OK || pumpMessages.isEmpty()) return null;
            long[] message = pumpMessages.remove(0);
            outInfo[1] = message[0];
            outInfo[2] = message[1];
            return pumpPayloads.remove(0);
        }
        @Override public int pumpReplyHost(long handle, long reqId, int status, String envelopeJson) {
            hostReplies.add(reqId + ":" + status + ":" + envelopeJson);
            return replyStatus;
        }
        @Override public int pumpReplyCatalog(long handle, long reqId, int outcome, int fallbackCode, String catalogJson) {
            catalogReplies.add(reqId + ":" + outcome + ":" + fallbackCode + ":" + catalogJson);
            return STATUS_OK;
        }
        @Override public int pumpReplyArtifact(long handle, long reqId, int status, String script) {
            artifactReplies.add(reqId + ":" + status + ":" + script);
            return STATUS_OK;
        }

        void script(long kind, long reqId, String payload) {
            pumpMessages.add(new long[] {kind, reqId});
            pumpPayloads.add(payload);
        }
    }

    private static void check(boolean condition, String what) {
        checks++;
        if (!condition) throw new AssertionError(what);
    }

    private static void expectOk(String what, Action action) {
        checks++;
        try {
            action.run();
        } catch (MdeException e) {
            throw new AssertionError(what + ": unexpected MdeException " + e.code() + " " + e.getMessage());
        }
    }

    private static String callIdOf(String requestJson) {
        try {
            return MdeJson.getString(MdeJson.parseObject(requestJson), "call_id");
        } catch (MdeException e) {
            throw new AssertionError("dispatched request is not a JSON object: " + requestJson);
        }
    }

    private static void await(CountDownLatch latch) {
        try {
            check(latch.await(5, TimeUnit.SECONDS), "latch is released in time");
        } catch (InterruptedException e) {
            throw new AssertionError(e);
        }
    }

    private static MdeDynamicEngine open(MdeDynamicEngine.Backend backend, String configJson) {
        checks++;
        try {
            return new MdeDynamicEngine(backend, configJson);
        } catch (MdeException e) {
            throw new AssertionError("open failed: " + e.code() + " " + e.getMessage());
        }
    }

    private static MdeException expectFailure(int expectedCode, String what, Action action) {
        checks++;
        try {
            action.run();
        } catch (MdeException e) {
            check(e.code() == expectedCode, what + ": expected code " + expectedCode + ", got " + e.code());
            check(e.getMessage() != null && !e.getMessage().isEmpty(), what + ": message must be non-empty");
            return e;
        }
        throw new AssertionError(what + ": expected MdeException " + expectedCode + ", call succeeded");
    }

    private static void lifecycle_and_idempotent_close() {
        MockBackend backend = new MockBackend();
        MdeDynamicEngine engine = open(backend, "{\"app_id\":\"demo\"}");
        check(!engine.isClosed(), "fresh engine is open");
        check(engine.rawHandle() == 7L, "handle comes from the backend");
        expectOk("isReady", () -> check(engine.isReady(), "isReady mirrors the backend"));
        expectOk("hasAbility", () -> check(engine.hasAbility("demo.ability"), "hasAbility mirrors the backend"));
        check("demo.ability".equals(backend.lastAbility), "ability name crosses the seam unchanged");
        expectOk("applyCatalogJson", () -> engine.applyCatalogJson("[{\"id\":\"c1\"}]"));
        expectOk("clearCatalog", engine::clearCatalog);
        expectOk("invokeSync", () -> check("{}".equals(engine.invokeSync("{\"ability\":\"demo.ability\"}", 250)),
                "invokeSync returns the backend response"));
        check(backend.lastTimeout == 250, "timeout crosses the seam unchanged");
        expectOk("lastFallbackCode", () -> check(engine.lastFallbackCode() == 0, "lastFallbackCode mirrors the backend"));
        engine.close();
        engine.close();
        check(engine.isClosed(), "closed engine reports isClosed");
        check(engine.rawHandle() == 0L, "closed engine exposes handle 0");
        check(backend.destroyed.equals(Arrays.asList(7L)), "close() destroys exactly once (idempotent)");
    }

    private static void closed_handle_rejection() {
        MockBackend backend = new MockBackend();
        MdeDynamicEngine engine = open(backend, "{}");
        engine.close();
        expectFailure(STATUS_INVALID_ARG, "invokeSync after close", () -> engine.invokeSync("{}", 10));
        expectFailure(STATUS_INVALID_ARG, "applyCatalogJson after close", () -> engine.applyCatalogJson("[]"));
        expectFailure(STATUS_INVALID_ARG, "clearCatalog after close", engine::clearCatalog);
        expectFailure(STATUS_INVALID_ARG, "isReady after close", () -> engine.isReady());
        expectFailure(STATUS_INVALID_ARG, "hasAbility after close", () -> engine.hasAbility("demo.ability"));
        expectFailure(STATUS_INVALID_ARG, "invokeAsync after close", () -> engine.invokeAsync("{}", null));
        expectFailure(STATUS_INVALID_ARG, "pumpPoll after close", () -> engine.pumpPoll(1));
        expectFailure(STATUS_INVALID_ARG, "replyHost after close", () -> engine.replyHost(1L, STATUS_OK, "{}"));
        expectFailure(STATUS_INVALID_ARG, "cancelCall after close", () -> engine.cancelCall("c"));
        expectFailure(STATUS_INVALID_ARG, "evalScript after close", () -> engine.evalScript("m", "1", 1, new String[1]));
        expectFailure(STATUS_INVALID_ARG, "syncCatalog after close", () -> engine.syncCatalog(1, new int[2]));
        expectFailure(STATUS_INVALID_ARG, "isAbilityCallable after close", () -> engine.isAbilityCallable("a", "b"));
        expectFailure(STATUS_INVALID_ARG, "loadedVersion after close", () -> engine.loadedVersion("a"));
        expectFailure(STATUS_INVALID_ARG, "lastFallbackCode after close", () -> engine.lastFallbackCode());
        expectFailure(STATUS_INVALID_ARG, "lastFallbackReason after close", () -> engine.lastFallbackReason());
        expectFailure(STATUS_INVALID_ARG, "triggerBackgroundRefresh after close", () -> engine.triggerBackgroundRefresh(true));
        expectFailure(STATUS_INVALID_ARG, "setHostBridge after close", () -> engine.setHostBridge(null));
        expectFailure(STATUS_INVALID_ARG, "setCatalogProvider after close", () -> engine.setCatalogProvider(null));
        check(backend.lastRequest == null, "a closed engine never reaches the backend");
        check(backend.lastAbility == null, "a closed engine never forwards ability names");
        check(backend.destroyed.equals(Arrays.asList(7L)), "rejections do not destroy twice");
    }

    private static void error_code_propagation() {
        MockBackend backend = new MockBackend();
        MdeDynamicEngine engine = open(backend, "{}");
        backend.invokeStatus = STATUS_NOT_FOUND;
        backend.response = "{\"ok\":false,\"code\":5}";
        MdeException notFound =
                expectFailure(STATUS_NOT_FOUND, "invokeSync NOT_FOUND", () -> engine.invokeSync("{\"ability\":\"missing\"}", 10));
        check(notFound.getMessage().contains("\"code\":5"), "the error response is carried in the message");
        backend.response = null;
        expectFailure(STATUS_NOT_FOUND, "invokeSync NOT_FOUND without response", () -> engine.invokeSync("{}", 10));
        backend.applyStatus = STATUS_MALFORMED_JSON;
        expectFailure(STATUS_MALFORMED_JSON, "applyCatalogJson MALFORMED_JSON", () -> engine.applyCatalogJson("[]"));
        backend.clearStatus = STATUS_MALFORMED_JSON;
        expectFailure(STATUS_MALFORMED_JSON, "clearCatalog MALFORMED_JSON", engine::clearCatalog);
        backend.invokeStatus = STATUS_OK;
        backend.response = "{}";
        expectOk("invokeSync after failures", () -> check("{}".equals(engine.invokeSync("{}", 10)),
                "OK status returns the response"));
        check(!engine.isClosed(), "failures leave the engine usable");
        engine.close();
    }

    private static void utf8_emoji_passthrough() {
        MockBackend backend = new MockBackend();
        MdeDynamicEngine engine = open(backend, "{}");
        String request = "{\"ability\":\"演示.能力\",\"params\":{\"emoji\":\"😀🚀\",\"text\":\"héllo wörld\"}}";
        String response = "{\"data\":{\"echo\":\"😀 演示\",\"flag\":\"🇨🇳\"}}";
        backend.response = response;
        expectOk("invokeSync", () -> check(response.equals(engine.invokeSync(request, 500)),
                "response (emoji + CJK) is returned unchanged"));
        check(request.equals(backend.lastRequest), "request (emoji + CJK) crosses the seam unchanged");
        expectOk("hasAbility", () -> check(engine.hasAbility("演示.能力😀"), "ability with emoji is forwarded"));
        check("演示.能力😀".equals(backend.lastAbility), "ability with emoji crosses the seam unchanged");
        engine.close();
    }

    private static void argument_and_create_failures() {
        MockBackend backend = new MockBackend();
        expectFailure(STATUS_INVALID_ARG, "null backend", () -> new MdeDynamicEngine(null, "{}"));
        expectFailure(STATUS_INVALID_ARG, "null config", () -> new MdeDynamicEngine(backend, null));
        backend.nextHandle = 0L;
        expectFailure(STATUS_INVALID_ARG, "backend create failure", () -> new MdeDynamicEngine(backend, "{}"));
        backend.nextHandle = 9L;
        MdeDynamicEngine engine = open(backend, "{}");
        expectFailure(STATUS_INVALID_ARG, "null request", () -> engine.invokeSync(null, 10));
        expectFailure(STATUS_INVALID_ARG, "null catalog", () -> engine.applyCatalogJson(null));
        expectFailure(STATUS_INVALID_ARG, "null ability", () -> engine.hasAbility(null));
        check(backend.lastRequest == null, "null requests never reach the backend");
        expectFailure(STATUS_INVALID_ARG, "null async request", () -> engine.invokeAsync(null, null));
        expectFailure(STATUS_INVALID_ARG, "null callable ability", () -> engine.isAbilityCallable(null, "x"));
        expectFailure(STATUS_INVALID_ARG, "null callable api", () -> engine.isAbilityCallable("x", null));
        expectFailure(STATUS_INVALID_ARG, "null version ability", () -> engine.loadedVersion(null));
        expectFailure(STATUS_INVALID_ARG, "null cancel callId", () -> engine.cancelCall(null));
        expectFailure(STATUS_INVALID_ARG, "null eval moduleKey", () -> engine.evalScript(null, "1", 1, new String[1]));
        expectFailure(STATUS_INVALID_ARG, "null eval source", () -> engine.evalScript("m", null, 1, new String[1]));
        check(backend.lastRequest == null, "null async requests never reach the backend");
        engine.close();
    }

    /** Diagnostics, HostBridge / CatalogProvider dispatch, async handlers, cancel, evalScript, syncCatalog. */
    private static void phase2b_pump_facades() {
        MockBackend backend = new MockBackend();
        MdeDynamicEngine engine = open(backend, "{}");
        String[] outError = new String[1];
        int[] outOutcome = new int[2];

        // Diagnostics
        expectOk("isAbilityCallable", () -> check(engine.isAbilityCallable("calc", "compute"), "isAbilityCallable mirrors the backend"));
        check("calc".equals(backend.lastAbility) && "compute".equals(backend.lastApi), "callable query crosses the seam unchanged");
        backend.callable = false;
        expectOk("isAbilityCallable false", () -> check(!engine.isAbilityCallable("calc", "nope"), "missing api is not callable"));
        expectOk("loadedVersion", () -> check("1.2.3".equals(engine.loadedVersion("calc")), "loadedVersion returns the backend version"));
        backend.versionStatus = STATUS_NOT_FOUND;
        expectFailure(STATUS_NOT_FOUND, "loadedVersion NOT_FOUND", () -> engine.loadedVersion("missing"));
        // Phase 2C-1 parity: fallback reason + background refresh through the seam
        expectOk("lastFallbackReason empty", () -> check("".equals(engine.lastFallbackReason()), "empty reason is \"\" not null"));
        backend.fallbackReason = "md5 mismatch";
        expectOk("lastFallbackReason", () -> check("md5 mismatch".equals(engine.lastFallbackReason()), "reason crosses the seam unchanged"));
        backend.reasonStatus = STATUS_NOT_FOUND;
        expectFailure(STATUS_NOT_FOUND, "lastFallbackReason NOT_FOUND", () -> engine.lastFallbackReason());
        backend.reasonStatus = STATUS_OK;
        backend.refreshStatus = STATUS_NOT_READY;
        expectOk("triggerBackgroundRefresh", () -> check(engine.triggerBackgroundRefresh(true) == STATUS_NOT_READY, "refresh returns the backend status"));
        check(backend.lastForce, "force flag crosses the seam unchanged");
        expectOk("triggerBackgroundRefresh throttled", () -> engine.triggerBackgroundRefresh(false));
        check(!backend.lastForce, "force=false crosses the seam unchanged");
        backend.refreshStatus = STATUS_OK;

        // Bridge / provider install drives the absolute channel flags
        final List<String> bridgeSync = new ArrayList<>();
        final List<Long> bridgeAsync = new ArrayList<>();
        expectOk("setHostBridge", () -> engine.setHostBridge(new MdeDynamicEngine.HostBridge() {
            @Override public String invokeSync(String ability, String api, String paramsJson) {
                bridgeSync.add(ability + "/" + api + " " + paramsJson);
                return "{\"status_code\":0,\"type\":\"ok\",\"error_code\":0,\"message\":\"\",\"data\":{\"value\":\"v1\"}}";
            }
            @Override public void invokeAsync(String ability, String api, String paramsJson, long reqId) {
                bridgeAsync.add(reqId);
            }
        }));
        check(backend.enableHost && !backend.enableCatalog, "setHostBridge enables only the host channel");
        expectOk("setCatalogProvider", () -> engine.setCatalogProvider(new MdeDynamicEngine.CatalogProvider() {
            @Override public String fetchCatalog() { return "{\"pages\":[]}"; }
        }));
        check(backend.enableCatalog, "setCatalogProvider enables the catalog channel");

        // Async invoke: the handler is registered under the announced call id and events reach it
        final List<String> events = new ArrayList<>();
        expectOk("invokeAsync", () -> check("call-1".equals(engine.invokeAsync(
                "{\"call_id\":\"call-1\",\"ability\":\"calc\",\"api\":\"compute\"}", (callId, kind, name, data, status) ->
                events.add(callId + ":" + kind + ":" + name + ":" + data + ":" + status))), "invokeAsync returns the call id"));
        check(backend.enableHost, "invokeAsync keeps the event channel enabled");
        backend.script(1L, 0L, "{\"call_id\":\"call-1\",\"kind\":\"named\",\"event\":\"progress\",\"data\":{\"pct\":10},\"status\":0}");
        expectOk("pumpPoll CALL_EVENT", () -> check(engine.pumpPoll(5), "pumpPoll serviced a CALL_EVENT"));
        backend.script(1L, 0L, "{\"call_id\":\"call-1\",\"kind\":\"result\",\"event\":\"result\",\"data\":{\"value\":42},\"status\":0}");
        expectOk("pumpPoll terminal", () -> check(engine.pumpPoll(0), "pumpPoll serviced the terminal event"));
        check(backend.lastPollTimeout == 0, "pumpPoll forwards the timeout");
        check(events.equals(Arrays.asList("call-1:0:progress:{\"pct\":10}:0", "call-1:1:result:{\"value\":42}:0")),
                "handler receives named then result events: " + events);
        backend.script(1L, 0L, "{\"call_id\":\"call-1\",\"kind\":\"error\",\"event\":\"result\",\"data\":\"late\",\"status\":9}");
        expectOk("pumpPoll after terminal", () -> check(engine.pumpPoll(0), "events after the terminal one are dropped silently"));
        check(events.size() == 2, "a terminal event retires the handler");

        // HOST_SYNC: the bridge answers, the facade replies on the pump
        backend.script(2L, 11L, "{\"ability\":\"rev\",\"api\":\"read\",\"params\":{\"id\":\"i1\",\"nested\":[1,\"😀\"]}}");
        expectOk("pumpPoll HOST_SYNC", () -> check(engine.pumpPoll(5), "pumpPoll serviced a HOST_SYNC"));
        check(bridgeSync.equals(Arrays.asList("rev/read {\"id\":\"i1\",\"nested\":[1,\"😀\"]}")),
                "params are re-serialized for the bridge: " + bridgeSync);
        check(backend.hostReplies.equals(Arrays.asList(
                "11:0:{\"status_code\":0,\"type\":\"ok\",\"error_code\":0,\"message\":\"\",\"data\":{\"value\":\"v1\"}}")),
                "the bridge reply crosses the seam unchanged");

        // HOST_ASYNC: the bridge is asked; the host answers through replyHost
        backend.script(3L, 12L, "{\"call_id\":\"c\",\"ability\":\"files\",\"api\":\"read\",\"params\":{\"path\":\"a.bin\"}}");
        expectOk("pumpPoll HOST_ASYNC", () -> check(engine.pumpPoll(5), "pumpPoll serviced a HOST_ASYNC"));
        check(bridgeAsync.equals(Arrays.asList(12L)), "the bridge receives the request id");
        expectOk("replyHost", () -> check(engine.replyHost(12L, STATUS_OK, "{\"status_code\":1,\"data\":{\"received\":10}}") == STATUS_OK,
                "replyHost returns OK"));
        check(backend.hostReplies.get(1).equals("12:0:{\"status_code\":1,\"data\":{\"received\":10}}"), "replyHost forwards the envelope");
        backend.replyStatus = STATUS_NOT_FOUND;
        expectFailure(STATUS_NOT_FOUND, "replyHost late", () -> engine.replyHost(12L, STATUS_OK, "{}"));
        backend.replyStatus = STATUS_OK;

        // Without a bridge the facade fails the reverse call with HOST_BRIDGE
        expectOk("clear host bridge", () -> engine.setHostBridge(null));
        check(!backend.enableHost, "clearing the bridge disables the host channel once no async call remains");
        backend.script(2L, 13L, "{\"ability\":\"rev\",\"api\":\"read\",\"params\":{}}");
        expectOk("pumpPoll HOST_SYNC without bridge", () -> check(engine.pumpPoll(5), "pumpPoll serviced a HOST_SYNC"));
        check(backend.hostReplies.get(2).equals("12:0:{}"), "the late replyHost is forwarded (and rejected by the core)");
        backend.script(3L, 14L, "{\"ability\":\"files\",\"api\":\"read\",\"params\":{}}");
        expectOk("pumpPoll HOST_ASYNC without bridge", () -> check(engine.pumpPoll(5), "pumpPoll serviced a HOST_ASYNC"));
        check(backend.hostReplies.subList(3, 5).equals(Arrays.asList("13:12:", "14:12:")), "no bridge -> HOST_BRIDGE reply for sync and async");

        // CATALOG_FETCH / ARTIFACT_LOAD go to the provider
        backend.script(4L, 15L, "{}");
        expectOk("pumpPoll CATALOG_FETCH", () -> check(engine.pumpPoll(5), "pumpPoll serviced a CATALOG_FETCH"));
        check(backend.catalogReplies.equals(Arrays.asList("15:0:0:{\"pages\":[]}")), "the fetched catalog is replied");
        backend.script(5L, 16L, "{\"url\":\"https://cdn.mde/x.js\",\"md5\":\"abc\"}");
        expectOk("pumpPoll ARTIFACT_LOAD", () -> check(engine.pumpPoll(5), "pumpPoll serviced an ARTIFACT_LOAD"));
        check(backend.artifactReplies.equals(Arrays.asList("16:5:")), "a provider without loadArtifact fails with NOT_FOUND");
        expectOk("artifact provider", () -> engine.setCatalogProvider(new MdeDynamicEngine.CatalogProvider() {
            @Override public String fetchCatalog() { return null; }
            @Override public String loadArtifact(String url, String md5) { return "export const x = '" + url + md5 + "';"; }
        }));
        backend.script(5L, 17L, "{\"url\":\"https://cdn.mde/y.js\",\"md5\":\"d41d8\"}");
        expectOk("pumpPoll ARTIFACT_LOAD with artifact", () -> check(engine.pumpPoll(5), "pumpPoll serviced an ARTIFACT_LOAD"));
        check(backend.artifactReplies.get(1).equals("17:0:export const x = 'https://cdn.mde/y.jsd41d8';"), "the artifact script is replied");
        backend.script(4L, 18L, "{}");
        expectOk("pumpPoll CATALOG_FETCH failed download", () -> check(engine.pumpPoll(5), "pumpPoll serviced a CATALOG_FETCH"));
        check(backend.catalogReplies.get(1).equals("18:3:0:"), "a null catalog maps to DOWNLOAD_FAILED");
        expectOk("pumpPoll idle", () -> check(!engine.pumpPoll(20), "an idle pump reports false"));

        // Malformed payloads surface as MALFORMED_JSON instead of reaching the host
        backend.script(1L, 0L, "[1,2]");
        expectFailure(STATUS_MALFORMED_JSON, "pumpPoll malformed payload", () -> engine.pumpPoll(1));
        backend.script(9L, 1L, "{}");
        expectOk("pumpPoll unknown kind", () -> check(engine.pumpPoll(1), "unknown kinds count as serviced"));
        backend.pollStatus = STATUS_REENTRANT;
        expectFailure(STATUS_REENTRANT, "pumpPoll REENTRANT", () -> engine.pumpPoll(1));
        backend.pollStatus = STATUS_OK;

        // Cancel: NOT_FOUND is an answer, other failures throw
        expectOk("cancelCall", () -> check(engine.cancelCall("call-1") == STATUS_OK, "cancelCall returns OK"));
        check("call-1".equals(backend.lastCallId), "cancelCall forwards the call id");
        backend.cancelStatus = STATUS_NOT_FOUND;
        expectOk("cancelCall NOT_FOUND", () -> check(engine.cancelCall("gone") == STATUS_NOT_FOUND, "NOT_FOUND is returned, not thrown"));
        backend.cancelStatus = STATUS_INVALID_ARG;
        expectFailure(STATUS_INVALID_ARG, "cancelCall failure", () -> engine.cancelCall("x"));
        backend.cancelStatus = STATUS_OK;

        // evalScript: a JS exception is the script's own failure (returned, error JSON in outError)
        expectOk("evalScript ok", () -> check(engine.evalScript("helper", "1 + 1", 200, outError) == STATUS_OK && outError[0] == null,
                "evalScript returns OK without an error"));
        check("1 + 1".equals(backend.lastEvalSource) && backend.lastEvalTimeout == 200, "evalScript forwards source and timeout");
        backend.evalStatus = STATUS_JS_EXCEPTION;
        backend.evalError = "{\"name\":\"SyntaxError\",\"message\":\"unexpected token\"}";
        expectOk("evalScript JS exception", () -> check(engine.evalScript("helper", "const = ;", 200, outError) == STATUS_JS_EXCEPTION
                && "{\"name\":\"SyntaxError\",\"message\":\"unexpected token\"}".equals(outError[0]), "evalScript returns the error object"));
        backend.evalStatus = STATUS_ENGINE_STOPPED;
        expectFailure(STATUS_ENGINE_STOPPED, "evalScript engine failure", () -> engine.evalScript("helper", "1", 200, outError));
        backend.evalStatus = STATUS_OK;
        backend.evalError = null;

        // syncCatalog
        expectOk("syncCatalog", () -> check(engine.syncCatalog(1500, outOutcome) == STATUS_OK && outOutcome[1] == 7,
                "syncCatalog returns the outcome and fills the fallback"));
        backend.syncCatalogStatus = STATUS_NOT_READY;
        expectFailure(STATUS_NOT_READY, "syncCatalog NOT_READY", () -> engine.syncCatalog(1500, outOutcome));
        backend.syncCatalogStatus = STATUS_OK;

        // Channel failures
        backend.asyncStatus = STATUS_NOT_READY;
        expectFailure(STATUS_NOT_READY, "invokeAsync NOT_READY", () -> engine.invokeAsync("{}", null));
        backend.asyncStatus = STATUS_OK;
        backend.pumpEnableStatus = STATUS_ENGINE_STOPPED;
        expectFailure(STATUS_ENGINE_STOPPED, "setHostBridge pumpEnable failure", () -> engine.setHostBridge(null));
        backend.pumpEnableStatus = STATUS_OK;
        engine.close();
    }

    /** F-8b237c38f623: the handler is registered before the engine can publish the call's events. */
    private static void async_handler_registered_before_dispatch() throws MdeException, InterruptedException {
        MockBackend backend = new MockBackend();
        backend.asyncCallId = null;  // the engine honors the announced id
        MdeDynamicEngine engine = open(backend, "{}");
        List<String> events = Collections.synchronizedList(new ArrayList<>());
        CountDownLatch dispatched = new CountDownLatch(1);
        CountDownLatch pumped = new CountDownLatch(1);
        backend.invokeHook = () -> {  // the engine publishes both events while invoke_async is still running
            String id = callIdOf(backend.lastRequest);
            backend.script(1L, 0L, "{\"call_id\":\"" + id + "\",\"kind\":\"named\",\"event\":\"started\",\"data\":{},\"status\":0}");
            backend.script(1L, 0L, "{\"call_id\":\"" + id + "\",\"kind\":\"result\",\"event\":\"result\",\"data\":{\"v\":1},\"status\":0}");
            dispatched.countDown();
            await(pumped);
        };
        Thread pump = new Thread(() -> {
            await(dispatched);
            try {
                while (engine.pumpPoll(50)) { /* drain both events before invokeAsync returns */ }
            } catch (MdeException e) {
                events.add("pumpPoll failed " + e.code());
            }
            pumped.countDown();
        });
        pump.start();
        String callId = engine.invokeAsync("{\"ability\":\"calc\",\"api\":\"compute\"}",
                (id, kind, name, data, status) -> events.add(id + ":" + kind + ":" + name));
        pump.join(5000);
        check(callId.startsWith("mde-facade-"), "a request without call_id gets a facade-generated id: " + callId);
        check(callId.equals(callIdOf(backend.lastRequest)), "the generated id is announced in the dispatched request");
        check(events.equals(Arrays.asList(callId + ":0:started", callId + ":1:result")),
                "events published during invokeAsync reach the handler: " + events);
        check(!backend.enableHost, "the event channel drops once the terminal event was delivered");
        engine.close();
    }

    /** F-1ab830bece0b + F-f43ca4a8e214: cancelCall keeps the handler for a terminal event that was already queued. */
    private static void cancel_keeps_queued_terminal_events() throws MdeException {
        MockBackend backend = new MockBackend();
        backend.asyncCallId = "call-c";  // the engine honors the announced id
        MdeDynamicEngine engine = open(backend, "{}");
        List<String> events = new ArrayList<>();
        MdeDynamicEngine.CallEventHandler handler =
                (id, kind, name, data, status) -> events.add(id + ":" + kind + ":" + name + ":" + status);
        engine.invokeAsync("{\"call_id\":\"call-c\",\"ability\":\"calc\",\"api\":\"compute\"}", handler);
        check(backend.enableHost && !backend.enableCatalog, "a live call enables only the event channel");
        backend.cancelStatus = STATUS_NOT_FOUND;  // the terminal result was queued before the cancel arrived
        check(engine.cancelCall("call-c") == STATUS_NOT_FOUND, "cancelCall answers NOT_FOUND for the finished call");
        check(backend.enableHost, "cancelCall keeps the event channel on until the terminal event is delivered");
        backend.script(1L, 0L, "{\"call_id\":\"call-c\",\"kind\":\"result\",\"event\":\"result\",\"data\":{\"v\":7},\"status\":0}");
        expectOk("pumpPoll queued terminal", () -> check(engine.pumpPoll(0), "the queued terminal event is delivered"));
        check(events.equals(Arrays.asList("call-c:1:result:0")), "cancelCall no longer swallows the queued result: " + events);
        check(!backend.enableHost, "the channel drops with the terminal event of the last live call");
        backend.script(1L, 0L, "{\"call_id\":\"call-c\",\"kind\":\"error\",\"event\":\"result\",\"data\":{},\"status\":8}");
        expectOk("pumpPoll after terminal", () -> check(engine.pumpPoll(0), "later events are still serviced"));
        check(events.size() == 1, "the terminal event retired the handler");
        engine.close();
    }

    /**
     * F-6459f4116373 + F-c8a121d7d3ad: a same-id supersession retires exactly the superseded call (its twin
     * keeps its handler and the event channel), and a malformed request is reported as MALFORMED_JSON instead
     * of being dispatched unannounced.
     */
    private static void same_id_supersession_and_malformed_async() throws MdeException {
        MockBackend backend = new MockBackend();
        backend.asyncCallId = "twin";  // the engine honors the announced id
        MdeDynamicEngine engine = open(backend, "{}");
        List<String> events = new ArrayList<>();
        MdeDynamicEngine.CallEventHandler first =
                (id, kind, name, data, status) -> events.add("first:" + kind + ":" + status);
        MdeDynamicEngine.CallEventHandler second =
                (id, kind, name, data, status) -> events.add("second:" + kind + ":" + status);
        engine.invokeAsync("{\"call_id\":\"twin\",\"ability\":\"calc\",\"api\":\"compute\"}", first);
        engine.invokeAsync("{\"call_id\":\"twin\",\"ability\":\"calc\",\"api\":\"compute\"}", second);
        check(backend.enableHost, "both twins keep the event channel on");
        // the engine settles the superseded call before the twin runs, so the SUPERSEDED error comes first
        backend.script(1L, 0L, "{\"call_id\":\"twin\",\"kind\":\"error\",\"event\":\"result\",\"data\":{},\"status\":9}");
        expectOk("pumpPoll superseded twin", () -> check(engine.pumpPoll(0), "superseded event serviced"));
        check(events.equals(Collections.singletonList("first:2:9")),
                "the superseded twin alone takes the SUPERSEDED error: " + events);
        check(backend.enableHost, "the superseding twin keeps the event channel on");
        backend.script(1L, 0L, "{\"call_id\":\"twin\",\"kind\":\"result\",\"event\":\"result\",\"data\":{\"v\":2},\"status\":0}");
        expectOk("pumpPoll twin result", () -> check(engine.pumpPoll(0), "twin result serviced"));
        check(events.equals(Arrays.asList("first:2:9", "second:1:0")),
                "the superseding twin keeps its own handler: " + events);
        check(!backend.enableHost, "the channel drops with the last live twin");

        // a malformed request used to be dispatched unannounced and come back as the engine's NOT_READY
        backend.asyncStatus = STATUS_NOT_READY;
        MdeException malformed = expectFailure(STATUS_MALFORMED_JSON, "invokeAsync malformed request",
                () -> engine.invokeAsync("{bad", null));
        check(malformed.getMessage().contains("invokeAsync"), "invokeAsync reports the malformed request itself");
        expectFailure(STATUS_MALFORMED_JSON, "invokeAsync non-object request", () -> engine.invokeAsync("[1]", null));
        check(!backend.enableHost, "a rejected request never latches the event channel");
        engine.close();
    }

    /** F-8b237c38f623 cleanup: a failed invokeAsync leaves no handler behind and restores the channel flags. */
    private static void failed_invoke_retires_handler() throws MdeException {
        MockBackend backend = new MockBackend();
        MdeDynamicEngine engine = open(backend, "{}");
        List<String> events = new ArrayList<>();
        MdeDynamicEngine.CallEventHandler handler = (id, kind, name, data, status) -> events.add(id + ":" + kind);
        backend.pumpEnableStatus = STATUS_ENGINE_STOPPED;
        expectFailure(STATUS_ENGINE_STOPPED, "invokeAsync pumpEnable failure",
                () -> engine.invokeAsync("{\"call_id\":\"call-s\",\"ability\":\"calc\",\"api\":\"compute\"}", handler));
        backend.pumpEnableStatus = STATUS_OK;
        backend.asyncStatus = STATUS_NOT_READY;
        expectFailure(STATUS_NOT_READY, "invokeAsync backend failure",
                () -> engine.invokeAsync("{\"call_id\":\"call-b\",\"ability\":\"calc\",\"api\":\"compute\"}", handler));
        backend.asyncStatus = STATUS_OK;
        check(!backend.enableHost, "a failed invokeAsync leaves the host channel off");
        backend.script(1L, 0L, "{\"call_id\":\"call-s\",\"kind\":\"result\",\"event\":\"result\",\"data\":{},\"status\":0}");
        expectOk("pumpPoll call-s", () -> check(engine.pumpPoll(0), "event serviced"));
        backend.script(1L, 0L, "{\"call_id\":\"call-b\",\"kind\":\"result\",\"event\":\"result\",\"data\":{},\"status\":0}");
        expectOk("pumpPoll call-b", () -> check(engine.pumpPoll(0), "event serviced"));
        check(events.isEmpty(), "handlers of failed calls are not registered: " + events);

        backend.asyncCallId = null;  // the engine honors the announced id
        String generated = engine.invokeAsync("{\"call_id\":\"\",\"ability\":\"calc\",\"api\":\"compute\"}", null);
        check(generated.startsWith("mde-facade-") && generated.equals(callIdOf(backend.lastRequest)),
                "an empty call_id is replaced by a generated one: " + backend.lastRequest);
        check(backend.enableHost, "a live call keeps the event channel on without a bridge");
        expectOk("close with live call", engine::close);
    }

    /** F-1a7c21309951: a throwing bridge / provider still answers the request instead of orphaning reqId. */
    private static void throwing_host_components_are_answered() throws MdeException {
        MockBackend backend = new MockBackend();
        MdeDynamicEngine engine = open(backend, "{}");
        expectOk("setHostBridge", () -> engine.setHostBridge(new MdeDynamicEngine.HostBridge() {
            @Override public String invokeSync(String ability, String api, String paramsJson) {
                throw new IllegalStateException("bridge down");
            }
            @Override public void invokeAsync(String ability, String api, String paramsJson, long reqId) {
                throw new IllegalStateException("bridge down");
            }
        }));
        expectOk("setCatalogProvider", () -> engine.setCatalogProvider(new MdeDynamicEngine.CatalogProvider() {
            @Override public String fetchCatalog() { throw new IllegalStateException("cdn down"); }
            @Override public String loadArtifact(String url, String md5) { throw new IllegalStateException("disk down"); }
        }));
        backend.script(2L, 21L, "{\"ability\":\"rev\",\"api\":\"read\",\"params\":{}}");
        expectOk("pumpPoll HOST_SYNC throws", () -> check(engine.pumpPoll(5), "HOST_SYNC serviced"));
        backend.script(3L, 22L, "{\"ability\":\"rev\",\"api\":\"read\",\"params\":{}}");
        expectOk("pumpPoll HOST_ASYNC throws", () -> check(engine.pumpPoll(5), "HOST_ASYNC serviced"));
        backend.script(4L, 23L, "{}");
        expectOk("pumpPoll CATALOG_FETCH throws", () -> check(engine.pumpPoll(5), "CATALOG_FETCH serviced"));
        backend.script(5L, 24L, "{\"url\":\"https://cdn.mde/z.js\",\"md5\":\"abc\"}");
        expectOk("pumpPoll ARTIFACT_LOAD throws", () -> check(engine.pumpPoll(5), "ARTIFACT_LOAD serviced"));
        check(backend.hostReplies.equals(Arrays.asList("21:12:", "22:12:")), "a throwing bridge is answered HOST_BRIDGE: " + backend.hostReplies);
        check(backend.catalogReplies.equals(Arrays.asList("23:3:3:")), "a throwing provider is answered DOWNLOAD_FAILED / INTERNAL: " + backend.catalogReplies);
        check(backend.artifactReplies.equals(Arrays.asList("24:3:")), "a throwing artifact loader is answered INTERNAL: " + backend.artifactReplies);
        engine.close();
    }

    private static void mdejson_roundtrip() throws MdeException {
        String text = "{\"call_id\":\"c😀\",\"kind\":\"named\",\"data\":{\"pct\":10,\"list\":[1,\"two\",null,true,false,-1.5]},"
                + "\"status\":0,\"esc\":\"a\\\"b\\\\c\\n\\u00e9\"}";
        Map<String, Object> parsed = MdeJson.parseObject(text);
        check("c😀".equals(MdeJson.getString(parsed, "call_id")), "MdeJson reads strings (emoji intact)");
        check(MdeJson.getLong(parsed, "status") == 0L, "MdeJson reads numbers");
        check(MdeJson.getString(parsed, "missing") == null && MdeJson.getLong(parsed, "kind") == 0L, "MdeJson defaults for absent keys");
        Object data = parsed.get("data");
        check(data instanceof Map && Long.valueOf(10L).equals(((Map<?, ?>) data).get("pct")), "MdeJson reads nested objects and integers");
        check(((Map<?, ?>) data).get("list") instanceof List && ((List<?>) ((Map<?, ?>) data).get("list")).size() == 6, "MdeJson reads arrays");
        check("a\"b\\c\né".equals(MdeJson.getString(parsed, "esc")), "MdeJson decodes escapes");
        String written = MdeJson.write(parsed);
        check(written.equals(MdeJson.write(MdeJson.parseObject(written))), "MdeJson write/parse round trip is stable");
        check(MdeJson.write(null).equals("null") && MdeJson.write(Arrays.asList(1L, "x")).equals("[1,\"x\"]")
                && MdeJson.write(new Object()).equals("null"), "MdeJson writes scalars, lists and null");
        MdeException malformed = expectFailure(STATUS_MALFORMED_JSON, "MdeJson array", () -> MdeJson.parseObject("[1]"));
        check(malformed.getMessage().contains("object expected"), "MdeJson reports the object requirement");
        expectFailure(STATUS_MALFORMED_JSON, "MdeJson garbage", () -> MdeJson.parseObject("{\"a\":}"));
        expectFailure(STATUS_MALFORMED_JSON, "MdeJson trailing", () -> MdeJson.parseObject("{} {}"));
        expectFailure(STATUS_MALFORMED_JSON, "MdeJson null", () -> MdeJson.parseObject(null));

        // F-703115391479: RFC 8259 integers beyond the signed int64 range stay valid numbers
        Map<String, Object> big = MdeJson.parseObject(
                "{\"big\":9223372036854775808,\"neg\":-9223372036854775809,\"max\":9223372036854775807}");
        check(Double.valueOf(9.223372036854776E18).equals(big.get("big")), "integers beyond int64 parse as doubles");
        check(Double.valueOf(-9.223372036854776E18).equals(big.get("neg")), "negative integers beyond int64 parse as doubles");
        check(Long.valueOf(Long.MAX_VALUE).equals(big.get("max")), "the int64 boundary still parses as long");
        check(MdeJson.write(big.get("big")).equals("9.223372036854776E18")
                && MdeJson.write(MdeJson.parseObject(MdeJson.write(big))).equals(MdeJson.write(big)),
                "beyond-int64 integers round trip through the writer");
    }

    private static void phase3a_observability_and_pump_loop() throws MdeException, InterruptedException {
        MockBackend backend = new MockBackend();
        MdeDynamicEngine engine = open(backend, "{}");
        check(engine.nativeHandle() == 7L, "nativeHandle returns live handle");
        CountDownLatch delivered = new CountDownLatch(1);
        List<String> obsEvents = Collections.synchronizedList(new ArrayList<>());
        engine.setObservabilityListener(payload -> {
            obsEvents.add(payload);
            delivered.countDown();
        });
        expectOk("enableObservabilityPump", () -> engine.enableObservabilityPump(true));
        check(backend.enableObservability, "enableObservabilityPump forwarded true");
        backend.script(MdeDynamicEngine.PUMP_OBSERVABILITY, 0L, "{\"kind\":\"event\",\"name\":\"catalog.apply\"}");
        engine.startPumpLoop(5);
        expectFailure(STATUS_REENTRANT, "manual pumpPoll while loop running", () -> engine.pumpPoll(0));
        check(delivered.await(5, TimeUnit.SECONDS), "pump loop delivered observability event");
        check(obsEvents.size() == 1 && obsEvents.get(0).contains("catalog.apply"), "observability payload intact");
        engine.stopPumpLoop();
        expectOk("disableObservabilityPump", () -> engine.enableObservabilityPump(false));
        check(!backend.enableObservability, "enableObservabilityPump forwarded false");
        engine.close();
        check(engine.nativeHandle() == 0L, "closed engine reports nativeHandle == 0");
    }

    public static void main(String[] args) throws MdeException, InterruptedException {
        lifecycle_and_idempotent_close();
        closed_handle_rejection();
        error_code_propagation();
        utf8_emoji_passthrough();
        argument_and_create_failures();
        phase2b_pump_facades();
        async_handler_registered_before_dispatch();
        cancel_keeps_queued_terminal_events();
        same_id_supersession_and_malformed_async();
        failed_invoke_retires_handler();
        throwing_host_components_are_answered();
        mdejson_roundtrip();
        phase3a_observability_and_pump_loop();
        System.out.println("AndroidFacadeTest PASS checks=" + checks);
    }
}
