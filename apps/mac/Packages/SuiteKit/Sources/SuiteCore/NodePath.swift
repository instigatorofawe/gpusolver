// Canonical node paths (contract C4, docs/design/node_paths.md). The only node identity in saved state,
// favorites, links and locks. Pio ids are converted at the edges (the engine does it: convert_path /
// canonical_path; headers carry `pioID`).
//
//   path  := "-" | step ("/" step)*
//   step  := [seat ":"] act | "D" card+
//   act   := "F" | "X" | "C" | ("B" | "R" | "A") chips      chips = street "bet-to", integer chip units
//   seat  := seat id of the SpotSpec (e.g. BTN); optional when the actor is implied (HU postflop)

public struct NodePath: Hashable, Sendable, Codable, CustomStringConvertible, ExpressibleByStringLiteral {
    public enum Act: Hashable, Sendable {
        case fold, check, call
        case bet(Int64), raise(Int64), allIn(Int64)
    }
    public enum Step: Hashable, Sendable, CustomStringConvertible {
        case action(seat: String?, Act)
        case deal([Card])

        public var description: String {
            switch self {
            case .deal(let cards): return "D" + cards.map(\.description).joined()
            case .action(let seat, let act):
                let prefix = seat.map { $0 + ":" } ?? ""
                switch act {
                case .fold: return prefix + "F"
                case .check: return prefix + "X"
                case .call: return prefix + "C"
                case .bet(let n): return prefix + "B\(n)"
                case .raise(let n): return prefix + "R\(n)"
                case .allIn(let n): return prefix + "A\(n)"
                }
            }
        }
    }

    public static let root = NodePath(validated: "-")
    public let string: String

    /// Validates the grammar; nil if `text` is not a canonical path.
    public init?(_ text: String) {
        guard NodePath.parse(text) != nil else { return nil }
        self.string = text
    }
    private init(validated: String) { self.string = validated }
    public init(stringLiteral value: String) {
        guard NodePath.parse(value) != nil else { preconditionFailure("invalid node path literal: \(value)") }
        self.string = value
    }
    public init(steps: [Step]) { self.string = steps.isEmpty ? "-" : steps.map(\.description).joined(separator: "/") }

    public init(from decoder: Decoder) throws {
        let s = try decoder.singleValueContainer().decode(String.self)
        guard NodePath.parse(s) != nil else {
            throw DecodingError.dataCorrupted(.init(codingPath: decoder.codingPath, debugDescription: "bad path \(s)"))
        }
        self.string = s
    }
    public func encode(to encoder: Encoder) throws {
        var c = encoder.singleValueContainer()
        try c.encode(string)
    }

    public var description: String { string }
    public var isRoot: Bool { string == "-" }
    public var steps: [Step] { NodePath.parse(string) ?? [] }
    public var parent: NodePath? {
        let s = steps
        return s.isEmpty ? nil : NodePath(steps: Array(s.dropLast()))
    }
    public func appending(_ step: Step) -> NodePath { NodePath(steps: steps + [step]) }
    /// Cards dealt along the path, in order.
    public var dealtCards: [Card] {
        steps.flatMap { step -> [Card] in
            if case .deal(let c) = step { return c }
            return []
        }
    }

    /// Parses `text` into steps; nil on a grammar error.
    public static func parse(_ text: String) -> [Step]? {
        if text == "-" { return [] }
        if text.isEmpty { return nil }
        var out: [Step] = []
        for raw in text.split(separator: "/", omittingEmptySubsequences: false) {
            guard let step = parseStep(raw) else { return nil }
            out.append(step)
        }
        return out
    }

    private static func parseStep(_ raw: Substring) -> Step? {
        guard let first = raw.first else { return nil }
        if first == "D" {
            guard let cards = Card.parseList(String(raw.dropFirst())), !cards.isEmpty, Set(cards).count == cards.count
            else { return nil }
            return .deal(cards)
        }
        var seat: String? = nil
        var body = raw
        if let colon = raw.firstIndex(of: ":") {
            let s = raw[..<colon]
            guard let f = s.first, f.isLetter, s.allSatisfy({ $0.isLetter || $0.isNumber || $0 == "_" || $0 == "+" })
            else { return nil }
            seat = String(s)
            body = raw[raw.index(after: colon)...]
        }
        guard let k = body.first else { return nil }
        let rest = body.dropFirst()
        switch k {
        case "F", "X", "C":
            guard rest.isEmpty else { return nil }
            return .action(seat: seat, k == "F" ? .fold : k == "X" ? .check : .call)
        case "B", "R", "A":
            guard !rest.isEmpty, rest.allSatisfy(\.isASCIIDigit), rest.count <= 15, let n = Int64(rest),
                  rest.first != "0" || rest.count == 1 else { return nil }
            return .action(seat: seat, k == "B" ? .bet(n) : k == "R" ? .raise(n) : .allIn(n))
        default:
            return nil
        }
    }
}

extension Character {
    var isASCIIDigit: Bool { ("0"..."9").contains(self) }
}

/// Favorites and deep links store a SolutionID (+ file hint) and a canonical path, never a SpotKey (D36).
public struct NodeAddress: Hashable, Sendable, Codable {
    public var solution: SolutionID
    public var fileHint: String?
    public var path: NodePath
    public init(solution: SolutionID, fileHint: String? = nil, path: NodePath) {
        self.solution = solution; self.fileHint = fileHint; self.path = path
    }
}
