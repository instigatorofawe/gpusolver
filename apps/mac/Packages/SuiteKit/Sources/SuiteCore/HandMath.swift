// Class aggregation and range summaries over the 1326 arrays of a NodeSnapshot (gui.md D6, §2.6;
// semantics docs/design/nodeview.md, C5). Runs in Swift on the main actor in microseconds, so a view or
// filter change never waits for the solver.
//
// Weights (C5): strategy mixes and frequencies weight combos by reach alone (§4); every value aggregate
// (EV, equity, EQR, per-action EV) weights combo c of seat s by w = reach[s][c] x matchups[s][c], where
// matchups is the opponent's reach over the combos compatible with c and the board (§5). v0.1 snapshots
// carry no `matchups` field, so HandMath computes it (inclusion-exclusion, O(1326)).

public enum HandMath {
    /// 52-bit mask of the cards.
    public static func cardMask(_ cards: [Card]) -> UInt64 {
        cards.reduce(0) { $0 | 1 << UInt64($1.index) }
    }

    /// Combos that do not touch the board.
    public static func liveMask(board: [Card]) -> HandMask {
        let m = cardMask(board)
        return HandMask(Combo.all.lazy.filter { !$0.blocked(by: m) }.map(\.index))
    }

    /// matchups[c] = Σ opponent reach over combos sharing no card with c (board-blocked combos are 0 in
    /// the opponent's reach already; c itself board-blocked -> 0).
    public static func matchups(opponentReach r: some RandomAccessCollection<Float>, board: [Card]) -> [Double] {
        precondition(r.count == Combo.count)
        let base = r.startIndex
        var total = 0.0
        var perCard = [Double](repeating: 0, count: 52)
        for c in 0..<Combo.count {
            let v = Double(r[r.index(base, offsetBy: c)])
            if v == 0 { continue }
            total += v
            let (h, l) = Combo.cardTable[c]
            perCard[Int(h)] += v
            perCard[Int(l)] += v
        }
        let bm = cardMask(board)
        var out = [Double](repeating: 0, count: Combo.count)
        for c in 0..<Combo.count {
            let (h, l) = Combo.cardTable[c]
            if bm & (1 << UInt64(h) | 1 << UInt64(l)) != 0 { continue }
            out[c] = max(0, total - perCard[Int(h)] - perCard[Int(l)] + Double(r[r.index(base, offsetBy: c)]))
        }
        return out
    }

    /// Value weights w[s][c] = reach x matchups for HU nodes; plain reach for other seat counts.
    public static func valueWeights(_ node: NodeSnapshot, seat s: Int) -> [Double] {
        let reach = node.reach.row(s)
        let base = reach.startIndex
        guard node.seats.count == 2 else { return reach.map(Double.init) }
        let m = node.matchups.rows == 2 ? node.matchups.row(s).map(Double.init)
            : matchups(opponentReach: node.reach.row(1 - s), board: node.header.board)
        return (0..<Combo.count).map { Double(reach[base + $0]) * m[$0] }
    }

    // MARK: Class grid

    /// One of the 169 cells, aggregated over its combos.
    public struct ClassAggregate: Sendable, Equatable {
        public var handClass: HandClass
        /// Combos not blocked by the board (0 = fully board-blocked: hatched).
        public var liveCombos: Int
        /// Combos present at the node (in range with non-zero reach).
        public var presentCombos: Int
        /// Weighted combos in range at the node, Σ reach (a 0.5 weight counts half).
        public var combos: Double
        /// Weight in range, 0...1: `combos` / Σ initial weight of the live combos when initial weights are
        /// given (C6 §5), else / `liveCombos` (gui.md §2.6). Drives the weight cell modes.
        public var weight: Double
        /// Actor only: reach-weighted strategy mix per action (engine order); empty otherwise.
        public var mix: [Double]
        /// Actor only, with action values: per-action EV of the hands taking it (w x strategy weighted).
        public var actionEV: [Double]
        public var ev: Double?
        public var equity: Double?
        public var eqr: Double?
        public var isBlocked: Bool { liveCombos == 0 }
        public var inRange: Bool { presentCombos > 0 && combos > 0 }
    }

