// Phase 2A-2 Task 3: Swift 6 end-to-end check of the iOS host facade. Replays the 12 frozen engine vectors
// (spec/vectors/phase2a_engine_vectors.json) through DynamicEngine with the same oracle as
// tests/shims/phase2a_ffi_replay.hpp, then pins idempotent close(), closed-engine errors, non-serializable
// NSDictionary input (zero NSException) and concurrent close()/invokeSync safety.
// Phase 2B (Task 4) adds QuickJS + Core Duplex Pump checks (phase2bChecks) through checks.check only, so
// vectors_run stays bound to the Phase 2A file.
// Prints the referee `[MDE_VECTOR_FILE]` / `[MDE_TEST_STATS]` lines and exits 1 on any failed check.
import Foundation

/// Mutable check counter; passed explicitly so no global state crosses isolation domains under Swift 6.
final class Checks {
    var run = 0
    var failures = 0
    var vectors = 0

    func check(_ condition: Bool, _ label: String) {
        run += 1
        if !condition {
            failures += 1
            FileHandle.standardError.write(Data("FAIL \(label)\n".utf8))
        }
    }

    func recordVector() {
        vectors += 1
    }

    var ok: Bool { failures == 0 }
}

func intOrZero(_ value: Any?) -> Int64 {
    guard let number = value as? NSNumber, CFGetTypeID(number) != CFBooleanGetTypeID() else { return 0 }
    return number.int64Value
}

func boolOrFalse(_ value: Any?) -> Bool {
    guard let number = value as? NSNumber, CFGetTypeID(number) == CFBooleanGetTypeID() else { return false }
    return number.boolValue
}

/// Structural JSON equality: object key order is irrelevant, array order matters, int/double/bool must match by type.
func jsonEqual(_ lhs: Any, _ rhs: Any) -> Bool {
    switch (lhs, rhs) {
    case let (l as [String: Any], r as [String: Any]):
        return l.count == r.count && l.allSatisfy { key, value in r[key].map { jsonEqual(value, $0) } ?? false }
    case let (l as [Any], r as [Any]):
        return l.count == r.count && zip(l, r).allSatisfy { jsonEqual($0, $1) }
    case let (l as String, r as String):
        return l == r
    case let (l as NSNumber, r as NSNumber):
        let lBool = CFGetTypeID(l) == CFBooleanGetTypeID()
        let rBool = CFGetTypeID(r) == CFBooleanGetTypeID()
        if lBool != rBool { return false }
        if lBool { return l == r }
        if CFNumberIsFloatType(l as CFNumber) != CFNumberIsFloatType(r as CFNumber) { return false }
        return l == r
    case (is NSNull, is NSNull):
        return true
    default:
        return false
    }
}

/// Subset comparison like the core oracle's json_contains: every key of `expected` must match `actual`.
func jsonContains(_ expected: Any, _ actual: Any) -> Bool {
    switch (expected, actual) {
    case let (e as [String: Any], a as [String: Any]):
        return e.allSatisfy { key, value in a[key].map { jsonContains(value, $0) } ?? false }
    case let (e as [Any], a as [Any]):
        return e.count == a.count && zip(e, a).allSatisfy { jsonContains($0, $1) }
    default:
        return jsonEqual(expected, actual)
    }
}

func buildRequest(_ request: [String: Any]) -> [String: Any] {
    var out: [String: Any] = [:]
    if let callId = request["call_id"] { out["call_id"] = callId }
    if let ability = request["ability"] { out["ability"] = ability }
    if let api = request["api"] { out["api"] = api }
    out["params"] = request["params"] ?? [String: Any]()
    if let events = request["events"] { out["events"] = events }
    return out
}

/// Abilities declared by any setup catalog of the vector (role "ability" entries), regardless of targeting.
func declaresAbility(_ vector: [String: Any], _ ability: String) -> Bool {
    for catalog in vector["setup_catalogs"] as? [String] ?? [] {
        guard let data = catalog.data(using: .utf8),
              let doc = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else { continue }
        for page in doc["pages"] as? [[String: Any]] ?? [] {
            for resource in page["resources"] as? [[String: Any]] ?? [] {
                for entry in resource["entries"] as? [[String: Any]] ?? [] {
                    if (entry["meta"] as? [String: Any])?["ability_name"] as? String == ability { return true }
                }
            }
        }
    }
    return false
}

/// Envelope-level assertions (prefix selects expected_* / post_expected_* / evict_expected_*).
func checkEnvelope(_ envelope: [String: Any], _ vector: [String: Any], _ prefix: String, _ checks: Checks) {
    let status = intOrZero(vector[prefix + "status"])
    checks.check(intOrZero(envelope["code"]) == status, "\(prefix)code == status \(status)")
    checks.check(boolOrFalse(envelope["ok"]) == (status == 0), "\(prefix)ok == (status == 0)")
    if let code = vector[prefix + "code"] {
        checks.check(intOrZero(envelope["code"]) == intOrZero(code), "\(prefix)code == \(code)")
    }
    if let prefix = vector[prefix + "call_id_prefix"] as? String {
        checks.check((envelope["call_id"] as? String ?? "").hasPrefix(prefix), "\(prefix)call_id prefix")
    }
    if let data = vector[prefix + "data"] {
        checks.check(envelope["data"].map { jsonEqual($0, data) } ?? false, "\(prefix)data")
    }
    if let detail = vector[prefix + "error_detail"] {
        let actual = (envelope["error"] as? [String: Any])?["detail"]
        checks.check(actual.map { jsonEqual($0, detail) } ?? false, "\(prefix)error.detail")
    }
    if let events = vector[prefix + "events"] {
        checks.check(envelope["events"].map { jsonEqual($0, events) } ?? false, "\(prefix)events")
    }
}

