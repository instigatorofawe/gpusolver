// Engine-neutral protocols (contract C3, gui.md §3.4). Feature modules depend on these, never on SolverKit;
// SolverKit (CxxJob, CxxSolution) and SuiteCoreTesting (MockEngine) conform.
import Foundation

public protocol EngineProvider: Sendable {
    var info: EngineInfo { get }                                     // id, capabilities, metric defs
    func check(_ spec: SpotSpec) async -> SpotCheckResult            // ms
    func estimate(_ spec: SpotSpec, _ o: EngineOptions) async throws(SolverError) -> TreeEstimate
    func makeJob() throws(SolverError) -> any SolveJob
    func probe(_ url: URL) async throws(SolverError) -> SolutionProbeInfo    // header + memory needed, ms
    func open(_ url: URL) async throws(SolverError) -> any SolutionSource     // v0.1 (Standard)
}

public protocol SolveJob: AnyObject, Sendable {
    func build(_ spec: SpotSpec, _ o: EngineOptions) throws(SolverError)     // non-blocking
    func go(_ t: SolveTargets) throws(SolverError)
    func stop() throws(SolverError)
    func setPerformance(_ p: PerformanceProfile, threads: Int?)
    func close()
    func progress(logCursor: UInt64) -> ProgressSnapshot                     // µs, MainActor-safe
    var solution: (any SolutionSource)? { get }                              // nil before Ready (D34)
    func requestValuePass() throws(SolverError)                              // Refresh (⇧⌘R)
    func save(to url: URL, mode: SaveMode) async throws(SolverError) -> SolutionRef   // v0.1 Standard
    func setLocks(_ locks: [LockSpec]) throws(SolverError)                  // v0.3, capability-gated
}

public protocol SolutionSource: AnyObject, Sendable {
    var info: SolutionInfo { get }               // spot, seats, capabilities, provenance
    func navigate(_ r: NodeRequest) async throws(SolverError) -> NavSnapshot       // line + node, one round trip
    func line(_ path: NodePath) async throws(SolverError) -> [NodeHeaderSnapshot]
    func node(_ r: NodeRequest) async throws(SolverError) -> NodeSnapshot
    func chance(_ path: NodePath) async throws(SolverError) -> ChanceSnapshot
    func runouts(_ template: NodePath, fields: NodeFields) async throws(SolverError) -> RunoutSnapshot  // v0.2
    func outline(from: NodePath, depth: Int) async throws(SolverError) -> TreeOutlineSnapshot          // v0.2
    func canonical(_ text: String) async -> NodePath?                         // Pio id / path / link
}

public protocol SolutionLibrary: Sendable {      // v0.2, over gs::api::Store
    func list(_ q: LibraryQuery) async throws(SolverError) -> [SolutionRecord]
    func open(_ id: SolutionID) async throws(SolverError) -> any SolutionSource
    func add(_ url: URL) async throws(SolverError)
    func setTags(_ id: SolutionID, _ tags: Set<String>) async throws(SolverError)
}