    /// 169 aggregates in HandClass order for `seat`. `initialWeights` (1326, e.g. the root reach) makes
    /// `weight` relative to the starting range.
    public static func classGrid(_ node: NodeSnapshot, seat: Int, initialWeights: [Float]? = nil) -> [ClassAggregate] {
        let board = cardMask(node.header.board)
        let present = node.present.indices.contains(seat) ? node.present[seat] : HandMask()
        let hasReach = node.reach.rows > seat
        let reach: [Float] = hasReach ? Array(node.reach.row(seat)) : []
        let isActor = node.header.actor == seat && node.strategy.rows == node.header.actions.count
            && node.strategy.rows > 0
        let nA = isActor ? node.strategy.rows : 0
        let hasValues = node.ev.rows > seat
        let hasEquity = node.equity.rows > seat
        let hasActionEV = isActor && node.actionEV.rows == nA
        let w: [Double] = (hasValues || hasEquity) && hasReach ? valueWeights(node, seat: seat) : []
        let pot = Double(node.header.pot)

        var out: [ClassAggregate] = []
        out.reserveCapacity(HandClass.count)
        for k in 0..<HandClass.count {
            var live = 0, nPresent = 0
            var combos = 0.0, initial = 0.0
            var mix = [Double](repeating: 0, count: nA)
            var aev = [Double](repeating: 0, count: hasActionEV ? nA : 0)
            var aevW = [Double](repeating: 0, count: hasActionEV ? nA : 0)
            var evSum = 0.0, eqSum = 0.0, wSum = 0.0, evReach = 0.0, eqReach = 0.0
            for c in HandClass.combos[k] {
                let (h, l) = Combo.cardTable[c]
                if board & (1 << UInt64(h) | 1 << UInt64(l)) != 0 { continue }
                live += 1
                if let iw = initialWeights { initial += Double(iw[c]) }
                guard present.contains(c), hasReach else { continue }
                let r = Double(reach[c])
                guard r > 0 else { continue }
                nPresent += 1
                combos += r
                for a in 0..<nA {
                    let p = Double(node.strategy[a, c])
                    mix[a] += r * p
                    if hasActionEV {
                        let wa = (w.isEmpty ? r : w[c]) * p
                        aev[a] += wa * Double(node.actionEV[a, c])
                        aevW[a] += wa
                    }
                }
                let wc = w.isEmpty ? r : w[c]
                wSum += wc
                if hasValues { evSum += wc * Double(node.ev[seat, c]); evReach += r * Double(node.ev[seat, c]) }
                if hasEquity { eqSum += wc * Double(node.equity[seat, c]); eqReach += r * Double(node.equity[seat, c]) }
            }
            if combos > 0 { for a in 0..<nA { mix[a] /= combos } }
            for a in aev.indices { aev[a] = aevW[a] > 0 ? aev[a] / aevW[a] : 0 }
            // Fall back to reach weights when the matchup weights vanish (a hand blocking every opponent hand).
            let useW = wSum > 0
            let ev: Double? = hasValues && combos > 0 ? (useW ? evSum / wSum : evReach / combos) : nil
            let eq: Double? = hasEquity && combos > 0 ? (useW ? eqSum / wSum : eqReach / combos) : nil
            var eqr: Double? = nil
            if let ev, let eq { eqr = eq > 0 && pot > 0 ? ev / (eq * pot) : 0 }
            let denom = initialWeights != nil ? initial : Double(live)
            out.append(ClassAggregate(handClass: HandClass(index: k), liveCombos: live, presentCombos: nPresent,
                                      combos: combos, weight: denom > 0 ? min(1, combos / denom) : 0,
                                      mix: combos > 0 ? mix : [], actionEV: combos > 0 ? aev : [],
                                      ev: ev, equity: eq, eqr: eqr))
        }
        return out
    }

    // MARK: Range summary

    /// Range-level numbers of one seat at a node (C5 §4-5); equal to the engine's NodeView aggregates.
    public struct RangeSummary: Sendable, Equatable {
        public var combos: Double
        public var ev: Double?
        public var equity: Double?
        public var eqr: Double?
        /// Actor only (engine order): reach-weighted frequency, weighted combos, average EV of the takers.
        public var actionFrequencies: [Double]
        public var actionCombos: [Double]
        public var actionAverageEV: [Double]
    }

