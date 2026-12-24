// Swift host facade over the Objective-C MdeDynamicEngine (platforms/ios/include/MdeDynamicEngine.h).
// Every throwing API surfaces a MdeEngineError carrying the core's mde_status_t; nothing else escapes.
import Foundation

/// Error thrown by every throwing `DynamicEngine` API.
/// - `code`: the core's mde_status_t value (0 = OK, 1 = INVALID_ARG, 2 = MALFORMED_JSON, ... 12 = HOST_BRIDGE).
/// - `envelope`: the engine's error reply when the core produced one (empty otherwise).
public struct MdeEngineError: Error, Equatable, CustomStringConvertible {
    public let code: Int32
    public let message: String
    public let envelope: [String: Any]

    public init(code: Int32, message: String, envelope: [String: Any] = [:]) {
        self.code = code
        self.message = message
        self.envelope = envelope
    }

    init(nsError: NSError) {
        self.init(code: Int32(nsError.code),
                  message: nsError.localizedDescription,
                  envelope: nsError.userInfo[MdeErrorEnvelopeKey] as? [String: Any] ?? [:])
    }

    public static func == (lhs: MdeEngineError, rhs: MdeEngineError) -> Bool {
        lhs.code == rhs.code && lhs.message == rhs.message
    }

    public var description: String {
        "MdeEngineError(code: \(code), message: \(message))"
    }
}

/// Host capabilities the engine reaches through the Core Duplex Pump (reverse sync / async calls).
/// Installed with `DynamicEngine.setHostBridge(_:)`; called from whichever thread runs `pumpPoll(timeoutMs:)`.
public protocol HostBridge: AnyObject {
    /// - Returns: the reply envelope, or `nil` to fail the call with `MDE_ERR_HOST_BRIDGE` (12).
    func invokeSync(ability: String, api: String, params: [String: Any]) -> [String: Any]?
    /// Reverse async call; answer later with `engine.replyHost(reqId:status:envelopeJson:)`.
    func invokeAsync(ability: String, api: String, params: [String: Any], reqId: UInt64, engine: DynamicEngine)
}

/// Catalog delivery through the pump (CATALOG_FETCH / ARTIFACT_LOAD); installed with
/// `DynamicEngine.setCatalogProvider(_:)`.
public protocol CatalogProvider: AnyObject {
    /// - Returns: the catalog JSON, or `nil` when the download failed (outcome `DOWNLOAD_FAILED` = 3).
    func fetchCatalog() -> String?
    /// - Returns: the artifact script, or `nil` to fail the load with `MDE_ERR_NOT_FOUND` (5).
    func loadArtifact(url: String, md5: String?) -> String?
}

extension CatalogProvider {
    public func loadArtifact(url: String, md5: String?) -> String? { nil }
}

/// One CALL_EVENT of a `DynamicEngine.invokeAsync(_:onEvent:)` call.
/// - `kind`: 0 named, 1 result, 2 error (mde_event_kind_t); result / error are terminal.
/// - `data`: the event payload as a JSON value (`NSNull` when absent).
public typealias CallEventHandler = (_ callId: String, _ kind: Int, _ event: String, _ data: Any, _ status: Int32) -> Void

/// Receives structured observability events/metrics forwarded through `MDE_PUMP_OBSERVABILITY`.
public typealias ObservabilityEventHandler = (_ payloadJson: String) -> Void

/// Outcome of `DynamicEngine.syncCatalog(timeoutMs:)`.
public struct CatalogSyncOutcome: Equatable {
    /// mde_sync_outcome_t: 0 OK, 1 NO_DELIVERY, 2 NOT_READY, 3 DOWNLOAD_FAILED.
    public let outcome: Int32
    /// Fallback code committed by this very sync call (0 = no fallback).
    public let fallback: Int32
}

// Objective-C adapters so plain Swift types can sit behind the ObjC facade.
private final class HostBridgeShim: NSObject, MdeHostBridge {
    private let target: HostBridge

    init(_ target: HostBridge) {
        self.target = target
        super.init()
    }

    func invokeSyncAbility(_ ability: String, api: String, params: [String : Any]) -> [String : Any]? {
        target.invokeSync(ability: ability, api: api, params: params)
    }

    func invokeAsyncAbility(_ ability: String, api: String, params: [String : Any], reqId: UInt64, engine: MdeDynamicEngine) {
        target.invokeAsync(ability: ability, api: api, params: params, reqId: reqId,
                           engine: DynamicEngine(borrowed: engine))
    }
}

