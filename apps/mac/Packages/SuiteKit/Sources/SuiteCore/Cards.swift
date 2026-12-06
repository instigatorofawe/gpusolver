// Cards, combos, hand classes and per-hand arrays (contract C3, gui.md §5.1).
// Numbering is identical to the engine's (cards.hpp, combos.hpp), so arrays cross the C++ boundary unchanged.

/// A card: index = 4 * rank + suit, rank 0...12 = 2...A, suit 0...3 = c, d, h, s (cards.hpp).
public struct Card: Hashable, Sendable, Comparable, Codable, CustomStringConvertible {
    public let index: UInt8

    public static let ranks: [Character] = Array("23456789TJQKA")
    public static let suits: [Character] = Array("cdhs")

    public init(index: UInt8) {
        precondition(index < 52, "card index out of range")
        self.index = index
    }
    public init(rank: Int, suit: Int) { self.init(index: UInt8(4 * rank + suit)) }
    /// "Qs", "8d"; case-insensitive rank and suit.
    public init?(_ text: some StringProtocol) {
        let chars = Array(text)
        guard chars.count == 2,
              let r = Card.ranks.firstIndex(of: Character(chars[0].uppercased())),
              let s = Card.suits.firstIndex(of: Character(chars[1].lowercased())) else { return nil }
        self.init(rank: r, suit: s)
    }
    public var rank: Int { Int(index) >> 2 }
    public var suit: Int { Int(index) & 3 }
    public var description: String { String([Card.ranks[rank], Card.suits[suit]]) }
    public static func < (a: Card, b: Card) -> Bool { a.index < b.index }

    /// "QsJh2h" -> [Qs, Jh, 2h]; nil on any malformed card.
    public static func parseList(_ text: String) -> [Card]? {
        let chars = Array(text)
        guard chars.count % 2 == 0 else { return nil }
        var out: [Card] = []
        for i in stride(from: 0, to: chars.count, by: 2) {
            guard let c = Card(String(chars[i...i + 1])) else { return nil }
            out.append(c)
        }
        return out
    }
}

/// One of the 1,326 two-card combos, in the engine's order: lexicographic by (lower card, higher card),
/// {2c,2d} = 0 ... {Ah,As} = 1325 (combos.hpp).
public struct Combo: Hashable, Sendable, Comparable, CustomStringConvertible {
    public static let count = 1326
    public let index: Int

    public init(index: Int) {
        precondition((0..<Combo.count).contains(index), "combo index out of range")
        self.index = index
    }
    public init(_ a: Card, _ b: Card) {
        precondition(a != b)
        let lo = Int(min(a.index, b.index)), hi = Int(max(a.index, b.index))
        self.init(index: lo * (101 - lo) / 2 + hi - 1)
    }
    /// Higher card first ("AhKh").
    public var cards: (high: Card, low: Card) { Combo.table[index] }
    public var description: String { "\(cards.high)\(cards.low)" }
    public var handClass: HandClass { HandClass(combo: self) }
    public func blocked(by mask: UInt64) -> Bool {
        let (h, l) = cards
        return mask & (1 << UInt64(h.index) | 1 << UInt64(l.index)) != 0
    }
    public static func < (a: Combo, b: Combo) -> Bool { a.index < b.index }

    public static let all: [Combo] = (0..<count).map { Combo(index: $0) }
    private static let table: [(high: Card, low: Card)] = {
        var t: [(high: Card, low: Card)] = []
        t.reserveCapacity(count)
        for lo in 0..<52 {
            for hi in (lo + 1)..<52 { t.append((Card(index: UInt8(hi)), Card(index: UInt8(lo)))) }
        }
        return t
    }()
}

/// One of the 169 cells of the 13x13 grid: row-major over ranks A...2; pairs on the diagonal, suited above
/// it, offsuit below ("AKs" = 1, "AKo" = 13). Same numbering as gs::api::class_of_combo().
public struct HandClass: Hashable, Sendable, Comparable, CustomStringConvertible {
    public static let count = 169
    public let index: Int