func invokeAndCheck(_ engine: DynamicEngine, _ request: [String: Any], _ vector: [String: Any], _ prefix: String,
                    _ timeout: UInt32, _ checks: Checks) {
    let expected = intOrZero(vector[prefix + "status"])
    do {
        let envelope = try engine.invokeSync(request: request, timeoutMs: timeout)
        checks.check(expected == 0, "\(prefix)status: invokeSync succeeded but expected status \(expected)")
        checkEnvelope(envelope, vector, prefix, checks)
    } catch let error as MdeEngineError {
        checks.check(Int64(error.code) == expected, "\(prefix)status: got \(error.code), expected \(expected)")
        if expected == 0 {
            checks.check(false, "\(prefix)invokeSync threw \(error.code): \(error.message)")
        } else if error.envelope.isEmpty {
            checks.check(false, "\(prefix)error envelope missing for status \(error.code)")
        } else {
            checkEnvelope(error.envelope, vector, prefix, checks)
        }
    } catch {
        checks.check(false, "\(prefix)invokeSync threw an unexpected error: \(error)")
    }
}

/// Phase 2B envelope assertions (tests/core/quickjs_runtime_test.cpp semantics): `error_detail` matches the
/// error object or its `detail`, `error_detail_partial` is a subset match, stack needles are substrings.
func checkEnvelopeP2B(_ envelope: [String: Any], _ vector: [String: Any], _ prefix: String, _ checks: Checks) {
    let status = intOrZero(vector[prefix + "status"])
    checks.check(intOrZero(envelope["code"]) == status, "\(prefix)code == status \(status)")
    checks.check(boolOrFalse(envelope["ok"]) == (status == 0), "\(prefix)ok == (status == 0)")
    if let data = vector[prefix + "data"] {
        checks.check(envelope["data"].map { jsonEqual($0, data) } ?? false, "\(prefix)data")
    }
    let error = envelope["error"] as? [String: Any]
    if let expectedError = vector[prefix + "error"] {
        checks.check(error.map { jsonEqual($0, expectedError) } ?? false, "\(prefix)error")
    }
    if let detail = vector[prefix + "error_detail"] {
        let actualDetail = error?["detail"]
        checks.check(actualDetail.map { jsonEqual($0, detail) } ?? false || error.map { jsonEqual($0, detail) } ?? false,
                     "\(prefix)error.detail")
    }
    if let partial = vector[prefix + "error_detail_partial"] {
        checks.check(error?["detail"].map { jsonContains(partial, $0) } ?? false, "\(prefix)error.detail partial")
    }
    if let needles = vector[prefix + "error_detail_stack_contains"] as? [String] {
        let stack = (error?["detail"] as? [String: Any])?["stack"] as? String ?? ""
        checks.check(needles.allSatisfy { stack.contains($0) }, "\(prefix)error.detail.stack contains \(needles)")
    }
    if let events = vector[prefix + "events"] {
        checks.check(envelope["events"].map { jsonEqual($0, events) } ?? false, "\(prefix)events")
    }
}

/// invokeAndCheck for the Phase 2B vectors (throws carry the error envelope like the sync status).
func invokeAndCheckP2B(_ engine: DynamicEngine, _ request: [String: Any], _ vector: [String: Any], _ prefix: String,
                       _ timeout: UInt32, _ checks: Checks) {
    let expected = intOrZero(vector[prefix + "status"])
    do {
        let envelope = try engine.invokeSync(request: request, timeoutMs: timeout)
        checks.check(expected == 0, "\(prefix)status: invokeSync succeeded but expected status \(expected)")
        checkEnvelopeP2B(envelope, vector, prefix, checks)
    } catch let error as MdeEngineError {
        checks.check(Int64(error.code) == expected, "\(prefix)status: got \(error.code), expected \(expected)")
        if error.envelope.isEmpty {
            checks.check(false, "\(prefix)error envelope missing for status \(error.code)")
        } else {
            checkEnvelopeP2B(error.envelope, vector, prefix, checks)
        }
    } catch {
        checks.check(false, "\(prefix)invokeSync threw an unexpected error: \(error)")
    }
}

