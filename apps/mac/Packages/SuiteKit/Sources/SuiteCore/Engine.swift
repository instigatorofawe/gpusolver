// Engine-neutral engine, job and progress types (contract C3; mirrors of C1's EngineInfo, Capabilities,
// EngineOptions, Estimate, Progress). Engine-specific options travel as JSON (D37).
import Foundation

public struct Capabilities: Hashable, Sendable, Codable {
    public var exactValues = true
    public var exploitability = true
    public var nodeLocking = false
    public var treeEditing = false
    public var resumable = true
    public var isomorphism = true
    public var runouts = false
    public var multiway = false
    public var preflop = false
    public var maxSeats = 2
    public var saveModes: Set<SaveMode> = [.standard]
    public init() {}
}

public struct MetricDef: Hashable, Sendable, Codable {
    public var id: String
    public var label: String
    public var unit: String
    public var lowerIsBetter: Bool
    public init(id: String, label: String, unit: String, lowerIsBetter: Bool = true) {
        self.id = id; self.label = label; self.unit = unit; self.lowerIsBetter = lowerIsBetter
    }
}

public struct EngineInfo: Hashable, Sendable {
    public var id: String
    public var name: String
    public var version: String
    public var capabilities: Capabilities
    public var metrics: [MetricDef]
    public var primaryMetric: String
    public var optionsSchemaJSON: String
    public init(id: String, name: String, version: String, capabilities: Capabilities, metrics: [MetricDef],
                primaryMetric: String, optionsSchemaJSON: String) {
        self.id = id; self.name = name; self.version = version; self.capabilities = capabilities
        self.metrics = metrics; self.primaryMetric = primaryMetric; self.optionsSchemaJSON = optionsSchemaJSON
    }
}

/// gui.md §3.6 (decision 2): Default = all cores one QoS level below the UI; Background = utility.
public enum PerformanceProfile: String, Hashable, Sendable, Codable, CaseIterable {
    case background, balanced, max
}

public struct EngineOptions: Hashable, Sendable {
    public var engineID: String
    public var threads: Int            // 0 = profile default
    public var performance: PerformanceProfile
    public var engineJSON: String      // engine-specific, e.g. HU {"backend":"hybrid","isomorphism":true}
    public init(engineID: String = "hu_postflop", threads: Int = 0, performance: PerformanceProfile = .balanced,
                engineJSON: String = "{}") {
        self.engineID = engineID; self.threads = threads; self.performance = performance; self.engineJSON = engineJSON
    }
}

public struct SolveTargets: Hashable, Sendable, Codable {
    public var targetMetric: Double     // HU: exploitability, % of the starting pot
    public var maxIterations: Int       // 0 = none
    public var maxSeconds: Double       // 0 = none
    public init(targetMetric: Double = 0.3, maxIterations: Int = 0, maxSeconds: Double = 0) {
        self.targetMetric = targetMetric; self.maxIterations = maxIterations; self.maxSeconds = maxSeconds
    }
}

public struct StreetCount: Hashable, Sendable {
    public var decisions: Int64
    public var boards: Int64
    public init(decisions: Int64, boards: Int64) { self.decisions = decisions; self.boards = boards }
}
public struct TreeEstimate: Hashable, Sendable {
    public var streets: [Street: StreetCount]
    public var bytes: UInt64
    public var bytesAvailable: UInt64
    public var fitsRAM: Bool
    public var estimatedMsPerIteration: Double?   // nil = unknown
    public var warnings: [String]
    public var detailsJSON: String                // engine-specific (HU: GPU limits)
    public init(streets: [Street: StreetCount], bytes: UInt64, bytesAvailable: UInt64, fitsRAM: Bool,
                estimatedMsPerIteration: Double?, warnings: [String], detailsJSON: String) {
        self.streets = streets; self.bytes = bytes; self.bytesAvailable = bytesAvailable; self.fitsRAM = fitsRAM
        self.estimatedMsPerIteration = estimatedMsPerIteration; self.warnings = warnings; self.detailsJSON = detailsJSON
    }
}

