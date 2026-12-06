// MockEngine: an EngineProvider / SolveJob / SolutionSource over the C7 fixtures with simulated progress.
// Previews and UI tests run on it (gui.md §6.5); it follows the same state machine as the real job
// (JobStateMachine, C8) so U3's Build / Go / Stop logic is exercised without the engine.
import Foundation
import Synchronization
import SuiteCore

public final class MockEngine: EngineProvider {
    public let info: EngineInfo
    /// Simulated speed: iterations per second while running, and build time.
    public let iterationsPerSecond: Double
    public let buildSeconds: Double

    public init(iterationsPerSecond: Double = 60, buildSeconds: Double = 0.2) throws {
        self.info = try Fixtures.engineInfo()
        self.iterationsPerSecond = iterationsPerSecond
        self.buildSeconds = buildSeconds
    }

    /// The checks the mock applies (board and player count); `check` reports them and `build` fails on them.
    static func diagnostics(_ spec: SpotSpec) -> [Diagnostic] {
        var d: [Diagnostic] = []
        let board = Card.parseList(spec.start.board)
        if board == nil || !(3...5).contains(board!.count) || Set(board!).count != board!.count {
            d.append(Diagnostic(severity: .error, pointer: "/start/board", message: "bad board"))
        }
        if spec.players.count != 2 {
            d.append(Diagnostic(severity: .error, pointer: "/players", message: "the HU engine needs 2 players"))
        }
        return d
    }

    public func check(_ spec: SpotSpec) async -> SpotCheckResult {
        let d = MockEngine.diagnostics(spec)
        let json = (try? CanonicalJSON.canonicalize(encoding: spec)) ?? ""
        return SpotCheckResult(diagnostics: d, normalizedJSON: json, spotKey: SpotKey(version: 1, hash: "mock"))
    }