    public init(index: Int) {
        precondition((0..<HandClass.count).contains(index))
        self.index = index
    }
    public init(row: Int, column: Int) { self.init(index: row * 13 + column) }
    public init(combo: Combo) {
        let (h, l) = combo.cards
        let row = 12 - max(h.rank, l.rank), col = 12 - min(h.rank, l.rank)
        if row == col { self.init(row: row, column: row) }
        else if h.suit == l.suit { self.init(row: row, column: col) }
        else { self.init(row: col, column: row) }
    }
    public var row: Int { index / 13 }
    public var column: Int { index % 13 }
    public var isPair: Bool { row == column }
    public var isSuited: Bool { row < column }
    /// Combos in the class when no card is blocked: 6, 4 or 12.
    public var comboCount: Int { isPair ? 6 : isSuited ? 4 : 12 }
    public var description: String {
        let r = Array("AKQJT98765432")
        if isPair { return String([r[row], r[row]]) }
        return isSuited ? String([r[row], r[column], "s"]) : String([r[column], r[row], "o"])
    }
    public static func < (a: HandClass, b: HandClass) -> Bool { a.index < b.index }

    /// combo index -> class index (1326 entries).
    public static let ofCombo: [Int] = Combo.all.map { HandClass(combo: $0).index }
    /// class index -> combo indices.
    public static let combos: [[Int]] = {
        var t = Array(repeating: [Int](), count: count)
        for (c, k) in ofCombo.enumerated() { t[k].append(c) }
        return t
    }()
}

/// rows x 1326 floats, row-major (strategies, EVs, reach). Copied from C++ through the data pointer.
public struct HandMatrix: Sendable, Equatable {
    public private(set) var rows: Int
    public private(set) var values: [Float]

    public init(rows: Int, values: [Float]) {
        precondition(values.count == rows * Combo.count, "HandMatrix needs rows x 1326 values")
        self.rows = rows
        self.values = values
    }
    public init(rows: Int, repeating v: Float = 0) {
        self.init(rows: rows, values: Array(repeating: v, count: rows * Combo.count))
    }
    public static let empty = HandMatrix(rows: 0, values: [])
    public var isEmpty: Bool { rows == 0 }
    public subscript(row: Int, combo: Int) -> Float {
        get { values[row * Combo.count + combo] }
        set { values[row * Combo.count + combo] = newValue }
    }
    public func row(_ r: Int) -> ArraySlice<Float> { values[(r * Combo.count)..<((r + 1) * Combo.count)] }
}

/// A set of combos (1326 bits).
public struct HandMask: Sendable, Equatable, Hashable {
    public private(set) var words: [UInt64] = Array(repeating: 0, count: 21)
    public init() {}
    public init(_ combos: some Sequence<Int>) { for c in combos { insert(c) } }
    public func contains(_ c: Int) -> Bool { words[c >> 6] >> UInt64(c & 63) & 1 != 0 }
    public mutating func insert(_ c: Int) { words[c >> 6] |= 1 << UInt64(c & 63) }
    public mutating func remove(_ c: Int) { words[c >> 6] &= ~(1 << UInt64(c & 63)) }
    public var count: Int { words.reduce(0) { $0 + $1.nonzeroBitCount } }
    public static let all: HandMask = HandMask(0..<Combo.count)
}

public enum Street: UInt8, Sendable, Codable, CaseIterable, Comparable {
    case preflop, flop, turn, river   // preflop exists for the suite; the HU engine rejects it
    public static func < (a: Street, b: Street) -> Bool { a.rawValue < b.rawValue }
}

/// Seats are arrays everywhere; HU = 2 (gui.md §5.1).
public struct SeatInfo: Hashable, Sendable, Codable {
    public var index: Int
    public var id: String     // "BB"
    public var role: String   // "OOP"
    public init(index: Int, id: String, role: String) {
        self.index = index
        self.id = id
        self.role = role
    }
}
