// Presentation model (contract C6, docs/design/gui_presentation.md §1-3, §6): action colours keyed by
// (action kind, pot fraction), band order, value heat scales. Pure values (no SwiftUI), so the solver app,
// the study app and the exporters share one definition; PokerUI turns RGB into SwiftUI colours.
import Foundation

/// An sRGB colour, components in 0...1.
public struct RGB: Hashable, Sendable, Codable, CustomStringConvertible {
    public var r: Double, g: Double, b: Double
    public init(r: Double, g: Double, b: Double) { self.r = r; self.g = g; self.b = b }
    /// "#3B78C9" or "3B78C9"; nil if malformed.
    public init?(hex: String) {
        var s = Substring(hex)
        if s.first == "#" { s = s.dropFirst() }
        guard s.count == 6, let v = UInt32(s, radix: 16) else { return nil }
        self.init(r: Double(v >> 16 & 0xFF) / 255, g: Double(v >> 8 & 0xFF) / 255, b: Double(v & 0xFF) / 255)
    }
    public var hex: String {
        func c(_ x: Double) -> Int { Int((min(max(x, 0), 1) * 255).rounded()) }
        return String(format: "#%02X%02X%02X", c(r), c(g), c(b))
    }
    public var description: String { hex }

    /// WCAG relative luminance.
    public var luminance: Double {
        func lin(_ c: Double) -> Double { c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4) }
        return 0.2126 * lin(r) + 0.7152 * lin(g) + 0.0722 * lin(b)
    }
    /// WCAG contrast ratio (1...21).
    public func contrast(with o: RGB) -> Double {
        let a = luminance, b = o.luminance
        return (max(a, b) + 0.05) / (min(a, b) + 0.05)
    }
    /// Black or white, whichever contrasts more (label colour on a band, C6 §5).
    public var legibleText: RGB { contrast(with: .black) >= contrast(with: .white) ? .black : .white }
    public func mix(_ o: RGB, _ t: Double) -> RGB {
        RGB(r: r + (o.r - r) * t, g: g + (o.g - g) * t, b: b + (o.b - b) * t)
    }
    public static let black = RGB(r: 0, g: 0, b: 0)
    public static let white = RGB(r: 1, g: 1, b: 1)
}

/// Palette keys of C6 §1. Raw values are the keys used by settings overrides.
public enum PaletteKey: String, Hashable, Sendable, Codable, CaseIterable {
    case fold, check, call
    case betLE25 = "bet.le25", betLE50 = "bet.le50", betLE80 = "bet.le80", betLE125 = "bet.le125"
    case betOver = "bet.over", allIn = "allin"

    /// Bet / raise shades, small to large (all-in excluded).
    public static let ramp: [PaletteKey] = [.betLE25, .betLE50, .betLE80, .betLE125, .betOver]

    /// Absolute shade of a bet or raise by pot fraction; upper bounds inclusive (C6 §1).
    public static func shade(potFraction f: Double) -> PaletteKey {
        if f <= 0.25 { return .betLE25 }
        if f <= 0.50 { return .betLE50 }
        if f <= 0.80 { return .betLE80 }
        if f <= 1.25 { return .betLE125 }
        return .betOver
    }
}

public enum PalettePreset: String, Hashable, Sendable, Codable, CaseIterable {
    case classic, colorBlind = "colour_blind"

    public var colors: [PaletteKey: RGB] {
        let t: [PaletteKey: String]
        switch self {
        case .classic:
            t = [.fold: "#3B78C9", .check: "#3DA35D", .call: "#2C8048", .betLE25: "#F09A7A", .betLE50: "#E5674A",
                 .betLE80: "#D13A33", .betLE125: "#A8212B", .betOver: "#7A1420", .allIn: "#4A0A12"]
        case .colorBlind:
            t = [.fold: "#0072B2", .check: "#009E73", .call: "#00745A", .betLE25: "#F5C27A", .betLE50: "#E69F00",
                 .betLE80: "#D55E00", .betLE125: "#9E4A00", .betOver: "#6B3300", .allIn: "#3A2200"]
        }
        return t.mapValues { RGB(hex: $0)! }
    }
}

/// Appearance ▸ Size shading (C6 §1): ours is absolute by pot fraction; Pio's is relative to the node.
public enum SizeShading: String, Hashable, Sendable, Codable, CaseIterable { case absolute, relative }

/// Appearance ▸ Band order (C6 §6).
public enum BandOrder: String, Hashable, Sendable, Codable, CaseIterable {
    case aggressiveFirst = "aggressive_first", engine

    /// Display order of `actions` as indices into the engine's list. Pio order: all-in, then bets / raises
    /// by size descending, then check / call, then fold. Data arrays keep engine order; views permute.
    public func permutation(_ actions: [ActionDescriptor]) -> [Int] {
        let idx = Array(actions.indices)
        guard self == .aggressiveFirst else { return idx }
        func rank(_ a: ActionDescriptor) -> Int {
            switch a.kind {
            case .allIn: 0
            case .bet, .raise: 1
            case .check, .call: 2
            case .fold: 3
            }
        }
        return idx.sorted { i, j in
            let a = actions[i], b = actions[j]
            if rank(a) != rank(b) { return rank(a) < rank(b) }
            if a.streetTo != b.streetTo { return a.streetTo > b.streetTo }
            return i < j
        }
    }
}

