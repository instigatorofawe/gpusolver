// ComboDetail (gui.md §2.6 "Combo detail", D19, §5.2): the suit matrix of one hand class on top (each
// cell = a combo's action mix; blocked combos greyed with the reason), per-combo rows below (strategy bar,
// per-action frequency, EV and per-action EV, equity, EQR, weight) and the class row. The host scrolls it
// (dock panel) when it does not fit.
import SwiftUI
import SuiteCore

public struct ComboDetail: View {
    public enum Sort: String, Hashable, Sendable, CaseIterable { case combo, ev, weight }

    let detail: HandMath.ClassDetail?
    let actions: [ActionDescriptor]
    let pot: Int64
    let display: ValueDisplay
    let caption: String
    let frozen: Bool
    @State private var sort: Sort = .ev

    /// - Parameters:
    ///   - detail: rows of the class (`HandMath.classDetail`); nil shows a hint ("hover a hand").
    ///   - actions: the node's actions (engine order; columns are shown in band order).
    ///   - pot: pot at the node (EV units).
    ///   - caption: context line, e.g. "at r:0:c:b18:c:8d · OOP to act".
    ///   - frozen: ⌥ is held (the panel ignores hover).
    public init(detail: HandMath.ClassDetail?, actions: [ActionDescriptor], pot: Int64, display: ValueDisplay = ValueDisplay(),
                caption: String = "", frozen: Bool = false) {
        self.detail = detail; self.actions = actions; self.pot = pot; self.display = display; self.caption = caption
        self.frozen = frozen
    }

    public var body: some View {
        if let detail {
            content(detail)
        } else {
            Text("Hover or click a hand in the grid").foregroundStyle(.secondary)
                .frame(maxWidth: .infinity, maxHeight: .infinity)
        }
    }

    @ViewBuilder func content(_ d: HandMath.ClassDetail) -> some View {
        let colors = display.palette.colors(for: actions)
        let order = display.bandOrder.permutation(actions)
        let hasActions = d.rows.contains { !$0.strategy.isEmpty }
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                Text(d.handClass.description).font(.headline)
                Text(caption).foregroundStyle(.secondary).lineLimit(1)
                if frozen { Text("(frozen: ⌥)").foregroundStyle(.orange) }
                Spacer()
                Picker("Sort", selection: $sort) {
                    Text("Combo").tag(Sort.combo); Text("EV").tag(Sort.ev); Text("Weight").tag(Sort.weight)
                }
                .pickerStyle(.menu).fixedSize()
            }
            SuitMatrix(detail: d, colors: colors, order: order)
            Grid(alignment: .trailing, horizontalSpacing: 10, verticalSpacing: 3) {
                    GridRow {
                        Text("combo").gridColumnAlignment(.leading)
                        if hasActions { Text("strategy").gridColumnAlignment(.leading) }
                        ForEach(order, id: \.self) { a in Text(short(actions[a])) }
                        Text("EV")
                        if d.rows.contains(where: { !$0.actionEV.isEmpty }) {
                            ForEach(order, id: \.self) { a in Text("EV·\(short(actions[a]))") }
                        }
                        Text("Eq"); Text("EQR"); Text("Weight")
                    }
                    .font(.caption.weight(.semibold)).foregroundStyle(.secondary)
                    ForEach(sorted(d.rows)) { row in
                        GridRow { rowCells(row, colors: colors, order: order, hasActions: hasActions,
                                           hasActionEV: d.rows.contains { !$0.actionEV.isEmpty }) }
                            .opacity(row.status == .present ? 1 : 0.45)
                    }
                    Divider().gridCellUnsizedAxes(.horizontal)
                    GridRow { classCells(d.aggregate, colors: colors, order: order, hasActions: hasActions,
                                         hasActionEV: d.rows.contains { !$0.actionEV.isEmpty }) }
                        .fontWeight(.semibold)
                }
                .font(.callout.monospacedDigit())
        }
        .padding(8)
        .accessibilityElement(children: .contain)
        .accessibilityLabel("Combo detail \(d.handClass)")
    }

    func short(_ a: ActionDescriptor) -> String {
        switch a.kind {
        case .fold: "Fold"
        case .check: "Check"
        case .call: "Call"
        case .bet: "Bet\(a.streetTo)"
        case .raise: "R\(a.streetTo)"
        case .allIn: "AI"
        }
    }

    func sorted(_ rows: [HandMath.ComboRow]) -> [HandMath.ComboRow] {
        switch sort {
        case .combo: rows
        case .ev: rows.sorted { ($0.ev ?? -.infinity) > ($1.ev ?? -.infinity) }
        case .weight: rows.sorted { $0.reach > $1.reach }
        }
    }

    @ViewBuilder func rowCells(_ r: HandMath.ComboRow, colors: [RGB], order: [Int], hasActions: Bool, hasActionEV: Bool) -> some View {
        let f = display.format
        HStack(spacing: 2) { Text(r.combo.cards.high.description); Text(r.combo.cards.low.description) }
            .gridColumnAlignment(.leading)
        if hasActions {
            if r.strategy.isEmpty { Text(statusText(r)).foregroundStyle(.secondary) }
            else { MixBar(fractions: order.map { r.strategy[$0] }, colors: order.map { colors[$0] }).frame(width: 110, height: 10) }
        }
        ForEach(order, id: \.self) { a in Text(r.strategy.indices.contains(a) ? f.percent(r.strategy[a]) : "") }
        Text(r.ev.map { display.ev($0, pot: pot) } ?? (hasActions ? "" : statusText(r)))
        if hasActionEV {
            ForEach(order, id: \.self) { a in Text(r.actionEV.indices.contains(a) ? display.ev(r.actionEV[a], pot: pot) : "") }
        }
        Text(r.equity.map(f.percent) ?? "")
        Text(r.eqr.map(f.eqr) ?? "")
        Text(r.status == .present ? String(format: "%.2f", r.reach) : "")
    }

    @ViewBuilder func classCells(_ a: HandMath.ClassAggregate, colors: [RGB], order: [Int], hasActions: Bool, hasActionEV: Bool) -> some View {
        let f = display.format
        Text("class").gridColumnAlignment(.leading)
        if hasActions {
            if a.mix.isEmpty { Text("") }
            else { MixBar(fractions: order.map { a.mix[$0] }, colors: order.map { colors[$0] }).frame(width: 110, height: 10) }
        }
        ForEach(order, id: \.self) { i in Text(a.mix.indices.contains(i) ? f.percent(a.mix[i]) : "") }
        Text(a.ev.map { display.ev($0, pot: pot) } ?? "")
        if hasActionEV {
            ForEach(order, id: \.self) { i in Text(a.actionEV.indices.contains(i) ? display.ev(a.actionEV[i], pot: pot) : "") }
        }
        Text(a.equity.map(f.percent) ?? "")
        Text(a.eqr.map(f.eqr) ?? "")
        Text(String(format: "%.2f", a.combos))
    }

    func statusText(_ r: HandMath.ComboRow) -> String {
        switch r.status {
        case .present: ""
        case .notInRange: "not in range"
        case .boardBlocked(let c): "blocked by \(c)"
        }
    }
}

