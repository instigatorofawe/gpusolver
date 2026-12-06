// Swift mirror of the C++ job state table (contract C8, src/session/job_state.hpp, docs/design/jobcore.md).
// U3's JobModel drives Build / Go / Stop enabling from it; both implementations are tested against
// tests/fixtures/jobstate/transitions.json.

public enum JobEvent: String, Hashable, Sendable, CaseIterable {
    // Commands
    case build, go, stop, setPerformance = "set_performance", save, close
    // Worker events
    case built, buildFailed = "build_failed", limitReached = "limit_reached", memoryPressure = "memory_pressure"
    case stopDone = "stop_done", finishDone = "finish_done", error
}

public enum JobStateMachine {
    public struct Transition: Hashable, Sendable {
        public var next: JobState
        public var rejection: SolverError.Code?   // nil = accepted
        public var accepted: Bool { rejection == nil }
    }

    public static func transition(_ s: JobState, _ e: JobEvent) -> Transition {
        func ok(_ n: JobState) -> Transition { Transition(next: n, rejection: nil) }
        func no(_ c: SolverError.Code) -> Transition { Transition(next: s, rejection: c) }
        let isCommand: Bool = [.build, .go, .stop, .setPerformance, .save, .close].contains(e)
        if s == .closed { return e == .close ? ok(s) : no(isCommand ? .stale : .internal) }
        let transient = s == .building || s == .stopping
        switch e {
        case .build:
            return transient || s == .running ? no(.busy) : ok(.building)
        case .go:
            if transient { return no(.busy) }
            if s == .running { return ok(s) }
            if s == .empty || s == .failed { return no(.invalidArgument) }
            return ok(.running)
        case .stop:
            if s == .building { return no(.busy) }
            return s == .running ? ok(.stopping) : ok(s)
        case .setPerformance:
            return ok(s)
        case .save:
            if transient || s == .running { return no(.busy) }
            return s == .stopped || s == .finished ? ok(s) : no(.invalidArgument)
        case .close:
            return ok(.closed)
        case .built:
            return s == .building ? ok(.ready) : no(.internal)
        case .buildFailed:
            return s == .building ? ok(.failed) : no(.internal)
        case .limitReached, .memoryPressure:
            return s == .running ? ok(.stopping) : no(.internal)
        case .stopDone:
            return s == .stopping ? ok(.stopped) : no(.internal)
        case .finishDone:
            return s == .stopping ? ok(.finished) : no(.internal)
        case .error:
            return transient || s == .running ? ok(.failed) : no(.internal)
        }
    }

    /// Job.solution is non-nil exactly in these states (gui.md §2.3).
    public static func solutionAvailable(_ s: JobState) -> Bool {
        [.ready, .running, .stopping, .stopped, .finished].contains(s)
    }
}

extension SolverError.Code {
    /// Spelling used by the shared fixtures ("invalid_argument").
    public var fixtureName: String {
        switch self {
        case .ok: "ok"
        case .invalidArgument: "invalid_argument"
        case .parseError: "parse_error"
        case .outOfMemory: "out_of_memory"
        case .metalUnavailable: "metal_unavailable"
        case .notFound: "not_found"
        case .busy: "busy"
        case .stale: "stale"
        case .cancelled: "cancelled"
        case .unsupported: "unsupported"
        case .io: "io"
        case .format: "format"
        case .internal: "internal"
        }
    }
    public init?(fixtureName: String) {
        guard let c = Self.allCases.first(where: { $0.fixtureName == fixtureName }) else { return nil }
        self = c
    }
}