    public func estimate(_ spec: SpotSpec, _ o: EngineOptions) async throws(SolverError) -> TreeEstimate {
        TreeEstimate(streets: [.flop: StreetCount(decisions: 4, boards: 1), .turn: StreetCount(decisions: 10, boards: 36),
                               .river: StreetCount(decisions: 26, boards: 1_476)],
                     bytes: 1_720_000_000, bytesAvailable: 31_400_000_000, fitsRAM: true,
                     estimatedMsPerIteration: nil, warnings: [], detailsJSON: #"{"fits_gpu":true}"#)
    }

    public func makeJob() throws(SolverError) -> any SolveJob {
        do {
            return try MockJob(engine: self)
        } catch let e as SolverError {
            throw e
        } catch {
            throw SolverError(.internal, "fixtures: \(error)")
        }
    }

    public func probe(_ url: URL) async throws(SolverError) -> SolutionProbeInfo {
        SolutionProbeInfo(headerJSON: #"{"schema":"gs.sol/1","mock":true}"#, openBytes: 1_720_000_000, fitsRAM: true)
    }

    public func open(_ url: URL) async throws(SolverError) -> any SolutionSource {
        do {
            return try MockSolution(iteration: 370)  // progress_finished.json
        } catch {
            throw SolverError(.format, "fixtures: \(error)")
        }
    }
}

/// Serves the fixture nodes by exact path; other paths answer `.notFound` (E5 dumps more fixtures).
public final class MockSolution: SolutionSource {
    public let info: SolutionInfo
    private let nodes: [NodePath: NavSnapshot]
    private let chances: [NodePath: ChanceSnapshot]
    private let iteration: UInt32

    public init(iteration: UInt32) throws {
        self.iteration = iteration
        var n = try Fixtures.navByPath()
        n[.root] = try Fixtures.nav(iteration == 0 ? "nav_root_ready.json" : "nav_root.json")
        nodes = n
        let c = try Fixtures.chance("chance_X_B18_C.json")
        chances = [c.path: c]
        let root = n[.root]!.node
        info = SolutionInfo(spotJSON: "{}", seats: root.seats, capabilities: Capabilities(), provenanceJSON: "{}")
    }

    public func navigate(_ r: NodeRequest) async throws(SolverError) -> NavSnapshot {
        guard var s = nodes[r.path] else { throw SolverError(.notFound, "no fixture for \(r.path)", location: r.path.string) }
        if !r.withLine { s.line = [] }
        if iteration > 0 {   // stamp the simulated job's iteration (strategies stay the fixture's)
            s.node.iteration = iteration
            if !s.node.ev.isEmpty { s.node.valuesIteration = iteration }
        }
        return s
    }
    public func line(_ path: NodePath) async throws(SolverError) -> [NodeHeaderSnapshot] {
        try await navigate(NodeRequest(path: path)).line
    }
    public func node(_ r: NodeRequest) async throws(SolverError) -> NodeSnapshot {
        try await navigate(r).node
    }
    public func chance(_ path: NodePath) async throws(SolverError) -> ChanceSnapshot {
        guard let c = chances[path] else { throw SolverError(.notFound, "no chance fixture for \(path)") }
        return c
    }
    public func runouts(_ template: NodePath, fields: NodeFields) async throws(SolverError) -> RunoutSnapshot {
        throw .unsupported("runout reports are v0.2")
    }
    public func outline(from: NodePath, depth: Int) async throws(SolverError) -> TreeOutlineSnapshot {
        throw .unsupported("tree outline is v0.2")
    }
    public func canonical(_ text: String) async -> NodePath? {
        if let p = NodePath(text) { return p }
        // Pio ids of the fixture nodes
        for (p, n) in nodes where n.node.header.pioID == text { return p }
        return nil
    }
}

/// Simulated job: Build takes `buildSeconds`, Go runs at `iterationsPerSecond`, exploitability decays as
/// 25 * (it + 1)^-0.75 % pot, the target finishes it. Progress is computed from the clock on each poll and
/// carries what the real job publishes (C1 Progress): named metrics (exploitability in % and chips, EV and
/// MES per seat), the exploitability trace for the sparkline, elapsed time, ms per iteration, ETA, memory,
/// values iteration, and log lines in the engine's wording ("Build tree OK!", "t= 0.1 s  it 10 ...").
public final class MockJob: SolveJob {
    private struct State {
        var state: JobState = .empty
        var phaseStart = Date()
        var baseIteration: UInt32 = 0
        var runSecondsBefore = 0.0     // solve time of earlier Go/Stop rounds
        var targets = SolveTargets()
        var log: [String] = []
        var seq: UInt64 = 0
        var solution: MockSolution?
        var stopReason = ""
        var buildError: SolverError?   // set by build for an invalid spot: Building -> Failed when the build "ends"
        var error: SolverError?
        var pot = 55.0
        var loggedIteration: UInt32 = 0
        var trace: [(it: UInt32, s: Double, v: Double)] = []
        var valuesIteration: UInt32 = 0
        var saved = false
    }
    private let engine: MockEngine
    private let s = Mutex(State())
    /// Root EVs of the fixture (nav_root.json), used for the ev / mes metrics.
    private static let rootEV: [Double] = (try? Fixtures.nav("nav_root.json").node.seatEV) ?? [27.5, 27.5]
    public static let memoryBytes: UInt64 = 1_733_654_280

    init(engine: MockEngine) throws { self.engine = engine }

    private func apply(_ e: JobEvent, _ st: inout State) throws(SolverError) {
        let t = JobStateMachine.transition(st.state, e)
        if let c = t.rejection { throw SolverError(c, "\(e.rawValue) is not possible while \(st.state.rawValue)") }
        st.state = t.next
        st.seq += 1
    }

    public func build(_ spec: SpotSpec, _ o: EngineOptions) throws(SolverError) {
        try s.withLock { (st: inout State) throws(SolverError) in
            try apply(.build, &st)
            st.phaseStart = Date()
            st.baseIteration = 0
            st.runSecondsBefore = 0
            st.loggedIteration = 0
            st.trace = []
            st.valuesIteration = 0
            st.saved = false
            st.solution = nil
            st.error = nil
            st.stopReason = ""
            st.pot = spec.start.pot
            // Like the engine, Build is accepted and the worker fails it: Building -> Failed with Progress.error.
            st.buildError = MockEngine.diagnostics(spec).first.map {
                SolverError(.invalidArgument, $0.message, location: $0.pointer)
            }
            st.log.append("Building tree... 4 flop / 18 turn / 90 river decisions; 1429 river boards (mock)")
        }
    }
    public func go(_ t: SolveTargets) throws(SolverError) {
        try s.withLock { (st: inout State) throws(SolverError) in
            advance(&st)
            let was = st.state
            try apply(.go, &st)
            st.targets = t
            if was != .running {
                st.phaseStart = Date()
                st.saved = false
                st.log.append(st.baseIteration == 0 ? "Solving... (mock, 12 threads)" : "Continuing from iteration \(st.baseIteration)...")
            }
            st.stopReason = ""
        }
    }
    public func stop() throws(SolverError) {
        try s.withLock { (st: inout State) throws(SolverError) in
            advance(&st)
            if st.state == .running {
                st.runSecondsBefore += Date().timeIntervalSince(st.phaseStart)
                st.baseIteration = iteration(st)
                try apply(.stop, &st)
                try apply(.stopDone, &st)
                st.stopReason = "user"
                st.valuesIteration = st.baseIteration
                st.log.append("Stopped: user. Values computed at iteration \(st.baseIteration).")
                st.solution = nil   // re-served at the new iteration
            } else {
                try apply(.stop, &st)
            }
        }
    }
    public func setPerformance(_ p: PerformanceProfile, threads: Int?) {}
    public func close() {
        s.withLock { st in
            st.state = .closed
            st.solution = nil
            st.seq += 1
        }
    }
    public func requestValuePass() throws(SolverError) {
        s.withLock { st in
            advance(&st)
            st.valuesIteration = iteration(st)
        }
    }

    private func iteration(_ st: State) -> UInt32 {
        guard st.state == .running else { return st.baseIteration }
        return st.baseIteration + UInt32(Date().timeIntervalSince(st.phaseStart) * engine.iterationsPerSecond)
    }
    private func runSeconds(_ st: State) -> Double {
        st.runSecondsBefore + (st.state == .running ? Date().timeIntervalSince(st.phaseStart) : 0)
    }
    static func exploitability(_ it: UInt32) -> Double { 25 * pow(Double(it) + 1, -0.75) }
    /// Iteration at which the decay reaches `target` (% pot).
    static func iterations(toReach target: Double) -> Double { target > 0 ? pow(25 / target, 4.0 / 3.0) - 1 : .infinity }
    /// Log and trace points: every 10 iterations up to 100, then every 50 up to 500, then every 100...
    static func nextCheckpoint(after it: UInt32) -> UInt32 {
        let step: UInt32 = it < 100 ? 10 : it < 500 ? 50 : it < 5000 ? 100 : 1000
        return (it / step + 1) * step
    }

    /// Applies time-driven worker events (build done, checkpoints, target reached).
    private func advance(_ st: inout State) {
        if st.state == .building, Date().timeIntervalSince(st.phaseStart) >= engine.buildSeconds {
            if let e = st.buildError {
                try? apply(.buildFailed, &st)
                st.error = e
                st.log.append("Build failed: \(e.message)")
            } else {
                try? apply(.built, &st)
                let gib = String(format: "%.2f", Double(MockJob.memoryBytes) / 1e9)
                st.log.append("Allocated \(gib) GB (mock, 12 threads) in \(String(format: "%.1f", engine.buildSeconds)) s")
                st.log.append("Build tree OK!")
            }
        }
        if st.state == .running {
            var it = iteration(st)
            let capped = st.targets.maxIterations > 0 && it >= UInt32(st.targets.maxIterations)
            if capped { it = UInt32(st.targets.maxIterations) }
            let reachIt = MockJob.iterations(toReach: st.targets.targetMetric)
            let reached = Double(it) >= reachIt
            if reached, !capped { it = UInt32(max(Double(st.baseIteration), reachIt.rounded(.up))) }
            let ips = engine.iterationsPerSecond
            while MockJob.nextCheckpoint(after: st.loggedIteration) <= it {
                let c = MockJob.nextCheckpoint(after: st.loggedIteration)
                st.loggedIteration = c
                let t = st.runSecondsBefore + Double(c - st.baseIteration) / ips
                let x = MockJob.exploitability(c)
                st.trace.append((c, t, x))
                st.log.append(String(format: "t=%6.1f s  it %5u   exploitability_pct %.3f", t, c, x))
            }
            if reached || capped {
                st.runSecondsBefore += Double(it - st.baseIteration) / ips
                st.baseIteration = it
                try? apply(.limitReached, &st)
                try? apply(.finishDone, &st)
                st.stopReason = capped ? "max iterations" : "accuracy reached"
                st.valuesIteration = it
                st.solution = nil
                st.log.append("Finished: \(st.stopReason).")
            }
        }
        if JobStateMachine.solutionAvailable(st.state), st.solution == nil {
            st.solution = try? MockSolution(iteration: st.baseIteration)
        }
    }

    public func progress(logCursor: UInt64) -> ProgressSnapshot {
        s.withLock { st in
            advance(&st)
            var p = ProgressSnapshot()
            p.seq = st.seq
            p.state = st.state
            p.iteration = iteration(st)
            p.phase = st.state == .building ? "tree" : ""
            p.elapsedSeconds = runSeconds(st)
            p.msPerIteration = 1000 / engine.iterationsPerSecond
            if p.iteration > 0 {
                let x = MockJob.exploitability(p.iteration)
                let chips = x / 100 * st.pot
                let ev = MockJob.rootEV
                p.metrics = [Metric(id: "exploitability_pct", value: x, atIteration: p.iteration),
                             Metric(id: "exploitability_chips", value: chips, atIteration: p.iteration)]
                for (i, e) in ev.enumerated() {
                    p.metrics.append(Metric(id: "ev_seat\(i)", value: e, atIteration: p.iteration))
                    p.metrics.append(Metric(id: "mes_seat\(i)", value: e + chips, atIteration: p.iteration))
                }
            }
            if st.state == .running {
                let remaining = MockJob.iterations(toReach: st.targets.targetMetric) - Double(p.iteration)
                p.etaSeconds = remaining.isFinite ? max(0, remaining) / engine.iterationsPerSecond : nil
            }
            p.traceIteration = st.trace.map { Float($0.it) }
            p.traceSeconds = st.trace.map { Float($0.s) }
            p.traceValue = st.trace.map { Float($0.v) }
            p.valuesIteration = st.valuesIteration
            p.memoryBytes = JobStateMachine.solutionAvailable(st.state) ? MockJob.memoryBytes : 0
            p.backend = "mock"
            p.threads = 12
            p.stopReason = st.stopReason
            p.error = st.error
            p.log = Array(st.log.dropFirst(Int(min(logCursor, UInt64(st.log.count)))))
            p.logCursor = UInt64(st.log.count)
            return p
        }
    }

    public var solution: (any SolutionSource)? {
        s.withLock { st in
            advance(&st)
            return st.solution
        }
    }

    public func save(to url: URL, mode: SaveMode) async throws(SolverError) -> SolutionRef {
        let state = s.withLock { $0.state }
        let t = JobStateMachine.transition(state, .save)
        if let c = t.rejection { throw SolverError(c, "save is not possible while \(state.rawValue)") }
        guard mode == .standard else { throw .unsupported("only Standard saves in v0.1") }
        s.withLock {
            $0.saved = true
            $0.log.append("Saved \(url.lastPathComponent) (Standard).")
        }
        return SolutionRef(id: SolutionID("01890a5d-ac96-774b-bcce-b302099a8057")!, file: url, mode: mode, bytes: 0)
    }

    public func setLocks(_ locks: [LockSpec]) throws(SolverError) { throw .unsupported("node locking is v0.3") }
}
