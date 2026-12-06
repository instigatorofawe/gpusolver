// gs.spot/1 and gs.spotdoc/1 as Codable values (contract C2/C3; schemas/gs.spot.v1.json,
// schemas/gs.spotdoc.v1.json). Optional fields stay nil when absent; null == absent (schemas/README.md §3),
// so decode -> encode -> canonicalize reproduces the canonical form of any valid document.
import Foundation

public struct SpotSpec: Hashable, Sendable, Codable {
    public var schema: String = "gs.spot/1"
    public var game: Game
    public var players: [Player]
    public var start: Start
    public var ranges: [String: String]
    public var tree: Tree

    public init(game: Game, players: [Player], start: Start, ranges: [String: String], tree: Tree) {
        self.game = game; self.players = players; self.start = start; self.ranges = ranges; self.tree = tree
    }

    public struct Rake: Hashable, Sendable, Codable {
        public var pct: Double?
        public var cap: Double?            // chips; nil = no cap
        public init(pct: Double? = 0, cap: Double? = nil) { self.pct = pct; self.cap = cap }
    }
    public struct Game: Hashable, Sendable, Codable {
        public var variant: String = "nlhe"
        public var bb: Double
        public var ante: Double?
        public var rake: Rake?
        public var chipUnit: Double?
        enum CodingKeys: String, CodingKey { case variant, bb, ante, rake, chipUnit = "chip_unit" }
        public init(variant: String = "nlhe", bb: Double, ante: Double? = nil, rake: Rake? = nil, chipUnit: Double? = nil) {
            self.variant = variant; self.bb = bb; self.ante = ante; self.rake = rake; self.chipUnit = chipUnit
        }
    }
    public struct Player: Hashable, Sendable, Codable {
        public var id: String
        public var role: String?
        public var stack: Double
        public init(id: String, role: String? = nil, stack: Double) { self.id = id; self.role = role; self.stack = stack }
    }
    public struct Start: Hashable, Sendable, Codable {
        public var street: String          // "preflop" | "flop" | "turn" | "river"
        public var board: String
        public var pot: Double
        public var inHand: [String]?
        public var toAct: String?
        public var committed: [String: Double]?
        enum CodingKeys: String, CodingKey { case street, board, pot, inHand = "in_hand", toAct = "to_act", committed }
        public init(street: String, board: String, pot: Double, inHand: [String]? = nil, toAct: String? = nil,
                    committed: [String: Double]? = nil) {
            self.street = street; self.board = board; self.pot = pot; self.inHand = inHand; self.toAct = toAct
            self.committed = committed
        }
    }

    /// Tagged union on "kind" (D26): only `sizes` is implemented until an MCCFR engine exists.
    public enum Tree: Hashable, Sendable, Codable {
        case sizes(SizesTree)
        case rules(RulesTree)
        enum K: String, CodingKey { case kind }
        public init(from decoder: Decoder) throws {
            let kind = try decoder.container(keyedBy: K.self).decode(String.self, forKey: .kind)
            switch kind {
            case "sizes": self = .sizes(try SizesTree(from: decoder))
            case "rules": self = .rules(try RulesTree(from: decoder))
            default:
                throw DecodingError.dataCorrupted(.init(codingPath: decoder.codingPath + [K.kind],
                                                        debugDescription: "unknown tree kind \(kind)"))
            }
        }
        public func encode(to encoder: Encoder) throws {
            switch self {
            case .sizes(let t): try t.encode(to: encoder)
            case .rules(let t): try t.encode(to: encoder)
            }
        }
    }

