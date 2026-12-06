// Node data snapshots: Swift mirrors of the C1 value types (contract C3; semantics in
// docs/design/nodeview.md, C5). Produced by any SolutionSource (CxxSolution, MockSolution, later the DB).

public enum NodeKind: String, Sendable, Codable {
    case decision, chance, terminalFold = "terminal_fold", terminalShowdown = "terminal_showdown"
}
public enum ActionKind: String, Sendable, Codable {
    case fold, check, call, bet, raise, allIn = "all_in"
}
public enum SizeBucket: String, Sendable, Codable {
    case none, small, medium, large, overbet, allIn = "all_in"
}

/// One action at a decision node. Colour and grouping derive from (kind, potFraction), never from position.
public struct ActionDescriptor: Hashable, Sendable, Codable {
    public var kind: ActionKind
    public var seat: Int
    public var streetTo: Int64      // street "bet-to" chips (engine token amount)
    public var totalCommit: Int64   // cumulative chips since the spot root (Pio node-id amount)
    public var potFraction: Double  // bet: size / pot before; raise: raise-to / pot after calling
    public var bucket: SizeBucket
    public var token: String        // canonical "X", "C", "F", "B18", "R54", "A975"
    public var pioToken: String     // "c", "f", "b18"
    public var label: String        // "Bet 18", "Raise to 54", "All-in 975"
    public init(kind: ActionKind, seat: Int, streetTo: Int64, totalCommit: Int64, potFraction: Double,
                bucket: SizeBucket, token: String, pioToken: String, label: String) {
        self.kind = kind; self.seat = seat; self.streetTo = streetTo; self.totalCommit = totalCommit
        self.potFraction = potFraction; self.bucket = bucket; self.token = token; self.pioToken = pioToken
        self.label = label
    }
}

public struct NodeHeaderSnapshot: Hashable, Sendable {
    public var path: NodePath
    public var pioID: String
    public var kind: NodeKind
    public var street: Street
    public var actor: Int?           // nil for chance / terminal
    public var board: [Card]         // display suits
    public var pot: Int64
    public var stacks: [Int64]       // per seat
    public var committed: [Int64]    // per seat
    public var actions: [ActionDescriptor]
    public var actionFrequencies: [Double]   // range frequency per action (line view)
    public var taken: Int?           // in a line: the action taken on the path
    public init(path: NodePath, pioID: String, kind: NodeKind, street: Street, actor: Int?, board: [Card],
                pot: Int64, stacks: [Int64], committed: [Int64], actions: [ActionDescriptor],
                actionFrequencies: [Double], taken: Int?) {
        self.path = path; self.pioID = pioID; self.kind = kind; self.street = street; self.actor = actor
        self.board = board; self.pot = pot; self.stacks = stacks; self.committed = committed
        self.actions = actions; self.actionFrequencies = actionFrequencies; self.taken = taken
    }
}

/// Which per-hand fields a query fills (bit values equal C++ gs::api::Fields).
public struct NodeFields: OptionSet, Hashable, Sendable {
    public let rawValue: UInt32
    public init(rawValue: UInt32) { self.rawValue = rawValue }
    public static let strategy = NodeFields(rawValue: 1)
    public static let reach = NodeFields(rawValue: 2)
    public static let values = NodeFields(rawValue: 4)
    public static let actionValues = NodeFields(rawValue: 8)
    public static let equity = NodeFields(rawValue: 16)
    public static let matchups = NodeFields(rawValue: 32)    // v0.2
    public static let categories = NodeFields(rawValue: 64)  // v0.2
    public static let browse: NodeFields = [.strategy, .reach]
    public static let all: NodeFields = [.strategy, .reach, .values, .actionValues, .equity]
}

public struct NodeRequest: Hashable, Sendable {
    public var path: NodePath
    public var fields: NodeFields
    public var allowStaleValues: Bool
    public var withLine: Bool
    public init(path: NodePath, fields: NodeFields = .browse, allowStaleValues: Bool = true, withLine: Bool = true) {
        self.path = path; self.fields = fields; self.allowStaleValues = allowStaleValues; self.withLine = withLine
    }
}