private final class CatalogProviderShim: NSObject, MdeCatalogProvider {
    private let target: CatalogProvider

    init(_ target: CatalogProvider) {
        self.target = target
        super.init()
    }

    func fetchCatalog() -> String? { target.fetchCatalog() }

    func loadArtifactUrl(_ url: String, md5: String?) -> String? { target.loadArtifact(url: url, md5: md5) }
}

/// Thread-safe Swift facade over the C99 engine ABI. `close()` is idempotent and may race with any
/// other call: the core retains the engine for the duration of each operation, so losers get a
/// `MdeEngineError` with INVALID_ARG (1) or ENGINE_STOPPED (11) instead of a use-after-free.
/// Marked `@unchecked Sendable` for that reason; the ObjC layer owns the synchronization.
public final class DynamicEngine: @unchecked Sendable {
    private let impl: MdeDynamicEngine
    private let owns: Bool

    /// Creates an engine from a JSON-serializable config dictionary.
    /// - Throws: `MdeEngineError` 1 when `config` cannot be serialized, 2 when the core rejects it.
    public init(config: [String: Any]) throws {
        do {
            impl = try MdeDynamicEngine(config: config)
        } catch let error as NSError {
            throw MdeEngineError(nsError: error)
        }
        owns = true
    }

    /// Wraps an engine the ObjC layer already owns (host bridge callbacks); never closes it.
    fileprivate init(borrowed impl: MdeDynamicEngine) {
        self.impl = impl
        owns = false
    }

    deinit {
        if owns { impl.close() }
    }

    /// `true` once a catalog has been applied and loaded; `false` after `close()`.
    public var isReady: Bool { impl.isReady }

    /// `true` once `close()` ran; every other operation then throws `MdeEngineError` 1.
    public var isClosed: Bool { impl.isClosed }

    /// Opaque core handle, 0 once closed. Exposed for tests and native debugging only.
    public var rawHandle: UInt64 { impl.rawHandle }

    /// Native uint64 handle for host C/C++ glue (e.g. `mde_engine_handle_set_js_runtime_port`), 0 once closed.
    public var nativeHandle: UInt64 { impl.nativeHandle }

    /// Listener for structured observability payloads forwarded through `MDE_PUMP_OBSERVABILITY`.
    public var onObservabilityEvent: ObservabilityEventHandler? {
        get { impl.onObservabilityEvent }
        set { impl.onObservabilityEvent = newValue }
    }

    /// Fallback code of the last catalog commit (0 = no fallback).
    public var lastFallbackCode: Int32 { impl.lastFallbackCode }

    /// Human-readable reason of the last catalog fallback ("" when none).
    public var lastFallbackReason: String { impl.lastFallbackReason }

    /// Asks the background worker to re-sync the catalog; `force` bypasses the refresh throttle.
    /// - Throws: `MdeEngineError` 1 once closed, 4 without a catalog provider.
    public func triggerBackgroundRefresh(force: Bool) throws {
        try translating { try impl.triggerBackgroundRefresh(force) }
    }

    /// `true` when the loaded catalog declares `ability`; `false` when closed or unknown.
    public func hasAbility(_ name: String) -> Bool { impl.hasAbility(name) }

    /// `true` when the loaded catalog exposes `api` on `ability`; `false` when closed or unknown.
    public func isAbilityCallable(_ ability: String, api: String) -> Bool { impl.isAbilityCallable(ability, api: api) }

    /// Applies (or hot-reloads) a catalog; a catalog with the same identity replaces the loaded one.
    public func applyCatalog(json: String) throws {
        try translating { try impl.applyCatalogJson(json) }
    }

    /// Drops the loaded catalog; the engine stays usable for later `applyCatalog(json:)` calls.
    public func clearCatalog() throws {
        try translating { try impl.clearCatalog() }
    }

    /// Invokes an ability synchronously and returns the reply envelope as a dictionary.
    /// - Throws: `MdeEngineError` 2 when `request` is not JSON-serializable; otherwise the core's status.
    public func invokeSync(request: [String: Any], timeoutMs: UInt32 = 500) throws -> [String: Any] {
        try translating { try impl.invokeSync(request, timeoutMs: timeoutMs) }
    }

