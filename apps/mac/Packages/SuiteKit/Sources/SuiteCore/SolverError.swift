// Typed errors (contract C3): every C++ Status maps to a SolverError (SolverKit), and every protocol
// method throws SolverError (typed throws). Shown inline at the field (`location` = JSON pointer), in the
// status bar for navigation, in the log for solve failures (gui.md §3.5).

public struct SolverError: Error, Hashable, Sendable, CustomStringConvertible {
    /// Same cases and order as gs::api::Code (raw values equal).
    public enum Code: Int32, Hashable, Sendable, CaseIterable {
        case ok, invalidArgument, parseError, outOfMemory, metalUnavailable, notFound, busy, stale, cancelled,
             unsupported, io, format, `internal`
    }
    public var code: Code
    public var message: String
    public var location: String   // JSON pointer into the spot or a path token; "" if none

    public init(_ code: Code, _ message: String = "", location: String = "") {
        self.code = code
        self.message = message
        self.location = location
    }
    public static let cancelled = SolverError(.cancelled, "cancelled")
    public static let stale = SolverError(.stale, "solution is stale")
    public static func unsupported(_ what: String) -> SolverError { SolverError(.unsupported, what) }

    public var description: String {
        location.isEmpty ? "\(code): \(message)" : "\(code) at \(location): \(message)"
    }
}
