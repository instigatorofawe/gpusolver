// Identity, library and view-state types (contract C3, gui.md §5.1, D36). Codecs for ViewState / FilterSet
// strings arrive in v0.2 (U5, U7); the types and the grammar (node_paths.md §6) are frozen now.
import Foundation

/// UUIDv7 per solve, lowercase string form.
public struct SolutionID: Hashable, Sendable, Codable, CustomStringConvertible {
    public let string: String
    public init?(_ s: String) {
        let pattern = #/^[0-9a-f]{8}-[0-9a-f]{4}-7[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/#
        guard s.wholeMatch(of: pattern) != nil else { return nil }
        string = s
    }
    public init(from decoder: Decoder) throws {
        let s = try decoder.singleValueContainer().decode(String.self)
        guard let v = SolutionID(s) else {
            throw DecodingError.dataCorrupted(.init(codingPath: decoder.codingPath, debugDescription: "bad UUIDv7 \(s)"))
        }
        self = v
    }
    public func encode(to encoder: Encoder) throws {
        var c = encoder.singleValueContainer()
        try c.encode(string)
    }
    public var description: String { string }
}

/// Index column only (D36): v1 hashes the normalized spot; v2 (E14) the canonical-board spot.
public struct SpotKey: Hashable, Sendable, Codable, CustomStringConvertible {
    public var version: Int
    public var hash: String
    public init(version: Int, hash: String) { self.version = version; self.hash = hash }
    /// "1:0123abcd..." as returned by check_spot.
    public init?(_ s: String) {
        let parts = s.split(separator: ":", maxSplits: 1)
        guard parts.count == 2, let v = Int(parts[0]), !parts[1].isEmpty else { return nil }
        version = v
        hash = String(parts[1])
    }
    public var description: String { "\(version):\(hash)" }
}

/// Free-form JSON object (gs.sol/1 provenance): engine, version, git, backend, options, iterations,
/// metrics, trace, wall, machine, created.
public struct Provenance: Hashable, Sendable {
    public var json: String
    public init(json: String) { self.json = json }
}

/// Grid player selection: never "OOP"/"IP" in data (gui.md §2.5).
public enum GridSelection: Hashable, Sendable, Codable {
    case actor, all, seat(Int)
}

public enum ViewMode: String, Hashable, Sendable, Codable, CaseIterable {
    case strategy, strategyEV = "strategy_ev", ev, equity, eqr, range, compareEV = "compare_ev"
}
public enum Units: String, Hashable, Sendable, Codable, CaseIterable { case chips, pot, bb }

/// Filters (v0.2 U7 builds the UI and codec); same type in the solver and the study app.
public struct FilterSet: Hashable, Sendable, Codable {
    public var madeCategories: Set<String> = []
    public var drawCategories: Set<String> = []
    public var highCardSuits: Set<Int> = []
    public var lowCardSuits: Set<Int> = []
    public var actions: Set<Int> = []
    public var equityRange: ClosedRange<Double>? = nil
    public var exactCombo: Int? = nil
    public var textures: Set<String> = []
    public init() {}
    public var isEmpty: Bool { self == FilterSet() }
}

/// Encodable into a compact query string (node_paths.md §6): tab, view mode, grid selection, units,
/// filters, dock tab.
public struct ViewState: Hashable, Sendable, Codable {
    public enum Tab: String, Hashable, Sendable, Codable { case tree, browser }
    public var tab: Tab = .browser
    public var mode: ViewMode = .strategy
    public var grid: GridSelection = .actor
    public var units: Units = .chips
    public var filters = FilterSet()
    public var dockTab: String? = nil
    public init() {}
}

public struct LibraryQuery: Hashable, Sendable {
    public var text: String   // "board:K72 tag:srp explo<0.5"
    public init(text: String) { self.text = text }
}
public struct SolutionRecord: Hashable, Sendable {
    public var id: SolutionID
    public var file: URL
    public var spotKey: SpotKey?
    public var name: String
    public var tags: Set<String>
    public var metric: Double?
    public var created: Date?
}
