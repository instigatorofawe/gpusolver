// SolverKit: the only module that sees C++ (gui.md §3.2). Wraps gs::api (C1) behind the SuiteCore
// protocols. Blocking C++ calls run on `CxxEngine.blockingQueue`, never on the caller's executor.
internal import GpusolverAPI
import Dispatch
import Foundation
import Synchronization
import SuiteCore

/// Runs a blocking C++ call off the cooperative pool and resumes the caller with its result.
func offPool<T: Sendable>(_ body: @escaping @Sendable () -> T) async -> T {
    await withCheckedContinuation { c in
        CxxEngine.blockingQueue.async { c.resume(returning: body()) }
    }
}

public final class CxxEngine: EngineProvider {
    static let blockingQueue = DispatchQueue(label: "isolver.solverkit.blocking", qos: .userInitiated,
                                             attributes: .concurrent)
    public let info: EngineInfo

    /// The registry entry `engineID` (C1 `engines()`); nil if the engine library does not provide it.
    public init?(engineID: String = "hu_postflop") {
        guard let e = API.engines().first(where: { String($0.id) == engineID }) else { return nil }
        info = Convert.engineInfo(e)
    }

    public static func registry() -> [EngineInfo] { API.engines().map(Convert.engineInfo) }

    public func check(_ spec: SpotSpec) async -> SpotCheckResult {
        guard let json = try? Convert.spotJSON(spec) else {
            return SpotCheckResult(diagnostics: [Diagnostic(severity: .error, pointer: "", message: "spot does not encode")],
                                   normalizedJSON: "", spotKey: nil)
        }
        return await offPool {
            let r = API.check_spot(std.string(json))
            let diags = r.diagnostics.map {
                Diagnostic(severity: Diagnostic.Severity(rawValue: Int($0.severity)) ?? .error,
                           pointer: String($0.pointer), message: String($0.message))
            }
            return SpotCheckResult(diagnostics: diags, normalizedJSON: String(r.normalized_json),
                                   spotKey: SpotKey(String(r.spot_key)))
        }
    }

    public func estimate(_ spec: SpotSpec, _ o: EngineOptions) async throws(SolverError) -> TreeEstimate {
        let json = try Convert.spotJSON(spec)
        let r: Result<TreeEstimate, SolverError> = await offPool {
            let e = API.estimate(std.string(json), Convert.options(o))
            if let err = Convert.error(e.status) { return .failure(err) }
            var streets: [Street: StreetCount] = [:]
            for s in e.streets { streets[Convert.street(s.street)] = StreetCount(decisions: s.decisions, boards: s.boards) }
            return .success(TreeEstimate(streets: streets, bytes: e.bytes, bytesAvailable: e.bytes_available,
                                         fitsRAM: e.fits_ram,
                                         estimatedMsPerIteration: e.est_ms_per_iteration > 0 ? e.est_ms_per_iteration : nil,
                                         warnings: Convert.strings(e.warnings), detailsJSON: String(e.details_json)))
        }
        return try r.get()
    }

    public func makeJob() throws(SolverError) -> any SolveJob {
        var st = API.Status()
        guard let job = API.job_create(std.string(info.id), &st) else {
            throw Convert.error(st) ?? SolverError(.internal, "job_create returned nil")
        }
        return CxxJob(job)
    }

    public func probe(_ url: URL) async throws(SolverError) -> SolutionProbeInfo {
        let path = url.path
        let r: Result<SolutionProbeInfo, SolverError> = await offPool {
            let p = API.probe_solution(std.string(path))
            if let e = Convert.error(p.status) { return .failure(e) }
            return .success(SolutionProbeInfo(headerJSON: String(p.header_json), openBytes: p.open_bytes, fitsRAM: p.fits_ram))
        }
        return try r.get()
    }

    public func open(_ url: URL) async throws(SolverError) -> any SolutionSource {
        let path = url.path
        let r: Result<CxxSolution, SolverError> = await offPool {
            var st = API.Status()
            guard let s = API.solution_open(std.string(path), 0, &st) else {
                return .failure(Convert.error(st) ?? SolverError(.internal, "solution_open returned nil"))
            }
            return .success(CxxSolution(s))
        }
        return try r.get()
    }
}

