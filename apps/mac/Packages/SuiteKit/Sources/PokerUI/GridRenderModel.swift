// The cached render model of the 13x13 grid (gui.md §3.5): computed once per snapshot, view or filter
// change; the Canvas draws only from it, and hovering never rebuilds it.
import Foundation
import SuiteCore

/// What a grid cell shows (gui.md §2.6, View ▸ ⌥⌘1-6).
nonisolated public enum GridMode: String, Hashable, Sendable, Codable, CaseIterable {
    case strategy, strategyEV = "strategy_ev", ev, equity, eqr, range

    public init(_ v: ViewMode) {
        switch v {
        case .strategy: self = .strategy
        case .strategyEV: self = .strategyEV
        case .ev, .compareEV: self = .ev
        case .equity: self = .equity
        case .eqr: self = .eqr
        case .range: self = .range
        }
    }
    public var isHeatMap: Bool { self == .ev || self == .equity || self == .eqr || self == .range }
}

/// Appearance ▸ Cell weight (C6 §5). v0.1 ships `none` (Pio's full cell) and `fillHeight`; Pio's
/// `squareSize` and `bandWidth` are v0.2 (U15).
nonisolated public enum CellWeightMode: String, Hashable, Sendable, Codable, CaseIterable {
    case none, fillHeight = "fill_height"
}

/// Inputs of the render model besides the node.
nonisolated public struct GridOptions: Sendable, Equatable {
    public var palette: ActionPalette
    public var bandOrder: BandOrder
    public var weightMode: CellWeightMode
    public var units: Units
    public var bigBlind: Double
    public var heatPalette: HeatScale.Palette
    /// Fixed heat scale (Settings); nil = fitted per node (C6 §3).
    public var fixedScale: HeatScale?
    /// Action summary filter (engine action indices); empty = none.
    public var actionFilter: Set<Int>
    /// Print per-action frequencies under the label when the cell is wide enough (Pio's cells, C6 §5).
    public var showActionNumbers: Bool
    /// Starting range of the seat (1326) so the weight is relative to it (C6 §5); nil = live combos.
    public var initialWeights: [Float]?
    public var format: NumberFormat

    public init(palette: ActionPalette = .classic, bandOrder: BandOrder = .aggressiveFirst,
                weightMode: CellWeightMode = .none, units: Units = .chips, bigBlind: Double = 2,
                heatPalette: HeatScale.Palette = .standard, fixedScale: HeatScale? = nil,
                actionFilter: Set<Int> = [], showActionNumbers: Bool = true, initialWeights: [Float]? = nil,
                format: NumberFormat = NumberFormat()) {
        self.palette = palette; self.bandOrder = bandOrder; self.weightMode = weightMode; self.units = units
        self.bigBlind = bigBlind; self.heatPalette = heatPalette; self.fixedScale = fixedScale
        self.actionFilter = actionFilter; self.showActionNumbers = showActionNumbers
        self.initialWeights = initialWeights; self.format = format
    }
    public static func == (a: GridOptions, b: GridOptions) -> Bool {
        a.palette == b.palette && a.bandOrder == b.bandOrder && a.weightMode == b.weightMode && a.units == b.units
            && a.bigBlind == b.bigBlind && a.heatPalette == b.heatPalette && a.fixedScale == b.fixedScale
            && a.actionFilter == b.actionFilter && a.showActionNumbers == b.showActionNumbers
            && a.initialWeights == b.initialWeights && a.format.locale == b.format.locale
    }
}

/// One vertical band of a strategy cell.
nonisolated public struct GridBand: Sendable, Equatable {
    public var action: Int          // engine index
    public var fraction: Double     // width share
    public var color: RGB
    public var dimmed: Bool         // not in the action filter
}

nonisolated public struct GridCell: Sendable, Equatable, Identifiable {
    public enum State: Sendable, Equatable { case normal, notInRange, blocked }
    public var handClass: HandClass
    public var label: String
    public var state: State
    /// Strategy modes: bands in display (band) order; empty in heat modes.
    public var bands: [GridBand]
    /// Heat modes: the cell colour.
    public var heat: RGB?
    /// Height share of the filled part, 0...1 (1 = full cell; < 1 only in the fill-height weight mode).
    public var fill: Double
    /// Corner value (Strategy+EV: class EV; heat modes: the value).
    public var corner: String?
    /// Per-action numbers in band order ("B121 0.39 B72 0.07 X 0.54"), shown in wide cells.
    public var actionLine: String?
    /// Filtered out by the action filter (drawn at 25% opacity).
    public var dimmed: Bool
    public var accessibilityText: String
    public var id: Int { handClass.index }
}

