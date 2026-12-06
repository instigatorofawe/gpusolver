// CardPicker and BoardSlots (gui.md §2.8, §5.2): the 13x4 card grid used for chance nodes (dealt /
// isomorphic / dead cards) and for picking a board in the setup; the row of board slots.
import SwiftUI
import SuiteCore

/// State of one card in the picker.
nonisolated public enum CardPickerState: Hashable, Sendable {
    case available
    /// Legal, solved through `representative` (shown with "~" and a tooltip).
    case isomorphic(representative: Card)
    /// On the board or dealt earlier on the path; not selectable.
    case dead
}

public struct CardPicker: View {
    let states: [Card: CardPickerState]
    let selected: Set<Card>
    let values: [Card: RGB]
    let fourColor: Bool
    let onPick: (Card) -> Void

    /// - Parameters:
    ///   - states: per-card state; cards not listed are available.
    ///   - selected: highlighted cards (current runout card, or the board being picked).
    ///   - values: optional per-card colours (v0.2 colouring by a metric, U10).
    ///   - onPick: called with a selectable card.
    public init(states: [Card: CardPickerState] = [:], selected: Set<Card> = [], values: [Card: RGB] = [:],
                fourColor: Bool = false, onPick: @escaping (Card) -> Void) {
        self.states = states; self.selected = selected; self.values = values; self.fourColor = fourColor
        self.onPick = onPick
    }

    /// A chance node's cards (ChanceSnapshot, C1 ChanceView) with the current card selected.
    public init(chance: ChanceSnapshot, selected: Card?, values: [Card: RGB] = [:], fourColor: Bool = false,
                onPick: @escaping (Card) -> Void) {
        var s: [Card: CardPickerState] = [:]
        for o in chance.cards {
            switch o.state {
            case .dead: s[o.card] = .dead
            case .isomorphic: s[o.card] = o.representative.map { .isomorphic(representative: $0) } ?? .available
            case .dealt: s[o.card] = .available
            }
        }
        self.init(states: s, selected: selected.map { [$0] } ?? [], values: values, fourColor: fourColor, onPick: onPick)
    }

    public var body: some View {
        Grid(horizontalSpacing: 3, verticalSpacing: 3) {
            GridRow {
                Text("")
                ForEach((0..<13).reversed(), id: \.self) { r in
                    Text(String(Card.ranks[r])).font(.caption.bold()).foregroundStyle(.secondary)
                }
            }
            ForEach([3, 2, 1, 0], id: \.self) { suit in
                GridRow {
                    Text(CardStyle.symbols[suit]).foregroundStyle(CardStyle.suitColor(suit, fourColor: fourColor))
                    ForEach((0..<13).reversed(), id: \.self) { rank in
                        cell(Card(rank: rank, suit: suit))
                    }
                }
            }
        }
        .accessibilityElement(children: .contain)
        .accessibilityLabel("Card picker")
    }

    @ViewBuilder func cell(_ card: Card) -> some View {
        let state = states[card] ?? .available
        let isSelected = selected.contains(card)
        let isDead = state == .dead
        Button { onPick(card) } label: {
            ZStack(alignment: .topTrailing) {
                Text(CardStyle.text(card))
                    .font(.system(size: 12, weight: .semibold, design: .rounded))
                    .foregroundStyle(isDead ? Color.secondary : CardStyle.suitColor(card.suit, fourColor: fourColor))
                    .frame(width: 32, height: 26)
                    .background(RoundedRectangle(cornerRadius: 4).fill(background(card, state: state, selected: isSelected)))
                    .overlay(RoundedRectangle(cornerRadius: 4)
                        .strokeBorder(isSelected ? Color.accentColor : Color.secondary.opacity(0.3), lineWidth: isSelected ? 2 : 1))
                if case .isomorphic = state {
                    Text("~").font(.caption2.bold()).foregroundStyle(.secondary).padding(.trailing, 2)
                }
            }
        }
        .buttonStyle(.plain)
        .disabled(isDead)
        .help(help(card, state))
        .accessibilityLabel(help(card, state))
    }

    func background(_ card: Card, state: CardPickerState, selected: Bool) -> Color {
        if state == .dead { return Color.secondary.opacity(0.25) }
        if let v = values[card] { return Color(v).opacity(0.85) }
        return selected ? Color.accentColor.opacity(0.18) : Color(nsColor: .textBackgroundColor)
    }

    func help(_ card: Card, _ state: CardPickerState) -> String {
        switch state {
        case .available: "\(card)"
        case .dead: "\(card): dead"
        case .isomorphic(let r): "\(card): solved as \(r)"
        }
    }
}

/// The board as slots: flop (3), turn, river; empty slots dashed. Clicking a slot reports its index.
public struct BoardSlots: View {
    let cards: [Card]
    let slotCount: Int
    let highlighted: Int?
    let fourColor: Bool
    let size: CardFace.Size
    let onTapSlot: ((Int) -> Void)?

    /// - Parameters:
    ///   - cards: the dealt cards (display suits), up to `slotCount`.
    ///   - slotCount: 5 for a full postflop board; 3 for a flop picker.
    ///   - highlighted: slot drawn with the accent ring (e.g. the card being chosen).
    ///   - onTapSlot: called with the slot index (filled or empty); nil = not interactive.
    public init(cards: [Card], slotCount: Int = 5, highlighted: Int? = nil, fourColor: Bool = false,
                size: CardFace.Size = .regular, onTapSlot: ((Int) -> Void)? = nil) {
        self.cards = cards; self.slotCount = max(slotCount, cards.count); self.highlighted = highlighted
        self.fourColor = fourColor; self.size = size; self.onTapSlot = onTapSlot
    }

    public var body: some View {
        HStack(spacing: 4) {
            ForEach(0..<slotCount, id: \.self) { i in
                slot(i)
                    .padding(.leading, i == 3 || i == 4 ? 4 : 0)   // gap before turn and river
            }
        }
        .accessibilityElement(children: .combine)
        .accessibilityLabel(cards.isEmpty ? "No board" : "Board " + cards.map(\.description).joined(separator: " "))
    }

    @ViewBuilder func slot(_ i: Int) -> some View {
        let content = Group {
            if i < cards.count {
                CardFace(cards[i], size: size, fourColor: fourColor)
            } else {
                RoundedRectangle(cornerRadius: 4)
                    .strokeBorder(Color.secondary.opacity(0.5), style: StrokeStyle(lineWidth: 1, dash: [3, 2]))
                    .frame(width: CardFace(Card(index: 0), size: size).dims.w, height: CardFace(Card(index: 0), size: size).dims.h)
            }
        }
        .overlay(RoundedRectangle(cornerRadius: 5).strokeBorder(Color.accentColor, lineWidth: highlighted == i ? 2 : 0))
        if let onTapSlot {
            Button { onTapSlot(i) } label: { content }.buttonStyle(.plain)
        } else {
            content
        }
    }
}