/// Mirrors mde_ffi::replay_vector: create → mock port → catalogs → readiness → abilities → invoke(s) → close.
func replayVector(_ vector: [String: Any], _ name: String, _ checks: Checks) {
    guard let config = vector["config"] as? [String: Any] else {
        checks.check(false, "\(name): vector has no config object")
        return
    }
    let engine: DynamicEngine
    do {
        engine = try DynamicEngine(config: config)
    } catch {
        checks.check(false, "\(name): create failed: \(error)")
        return
    }
    defer { engine.close() }

    if let mock = vector["mock_host"] as? [String: Any] {
        let replies = mock["async_replies"] as? [String] ?? []
        let repliesJson = String(data: (try? JSONSerialization.data(withJSONObject: replies)) ?? Data("[]".utf8),
                                 encoding: .utf8) ?? "[]"
        checks.check(mde_swift_test_attach_mock_host(engine.rawHandle, mock["sync_reply"] as? String ?? "",
                                                     repliesJson, boolOrFalse(mock["throw_exc"])),
                     "\(name): mock host port attached")
    }

    let configured = UInt32(clamping: intOrZero(config["default_timeout_ms"]))
    let timeout: UInt32 = (configured == 0 || configured > 1000) ? 200 : configured
    checks.check(!engine.isReady, "\(name): isReady == false before catalogs")
    for (index, catalog) in (vector["setup_catalogs"] as? [String] ?? []).enumerated() {
        do {
            try engine.applyCatalog(json: catalog)
        } catch {
            checks.check(false, "\(name): setup catalog \(index) rejected: \(error)")
        }
    }
    checks.check(engine.isReady, "\(name): isReady == true after catalogs")

    let request = vector["request"] as? [String: Any] ?? [:]
    let ability = request["ability"] as? String ?? ""
    checks.check(engine.hasAbility(ability) == declaresAbility(vector, ability), "\(name): hasAbility(\(ability))")
    checks.check(!engine.hasAbility("__missing__"), "\(name): hasAbility(__missing__) == false")
    invokeAndCheck(engine, buildRequest(request), vector, "expected_", timeout, checks)

    if let post = vector["post_catalog"] as? String, let postRequest = vector["post_request"] as? [String: Any] {
        do {
            try engine.applyCatalog(json: post)
            invokeAndCheck(engine, buildRequest(postRequest), vector, "post_expected_", timeout, checks)
        } catch {
            checks.check(false, "\(name): post_catalog rejected: \(error)")
        }
    }
    if let evict = vector["evict_catalog"] as? String, let evictRequest = vector["evict_request"] as? [String: Any] {
        do {
            try engine.applyCatalog(json: evict)
            invokeAndCheck(engine, buildRequest(evictRequest), vector, "evict_expected_", timeout, checks)
        } catch {
            checks.check(false, "\(name): evict_catalog rejected: \(error)")
        }
    }

    engine.close()
    checks.check(engine.isClosed && engine.rawHandle == 0, "\(name): closed after close()")
    checks.check(mde_test_live_engines() == 0, "\(name): live_engines == 0 after close()")
}

/// Idempotent close(), closed-engine rejections (INVALID_ARG == 1), non-serializable NSDictionary (zero NSException)
/// and deinit-driven close.
func facadeBehaviorChecks(_ checks: Checks, _ vectors: [[String: Any]]) {
    let config = vectors[0]["config"] as? [String: Any] ?? [:]
    let catalog = (vectors[0]["setup_catalogs"] as? [String] ?? ["{}"])[0]

    do {
        let bad: [String: Any] = ["bad": NSObject()]
        _ = try DynamicEngine(config: bad)
        checks.check(false, "non-serializable config: create must throw")
    } catch let error as MdeEngineError {
        checks.check(error.code == 1, "non-serializable config -> INVALID_ARG(1), got \(error.code)")
    } catch {
        checks.check(false, "non-serializable config: unexpected error \(error)")
    }

    let engine: DynamicEngine
    do {
        engine = try DynamicEngine(config: config)
        checks.check(!engine.isClosed && engine.rawHandle != 0, "fresh engine is open with a non-zero handle")
        checks.check(mde_test_live_engines() == 1, "exactly one live engine after create")
        do {
            try engine.applyCatalog(json: catalog)
            checks.check(engine.isReady, "isReady after catalog")
        } catch {
            checks.check(false, "applyCatalog failed: \(error)")
        }
        do {
            let bad: [String: Any] = ["bad": NSObject()]
            _ = try engine.invokeSync(request: bad, timeoutMs: 200)
            checks.check(false, "non-serializable request: invokeSync must throw")
        } catch let error as MdeEngineError {
            checks.check(error.code == 2, "non-serializable request -> MALFORMED_JSON(2), got \(error.code)")
        }
        do {
            try engine.clearCatalog()
            checks.check(!engine.isReady, "isReady == false after clearCatalog")
        } catch {
            checks.check(false, "clearCatalog failed: \(error)")
        }
    } catch {
        checks.check(false, "behavior fixture: \(error)")
        return
    }

    engine.close()
    engine.close()
    checks.check(engine.isClosed && engine.rawHandle == 0 && !engine.isReady, "close() is idempotent and observable")
    checks.check(!engine.hasAbility("demo"), "hasAbility == false after close()")
    checks.check(mde_test_live_engines() == 0, "close() destroyed the engine")
    do {
        try engine.applyCatalog(json: catalog)
        checks.check(false, "closed applyCatalog must throw")
    } catch let error as MdeEngineError {
        checks.check(error.code == 1, "closed applyCatalog -> INVALID_ARG(1), got \(error.code)")
    } catch {
        checks.check(false, "closed applyCatalog: unexpected error \(error)")
    }
    do {
        try engine.clearCatalog()
        checks.check(false, "closed clearCatalog must throw")
    } catch let error as MdeEngineError {
        checks.check(error.code == 1, "closed clearCatalog -> INVALID_ARG(1), got \(error.code)")
    } catch {
        checks.check(false, "closed clearCatalog: unexpected error \(error)")
    }
    do {
        let request: [String: Any] = ["ability": "demo", "api": "echo", "params": ["text": "x"]]
        _ = try engine.invokeSync(request: request, timeoutMs: 200)
        checks.check(false, "closed invokeSync must throw")
    } catch let error as MdeEngineError {
        checks.check(error.code == 1, "closed invokeSync -> INVALID_ARG(1), got \(error.code)")
    } catch {
        checks.check(false, "closed invokeSync: unexpected error \(error)")
    }

    do {
        let temporary = try DynamicEngine(config: config)
        checks.check(temporary.rawHandle != 0, "deinit fixture created")
    } catch {
        checks.check(false, "deinit fixture: \(error)")
    }
    checks.check(mde_test_live_engines() == 0, "deinit closes the engine")
}