/// All per-combo data of one node for every seat, so hovering never calls the engine.
public struct NodeSnapshot: Sendable, Equatable {
    public var header: NodeHeaderSnapshot
    public var seats: [SeatInfo]
    public var resolvedPath: NodePath       // solved instance (differs under isomorphism)
    public var iteration: UInt32
    public var valuesIteration: UInt32
    public var valuesStale: Bool
    public var valuesEstimated: Bool
    public var present: [HandMask]          // per seat
    public var reach: HandMatrix            // seats x 1326
    public var strategy: HandMatrix         // actions x 1326 (actor)
    public var ev: HandMatrix               // seats x 1326, empty unless requested
    public var equity: HandMatrix
    public var eqr: HandMatrix
    public var actionEV: HandMatrix         // actions x 1326 (actor)
    public var matchups: HandMatrix         // v0.2
    public var seatCombos: [Double]
    public var seatEV: [Double]
    public var seatEquity: [Double]
    public var seatEQR: [Double]
    public var actionFrequencies: [Double]
    public var actionFrequenciesReal: [Double]
    public var actionCombos: [Double]
    public var actionAverageEV: [Double]
    public init(header: NodeHeaderSnapshot, seats: [SeatInfo], resolvedPath: NodePath, iteration: UInt32,
                valuesIteration: UInt32, valuesStale: Bool, valuesEstimated: Bool, present: [HandMask],
                reach: HandMatrix, strategy: HandMatrix, ev: HandMatrix, equity: HandMatrix, eqr: HandMatrix,
                actionEV: HandMatrix, matchups: HandMatrix, seatCombos: [Double], seatEV: [Double],
                seatEquity: [Double], seatEQR: [Double], actionFrequencies: [Double],
                actionFrequenciesReal: [Double], actionCombos: [Double], actionAverageEV: [Double]) {
        self.header = header; self.seats = seats; self.resolvedPath = resolvedPath; self.iteration = iteration
        self.valuesIteration = valuesIteration; self.valuesStale = valuesStale; self.valuesEstimated = valuesEstimated
        self.present = present; self.reach = reach; self.strategy = strategy; self.ev = ev; self.equity = equity
        self.eqr = eqr; self.actionEV = actionEV; self.matchups = matchups; self.seatCombos = seatCombos
        self.seatEV = seatEV; self.seatEquity = seatEquity; self.seatEQR = seatEQR
        self.actionFrequencies = actionFrequencies; self.actionFrequenciesReal = actionFrequenciesReal
        self.actionCombos = actionCombos; self.actionAverageEV = actionAverageEV
    }
}

/// Line headers and the node in one round trip (D35).
public struct NavSnapshot: Sendable, Equatable {
    public var line: [NodeHeaderSnapshot]
    public var node: NodeSnapshot
    public init(line: [NodeHeaderSnapshot], node: NodeSnapshot) { self.line = line; self.node = node }
}

public enum CardState: String, Sendable, Codable { case dealt, isomorphic, dead }
public struct CardOutcome: Hashable, Sendable {
    public var card: Card
    public var state: CardState
    public var representative: Card?   // the solved card (isomorphic), the card itself (dealt), nil (dead)
    public init(card: Card, state: CardState, representative: Card?) {
        self.card = card; self.state = state; self.representative = representative
    }
}
public struct ChanceSnapshot: Sendable, Equatable {
    public var path: NodePath
    public var street: Street          // the street the card starts
    public var cards: [CardOutcome]    // all 52, card-index order
    public init(path: NodePath, street: Street, cards: [CardOutcome]) {
        self.path = path; self.street = street; self.cards = cards
    }
}

// v0.2 (E9): types frozen now, filled later.
public struct RunoutRow: Sendable, Equatable {
    public var card: Card
    public var available: Bool
    public var actionFrequencies: [Double]
    public var seatEV: [Double]
    public var seatEquity: [Double]
}
public struct RunoutSnapshot: Sendable, Equatable {
    public var template: NodePath
    public var actions: [ActionDescriptor]
    public var rows: [RunoutRow]
    public var average: RunoutRow?
}
public struct OutlineNode: Sendable, Equatable {
    public var path: NodePath
    public var kind: NodeKind
    public var actor: Int?
    public var pot: Int64
    public var actions: [ActionDescriptor]
    public var depth: Int
}
public struct TreeOutlineSnapshot: Sendable, Equatable {
    public var nodes: [OutlineNode]
}
