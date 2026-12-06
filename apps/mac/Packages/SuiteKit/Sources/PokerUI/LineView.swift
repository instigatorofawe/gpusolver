// LineView (gui.md §2.5 "Line view", §5.2): Pio's tree strip. One box per node on the line: decision
// boxes list every action with its range frequency (D16) and mark the action taken; chance boxes show the
// dealt card ("~" when it was solved through an isomorphic card); the current node is highlighted.
import AppKit
import SwiftUI
import SuiteCore

/// Formatting choices shared by the browser components.
nonisolated public struct ValueDisplay: Sendable, Equatable {
    public var units: Units
    public var bigBlind: Double
    public var format: NumberFormat
    public var palette: ActionPalette
    public var bandOrder: BandOrder
    public init(units: Units = .chips, bigBlind: Double = 2, format: NumberFormat = NumberFormat(),
                palette: ActionPalette = .classic, bandOrder: BandOrder = .aggressiveFirst) {
        self.units = units; self.bigBlind = bigBlind; self.format = format; self.palette = palette
        self.bandOrder = bandOrder
    }
    public static func == (a: ValueDisplay, b: ValueDisplay) -> Bool {
        a.units == b.units && a.bigBlind == b.bigBlind && a.format.locale == b.format.locale
            && a.palette == b.palette && a.bandOrder == b.bandOrder
    }

    /// "Bet 18" / "Bet 33%" / "Bet 9 bb" per View ▸ Units; check / call / fold unchanged.
    public func label(_ a: ActionDescriptor, pot: Int64) -> String {
        let name: String
        switch a.kind {
        case .fold, .check, .call: return a.label
        case .bet: name = "Bet"
        case .raise: name = "Raise to"
        case .allIn: name = "All-in"
        }
        switch units {
        case .chips: return a.label
        case .pot: return "\(name) \(Int((a.potFraction * 100).rounded()))%"
        case .bb: return "\(name) \(format.amount(Double(a.streetTo), units: .bb, bb: bigBlind))"
        }
    }
    /// The size in the other units, for tooltips ("18 chips · 33% pot").
    public func sizeHelp(_ a: ActionDescriptor) -> String {
        guard a.kind == .bet || a.kind == .raise || a.kind == .allIn else { return a.label }
        return "\(a.label) · \(Int((a.potFraction * 100).rounded()))% pot · \(format.amount(Double(a.totalCommit))) total"
    }
    public func ev(_ chips: Double, pot: Int64) -> String { format.ev(chips, units: units, pot: Double(pot), bb: bigBlind) }
}

public struct LineView: View {
    let line: [NodeHeaderSnapshot]
    let seats: [SeatInfo]
    let resolvedPath: NodePath?
    let display: ValueDisplay
    let onSelectAction: (NodePath, ActionDescriptor) -> Void
    let onSelectChance: (NodePath) -> Void
    let onSelectNode: (NodePath) -> Void

    /// - Parameters:
    ///   - line: headers from the root to the current node (NavSnapshot.line); `taken` marks the path.
    ///   - seats: seat ids and roles for the box titles.
    ///   - resolvedPath: the current node's solved instance; deals that differ show "~ solved as …".
    ///   - onSelectAction: an action in any box (re-branch there; v0.1 cuts the rest of the line).
    ///   - onSelectChance: a chance box (open the card picker for that node).
    ///   - onSelectNode: a box title (go to that node).
    public init(line: [NodeHeaderSnapshot], seats: [SeatInfo], resolvedPath: NodePath? = nil,
                display: ValueDisplay = ValueDisplay(),
                onSelectAction: @escaping (NodePath, ActionDescriptor) -> Void,
                onSelectChance: @escaping (NodePath) -> Void = { _ in },
                onSelectNode: @escaping (NodePath) -> Void = { _ in }) {
        self.line = line; self.seats = seats; self.resolvedPath = resolvedPath; self.display = display
        self.onSelectAction = onSelectAction; self.onSelectChance = onSelectChance; self.onSelectNode = onSelectNode
    }

    public var body: some View {
        ScrollViewReader { proxy in
            ScrollView(.horizontal) { strip }
            .onChange(of: line.last?.path) { _, p in
                if let p { withAnimation(.snappy) { proxy.scrollTo(p, anchor: .trailing) } }
            }
            .onAppear { if let p = line.last?.path { proxy.scrollTo(p, anchor: .trailing) } }
        }
        .accessibilityElement(children: .contain)
        .accessibilityLabel("Line")
    }

    /// The boxes without the scroll view (also used by snapshot tests: ImageRenderer draws no ScrollView).
    var strip: some View {
        HStack(alignment: .top, spacing: 0) {
            ForEach(Array(line.enumerated()), id: \.element.path) { i, h in
                if i > 0 { connector }
                box(h, index: i).id(h.path)
            }
        }
        .padding(8)
    }

    var connector: some View {
        Rectangle().fill(Color.secondary.opacity(0.5)).frame(width: 14, height: 1).padding(.top, 30)
    }

