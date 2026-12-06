// Shared styling for PokerUI (C6): RGB -> SwiftUI colours, cell state colours, card faces.
import SwiftUI
import SuiteCore

extension Color {
    /// sRGB colour from the presentation model.
    nonisolated public init(_ rgb: RGB) { self.init(.sRGB, red: rgb.r, green: rgb.g, blue: rgb.b, opacity: 1) }
}

/// Colours of the grid cell states (C6 §5) for the current colour scheme.
nonisolated public struct GridStyle: Sendable, Equatable {
    public var notInRange: RGB
    public var background: RGB
    public var hatch: RGB
    public var hover: RGB
    public var gridLine: RGB
    public var labelOnEmpty: RGB

    public static func forScheme(_ scheme: ColorScheme) -> GridStyle {
        scheme == .dark
            ? GridStyle(notInRange: RGB(hex: "#4A4A4A")!, background: RGB(hex: "#1E1E1E")!,
                        hatch: RGB(hex: "#6A6A6A")!, hover: .white, gridLine: RGB(hex: "#101010")!,
                        labelOnEmpty: RGB(hex: "#D0D0D0")!)
            : GridStyle(notInRange: RGB(hex: "#9A9A9A")!, background: RGB(hex: "#FFFFFF")!,
                        hatch: RGB(hex: "#B8B8B8")!, hover: .white, gridLine: RGB(hex: "#E2E2E2")!,
                        labelOnEmpty: RGB(hex: "#303030")!)
    }
}

/// Suit symbols and colours (two- or four-colour deck, Settings ▸ Appearance).
public enum CardStyle {
    public static let symbols: [String] = ["♣", "♦", "♥", "♠"]
    public static func suitColor(_ suit: Int, fourColor: Bool) -> Color {
        switch (suit, fourColor) {
        case (0, true): Color(RGB(hex: "#2E8B3A")!)
        case (1, true): Color(RGB(hex: "#2F6FD0")!)
        case (1, false), (2, _): Color(RGB(hex: "#D0312D")!)
        default: Color.primary
        }
    }
    public static func text(_ card: Card) -> String { "\(Card.ranks[card.rank])\(symbols[card.suit])" }
}

/// One card face ("Q♠"), used by BoardSlots, CardPicker, LineView and ComboDetail.
public struct CardFace: View {
    public enum Size: Sendable { case small, regular, large }
    let card: Card
    let size: Size
    let fourColor: Bool

    public init(_ card: Card, size: Size = .regular, fourColor: Bool = false) {
        self.card = card; self.size = size; self.fourColor = fourColor
    }

    var dims: (w: CGFloat, h: CGFloat, font: CGFloat) {
        switch size {
        case .small: (20, 26, 11)
        case .regular: (28, 36, 14)
        case .large: (38, 50, 19)
        }
    }

    public var body: some View {
        let d = dims
        HStack(spacing: 0) {
            Text(String(Card.ranks[card.rank])).font(.system(size: d.font, weight: .bold, design: .rounded))
            Text(CardStyle.symbols[card.suit]).font(.system(size: d.font * 0.9))
        }
        .foregroundStyle(CardStyle.suitColor(card.suit, fourColor: fourColor))
        .frame(width: d.w, height: d.h)
        .background(RoundedRectangle(cornerRadius: 4).fill(Color(nsColor: .textBackgroundColor)))
        .overlay(RoundedRectangle(cornerRadius: 4).strokeBorder(Color.secondary.opacity(0.4), lineWidth: 1))
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(card.description)
    }
}

/// A horizontal strategy bar (action mix), used by ActionSummary and ComboDetail rows.
public struct MixBar: View {
    let fractions: [Double]
    let colors: [RGB]
    public init(fractions: [Double], colors: [RGB]) { self.fractions = fractions; self.colors = colors }
    public var body: some View {
        Canvas { ctx, size in
            var x = 0.0
            let total = max(fractions.reduce(0, +), 1e-12)
            for (f, c) in zip(fractions, colors) {
                let w = size.width * f / total
                ctx.fill(Path(CGRect(x: x, y: 0, width: w, height: size.height)), with: .color(Color(c)))
                x += w
            }
        }
        .accessibilityHidden(true)
    }
}