/// Thread-safe collector for the concurrent check (Swift 6 forbids sharing non-Sendable state across isolation domains).
final class ResultBox: @unchecked Sendable {
    private let lock = NSLock()
    private var storage: [Int32] = []

    func record(_ code: Int32) {
        lock.lock()
        storage.append(code)
        lock.unlock()
    }

    var codes: [Int32] {
        lock.lock()
        defer { lock.unlock() }
        return storage
    }
}

/// Concurrent close() while worker threads invokeSync: no crash (ASan guards the ref-counted handle) and every
/// call either succeeds (0) or fails with INVALID_ARG (1) / ENGINE_STOPPED (11).
// Phase 2D: Phase 2C-1 facade parity (lastFallbackReason / triggerBackgroundRefresh + snake_case config keys).
func phase2dChecks(_ checks: Checks, _ vectors: [[String: Any]]) {
    var config = vectors[0]["config"] as? [String: Any] ?? [:]
    config.merge(["compat_bundle_shim": true, "verify_artifact_md5": true, "max_concurrent_downloads": 3,
                  "artifact_download_timeout_ms": 1500, "artifact_max_retries": 1,
                  "catalog_refresh_min_interval_ms": 200]) { _, new in new }
    let catalog = (vectors[0]["setup_catalogs"] as? [String] ?? ["{}"])[0]
    do {
        let engine = try DynamicEngine(config: config)
        defer { engine.close() }
        checks.check(engine.lastFallbackReason == "", "phase2d: lastFallbackReason == \"\" on a fresh engine")
        expectError(4, "phase2d: triggerBackgroundRefresh without a provider -> NOT_READY(4)", checks) {
            try engine.triggerBackgroundRefresh(force: false)
        }
        do {
            try engine.applyCatalog(json: catalog)
            checks.check(engine.isReady, "phase2d: snake_case Phase 2C-1 config keys accepted, catalog loads")
            checks.check(engine.lastFallbackCode == 0 && engine.lastFallbackReason == "",
                         "phase2d: no fallback after a clean apply")
        } catch {
            checks.check(false, "phase2d: applyCatalog failed: \(error)")
        }
        engine.close()
        checks.check(engine.lastFallbackReason == "", "phase2d: lastFallbackReason == \"\" once closed")
        expectError(1, "phase2d: triggerBackgroundRefresh after close -> INVALID_ARG(1)", checks) {
            try engine.triggerBackgroundRefresh(force: true)
        }
    } catch {
        checks.check(false, "phase2d: create failed: \(error)")
    }
}

func concurrentCloseCheck(_ checks: Checks, _ vectors: [[String: Any]]) {
    let config = vectors[0]["config"] as? [String: Any] ?? [:]
    let catalog = (vectors[0]["setup_catalogs"] as? [String] ?? ["{}"])[0]
    let engine: DynamicEngine
    do {
        engine = try DynamicEngine(config: config)
        try engine.applyCatalog(json: catalog)
    } catch {
        checks.check(false, "concurrent fixture: \(error)")
        return
    }
    let box = ResultBox()
    let group = DispatchGroup()
    let workers = 4
    let iterations = 150
    for _ in 0..<workers {
        group.enter()
        DispatchQueue.global().async {
            defer { group.leave() }
            let request: [String: Any] = ["ability": "demo", "api": "echo", "params": ["text": "race 🚀"]]
            for _ in 0..<iterations {
                do {
                    _ = try engine.invokeSync(request: request, timeoutMs: 500)
                    box.record(0)
                } catch let error as MdeEngineError {
                    box.record(error.code)
                } catch {
                    box.record(-1)
                }
            }
        }
    }
    Thread.sleep(forTimeInterval: 0.01)
    engine.close()
    group.wait()
    let codes = box.codes
    checks.check(codes.count == workers * iterations, "concurrent: every invokeSync returned (\(codes.count))")
    checks.check(codes.allSatisfy { $0 == 0 || $0 == 1 || $0 == 11 },
                 "concurrent: only 0 / INVALID_ARG / ENGINE_STOPPED observed (\(Set(codes).sorted()))")
    checks.check(engine.isClosed && mde_test_live_engines() == 0, "concurrent: closed engine destroyed")
}

// MARK: - Phase 2B: QuickJS runtime + Core Duplex Pump facades

/// Loads spec/vectors/phase2b_quickjs_vectors.json from the directory of the Phase 2A vector file.
func loadPhase2BVectors(_ vectorsPath: String, _ checks: Checks) -> [[String: Any]] {
    let path = URL(fileURLWithPath: vectorsPath).deletingLastPathComponent()
        .appendingPathComponent("phase2b_quickjs_vectors.json").path
    do {
        let data = try Data(contentsOf: URL(fileURLWithPath: path))
        let vectors = try JSONSerialization.jsonObject(with: data) as? [[String: Any]] ?? []
        checks.check(vectors.count == 12, "phase2b: 12 QuickJS vectors loaded (\(vectors.count))")
        return vectors
    } catch {
        checks.check(false, "phase2b: vector load failed: \(error)")
        return []
    }
}

/// Runs a vector's eval_scripts through the facade: OK scripts must not throw, failing ones must throw their status.
func evalScripts(_ engine: DynamicEngine, _ vector: [String: Any], _ name: String, _ checks: Checks) {
    for (index, script) in (vector["eval_scripts"] as? [[String: Any]] ?? []).enumerated() {
        let expected = Int32(intOrZero(script["expected_status"]))
        let moduleKey = script["module_key"] as? String ?? ""
        let source = script["source"] as? String ?? ""
        do {
            try engine.evalScript(moduleKey: moduleKey, source: source, timeoutMs: 200)
            checks.check(expected == 0, "\(name): eval_script \(index) succeeded but expected status \(expected)")
        } catch let error as MdeEngineError {
            checks.check(error.code == expected, "\(name): eval_script \(index) got \(error.code), expected \(expected)")
            if expected == 0 || error.envelope.isEmpty {
                checks.check(false, "\(name): eval_script \(index) error envelope missing for status \(error.code)")
            }
        } catch {
            checks.check(false, "\(name): eval_script \(index) unexpected error \(error)")
        }
    }
}

