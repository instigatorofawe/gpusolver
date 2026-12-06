// Keyboard Shortcuts window (⌘/; gui.md §1.2 principle 8, §2.12): every shortcut, grouped like the menus,
// with PioSolver's key where ours differs. Built from the same AppCommand table as the menu bar.
import SwiftUI

public struct CheatSheet: View {
    @State private var query = ""
    public init() {}

    /// System items the cheat sheet lists for completeness (not in AppCommand).
    static let system: [(MenuName, String, String)] = [
        (.app, "Settings…", "⌘,"), (.app, "Hide iSolver", "⌘H"), (.app, "Quit iSolver", "⌘Q"),
        (.file, "Close", "⌘W"), (.file, "Duplicate", "⇧⌘S"), (.file, "Save As…", "⌥⇧⌘S"),
        (.edit, "Undo / Redo", "⌘Z / ⇧⌘Z"), (.edit, "Copy (range at the node, Pio text)", "⌘C"),
        (.view, "Enter Full Screen", "⌃⌘F"),
    ]

    public var body: some View {
        List {
            ForEach(MenuName.allCases, id: \.self) { menu in
                let rows = rows(menu)
                if !rows.isEmpty {
                    Section(menu.rawValue) {
                        ForEach(rows, id: \.title) { r in
                            HStack(alignment: .firstTextBaseline) {
                                Text(r.title)
                                if let v = r.version { Text(v).font(.caption).foregroundStyle(.tertiary) }
                                Spacer()
                                if let pio = r.pio { Text("Pio: \(pio)").font(.caption).foregroundStyle(.secondary) }
                                Text(r.keys).monospaced().frame(minWidth: 90, alignment: .trailing)
                            }
                        }
                    }
                }
            }
        }
        .searchable(text: $query, placement: .toolbar, prompt: "Filter")
        .navigationTitle("Keyboard Shortcuts")
    }

    struct Row { var title: String; var keys: String; var version: String?; var pio: String? }

    func rows(_ menu: MenuName) -> [Row] {
        var out = CheatSheet.system.filter { $0.0 == menu }.map { Row(title: $0.1, keys: $0.2) }
        for c in AppCommand.inMenu(menu) {
            guard c.shortcut != nil || c.extraKeys != nil else { continue }
            var keys = c.shortcut.map { $0.isBareKey && c == .takeAction ? "1 … 9" : $0.description } ?? ""
            if let extra = c.extraKeys, c != .takeAction { keys += keys.isEmpty ? extra : "  ·  \(extra)" }
            out.append(Row(title: c.title, keys: keys, version: c.version == "v0.1" ? nil : c.version, pio: c.pioEquivalent))
        }
        guard !query.isEmpty else { return out }
        return out.filter { $0.title.localizedCaseInsensitiveContains(query) || $0.keys.localizedCaseInsensitiveContains(query) }
    }
}

/// Help ▸ What the Numbers Mean (gui.md §2.13 "Numbers"; our own text).
public struct NumbersHelp: View {
    public init() {}
    static let rows: [(String, String)] = [
        ("EV (chips)", "Chips the hand expects to win from the pot as it stands at this node, counting future bets; folding is 0. The two ranges' EVs add up to the pot (without rake)."),
        ("EV (% pot)", "EV divided by the pot at the node."),
        ("Equity", "Share of the pot the hand wins at showdown against the opponent's range at the node, all runouts equally likely, card removal included; ties count half."),
        ("EQR", "EV / (equity × pot): how much of its equity the hand realizes (v0.2)."),
        ("Frequency", "Share of the range's combos (weighted by how often they reach the node) taking the action."),
        ("Combos", "Weighted combos: a combo in the range at 50% counts half."),
        ("Exploitability", "How much a perfect counter-strategy would win against the current strategies, averaged over both players, in chips and % of the starting pot."),
        ("values @ it N", "Values come from a value pass at iteration N; strategies may be newer while solving. Refresh (⇧⌘R) recomputes them."),
    ]
    public var body: some View {
        List(NumbersHelp.rows, id: \.0) { r in
            VStack(alignment: .leading, spacing: 3) {
                Text(r.0).font(.headline)
                Text(r.1).foregroundStyle(.secondary)
            }
            .padding(.vertical, 3)
        }
        .navigationTitle("What the Numbers Mean")
    }
}