nonisolated public struct GridRenderModel: Sendable, Equatable {
    public var mode: GridMode
    public var cells: [GridCell]
    public var heatScale: HeatScale?
    /// "OOP (BB) to act · Strategy · 287.3 of 412.0 combos" style caption parts.
    public var seatTitle: String
    public var combos: Double
    public var weightMode: CellWeightMode

    public init(mode: GridMode, cells: [GridCell], heatScale: HeatScale?, seatTitle: String, combos: Double,
                weightMode: CellWeightMode) {
        precondition(cells.count == HandClass.count)
        self.mode = mode; self.cells = cells; self.heatScale = heatScale; self.seatTitle = seatTitle
        self.combos = combos; self.weightMode = weightMode
    }

    /// An empty grid (labels only), e.g. while nothing is loaded.
    public static let empty = GridRenderModel(
        mode: .strategy,
        cells: (0..<HandClass.count).map {
            let k = HandClass(index: $0)
            return GridCell(handClass: k, label: k.description, state: .notInRange, bands: [], heat: nil, fill: 1,
                            corner: nil, actionLine: nil, dimmed: false, accessibilityText: "\(k): no data")
        },
        heatScale: nil, seatTitle: "", combos: 0, weightMode: .none)

    /// Centre of the EV heat map: the seat's range EV (HandMath.summary, the value the node panel shows),
    /// else the combo-weighted mean of the class EVs.
    static func evCentre(_ node: NodeSnapshot, seat: Int, agg: [HandMath.ClassAggregate]) -> Double {
        if let ev = HandMath.summary(node, seat: seat).ev, ev.isFinite { return ev }
        var sum = 0.0, w = 0.0
        for a in agg where a.inRange { if let ev = a.ev { sum += a.combos * ev; w += a.combos } }
        return w > 0 ? sum / w : 0
    }

    /// Builds the model for `seat` at `node`. Strategy modes on a non-acting seat fall back to the range
    /// heat map (that seat has no decision here).
    public static func make(node: NodeSnapshot, seat: Int, mode requested: GridMode, options o: GridOptions = GridOptions(),
                            aggregates: [HandMath.ClassAggregate]? = nil) -> GridRenderModel {
        let agg = aggregates ?? HandMath.classGrid(node, seat: seat, initialWeights: o.initialWeights)
        let actions = node.header.actions
        let isActor = node.header.actor == seat && node.strategy.rows == actions.count && !actions.isEmpty
        var mode = requested
        if !isActor && (mode == .strategy || mode == .strategyEV) { mode = .range }
        let hasValues = agg.contains { $0.ev != nil }
        if !hasValues && (mode == .ev || mode == .eqr) { mode = .range }
        if !agg.contains(where: { $0.equity != nil }) && mode == .equity { mode = .range }

        let colors = o.palette.colors(for: actions)
        let order = o.bandOrder.permutation(actions)
        let pot = Double(node.header.pot)
        let f = o.format

        // Heat scale over the present classes.
        func metric(_ a: HandMath.ClassAggregate) -> Double? {
            switch mode {
            case .ev: a.ev
            case .equity: a.equity
            case .eqr: a.eqr
            case .range: a.weight
            case .strategy, .strategyEV: nil
            }
        }
        var scale: HeatScale? = nil
        if mode.isHeatMap {
            let values = agg.filter(\.inRange).compactMap(metric)
            switch mode {
            case .range: scale = o.fixedScale ?? HeatScale(kind: .sequential, lower: 0, upper: 1, palette: o.heatPalette)
            case .ev:
                // Centre = the seat's range EV at the node (C6 §3 as corrected by U2-6): under C5 every
                // class EV is a pot share >= 0, so a scale centred at 0 put every class in its upper third.
                scale = o.fixedScale ?? HeatScale.fitting(values, kind: .diverging,
                                                          centre: evCentre(node, seat: seat, agg: agg),
                                                          palette: o.heatPalette)
            case .equity: scale = o.fixedScale ?? HeatScale.fitting(values, kind: .diverging, centre: 0.5, palette: o.heatPalette)
            case .eqr: scale = o.fixedScale ?? HeatScale.fitting(values, kind: .diverging, centre: 1, palette: o.heatPalette)
            default: break
            }
        }
        func evText(_ v: Double) -> String { f.ev(v, units: o.units, pot: pot, bb: o.bigBlind) }
        func short(_ a: ActionDescriptor) -> String {
            switch a.kind {
            case .fold: "F"
            case .check: "X"
            case .call: "C"
            case .bet: "B\(a.streetTo)"
            case .raise: "R\(a.streetTo)"
            case .allIn: "A\(a.streetTo)"
            }
        }

        var cells: [GridCell] = []
        cells.reserveCapacity(HandClass.count)
        for a in agg {
            let k = a.handClass
            let label = k.description
            if a.isBlocked {
                cells.append(GridCell(handClass: k, label: label, state: .blocked, bands: [], heat: nil, fill: 1,
                                      corner: nil, actionLine: nil, dimmed: false,
                                      accessibilityText: "\(label): blocked by the board"))
                continue
            }
            if !a.inRange {
                cells.append(GridCell(handClass: k, label: label, state: .notInRange, bands: [], heat: nil, fill: 1,
                                      corner: nil, actionLine: nil, dimmed: false,
                                      accessibilityText: "\(label): not in range"))
                continue
            }
            let fill = o.weightMode == .fillHeight ? a.weight : 1
            let combosText = "\(f.combos(a.combos)) combos"
            switch mode {
            case .strategy, .strategyEV:
                let filtered = !o.actionFilter.isEmpty
                let bands = order.map { i in
                    GridBand(action: i, fraction: a.mix.indices.contains(i) ? a.mix[i] : 0, color: colors[i],
                             dimmed: filtered && !o.actionFilter.contains(i))
                }
                let selectedShare = filtered ? o.actionFilter.reduce(0.0) { $0 + (a.mix.indices.contains($1) ? a.mix[$1] : 0) } : 1
                let parts = order.map { i in
                    "\(actions[i].label.lowercased()) \(f.percent(a.mix.indices.contains(i) ? a.mix[i] : 0))"
                }
                var corner: String? = nil
                var acc = "\(label): " + parts.joined(separator: ", ") + ", " + combosText
                if mode == .strategyEV, let ev = a.ev {
                    corner = evText(ev)
                    acc += ", EV \(corner!)"
                }
                let line = o.showActionNumbers
                    ? order.filter { a.mix.indices.contains($0) && a.mix[$0] >= 0.005 }
                        .map { "\(short(actions[$0])) \(f.fraction(a.mix[$0]))" }
                        .joined(separator: " ")
                    : nil
                cells.append(GridCell(handClass: k, label: label, state: .normal, bands: bands, heat: nil, fill: fill,
                                      corner: corner, actionLine: line, dimmed: filtered && selectedShare < 0.005,
                                      accessibilityText: acc))
            case .ev, .equity, .eqr, .range:
                let v = metric(a) ?? 0
                let text: String
                switch mode {
                case .ev: text = evText(v)
                case .equity: text = f.percent(v)
                case .eqr: text = f.eqr(v)
                default: text = f.combos(a.combos)
                }
                let name = mode == .ev ? "EV" : mode == .equity ? "equity" : mode == .eqr ? "EQR" : "combos"
                cells.append(GridCell(handClass: k, label: label, state: .normal, bands: [],
                                      heat: scale!.color(v), fill: fill, corner: text, actionLine: nil, dimmed: false,
                                      accessibilityText: "\(label): \(name) \(text), \(combosText)"))
            }
        }
        let seatInfo = node.seats.indices.contains(seat) ? node.seats[seat] : SeatInfo(index: seat, id: "", role: "")
        let who = seatInfo.id.isEmpty ? seatInfo.role : "\(seatInfo.role) (\(seatInfo.id))"
        let combos = agg.map(\.combos).reduce(0, +)
        let title = node.header.actor == seat ? "\(who) to act" : who
        return GridRenderModel(mode: mode, cells: cells, heatScale: scale, seatTitle: title, combos: combos,
                               weightMode: o.weightMode)
    }
}