/// Replays every QuickJS vector that needs no mock host port through the Swift facade on the sync path.
func phase2bReplaySync(_ vectors: [[String: Any]], _ checks: Checks) {
    for (index, vector) in vectors.enumerated() {
        if vector["mock_host"] != nil || (vector["invoke_mode"] as? String) == "async" || vector["held_replies"] != nil {
            continue  // reverse host calls need the pump; phase2bPumpChecks covers them
        }
        let name = "\(index):\(vector["name"] as? String ?? "?")"
        guard let config = vector["config"] as? [String: Any] else {
            checks.check(false, "\(name): vector has no config object")
            continue
        }
        let engine: DynamicEngine
        do {
            engine = try DynamicEngine(config: config)
        } catch {
            checks.check(false, "\(name): create failed: \(error)")
            continue
        }
        defer { engine.close() }
        checks.check(engine.lastFallbackCode == 0, "\(name): lastFallbackCode == 0 on a fresh engine")
        for catalog in vector["setup_catalogs"] as? [String] ?? [] {
            do {
                try engine.applyCatalog(json: catalog)
            } catch {
                checks.check(false, "\(name): setup catalog rejected: \(error)")
            }
        }
        checks.check(engine.isReady, "\(name): isReady after catalogs")
        evalScripts(engine, vector, name, checks)
        let request = vector["request"] as? [String: Any] ?? [:]
        let ability = request["ability"] as? String ?? ""
        checks.check(engine.isAbilityCallable(ability, api: request["api"] as? String ?? "") == declaresAbility(vector, ability),
                     "\(name): isAbilityCallable(\(ability)) mirrors the catalog")
        checks.check(!engine.isAbilityCallable("__missing__", api: "x"), "\(name): isAbilityCallable(__missing__) == false")
        let configured = UInt32(clamping: intOrZero(config["default_timeout_ms"]))
        let timeout: UInt32 = (configured == 0 || configured > 1000) ? 500 : configured
        invokeAndCheckP2B(engine, buildRequest(request), vector, "expected_", timeout, checks)
        if let evict = vector["evict_catalog"] as? String, let evictRequest = vector["evict_request"] as? [String: Any] {
            do {
                try engine.applyCatalog(json: evict)
                invokeAndCheckP2B(engine, buildRequest(evictRequest), vector, "evict_expected_", timeout, checks)
            } catch {
                checks.check(false, "\(name): evict_catalog rejected: \(error)")
            }
        }
        engine.close()
        checks.check(engine.isClosed && mde_test_live_engines() == 0, "\(name): closed with no live engine")
    }
}

/// Thread-safe event collector: async handlers fire on the pump thread.
final class EventBox: @unchecked Sendable {
    struct Event {
        let callId: String
        let kind: Int
        let name: String
        let data: Any
        let status: Int32
    }

    private let lock = NSLock()
    private var storage: [Event] = []

    func add(_ callId: String, _ kind: Int, _ name: String, _ data: Any, _ status: Int32) {
        lock.lock()
        storage.append(Event(callId: callId, kind: kind, name: name, data: data, status: status))
        lock.unlock()
    }

    var events: [Event] {
        lock.lock()
        defer { lock.unlock() }
        return storage
    }

    var hasTerminal: Bool { events.contains { $0.kind != 0 } }
}

/// Thread-safe holder for the outcome of a syncCatalog run on a worker thread.
final class OutcomeBox: @unchecked Sendable {
    private let lock = NSLock()
    private var storage: CatalogSyncOutcome?

    func set(_ value: CatalogSyncOutcome) {
        lock.lock()
        storage = value
        lock.unlock()
    }

    var value: CatalogSyncOutcome? {
        lock.lock()
        defer { lock.unlock() }
        return storage
    }
}

/// Polls the pump until `done` holds or the spin budget is spent.
func pumpUntil(_ engine: DynamicEngine, _ label: String, _ checks: Checks, _ done: () -> Bool) {
    var spins = 0
    while !done() && spins < 600 {
        do {
            _ = try engine.pumpPoll(timeoutMs: 5)
        } catch {
            checks.check(false, "\(label): pumpPoll failed: \(error)")
            return
        }
        spins += 1
    }
    checks.check(done(), "\(label): settled within \(spins) spins")
}

func expectError(_ code: Int32, _ label: String, _ checks: Checks, _ body: () throws -> Void) {
    do {
        try body()
        checks.check(false, "\(label): expected MdeEngineError \(code), call succeeded")
    } catch let error as MdeEngineError {
        checks.check(error.code == code, "\(label): expected \(code), got \(error.code)")
    } catch {
        checks.check(false, "\(label): unexpected error \(error)")
    }
}

/// Answers every reverse sync call with a fixed OK envelope and records what crossed the pump.
final class SyncBridge: HostBridge {
    private let lock = NSLock()
    private var storage: [String] = []

    var calls: [String] {
        lock.lock()
        defer { lock.unlock() }
        return storage
    }