/// 4x4 suit matrix: row = suit of the first card, column = suit of the second (♠ ♥ ♦ ♣); pairs fill the
/// upper triangle, suited hands the diagonal, offsuit hands the rest.
struct SuitMatrix: View {
    let detail: HandMath.ClassDetail
    let colors: [RGB]
    let order: [Int]
    static let suits = [3, 2, 1, 0]

    var body: some View {
        let k = detail.handClass
        let ranks = Array("AKQJT98765432")
        let hi = ranks[k.isSuited || k.isPair ? k.row : k.column], lo = ranks[k.isSuited || k.isPair ? k.column : k.row]
        var cells: [Int: HandMath.ComboRow] = [:]
        for r in detail.rows {
            let (h, l) = r.combo.cards
            cells[Self.suits.firstIndex(of: h.suit)! * 4 + Self.suits.firstIndex(of: l.suit)!] = r
        }
        return Grid(horizontalSpacing: 3, verticalSpacing: 3) {
            GridRow {
                Text("")
                ForEach(Self.suits, id: \.self) { s in Text("\(lo)\(CardStyle.symbols[s])").font(.caption) }
            }
            ForEach(0..<4, id: \.self) { i in
                GridRow {
                    Text("\(hi)\(CardStyle.symbols[Self.suits[i]])").font(.caption)
                    ForEach(0..<4, id: \.self) { j in cell(cells[i * 4 + j]) }
                }
            }
        }
    }

    @ViewBuilder func cell(_ r: HandMath.ComboRow?) -> some View {
        let shape = RoundedRectangle(cornerRadius: 3)
        Group {
            if let r, r.status == .present, !r.strategy.isEmpty {
                MixBar(fractions: order.map { r.strategy[$0] }, colors: order.map { colors[$0] }).clipShape(shape)
            } else if let r, r.status == .present {
                shape.fill(Color.accentColor.opacity(0.35 + 0.65 * min(1, r.reach)))
            } else if let r {
                shape.fill(Color.secondary.opacity(0.2))
                    .overlay(Text(r.status == .notInRange ? "–" : "×").font(.caption2).foregroundStyle(.secondary))
            } else {
                Color.clear
            }
        }
        .frame(width: 44, height: 16)
        .help(r.map { "\($0.combo)" } ?? "")
    }
}