public final class CxxJob: SolveJob {
    private let job: API.Job
    /// One CxxSolution per live C++ Solution object (same object for the life of a build).
    private let cached = Mutex<CxxSolution?>(nil)

    init(_ job: API.Job) { self.job = job }

    public func build(_ spec: SpotSpec, _ o: EngineOptions) throws(SolverError) {
        let json = try Convert.spotJSON(spec)
        try Convert.check(job.build(std.string(json), Convert.options(o)))
    }
    public func go(_ t: SolveTargets) throws(SolverError) {
        var x = API.Targets()
        x.target_metric = t.targetMetric
        x.max_iterations = UInt32(clamping: t.maxIterations)
        x.max_seconds = t.maxSeconds
        try Convert.check(job.go(x))
    }
    public func stop() throws(SolverError) { try Convert.check(job.stop()) }
    public func setPerformance(_ p: PerformanceProfile, threads: Int?) {
        let perf = API.Performance(rawValue: UInt8(Convert.perfs.firstIndex(of: p)!))!
        _ = job.set_performance(perf, Int32(threads ?? 0))
    }
    public func close() {
        _ = job.close()
        cached.withLock { $0 = nil }
    }
    public func progress(logCursor: UInt64) -> ProgressSnapshot { Convert.progress(job.progress(logCursor)) }

    public var solution: (any SolutionSource)? {
        guard let raw = job.solution() else {
            cached.withLock { $0 = nil }
            return nil
        }
        return cached.withLock { c -> CxxSolution in
            if let s = c, s.identity == CxxSolution.identity(of: raw) { return s }
            let s = CxxSolution(raw)
            c = s
            return s
        }
    }

    public func requestValuePass() throws(SolverError) {
        // C1 has no Job::request_value_pass (JobCore has it); a query with allow_stale_values = false runs the
        // pass in v0.1. Open issue for E1/E5: expose it on Job (gui.md Appendix C).
        throw .unsupported("use NodeRequest(allowStaleValues: false) until Job::request_value_pass exists")
    }

    public func save(to url: URL, mode: SaveMode) async throws(SolverError) -> SolutionRef {
        let job = self.job, path = url.path
        let m = API.SaveMode(rawValue: UInt8(Convert.saveModes.firstIndex(of: mode)!))!
        let r: Result<SolutionRef, SolverError> = await offPool {
            let s = job.save(std.string(path), m)
            if let e = Convert.error(s.status) { return .failure(e) }
            guard let id = SolutionID(String(s.solution_id)) else {
                return .failure(SolverError(.internal, "save returned a bad solution id"))
            }
            return .success(SolutionRef(id: id, file: URL(fileURLWithPath: String(s.file)), mode: mode, bytes: s.bytes))
        }
        return try r.get()
    }

    public func setLocks(_ locks: [LockSpec]) throws(SolverError) {
        let data = (try? JSONEncoder().encode(locks)) ?? Data("[]".utf8)
        try Convert.check(job.set_locks(std.string(String(decoding: data, as: UTF8.self))))
    }
}

/// Query wrapper with the cancellation watermark (D7): every query takes a fresh epoch; `navigate`
/// supersedes all older queries (latest wins, the browser's ⌘↓ bursts), and cancelling the calling Task
/// cancels its own query. A cancelled query throws `.cancelled` within microseconds, even mid-batch.
public final class CxxSolution: SolutionSource {
    let raw: API.Solution
    private let epochs = Atomic<UInt64>(0)
    public let info: SolutionInfo
    /// Address of the C++ object (foreign reference types do not support ===).
    let identity: UInt
    static func identity(of s: API.Solution) -> UInt { UInt(bitPattern: unsafeBitCast(s, to: UnsafeRawPointer.self)) }