    func invokeSync(ability: String, api: String, params: [String: Any]) -> [String: Any]? {
        lock.lock()
        storage.append("\(ability)/\(api) \(params["id"] ?? "")")
        lock.unlock()
        return ["status_code": 0, "type": "ok", "error_code": 0, "message": "", "data": ["value": "v1"]]
    }

    func invokeAsync(ability: String, api: String, params: [String: Any], reqId: UInt64, engine: DynamicEngine) {}
}

/// Holds every reverse async request so the test can answer or cancel it explicitly.
final class HoldingBridge: HostBridge {
    private let lock = NSLock()
    private var ids: [UInt64] = []

    var reqIds: [UInt64] {
        lock.lock()
        defer { lock.unlock() }
        return ids
    }

    func invokeSync(ability: String, api: String, params: [String: Any]) -> [String: Any]? { nil }

    func invokeAsync(ability: String, api: String, params: [String: Any], reqId: UInt64, engine: DynamicEngine) {
        lock.lock()
        ids.append(reqId)
        lock.unlock()
    }
}

final class StaticCatalogProvider: CatalogProvider {
    let json: String
    private(set) var fetches = 0

    init(_ json: String) {
        self.json = json
    }

    func fetchCatalog() -> String? {
        fetches += 1
        return json
    }
}

