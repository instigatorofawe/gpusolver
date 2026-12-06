// Pio node ids <-> canonical node paths for heads-up postflop spots (contract C4, node_paths.md §3).
//
// The engine converts with the tree (`Solution.canonical`, `gs::api::convert_path`); this is the Swift
// fallback for places without a source (history, favorites, the node field before a solution exists,
// paste). It replays the HU postflop betting rules instead of the tree:
//   - seat 0 (OOP) acts first on every street, the actor alternates after each action;
//   - `B`/`R`/`A` carry the street bet-to, Pio's `b<n>` the actor's cumulative chips since the spot root;
//   - Pio's `c` is a check when the actor faces no bet, otherwise a call;
//   - `b<n>` is `A` when it puts the actor all-in (n == effective stack, needs `stacks`), `R` when the actor
//     faces a bet, else `B`.
// Verified against every C4 vector (tests/fixtures/path/*.json) in Swift tests (PioNodeIDTests).
import Foundation

public enum PioNodeID {
    /// "r:0:c:b18:c:8d" for "X/B18/C/D8d". Seat prefixes are dropped (Pio ids carry none).
    public static func pio(_ path: NodePath) -> String {
        var b = Betting()
        var out = "r:0"
        for step in path.steps {
            switch step {
            case .deal(let cards):
                out += ":" + cards.map(\.description).joined()
                b.deal()
            case .action(_, let act):
                switch act {
                case .fold: out += ":f"
                case .check, .call: out += ":c"
                case .bet(let n), .raise(let n), .allIn(let n): out += ":b\(b.streetStart[b.actor] + n)"
                }
                b.apply(act)
            }
        }
        return out
    }

    /// Canonical path of a Pio node id. `stacks` (chips behind at the spot root, per seat) lets a `b<n>`
    /// that puts the actor all-in come back as `A`; without it every bet reads as `B`/`R`. The `r:0` prefix
    /// is optional. Returns nil on a malformed id or an impossible amount (below the street commitment).
    public static func canonical(_ pio: String, stacks: [Int64]? = nil) -> NodePath? {
        var tokens = pio.split(separator: ":", omittingEmptySubsequences: false).map(String.init)
        if tokens.count >= 2, tokens[0] == "r", tokens[1] == "0" { tokens.removeFirst(2) }
        else if tokens == ["r"] { return nil }
        if tokens.contains(where: \.isEmpty) { return nil }
        let effective = stacks.flatMap { $0.count >= 2 ? $0.min() : nil }
        var b = Betting()
        var steps: [NodePath.Step] = []
        for t in tokens {
            if t == "f" {
                steps.append(.action(seat: nil, .fold)); b.apply(.fold)
            } else if t == "c" {
                let act: NodePath.Act = b.facing ? .call : .check
                steps.append(.action(seat: nil, act)); b.apply(act)
            } else if t.first == "b" {
                let digits = t.dropFirst()
                guard !digits.isEmpty, digits.allSatisfy(\.isASCIIDigit), digits.count <= 15,
                      digits.first != "0" || digits.count == 1, let total = Int64(digits) else { return nil }
                let street = total - b.streetStart[b.actor]
                guard street > b.streetTo.max()! else { return nil }
                let act: NodePath.Act = total == effective ? .allIn(street) : b.facing ? .raise(street) : .bet(street)
                steps.append(.action(seat: nil, act)); b.apply(act)
            } else if let cards = Card.parseList(t), !cards.isEmpty, Set(cards).count == cards.count {
                steps.append(.deal(cards)); b.deal()
            } else {
                return nil
            }
        }
        return NodePath(steps: steps)
    }

    /// Display helper for the node field: the Pio form or the canonical form (Settings ▸ Data presentation).
    public enum Form: String, Hashable, Sendable, Codable, CaseIterable { case pio, canonical }
    public static func display(_ path: NodePath, form: Form) -> String {
        form == .pio ? pio(path) : path.string
    }

    /// Parses user input in either form (a canonical path, a Pio id with or without `r:0`).
    public static func parse(_ text: String, stacks: [Int64]? = nil) -> NodePath? {
        let t = text.trimmingCharacters(in: .whitespacesAndNewlines)
        if let p = NodePath(t) { return p }
        return canonical(t, stacks: stacks)
    }

    /// HU postflop betting state: street commitments since the spot root.
    struct Betting {
        var actor = 0
        var streetStart: [Int64] = [0, 0]   // cumulative commitment at the start of the street
        var streetTo: [Int64] = [0, 0]      // street bet-to
        var facing: Bool { streetTo[1 - actor] > streetTo[actor] }

        mutating func apply(_ act: NodePath.Act) {
            switch act {
            case .fold, .check: break
            case .call: streetTo[actor] = streetTo[1 - actor]
            case .bet(let n), .raise(let n), .allIn(let n): streetTo[actor] = n
            }
            actor = 1 - actor
        }
        mutating func deal() {
            for s in 0..<2 { streetStart[s] += streetTo[s] }
            streetTo = [0, 0]
            actor = 0
        }
    }
}