public struct Diagnostic: Hashable, Sendable {
    public enum Severity: Int, Sendable { case info = 0, warning = 1, error = 2 }
    public var severity: Severity
    public var pointer: String      // JSON pointer into the spot (schemas/diagnostics.md)
    public var message: String
    public init(severity: Severity, pointer: String, message: String) {
        self.severity = severity; self.pointer = pointer; self.message = message
    }
}
public struct SpotCheckResult: Hashable, Sendable {
    public var diagnostics: [Diagnostic]
    public var normalizedJSON: String
    public var spotKey: SpotKey?
    public var isValid: Bool { !diagnostics.contains { $0.severity == .error } }
    public init(diagnostics: [Diagnostic], normalizedJSON: String, spotKey: SpotKey?) {
        self.diagnostics = diagnostics; self.normalizedJSON = normalizedJSON; self.spotKey = spotKey
    }
}

/// The calculation state machine (gui.md §2.3, C8). Transitions: JobStateMachine.
public enum JobState: String, Hashable, Sendable, Codable, CaseIterable {
    case empty, building, ready, running, stopping, stopped, finished, failed, closed
}

public struct Metric: Hashable, Sendable {
    public var id: String
    public var value: Double
    public var atIteration: UInt32
    public init(id: String, value: Double, atIteration: UInt32) { self.id = id; self.value = value; self.atIteration = atIteration }
}

/// Polled at 10 Hz (D5). `log` holds only the lines after the caller's cursor.
public struct ProgressSnapshot: Hashable, Sendable {
    public var seq: UInt64 = 0
    public var state: JobState = .empty
    public var iteration: UInt32 = 0
    public var phase: String = ""             // "tree", "allocating", "warming GPU"
    public var elapsedSeconds: Double = 0
    public var msPerIteration: Double = 0
    public var etaSeconds: Double? = nil
    public var metrics: [Metric] = []
    public var traceIteration: [Float] = []
    public var traceSeconds: [Float] = []
    public var traceValue: [Float] = []
    public var valuesIteration: UInt32 = 0
    public var memoryBytes: UInt64 = 0
    public var backend: String = ""
    public var threads: Int = 0
    public var performance: PerformanceProfile = .balanced
    public var stopReason: String = ""
    public var error: SolverError? = nil
    public var log: [String] = []
    public var logCursor: UInt64 = 0
    public init() {}
    public func metric(_ id: String) -> Metric? { metrics.first { $0.id == id } }
}

public enum SaveMode: String, Hashable, Sendable, Codable, CaseIterable {
    case full, standard, noRivers = "no_rivers", noTurns = "no_turns"
}

public struct SolutionRef: Hashable, Sendable, Codable {
    public var id: SolutionID
    public var file: URL
    public var mode: SaveMode
    public var bytes: UInt64
    public init(id: SolutionID, file: URL, mode: SaveMode, bytes: UInt64) {
        self.id = id; self.file = file; self.mode = mode; self.bytes = bytes
    }
}

public struct SolutionProbeInfo: Hashable, Sendable {
    public var headerJSON: String
    public var openBytes: UInt64        // memory needed to open it (v0.1: a full arena, §3.7)
    public var fitsRAM: Bool
    public init(headerJSON: String, openBytes: UInt64, fitsRAM: Bool) {
        self.headerJSON = headerJSON; self.openBytes = openBytes; self.fitsRAM = fitsRAM
    }
}

public struct SolutionInfo: Hashable, Sendable {
    public var spotJSON: String
    public var seats: [SeatInfo]
    public var capabilities: Capabilities
    public var provenanceJSON: String
    public init(spotJSON: String, seats: [SeatInfo], capabilities: Capabilities, provenanceJSON: String) {
        self.spotJSON = spotJSON; self.seats = seats; self.capabilities = capabilities; self.provenanceJSON = provenanceJSON
    }
}

/// v0.3 (E10): one lock; the shape is frozen now, the engine side comes later.
public struct LockSpec: Hashable, Sendable, Codable {
    public var path: NodePath
    public var allRunouts: Bool
    public var combos: [Int]               // combo indices locked
    public var strategy: [[Float]]         // per locked combo, per action
    public init(path: NodePath, allRunouts: Bool, combos: [Int], strategy: [[Float]]) {
        self.path = path; self.allRunouts = allRunouts; self.combos = combos; self.strategy = strategy
    }
}