/// CatalogProvider / HostBridge injection through the pump: CATALOG_FETCH on a worker thread, reverse sync
/// and async host calls, replyHost, cancelCall, diagnostics and evalScript.
func phase2bPumpChecks(_ vectors: [[String: Any]], _ checks: Checks) {
    guard vectors.count >= 10,
          let config0 = vectors[0]["config"] as? [String: Any],
          let catalog0 = (vectors[0]["setup_catalogs"] as? [String])?.first,
          let config8 = vectors[8]["config"] as? [String: Any],
          let catalogs8 = vectors[8]["setup_catalogs"] as? [String],
          let config9 = vectors[9]["config"] as? [String: Any],
          let catalogs9 = vectors[9]["setup_catalogs"] as? [String] else {
        checks.check(false, "phase2b pump: fixtures missing")
        return
    }

    // 1. CatalogProvider: syncCatalog blocks a worker while this thread answers CATALOG_FETCH.
    do {
        let engine = try DynamicEngine(config: config0)
        defer { engine.close() }
        let provider = StaticCatalogProvider(catalog0)
        try engine.setCatalogProvider(provider)
        checks.check(!engine.isReady, "catalog provider: not ready before syncCatalog")
        let box = ResultBox()
        let outcome = OutcomeBox()
        let group = DispatchGroup()
        group.enter()
        DispatchQueue.global().async {
            defer { group.leave() }
            do {
                outcome.set(try engine.syncCatalog(timeoutMs: 2000))
                box.record(0)
            } catch let error as MdeEngineError {
                box.record(error.code)
            } catch {
                box.record(-1)
            }
        }
        pumpUntil(engine, "catalog provider", checks) { box.codes.count == 1 }
        group.wait()
        checks.check(box.codes == [0] && outcome.value == CatalogSyncOutcome(outcome: 0, fallback: 0),
                     "catalog provider: syncCatalog -> SYNC_OK, fallback 0 (codes \(box.codes), outcome \(String(describing: outcome.value)))")
        checks.check(provider.fetches == 1, "catalog provider: fetchCatalog called once (\(provider.fetches))")
        checks.check(engine.isReady && engine.lastFallbackCode == 0, "catalog provider: isReady after syncCatalog")
        evalScripts(engine, vectors[0], "catalog provider", checks)
        let request = vectors[0]["request"] as? [String: Any] ?? [:]
        do {
            let envelope = try engine.invokeSync(request: buildRequest(request), timeoutMs: 500)
            checks.check(jsonEqual(envelope["data"] ?? NSNull(), vectors[0]["expected_data"] ?? NSNull()),
                         "catalog provider: the synced catalog answers vector 0")
        } catch {
            checks.check(false, "catalog provider: invokeSync failed: \(error)")
        }
        try engine.setCatalogProvider(nil)
        engine.close()
    } catch {
        checks.check(false, "catalog provider fixture: \(error)")
    }

    // 2. HostBridge sync: a reverse syncCall surfaces as HOST_SYNC on the polling thread.
    do {
        let engine = try DynamicEngine(config: config8)
        defer { engine.close() }
        for catalog in catalogs8 {
            try engine.applyCatalog(json: catalog)
        }
        let bridge = SyncBridge()
        try engine.setHostBridge(bridge)
        let events = EventBox()
        let callId = try engine.invokeAsync(["call_id": "swift-rsync-1", "ability": "rev", "api": "read", "params": ["id": "i1"]]) {
            events.add($0, $1, $2, $3, $4)
        }
        checks.check(callId == "swift-rsync-1", "host bridge sync: invokeAsync returns the call id")
        pumpUntil(engine, "host bridge sync", checks) { events.hasTerminal }
        checks.check(bridge.calls == ["rev/read i1"], "host bridge sync: syncCall crossed the pump (\(bridge.calls))")
        let terminal = events.events.last
        checks.check(terminal?.kind == 1 && jsonEqual(terminal?.data ?? NSNull(), ["value": "v1"]),
                     "host bridge sync: result carries the bridge reply")
        // A request without call_id: the facade announces a generated id and registers the handler before
        // dispatch, so the result still reaches it under the returned id.
        let implicit = EventBox()
        let implicitId = try engine.invokeAsync(["ability": "rev", "api": "read", "params": ["id": "i2"]]) {
            implicit.add($0, $1, $2, $3, $4)
        }
        pumpUntil(engine, "host bridge sync implicit id", checks) { implicit.hasTerminal }
        checks.check(implicitId.hasPrefix("mde-facade-") && implicit.events.last?.callId == implicitId
                     && implicit.events.last?.kind == 1,
                     "host bridge sync: handler registered before dispatch under \(implicitId)")
        // Once no async call is outstanding the call-event channel closes again: clearing the bridge
        // disables the host channel, so a reverse syncCall fails fast with HOST_BRIDGE (12) instead of
        // waiting for a poller that will never come (TIMEOUT = 6).
        try engine.setHostBridge(nil)
        if let envelope = try? engine.invokeSync(request: ["call_id": "swift-chan-1", "ability": "rev", "api": "read",
                                                           "params": ["id": "i3"]], timeoutMs: 2000) {
            checks.check((envelope["data"] as? [String: Any])?["failed"] as? Int == 12,
                         "host bridge sync: host channel closed after the last call, expected failed 12 (data \(String(describing: envelope["data"])))")
        } else {
            checks.check(false, "host bridge sync: invokeSync after clearing the bridge failed")
        }
        engine.close()
    } catch {
        checks.check(false, "host bridge sync fixture: \(error)")
    }

    // 3. HostBridge async: replyHost (non-terminal then terminal), cancelCall, diagnostics, evalScript.
    do {
        let engine = try DynamicEngine(config: config9)
        defer { engine.close() }
        for catalog in catalogs9 {
            try engine.applyCatalog(json: catalog)
        }
        let bridge = HoldingBridge()
        try engine.setHostBridge(bridge)
        checks.check(engine.isReady && engine.hasAbility("files"), "host bridge async: catalog loaded")
        expectError(4, "loadedVersion before evaluation", checks) { _ = try engine.loadedVersion("files") }
        let events = EventBox()
        _ = try engine.invokeAsync(["call_id": "swift-rasync-1", "ability": "files", "api": "read", "params": ["path": "a.bin"]]) {
            events.add($0, $1, $2, $3, $4)
        }
        pumpUntil(engine, "host bridge async", checks) { bridge.reqIds.count == 1 }
        let reqId = bridge.reqIds.first ?? 0
        try engine.replyHost(reqId: reqId, status: 0,
                             envelopeJson: "{\"status_code\":1,\"type\":\"ok\",\"error_code\":0,\"message\":\"\",\"data\":{\"received\":10}}")
        pumpUntil(engine, "progress event", checks) { events.events.contains { $0.name == "onEvent" } }
        try engine.replyHost(reqId: reqId, status: 0,
                             envelopeJson: "{\"status_code\":99,\"type\":\"ok\",\"error_code\":0,\"message\":\"\",\"data\":{\"bytes\":10}}")
        pumpUntil(engine, "terminal event", checks) { events.hasTerminal }
        let terminal = events.events.last
        checks.check(terminal?.kind == 1 && terminal?.callId == "swift-rasync-1"
                     && jsonEqual(terminal?.data ?? NSNull(), ["done": true, "bytes": 10]),
                     "host bridge async: result data from replyHost under the call id")
        expectError(5, "replyHost after terminal", checks) { try engine.replyHost(reqId: reqId, status: 0, envelopeJson: "{}") }

        // cancelCall: the held request is withdrawn and the call ends with a CANCELLED error event.
        let cancelled = EventBox()
        _ = try engine.invokeAsync(["call_id": "swift-cancel-1", "ability": "files", "api": "read", "params": ["path": "c.bin"]]) {
            cancelled.add($0, $1, $2, $3, $4)
        }
        pumpUntil(engine, "held call", checks) { bridge.reqIds.count == 2 }
        try engine.cancelCall("swift-cancel-1")
        pumpUntil(engine, "cancel terminal", checks) { cancelled.hasTerminal }
        let cancelEvent = cancelled.events.last
        checks.check(cancelEvent?.kind == 2 && cancelEvent?.status == 8,
                     "cancelCall: error event with CANCELLED (8), got kind \(cancelEvent?.kind ?? -1) status \(cancelEvent?.status ?? -1)")
        expectError(5, "replyHost after cancel", checks) { try engine.replyHost(reqId: bridge.reqIds[1], status: 0, envelopeJson: "{}") }
        expectError(5, "cancelCall twice", checks) { try engine.cancelCall("swift-cancel-1") }

        // Same-call_id supersession (F-6459f4116373): the twin that supersedes a live call must not take the
        // superseded call's SUPERSEDED error, and the host channel must stay on while the twin is still live.
        let twins = EventBox()
        _ = try engine.invokeAsync(["call_id": "swift-twin", "ability": "files", "api": "read", "params": ["path": "t1.bin"]]) {
            twins.add("first:" + $0, $1, $2, $3, $4)
        }
        pumpUntil(engine, "first twin held", checks) { bridge.reqIds.count == 3 }
        _ = try engine.invokeAsync(["call_id": "swift-twin", "ability": "files", "api": "read", "params": ["path": "t2.bin"]]) {
            twins.add("second:" + $0, $1, $2, $3, $4)
        }
        pumpUntil(engine, "superseded twin", checks) {
            twins.events.contains { $0.callId == "first:swift-twin" && $0.kind != 0 }
        }
        pumpUntil(engine, "second twin held", checks) { bridge.reqIds.count == 4 }
        let superseded = twins.events.first { $0.callId == "first:swift-twin" && $0.kind != 0 }
        checks.check(superseded?.kind == 2 && superseded?.status == 9,
                     "same-id supersession: SUPERSEDED (9) error for the superseded call, got kind \(superseded?.kind ?? -1) status \(superseded?.status ?? -1)")
        try engine.setHostBridge(nil)  // the host channel must stay on: the superseding twin is still live
        try engine.replyHost(reqId: bridge.reqIds[3], status: 0,
                             envelopeJson: "{\"status_code\":99,\"type\":\"ok\",\"error_code\":0,\"message\":\"\",\"data\":{\"bytes\":2}}")
        pumpUntil(engine, "superseding twin terminal", checks) {
            twins.events.contains { $0.callId == "second:swift-twin" && $0.kind != 0 }
        }
        let twinResult = twins.events.last { $0.callId == "second:swift-twin" }
        checks.check(twinResult?.kind == 1 && jsonEqual(twinResult?.data ?? NSNull(), ["done": true, "bytes": 2]),
                     "same-id supersession: the superseding twin keeps its handler and receives its result, got kind \(twinResult?.kind ?? -1) status \(twinResult?.status ?? -1) data \(twinResult?.data ?? "none")")

        checks.check(engine.isAbilityCallable("files", api: "read") && !engine.isAbilityCallable("files", api: "nope")
                     && !engine.isAbilityCallable("__missing__", api: "read"), "isAbilityCallable after the calls")
        let version = try engine.loadedVersion("files")
        checks.check(!version.isEmpty, "loadedVersion after evaluation: \(version)")
        expectError(5, "loadedVersion missing", checks) { _ = try engine.loadedVersion("__missing__") }
        do {
            try engine.evalScript(moduleKey: "helper:swift", source: "function broken( {", timeoutMs: 200)
            checks.check(false, "evalScript: a syntax error must throw")
        } catch let error as MdeEngineError {
            checks.check(error.code == 10 && !(error.envelope["name"] as? String ?? "").isEmpty,
                         "evalScript: JS_EXCEPTION with the error envelope (\(error.code))")
        }
        try engine.evalScript(moduleKey: "helper:swift", source: "globalThis.__swiftHelper = 1;", timeoutMs: 200)
        try engine.setHostBridge(nil)
        engine.close()
        checks.check(engine.isClosed && mde_test_live_engines() == 0, "host bridge async: closed with no live engine")
    } catch {
        checks.check(false, "host bridge async fixture: \(error)")
    }
}

