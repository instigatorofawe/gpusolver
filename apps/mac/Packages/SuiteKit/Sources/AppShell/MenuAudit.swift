// MenuAudit (gui.md §2.12 "⌥⌘S check", v0.1 acceptance): walks the menu bar and reports key equivalents
// used by more than one item. Unit-tested on built menus (AppShellTests) and run against the real menu
// bar of the built app: `ISOLVER_MENU_AUDIT=<report.json> iSolver.app/Contents/MacOS/iSolver` writes the
// report and exits 0 (no duplicates) or 2 (duplicates); apps/mac/scripts/menu_audit.sh does both.
import AppKit
import Foundation

public enum MenuAudit {
    public struct Entry: Codable, Hashable, Sendable {
        public var path: String          // "View > Strategy"
        public var shortcut: String      // "⌥⌘1"
        public var enabled: Bool
    }
    public struct Report: Codable, Sendable {
        public var entries: [Entry]
        public var duplicates: [[Entry]]
        /// Every item ("File > Save Solution…"), with or without a key equivalent.
        public var items: [String] = []
        public var ok: Bool { duplicates.isEmpty }
    }

    /// Key equivalent of an item, normalized: an upper-case letter means ⇧ + the lower-case letter.
    public static func shortcut(of item: NSMenuItem) -> (key: String, modifiers: NSEvent.ModifierFlags)? {
        let raw = item.keyEquivalent
        guard !raw.isEmpty else { return nil }
        var mods = item.keyEquivalentModifierMask.intersection([.command, .option, .shift, .control, .function])
        var key = raw
        if raw.count == 1, let c = raw.first, c.isLetter, c.isUppercase {
            mods.insert(.shift)
            key = raw.lowercased()
        }
        return (key, mods)
    }

    static func glyph(_ key: String, _ m: NSEvent.ModifierFlags) -> String {
        var s = ""
        if m.contains(.control) { s += "⌃" }
        if m.contains(.option) { s += "⌥" }
        if m.contains(.shift) { s += "⇧" }
        if m.contains(.command) { s += "⌘" }
        let named: [UInt32: String] = [0xF700: "↑", 0xF701: "↓", 0xF702: "←", 0xF703: "→", 0x08: "⌫", 0x7F: "⌫",
                                       0x1B: "⎋", 0x20: "Space", 0x0D: "↩", 0x09: "⇥"]
        let u = key.unicodeScalars.first.map(\.value) ?? 0
        return s + (named[u] ?? key.uppercased())
    }

    /// Asks dynamic menus to populate themselves (SwiftUI fills some on update).
    @MainActor public static func populate(_ menu: NSMenu) {
        menu.delegate?.menuNeedsUpdate?(menu)
        menu.update()
        for item in menu.items { if let s = item.submenu { populate(s) } }
    }

    /// All items with a key equivalent and the groups that share one.
    @MainActor public static func audit(_ menu: NSMenu) -> Report {
        var entries: [Entry] = []
        var items: [String] = []
        var byKey: [String: [Entry]] = [:]
        func walk(_ m: NSMenu, _ prefix: String) {
            for item in m.items where !item.isSeparatorItem {
                let path = prefix.isEmpty ? item.title : "\(prefix) > \(item.title)"
                items.append(path)
                if let (k, mods) = shortcut(of: item) {
                    let e = Entry(path: path, shortcut: glyph(k, mods), enabled: item.isEnabled)
                    entries.append(e)
                    byKey["\(k)|\(mods.rawValue)", default: []].append(e)
                }
                if let s = item.submenu, s !== NSApp?.servicesMenu { walk(s, path) }
            }
        }
        walk(menu, "")
        let dups = byKey.values.filter { $0.count > 1 }.sorted { $0[0].shortcut < $1[0].shortcut }
        return Report(entries: entries, duplicates: dups, items: items)
    }

    /// When ISOLVER_MENU_AUDIT is set: wait for the scenes to build the menu bar, write the report there
    /// and exit (0 = no repeated key equivalents, 2 = repeats).
    @MainActor public static func runIfRequested() {
        guard let out = ProcessInfo.processInfo.environment["ISOLVER_MENU_AUDIT"], !out.isEmpty else { return }
        Task { @MainActor in
            try? await Task.sleep(for: .seconds(2))
            guard let main = NSApp.mainMenu else {
                FileHandle.standardError.write(Data("menu audit: no main menu\n".utf8))
                exit(3)
            }
            populate(main)
            let report = audit(main)
            let enc = JSONEncoder()
            enc.outputFormatting = [.prettyPrinted, .sortedKeys]
            try? enc.encode(report).write(to: URL(fileURLWithPath: out))
            print("menu audit: \(report.entries.count) key equivalents, \(report.duplicates.count) repeated")
            for d in report.duplicates { print("  \(d[0].shortcut): " + d.map(\.path).joined(separator: " | ")) }
            exit(report.ok ? 0 : 2)
        }
    }
}
