// ActionSummary (gui.md §2.6 "Action summary", §5.2): one chip per action in its colour with label and
// size, range frequency, combos and the average EV of the hands taking it, above a thin bar of the whole
// range's mix. Clicking a chip filters the grid to that action; ⌘-click adds actions; Esc clears.
import AppKit
import SwiftUI
import SuiteCore

/// One action's numbers (engine order index `action`).
nonisolated public struct ActionSummaryItem: Hashable, Sendable, Identifiable {
    public var action: Int
    public var descriptor: ActionDescriptor
    public var frequency: Double
    public var combos: Double
    public var averageEV: Double?
    public var id: Int { action }
    public init(action: Int, descriptor: ActionDescriptor, frequency: Double, combos: Double, averageEV: Double?) {
        self.action = action; self.descriptor = descriptor; self.frequency = frequency; self.combos = combos
        self.averageEV = averageEV
    }

    /// Items of the acting seat at `node` (engine order), from the node's range aggregates (C5 §4-5).
    public static func items(_ node: NodeSnapshot) -> [ActionSummaryItem] {
        node.header.actions.enumerated().map { i, a in
            ActionSummaryItem(action: i, descriptor: a,
                              frequency: node.actionFrequencies.indices.contains(i) ? node.actionFrequencies[i] : 0,
                              combos: node.actionCombos.indices.contains(i) ? node.actionCombos[i] : 0,
                              averageEV: node.actionAverageEV.indices.contains(i) ? node.actionAverageEV[i] : nil)
        }
    }
}

public struct ActionSummary: View {
    let items: [ActionSummaryItem]
    let pot: Int64
    let display: ValueDisplay
    @Binding var filter: Set<Int>

    /// - Parameters:
    ///   - items: one per action, engine order (`ActionSummaryItem.items(node)`); shown in band order.
    ///   - pot: pot at the node (for % pot sizes and EV units).
    ///   - filter: selected actions (engine indices) the grid filters to; empty = none.
    public init(items: [ActionSummaryItem], pot: Int64, display: ValueDisplay = ValueDisplay(), filter: Binding<Set<Int>>) {
        self.items = items; self.pot = pot; self.display = display; self._filter = filter
    }

    public var body: some View {
        let actions = items.map(\.descriptor)
        let colors = display.palette.colors(for: actions)
        let order = display.bandOrder.permutation(actions)
        VStack(alignment: .leading, spacing: 6) {
            MixBar(fractions: order.map { items[$0].frequency }, colors: order.map { colors[$0] })
                .frame(height: 6)
                .clipShape(Capsule())
            FlowChips(spacing: 6) {
                ForEach(order, id: \.self) { i in chip(items[i], color: colors[i]) }
            }
        }
        .onKeyPress(.escape) {
            guard !filter.isEmpty else { return .ignored }
            filter = []
            return .handled
        }
        .accessibilityElement(children: .contain)
        .accessibilityLabel("Actions")
    }

    @ViewBuilder func chip(_ item: ActionSummaryItem, color: RGB) -> some View {
        let selected = filter.contains(item.action)
        let dim = !filter.isEmpty && !selected
        Button { toggle(item.action, additive: NSEvent.modifierFlags.contains(.command)) } label: {
            HStack(spacing: 6) {
                RoundedRectangle(cornerRadius: 2).fill(Color(color)).frame(width: 10, height: 26)
                VStack(alignment: .leading, spacing: 1) {
                    Text(display.label(item.descriptor, pot: pot)).font(.callout.weight(.semibold))
                    HStack(spacing: 8) {
                        Text(display.format.percent(item.frequency))
                        Text("\(display.format.combos(item.combos))c")
                        if let ev = item.averageEV { Text("EV \(display.ev(ev, pot: pot))") }
                    }
                    .font(.caption.monospacedDigit())
                    .foregroundStyle(.secondary)
                }
            }
            .padding(.horizontal, 8).padding(.vertical, 4)
            .background(RoundedRectangle(cornerRadius: 6).fill(selected ? Color(color).opacity(0.25) : Color(nsColor: .controlBackgroundColor)))
            .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(selected ? Color(color) : Color.secondary.opacity(0.25),
                                                                     lineWidth: selected ? 2 : 1))
            .opacity(dim ? 0.5 : 1)
        }
        .buttonStyle(.plain)
        .help(display.sizeHelp(item.descriptor))
        .accessibilityLabel("\(item.descriptor.label), \(display.format.percent(item.frequency)), \(display.format.combos(item.combos)) combos")
        .accessibilityAddTraits(selected ? .isSelected : [])
    }

    /// Click: filter to this action (or clear when it is the only one); ⌘-click: add / remove it.
    func toggle(_ a: Int, additive: Bool) {
        filter = ActionSummary.toggled(filter, a, additive: additive)
    }
    nonisolated public static func toggled(_ f: Set<Int>, _ a: Int, additive: Bool) -> Set<Int> {
        if additive { return f.symmetricDifference([a]) }
        return f == [a] ? [] : [a]
    }
}

/// Wrapping row layout for chips.
struct FlowChips: Layout {
    var spacing: CGFloat
    func sizeThatFits(proposal: ProposedViewSize, subviews: Subviews, cache: inout ()) -> CGSize {
        let maxW = proposal.width ?? .infinity
        var x: CGFloat = 0, y: CGFloat = 0, row: CGFloat = 0, width: CGFloat = 0
        for s in subviews {
            let d = s.sizeThatFits(.unspecified)
            if x > 0 && x + d.width > maxW { y += row + spacing; x = 0; row = 0 }
            x += d.width + spacing
            row = max(row, d.height)
            width = max(width, x - spacing)
        }
        return CGSize(width: width, height: y + row)
    }
    func placeSubviews(in bounds: CGRect, proposal: ProposedViewSize, subviews: Subviews, cache: inout ()) {
        var x = bounds.minX, y = bounds.minY, row: CGFloat = 0
        for s in subviews {
            let d = s.sizeThatFits(.unspecified)
            if x > bounds.minX && x + d.width > bounds.maxX { y += row + spacing; x = bounds.minX; row = 0 }
            s.place(at: CGPoint(x: x, y: y), proposal: ProposedViewSize(d))
            x += d.width + spacing
            row = max(row, d.height)
        }
    }
}
