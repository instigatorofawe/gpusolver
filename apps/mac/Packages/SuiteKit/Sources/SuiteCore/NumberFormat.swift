// The one number formatter (contract C6 §4, gui.md §1.2 principle 4). Data stays in chips and fractions;
// only views format, and they all format through here. Locale-aware grouping and decimal mark.
import Foundation

public struct NumberFormat: Sendable {
    public var locale: Locale
    public init(locale: Locale = .current) { self.locale = locale }

    private func fixed(_ v: Double, _ digits: Int, grouping: Bool = true) -> String {
        v.formatted(.number.precision(.fractionLength(digits)).grouping(grouping ? .automatic : .never).locale(locale))
    }

    /// EV in the chosen units: chips 2 decimals ("41.25"), % pot 1 decimal ("37.5%"), bb 2 decimals ("20.63 bb").
    public func ev(_ chips: Double, units: Units = .chips, pot: Double = 0, bb: Double = 1) -> String {
        switch units {
        case .chips: return fixed(chips, 2)
        case .pot: return pot > 0 ? fixed(chips / pot * 100, 1) + "%" : "–"
        case .bb: return bb > 0 ? fixed(chips / bb, 2) + " bb" : "–"
        }
    }

    /// Amounts (pot, stacks, sizes): integer when integral, else 1 decimal ("27.5").
    public func amount(_ chips: Double) -> String {
        chips == chips.rounded() ? fixed(chips, 0) : fixed(chips, 1)
    }
    public func amount(_ chips: Int64) -> String { amount(Double(chips)) }
    /// An amount in the chosen units: chips, % of `pot`, or bb.
    public func amount(_ chips: Double, units: Units, pot: Double = 0, bb: Double = 1) -> String {
        switch units {
        case .chips: return amount(chips)
        case .pot: return pot > 0 ? fixed(chips / pot * 100, 0) + "%" : "–"
        case .bb: return bb > 0 ? fixed(chips / bb, 1) + " bb" : "–"
        }
    }

    /// Frequencies and equity, from a fraction: 1 decimal ("44.7%").
    public func percent(_ fraction: Double) -> String { fixed(fraction * 100, 1) + "%" }
    /// A frequency as a plain fraction with `digits` decimals ("0.39"; "0,39" in de_DE), for the per-action
    /// numbers of wide strategy cells (C6 §5).
    public func fraction(_ f: Double, digits: Int = 2) -> String { fixed(f, digits, grouping: false) }
    /// EQR as a percentage without decimals ("112%").
    public func eqr(_ ratio: Double) -> String { fixed(ratio * 100, 0) + "%" }
    /// Weighted combos, 1 decimal ("93.1").
    public func combos(_ c: Double) -> String { fixed(c, 1) }

    /// Exploitability in % of the starting pot, 3 significant digits ("0.284%").
    public func exploitabilityPercent(_ pct: Double) -> String { significant(pct, 3) + "%" }
    /// Exploitability in chips, 3 significant digits, trailing zeros dropped ("0.16").
    public func exploitabilityChips(_ chips: Double) -> String { significant(chips, 3, trim: true) }

    func significant(_ v: Double, _ digits: Int, trim: Bool = false) -> String {
        guard v.isFinite else { return "–" }
        if v == 0 { return "0" }
        let mag = Int(floor(log10(abs(v))))
        let decimals = max(0, digits - 1 - mag)
        if trim {
            return v.formatted(.number.precision(.significantDigits(1...digits)).grouping(.never).locale(locale))
        }
        return fixed(v, decimals, grouping: false)
    }

    /// Iteration counts, grouped ("1,240").
    public func iteration<I: BinaryInteger>(_ n: I) -> String { Int64(n).formatted(.number.grouping(.automatic).locale(locale)) }

    /// Memory in binary units, 1 decimal from KiB up ("1.7 GiB").
    public func bytes(_ n: UInt64) -> String {
        let units = ["B", "KiB", "MiB", "GiB", "TiB"]
        var v = Double(n), i = 0
        while v >= 1024, i < units.count - 1 { v /= 1024; i += 1 }
        return i == 0 ? "\(n) B" : fixed(v, 1) + " " + units[i]
    }

    /// Durations: "0.12 s" below 10 s, "42 s" below a minute, "1 m 05 s", "2 h 03 m".
    public func duration(_ s: Double) -> String {
        guard s.isFinite, s >= 0 else { return "–" }
        if s < 10 { return fixed(s, 2) + " s" }
        if s < 60 { return fixed(s, 0) + " s" }
        let t = Int(s.rounded())
        if t < 3600 { return "\(t / 60) m " + String(format: "%02d", t % 60) + " s" }
        return "\(t / 3600) h " + String(format: "%02d", t / 60 % 60) + " m"
    }
    /// Rough ETA: "~40 s", "~2 m", "~1 h 10 m".
    public func eta(_ s: Double?) -> String {
        guard let s, s.isFinite, s >= 0 else { return "–" }
        if s < 60 { return "~\(Int(s.rounded())) s" }
        let m = Int((s / 60).rounded())
        if m < 60 { return "~\(m) m" }
        return "~\(m / 60) h \(m % 60) m"
    }

    /// Value text with the C5 flags: "≈" for estimated values.
    public func flagged(_ text: String, estimated: Bool) -> String { estimated ? "≈" + text : text }
}