    /// Card dealt at the chance node `i` on this line (from the next header's board), and the card it was
    /// solved as, if different.
    func dealt(at i: Int) -> (card: Card?, solvedAs: Card?) {
        guard i + 1 < line.count else { return (nil, nil) }
        let path = line[i + 1].path
        guard case .deal(let cards)? = path.steps.last, let card = cards.last else { return (nil, nil) }
        let dealIndex = path.steps.filter { if case .deal = $0 { true } else { false } }.count - 1
        guard let resolved = resolvedPath else { return (card, nil) }
        let deals = resolved.steps.compactMap { s -> Card? in if case .deal(let c) = s { c.last } else { nil } }
        let solved = deals.indices.contains(dealIndex) ? deals[dealIndex] : nil
        return (card, solved == card ? nil : solved)
    }

    @ViewBuilder func box(_ h: NodeHeaderSnapshot, index i: Int) -> some View {
        let isCurrent = i == line.count - 1
        VStack(alignment: .leading, spacing: 2) {
            Button { onSelectNode(h.path) } label: {
                Text(title(h)).font(.caption.weight(.semibold)).foregroundStyle(.secondary)
                    .frame(maxWidth: .infinity, alignment: .leading)
            }
            .buttonStyle(.plain)
            .help(help(h))
            switch h.kind {
            case .decision: decisionRows(h)
            case .chance: chanceRow(h, index: i)
            case .terminalFold: Text("Fold").font(.callout).foregroundStyle(.secondary)
            case .terminalShowdown: Text("Showdown").font(.callout).foregroundStyle(.secondary)
            }
        }
        .padding(6)
        .frame(minWidth: 120, alignment: .leading)
        .background(RoundedRectangle(cornerRadius: 6).fill(isCurrent ? Color.accentColor.opacity(0.12) : Color(nsColor: .controlBackgroundColor)))
        .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(isCurrent ? Color.accentColor : Color.secondary.opacity(0.3),
                                                                 lineWidth: isCurrent ? 1.5 : 1))
        .contextMenu {
            Button("Copy Node ID (Pio)") { copy(h.pioID.isEmpty ? PioNodeID.pio(h.path) : h.pioID) }
            Button("Copy Node Path") { copy(h.path.string) }
        }
        .accessibilityElement(children: .contain)
        .accessibilityLabel(title(h) + (isCurrent ? ", current node" : ""))
    }

    func title(_ h: NodeHeaderSnapshot) -> String {
        let pot = display.format.amount(Double(h.pot))
        switch h.kind {
        case .decision:
            let role = h.actor.flatMap { a in seats.indices.contains(a) ? seats[a].role : nil } ?? "Seat \(h.actor ?? 0)"
            return "\(role) \(pot)"
        case .chance: return (h.street == .flop ? "TURN" : h.street == .turn ? "RIVER" : "DEAL") + "  \(pot)"
        case .terminalFold, .terminalShowdown: return "END  \(pot)"
        }
    }

    func help(_ h: NodeHeaderSnapshot) -> String {
        let stacks = h.stacks.enumerated().map { i, s in
            let role = seats.indices.contains(i) ? seats[i].role : "Seat \(i)"
            return "\(role) \(display.format.amount(Double(s)))"
        }.joined(separator: " / ")
        return "\(h.pioID.isEmpty ? PioNodeID.pio(h.path) : h.pioID)  ·  pot \(display.format.amount(Double(h.pot)))  ·  stacks \(stacks)"
    }

    @ViewBuilder func decisionRows(_ h: NodeHeaderSnapshot) -> some View {
        let colors = display.palette.colors(for: h.actions)
        ForEach(display.bandOrder.permutation(h.actions), id: \.self) { a in
            let action = h.actions[a]
            Button { onSelectAction(h.path, action) } label: {
                HStack(spacing: 4) {
                    Text(h.taken == a ? "▸" : " ").font(.caption.bold()).frame(width: 8)
                    RoundedRectangle(cornerRadius: 1.5).fill(Color(colors[a])).frame(width: 4, height: 13)
                    Text(display.label(action, pot: h.pot))
                        .fontWeight(h.taken == a ? .semibold : .regular)
                    Spacer(minLength: 8)
                    if h.actionFrequencies.indices.contains(a) {
                        Text(display.format.percent(h.actionFrequencies[a])).monospacedDigit().foregroundStyle(.secondary)
                    }
                }
                .font(.callout)
                .padding(.vertical, 1)
                .padding(.horizontal, 2)
                .background(RoundedRectangle(cornerRadius: 3).fill(h.taken == a ? Color.accentColor.opacity(0.18) : .clear))
                .contentShape(Rectangle())
            }
            .buttonStyle(.plain)
            .help(display.sizeHelp(action))
        }
    }

    @ViewBuilder func chanceRow(_ h: NodeHeaderSnapshot, index i: Int) -> some View {
        let d = dealt(at: i)
        Button { onSelectChance(h.path) } label: {
            HStack(spacing: 4) {
                if let c = d.card { CardFace(c, size: .small) } else { Text("Choose…").font(.callout) }
                Image(systemName: "chevron.down").font(.caption2)
                if let s = d.solvedAs { Text("(\(s) ~)").font(.caption).foregroundStyle(.secondary) }
            }
        }
        .buttonStyle(.plain)
        .help(d.solvedAs.map { "solved as \($0)" } ?? "Choose the card")
    }

    func copy(_ s: String) {
        NSPasteboard.general.clearContents()
        NSPasteboard.general.setString(s, forType: .string)
    }
}