    init(_ raw: API.Solution) {
        self.raw = raw
        self.identity = CxxSolution.identity(of: raw)
        let spot = String(raw.spot_json())
        var seats: [SeatInfo] = []
        if let d = spot.data(using: .utf8), let o = try? JSONSerialization.jsonObject(with: d) as? [String: Any],
           let ps = o["players"] as? [[String: Any]] {
            seats = ps.enumerated().map { SeatInfo(index: $0.offset, id: $0.element["id"] as? String ?? "",
                                                  role: $0.element["role"] as? String ?? "") }
        }
        info = SolutionInfo(spotJSON: spot, seats: seats, capabilities: Convert.capabilities(raw.capabilities()),
                            provenanceJSON: String(raw.provenance_json()))
    }

    private func nextEpoch() -> UInt64 { epochs.add(1, ordering: .relaxed).newValue }

    /// Runs `body(epoch)` off the pool; Task cancellation raises the watermark past this query's epoch.
    private func query<T: Sendable>(supersede: Bool,
                                    _ body: @escaping @Sendable (API.Solution, UInt64) -> Result<T, SolverError>)
        async throws(SolverError) -> T {
        let epoch = nextEpoch()
        let raw = self.raw
        if supersede { raw.cancel_before(epoch) }
        if Task.isCancelled { throw .cancelled }
        let r = await withTaskCancellationHandler {
            await offPool { body(raw, epoch) }
        } onCancel: {
            raw.cancel_before(epoch + 1)
        }
        return try r.get()
    }

    public func navigate(_ r: NodeRequest) async throws(SolverError) -> NavSnapshot {
        try await query(supersede: true) { raw, epoch in
            let n = raw.navigate(Convert.query(r, epoch: epoch))
            if let e = Convert.error(n.status) { return .failure(e) }
            do throws(SolverError) {
                return .success(NavSnapshot(line: n.line.map(Convert.header), node: try Convert.node(n.node)))
            } catch {
                return .failure(error)
            }
        }
    }
    public func line(_ path: NodePath) async throws(SolverError) -> [NodeHeaderSnapshot] {
        try await query(supersede: false) { raw, _ in
            let l = raw.line(std.string(path.string))
            if let e = Convert.error(l.status) { return .failure(e) }
            return .success(l.nodes.map(Convert.header))
        }
    }
    public func node(_ r: NodeRequest) async throws(SolverError) -> NodeSnapshot {
        try await query(supersede: false) { raw, epoch in
            do throws(SolverError) {
                return .success(try Convert.node(raw.node(Convert.query(r, epoch: epoch))))
            } catch {
                return .failure(error)
            }
        }
    }
    public func chance(_ path: NodePath) async throws(SolverError) -> ChanceSnapshot {
        try await query(supersede: false) { raw, _ in
            let c = raw.chance(std.string(path.string))
            if let e = Convert.error(c.status) { return .failure(e) }
            let cards = c.cards.map {
                CardOutcome(card: Card(index: UInt8($0.card)), state: Convert.cardStates[Int($0.state.rawValue)],
                            representative: $0.representative >= 0 ? Card(index: UInt8($0.representative)) : nil)
            }
            return .success(ChanceSnapshot(path: Convert.path(c.path), street: Convert.street(c.street), cards: cards))
        }
    }
    public func runouts(_ template: NodePath, fields: NodeFields) async throws(SolverError) -> RunoutSnapshot {
        throw .unsupported("runout reports are v0.2 (E9)")
    }
    public func outline(from: NodePath, depth: Int) async throws(SolverError) -> TreeOutlineSnapshot {
        throw .unsupported("tree outline is v0.2 (E9)")
    }
    public func canonical(_ text: String) async -> NodePath? {
        let raw = self.raw
        return await offPool {
            var st = API.Status()
            let p = raw.canonical_path(std.string(text), &st)
            return st.code.rawValue == 0 ? NodePath(String(p)) : nil
        }
    }

    /// Current watermark (tests and diagnostics).
    public var cancelWatermark: UInt64 { raw.cancel_watermark() }
    public var memoryBytes: UInt64 { raw.memory_bytes() }
}