    /// Semver of the loaded ability.
    /// - Throws: `MdeEngineError` 5 when the catalog lacks the ability, 4 until it has been evaluated.
    public func loadedVersion(_ ability: String) throws -> String {
        try translating { try impl.loadedVersion(ability) }
    }

    /// Evaluates `source` as the QuickJS module `moduleKey`.
    /// - Throws: `MdeEngineError` 10 with the JS error object as `envelope` when the script fails.
    public func evalScript(moduleKey: String, source: String, timeoutMs: UInt32 = 200) throws {
        try translating { try impl.evalScriptModule(moduleKey, source: source, timeoutMs: timeoutMs) }
    }

    /// Installs (or clears) the host bridge; the pump host channel follows the installation.
    public func setHostBridge(_ bridge: (any HostBridge)?) throws {
        try translating { try impl.setHostBridge(bridge.map { HostBridgeShim($0) }) }
    }

    /// Installs (or clears) the catalog provider; the pump catalog channel follows the installation.
    public func setCatalogProvider(_ provider: (any CatalogProvider)?) throws {
        try translating { try impl.setCatalogProvider(provider.map { CatalogProviderShim($0) }) }
    }

    /// Null-callback async invoke: the call runs on the engine while its events surface on the pump.
    /// `onEvent` is registered before the call is dispatched: a non-empty `call_id` string in `request`
    /// is kept, otherwise the facade announces a generated id.
    /// - Returns: the call id.
    @discardableResult
    public func invokeAsync(_ request: [String: Any],
                            onEvent: CallEventHandler? = nil) throws -> String {
        // `CallEventHandler` mirrors the imported block type exactly, so the closure converts as-is.
        return try translating { try impl.invokeAsync(request, onEvent: onEvent) }
    }

    /// Enables or disables non-blocking forwarding of structured observability events/metrics via the pump.
    public func enableObservabilityPump(_ enable: Bool) throws {
        try translating { try impl.enableObservabilityPump(enable) }
    }

    /// Starts a background serial `DispatchQueue` pump loop (captures weak self to avoid retain cycles).
    /// While running, manual `pumpPoll(timeoutMs:)` throws `MdeEngineError` 7 (`MDE_ERR_REENTRANT`).
    public func startPumpLoop(pollTimeoutMs: UInt32 = 50) {
        impl.startPumpLoop(withPollTimeoutMs: pollTimeoutMs)
    }

    /// Stops the background pump loop started by `startPumpLoop(pollTimeoutMs:)`.
    public func stopPumpLoop() {
        impl.stopPumpLoop()
    }

    /// Services at most one pump message on the calling thread (events, host bridge, catalog provider).
    /// - Returns: `true` when a message was serviced, `false` when the pump was idle.
    @discardableResult
    public func pumpPoll(timeoutMs: UInt32) throws -> Bool {
        var serviced: ObjCBool = false
        let status: Int32 = impl.pumpPollTimeoutMs(timeoutMs, serviced: &serviced)
        if status != 0 {
            throw MdeEngineError(code: status, message: "mde pumpPoll failed (\(status))")
        }
        return serviced.boolValue
    }

    /// Answers a `HostBridge.invokeAsync` request; terminal envelopes retire `reqId`.
    public func replyHost(reqId: UInt64, status: Int32 = 0, envelopeJson: String) throws {
        try translating { try impl.replyHostReqId(reqId, status: status, envelopeJson: envelopeJson) }
    }

    /// Cancels an async call; its handler (if any) receives the terminal error event on the next poll.
    public func cancelCall(_ callId: String) throws {
        try translating { try impl.cancelCall(callId) }
    }

    /// Blocks until the catalog commits (never call on the pump thread: CATALOG_FETCH needs the pump).
    public func syncCatalog(timeoutMs: UInt32) throws -> CatalogSyncOutcome {
        var outcome: Int32 = 2  // MDE_SYNC_NOT_READY
        var fallback: Int32 = 0
        try translating { try impl.syncCatalogTimeoutMs(timeoutMs, outcome: &outcome, fallback: &fallback) }
        return CatalogSyncOutcome(outcome: outcome, fallback: fallback)
    }

    /// Releases the engine. Idempotent and thread-safe.
    public func close() {
        impl.close()
    }

    private func translating<T>(_ body: () throws -> T) throws -> T {
        do {
            return try body()
        } catch let error as NSError {
            throw MdeEngineError(nsError: error)
        }
    }
}