    public struct SeatSizes: Hashable, Sendable, Codable {
        public var seat: String
        public var bet: String?
        public var raise: String?
        public var addAllin: Bool?      // E4: per street / seat override of SizesTree.addAllin (Pio's per-box flag)
        public var dont3bet: Bool?      // E4: per street override of SizesTree.dont3bet (IP seat only)
        enum CodingKeys: String, CodingKey { case seat, bet, raise, addAllin = "add_allin", dont3bet = "dont_3bet" }
        public init(seat: String, bet: String? = nil, raise: String? = nil, addAllin: Bool? = nil, dont3bet: Bool? = nil) {
            self.seat = seat; self.bet = bet; self.raise = raise; self.addAllin = addAllin; self.dont3bet = dont3bet
        }
    }
    /// Donk sizes: absent or "" = OOP's regular bet sizes; "none" = no leading bet (Pio's empty donk field).
    public struct Donk: Hashable, Sendable, Codable {
        public var turn: String?
        public var river: String?
        public init(turn: String? = nil, river: String? = nil) { self.turn = turn; self.river = river }
    }
    public struct Sizes: Hashable, Sendable, Codable {
        public var flop: [SeatSizes]?
        public var turn: [SeatSizes]?
        public var river: [SeatSizes]?
        public var donk: Donk?
        public init(flop: [SeatSizes]? = nil, turn: [SeatSizes]? = nil, river: [SeatSizes]? = nil, donk: Donk? = nil) {
            self.flop = flop; self.turn = turn; self.river = river; self.donk = donk
        }
    }
    public struct AddAllIn: Hashable, Sendable, Codable {
        public var maxPotPct: Double?
        enum CodingKeys: String, CodingKey { case maxPotPct = "max_pot_pct" }
        public init(maxPotPct: Double? = nil) { self.maxPotPct = maxPotPct }
    }
    public struct OneSizeAfterRaise: Hashable, Sendable, Codable {
        public var bet: String?
        public var raise: String?
        public init(bet: String? = nil, raise: String? = nil) { self.bet = bet; self.raise = raise }
    }
    public struct SizesTree: Hashable, Sendable, Codable {
        public var kind: String = "sizes"
        public var syntax: String?                     // "pio" (default) | "engine"
        public var sizes: Sizes
        public var addAllinSPR: Double?
        public var forceAllinSPR: Double?
        public var merging: Double?
        public var allinThresholdPctStack: Double?     // Pio % of starting stack; nil = off (E4)
        public var addAllin: AddAllIn?                 // Pio "Add all-in"; nil = off
        public var raiseCap: [Int?]?                   // per street; nil entry = unlimited
        public var capMode: String?                    // "nl" | "limit"
        public var dont3bet: Bool?
        public var forceFlop: String?                  // "none" | "oop_bet" | "oop_check_ip_bet"
        public var minBet: Double?
        public var oneSizeAfterRaise: OneSizeAfterRaise?
        public var edits: [JSONValue]?                 // reserved, v0.2 (E8)
        enum CodingKeys: String, CodingKey {
            case kind, syntax, sizes, merging, edits
            case addAllinSPR = "add_allin_spr", forceAllinSPR = "force_allin_spr"
            case allinThresholdPctStack = "allin_threshold_pct_stack", addAllin = "add_allin"
            case raiseCap = "raise_cap", capMode = "cap_mode", dont3bet = "dont_3bet", forceFlop = "force_flop"
            case minBet = "min_bet", oneSizeAfterRaise = "one_size_after_raise"
        }
        public init(syntax: String? = "pio", sizes: Sizes) { self.syntax = syntax; self.sizes = sizes }
    }
    public struct Rule: Hashable, Sendable, Codable {
        public var when: [String: JSONValue]?
        public var allow: [String]
        public var sizes: String?
    }
    public struct RulesTree: Hashable, Sendable, Codable {   // reserved (D26)
        public var kind: String = "rules"
        public var rules: [Rule]
    }
}

/// An .ispot document (gs.spotdoc/1).
public struct SpotDocument: Hashable, Sendable, Codable {
    public var schema: String = "gs.spotdoc/1"
    public var name: String?
    public var spot: SpotSpec
    public var engine: Engine?
    public var targets: Targets?
    public var solutions: [SavedSolution]?
    public var ui: UIState?

    public init(name: String? = nil, spot: SpotSpec) { self.name = name; self.spot = spot }

    public struct Engine: Hashable, Sendable, Codable {
        public var engineID: String?
        public var threads: Int?
        public var perf: PerformanceProfile?
        public var options: [String: JSONValue]?
        enum CodingKeys: String, CodingKey { case engineID = "engine_id", threads, perf, options }
    }
    public struct Targets: Hashable, Sendable, Codable {
        public var targetMetric: Double?
        public var maxIterations: Int?
        public var maxSeconds: Double?
        enum CodingKeys: String, CodingKey {
            case targetMetric = "target_metric", maxIterations = "max_iterations", maxSeconds = "max_seconds"
        }
    }
    public struct SavedSolution: Hashable, Sendable, Codable {
        public var file: String
        public var solutionID: SolutionID
        public var mode: SaveMode?
        public var metric: Double?
        enum CodingKeys: String, CodingKey { case file, solutionID = "solution_id", mode, metric }
        public init(file: String, solutionID: SolutionID, mode: SaveMode? = nil, metric: Double? = nil) {
            self.file = file; self.solutionID = solutionID; self.mode = mode; self.metric = metric
        }
    }
    public struct UIState: Hashable, Sendable, Codable {
        public var lastPath: NodePath?
        public var view: String?
        enum CodingKeys: String, CodingKey { case lastPath = "last_path", view }
    }
}

/// Any JSON value (engine options, reserved fields), kept losslessly.
public indirect enum JSONValue: Hashable, Sendable, Codable {
    case null, bool(Bool), number(Double), string(String), array([JSONValue]), object([String: JSONValue])
    public init(from decoder: Decoder) throws {
        let c = try decoder.singleValueContainer()
        if c.decodeNil() { self = .null }
        else if let b = try? c.decode(Bool.self) { self = .bool(b) }
        else if let n = try? c.decode(Double.self) { self = .number(n) }
        else if let s = try? c.decode(String.self) { self = .string(s) }
        else if let a = try? c.decode([JSONValue].self) { self = .array(a) }
        else { self = .object(try c.decode([String: JSONValue].self)) }
    }
    public func encode(to encoder: Encoder) throws {
        var c = encoder.singleValueContainer()
        switch self {
        case .null: try c.encodeNil()
        case .bool(let b): try c.encode(b)
        case .number(let n): try c.encode(n)
        case .string(let s): try c.encode(s)
        case .array(let a): try c.encode(a)
        case .object(let o): try c.encode(o)
        }
    }
}