    /// `mask` restricts the summary to a subset of combos (v0.2 filters; nil = all).
    public static func summary(_ node: NodeSnapshot, seat: Int, mask: HandMask? = nil) -> RangeSummary {
        let present = node.present.indices.contains(seat) ? node.present[seat] : HandMask()
        guard node.reach.rows > seat else {
            return RangeSummary(combos: 0, ev: nil, equity: nil, eqr: nil, actionFrequencies: [], actionCombos: [],
                                actionAverageEV: [])
        }
        let reach = Array(node.reach.row(seat))
        let isActor = node.header.actor == seat && node.strategy.rows == node.header.actions.count
        let nA = isActor ? node.strategy.rows : 0
        let hasValues = node.ev.rows > seat, hasEquity = node.equity.rows > seat
        let hasActionEV = isActor && node.actionEV.rows == nA && nA > 0
        let w: [Double] = hasValues || hasEquity || hasActionEV ? valueWeights(node, seat: seat) : []
        var combos = 0.0, wSum = 0.0, ev = 0.0, eq = 0.0
        var aCombos = [Double](repeating: 0, count: nA)
        var aEV = [Double](repeating: 0, count: nA), aW = [Double](repeating: 0, count: nA)
        for c in 0..<Combo.count where present.contains(c) && (mask?.contains(c) ?? true) {
            let r = Double(reach[c])
            combos += r
            let wc = w.isEmpty ? r : w[c]
            wSum += wc
            if hasValues { ev += wc * Double(node.ev[seat, c]) }
            if hasEquity { eq += wc * Double(node.equity[seat, c]) }
            for a in 0..<nA {
                let p = Double(node.strategy[a, c])
                aCombos[a] += r * p
                if hasActionEV { aEV[a] += wc * p * Double(node.actionEV[a, c]); aW[a] += wc * p }
            }
        }
        let seatEV: Double? = hasValues && wSum > 0 ? ev / wSum : nil
        let seatEq: Double? = hasEquity && wSum > 0 ? eq / wSum : nil
        var eqr: Double? = nil
        if let seatEV, let seatEq { eqr = seatEq > 0 && node.header.pot > 0 ? seatEV / (seatEq * Double(node.header.pot)) : 0 }
        return RangeSummary(combos: combos, ev: seatEV, equity: seatEq, eqr: eqr,
                            actionFrequencies: aCombos.map { combos > 0 ? $0 / combos : 0 }, actionCombos: aCombos,
                            actionAverageEV: hasActionEV ? (0..<nA).map { aW[$0] > 0 ? aEV[$0] / aW[$0] : 0 } : [])
    }

    // MARK: Combo detail

    public struct ComboRow: Sendable, Equatable, Identifiable {
        public enum Status: Sendable, Equatable { case present, notInRange, boardBlocked(Card) }
        public var combo: Combo
        public var status: Status
        public var reach: Double
        public var strategy: [Double]     // actor only, engine order
        public var actionEV: [Double]     // actor only, with action values
        public var ev: Double?
        public var equity: Double?
        public var eqr: Double?
        public var id: Int { combo.index }
    }
    /// The combo detail of one class (gui.md §2.6): one row per combo (suit matrix and table), and the class
    /// aggregate.
    public struct ClassDetail: Sendable, Equatable {
        public var handClass: HandClass
        public var seat: Int
        public var rows: [ComboRow]
        public var aggregate: ClassAggregate
    }

    public static func classDetail(_ node: NodeSnapshot, seat: Int, handClass: HandClass,
                                   aggregate: ClassAggregate? = nil) -> ClassDetail {
        let boardCards = node.header.board
        let board = cardMask(boardCards)
        let present = node.present.indices.contains(seat) ? node.present[seat] : HandMask()
        let isActor = node.header.actor == seat && node.strategy.rows == node.header.actions.count
        let nA = isActor ? node.strategy.rows : 0
        let pot = Double(node.header.pot)
        let rows = HandClass.combos[handClass.index].map { c -> ComboRow in
            let combo = Combo(index: c)
            let (h, l) = combo.cards
            if board & (1 << UInt64(h.index) | 1 << UInt64(l.index)) != 0 {
                let blocker = boardCards.first { $0 == h || $0 == l } ?? h
                return ComboRow(combo: combo, status: .boardBlocked(blocker), reach: 0, strategy: [], actionEV: [],
                                ev: nil, equity: nil, eqr: nil)
            }
            let r = node.reach.rows > seat ? Double(node.reach[seat, c]) : 0
            guard present.contains(c), r > 0 else {
                return ComboRow(combo: combo, status: .notInRange, reach: 0, strategy: [], actionEV: [], ev: nil,
                                equity: nil, eqr: nil)
            }
            let ev = node.ev.rows > seat ? Double(node.ev[seat, c]) : nil
            let eq = node.equity.rows > seat ? Double(node.equity[seat, c]) : nil
            var eqr: Double? = node.eqr.rows > seat ? Double(node.eqr[seat, c]) : nil
            if eqr == nil, let ev, let eq { eqr = eq > 0 && pot > 0 ? ev / (eq * pot) : 0 }
            return ComboRow(combo: combo, status: .present, reach: r,
                            strategy: (0..<nA).map { Double(node.strategy[$0, c]) },
                            actionEV: node.actionEV.rows == nA ? (0..<nA).map { Double(node.actionEV[$0, c]) } : [],
                            ev: ev, equity: eq, eqr: eqr)
        }
        let agg = aggregate ?? classGrid(node, seat: seat)[handClass.index]
        return ClassDetail(handClass: handClass, seat: seat, rows: rows, aggregate: agg)
    }
}

extension Combo {
    /// combo index -> (high card index, low card index), for hot loops.
    public static let cardTable: [(UInt8, UInt8)] = Combo.all.map { ($0.cards.high.index, $0.cards.low.index) }
}