func phase2bChecks(_ vectorsPath: String, _ checks: Checks) {
    let vectors = loadPhase2BVectors(vectorsPath, checks)
    phase2bReplaySync(vectors, checks)
    phase2bPumpChecks(vectors, checks)
}

func phase3aChecks(_ checks: Checks, _ vectors: [[String: Any]]) {
    let config = vectors[0]["config"] as? [String: Any] ?? [:]
    let catalog = (vectors[0]["setup_catalogs"] as? [String] ?? ["{}"])[0]
    do {
        let engine = try DynamicEngine(config: config)
        defer { engine.close() }
        checks.check(engine.nativeHandle != 0 && engine.nativeHandle == engine.rawHandle,
                     "phase3a: nativeHandle exposes live handle")
        let sem = DispatchSemaphore(value: 0)
        let box = EventBox()
        engine.onObservabilityEvent = { payload in
            box.add("obs", 7, "observability", payload, 0)
            if payload.contains("catalog.apply") {
                sem.signal()
            }
        }
        try engine.enableObservabilityPump(true)
        engine.startPumpLoop(pollTimeoutMs: 10)
        expectError(7, "phase3a: manual pumpPoll rejected while loop running", checks) {
            _ = try engine.pumpPoll(timeoutMs: 0)
        }
        try engine.applyCatalog(json: catalog)
        let waited = sem.wait(timeout: .now() + .seconds(2))
        checks.check(waited == .success && box.events.contains { ($0.data as? String ?? "").contains("catalog.apply") },
                     "phase3a: background pump loop delivered catalog.apply observability event")
        engine.stopPumpLoop()
        try engine.enableObservabilityPump(false)
        engine.close()
        checks.check(engine.nativeHandle == 0 && mde_test_live_engines() == 0,
                     "phase3a: closed engine reports nativeHandle == 0")
    } catch {
        checks.check(false, "phase3a: unexpected error \(error)")
    }
}

@main
struct IosSwiftFacadeMain {
    static func main() {
        let checks = Checks()
        let vectorsPath = CommandLine.arguments.count > 1 ? CommandLine.arguments[1] : "spec/vectors/phase2a_engine_vectors.json"
        do {
            let data = try Data(contentsOf: URL(fileURLWithPath: vectorsPath))
            let vectors = try JSONSerialization.jsonObject(with: data) as? [[String: Any]] ?? []
            checks.check(vectors.count == 12, "vector file holds 12 vectors (\(vectors.count))")
            for (index, vector) in vectors.enumerated() {
                checks.recordVector()
                replayVector(vector, "\(index):\(vector["name"] as? String ?? "?")", checks)
            }
            facadeBehaviorChecks(checks, vectors)
            phase2dChecks(checks, vectors)
            concurrentCloseCheck(checks, vectors)
            phase2bChecks(vectorsPath, checks)
            phase3aChecks(checks, vectors)
            checks.check(mde_test_live_buffers() == 0, "live_buffers == 0 at exit")
        } catch {
            checks.check(false, "fatal: \(error)")
        }
        print("[MDE_VECTOR_FILE] \(vectorsPath)")
        print("[MDE_TEST_STATS] vectors_run=\(checks.vectors) checks_run=\(checks.run) failures=\(checks.failures)")
        print(checks.ok ? "ios_swift_facade_main PASS" : "ios_swift_facade_main FAIL")
        exit(checks.ok ? 0 : 1)
    }
}