/// Colour of an action = f(kind, pot fraction), never of its list position (gui.md §2.13).
public struct ActionPalette: Hashable, Sendable, Codable {
    public var preset: PalettePreset
    public var shading: SizeShading
    /// Settings overrides: a PaletteKey raw value ("bet.le50") or an exact size ("bet:75%") -> colour.
    public var overrides: [String: RGB]

    public init(preset: PalettePreset = .classic, shading: SizeShading = .absolute, overrides: [String: RGB] = [:]) {
        self.preset = preset; self.shading = shading; self.overrides = overrides
    }
    public static let classic = ActionPalette()

    public func color(_ key: PaletteKey) -> RGB { overrides[key.rawValue] ?? preset.colors[key]! }

    /// The absolute key of one action.
    public static func key(_ a: ActionDescriptor) -> PaletteKey {
        switch a.kind {
        case .fold: .fold
        case .check: .check
        case .call: .call
        case .allIn: .allIn
        case .bet, .raise: PaletteKey.shade(potFraction: a.potFraction)
        }
    }

    /// Colour of one action, ignoring relative shading (no siblings known).
    public func color(for a: ActionDescriptor) -> RGB { colors(for: [a])[0] }

    /// Colours of a node's actions, in the given (engine) order. Relative shading spreads the node's bets
    /// and raises over the ramp in size order; a lone bet gets the middle shade (Pio: base shade).
    public func colors(for actions: [ActionDescriptor]) -> [RGB] {
        var keys = actions.map(ActionPalette.key)
        if shading == .relative {
            let sized = actions.indices.filter { actions[$0].kind == .bet || actions[$0].kind == .raise }
                .sorted { actions[$0].streetTo < actions[$1].streetTo }
            let n = sized.count
            for (rank, i) in sized.enumerated() {
                let r = PaletteKey.ramp
                keys[i] = n == 1 ? r[2] : r[Int((Double(rank) * Double(r.count - 1) / Double(n - 1)).rounded())]
            }
        }
        return actions.indices.map { i in
            let a = actions[i]
            if a.kind == .bet || a.kind == .raise || a.kind == .allIn,
               let o = overrides["bet:\(Int((a.potFraction * 100).rounded()))%"] { return o }
            return color(keys[i])
        }
    }
}

/// Value heat maps (C6 §3).
public struct HeatScale: Hashable, Sendable {
    public enum Kind: Hashable, Sendable { case sequential, diverging }
    public enum Palette: String, Hashable, Sendable, Codable, CaseIterable {
        case standard            // sequential dark blue -> teal -> yellow; diverging purple <- grey -> green
        case pio                 // Pio's classic EV look: red -> yellow -> green (setting, not default)
    }
    public var kind: Kind
    public var lower: Double
    public var upper: Double
    public var centre: Double
    public var palette: Palette

    public init(kind: Kind, lower: Double, upper: Double, centre: Double = 0, palette: Palette = .standard) {
        self.kind = kind; self.lower = lower; self.upper = upper; self.centre = centre; self.palette = palette
    }

    /// Per-node scale from the values present: sequential min...max; diverging symmetric around `centre`.
    public static func fitting(_ values: [Double], kind: Kind, centre: Double = 0, palette: Palette = .standard) -> HeatScale {
        let v = values.filter(\.isFinite)
        guard let lo = v.min(), let hi = v.max() else {
            return HeatScale(kind: kind, lower: centre - 1, upper: centre + 1, centre: centre, palette: palette)
        }
        switch kind {
        case .sequential:
            return HeatScale(kind: kind, lower: lo, upper: hi > lo ? hi : lo + 1, centre: centre, palette: palette)
        case .diverging:
            let r = max(abs(hi - centre), abs(lo - centre), 1e-9)
            return HeatScale(kind: kind, lower: centre - r, upper: centre + r, centre: centre, palette: palette)
        }
    }

    static let sequentialStops = ["#1B2A6B", "#1F7A8C", "#3FB59A", "#F2D33B"].map { RGB(hex: $0)! }
    static let divergingStops = ["#5B2A86", "#9A7CB8", "#8E8E8E", "#7DBE7A", "#1F8A3B"].map { RGB(hex: $0)! }
    static let pioStops = ["#C8302C", "#E8C33A", "#3A9A3E"].map { RGB(hex: $0)! }

    var stops: [RGB] {
        switch (palette, kind) {
        case (.pio, _): HeatScale.pioStops
        case (.standard, .sequential): HeatScale.sequentialStops
        case (.standard, .diverging): HeatScale.divergingStops
        }
    }

    /// Position of `v` on the scale, 0...1 (clamped).
    public func position(_ v: Double) -> Double {
        guard upper > lower, v.isFinite else { return 0.5 }
        return min(max((v - lower) / (upper - lower), 0), 1)
    }
    public func color(_ v: Double) -> RGB { color(atPosition: position(v)) }
    public func color(atPosition t: Double) -> RGB {
        let s = stops
        let x = min(max(t, 0), 1) * Double(s.count - 1)
        let i = min(Int(x), s.count - 2)
        return s[i].mix(s[i + 1], x - Double(i))
    }
}
