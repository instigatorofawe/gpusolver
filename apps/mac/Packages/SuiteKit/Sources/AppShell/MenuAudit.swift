// MenuAudit (gui.md §2.12 "⌥⌘S check", v0.1 acceptance): walks the menu bar and reports key equivalents
// used by more than one item. Unit-tested on built menus (AppShellTests) and run against the real menu
// bar of the built app: `ISOLVER_MENU_AUDIT=<report.json> iSolver.app/Contents/MacOS/iSolver` opens a Spot
// window, writes the report of three menu states and exits 0 (no duplicates) or 2 (duplicates);
// apps/mac/scripts/menu_audit.sh does both.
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
        /// Caveats of the state (e.g. the Spot window could not be made key, so enabled states are stale).
        public var note: String? = nil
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
        // AppKit inserts some items (Enter Full Screen, the tab items) only when a menu opens.
        menu.delegate?.menuWillOpen?(menu)
        menu.update()
        for item in menu.items { if let s = item.submenu { populate(s) } }
        menu.delegate?.menuDidClose?(menu)
    }

    /// Items AppKit adds to a window's menus only while the menu is open (so a walk of the menu bar does not
    /// see them); the live audit counts them so that no app item can take their key equivalents.
    public static let appKitInserted: [(path: String, key: String, modifiers: NSEvent.ModifierFlags)] = [
        ("View > Enter Full Screen", "f", [.control, .command]),
        ("Window > Show All Tabs", "\\", [.shift, .command]),
        ("Window > Show Next Tab", "\t", [.control]),
        ("Window > Show Previous Tab", "\t", [.control, .shift]),
    ]

    /// All items with a key equivalent and the groups that share one. `includeAppKitItems` adds
    /// `appKitInserted` items the walk did not find (the state with a document window).
    @MainActor public static func audit(_ menu: NSMenu, includeAppKitItems: Bool = false) -> Report {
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
        if includeAppKitItems {
            for (path, k, mods) in appKitInserted where !items.contains(path) {
                let e = Entry(path: path + " (AppKit)", shortcut: glyph(k, mods), enabled: true)
                entries.append(e)
                byKey["\(k)|\(mods.rawValue)", default: []].append(e)
            }
        }
        let dups = byKey.values.filter { $0.count > 1 }.sorted { $0[0].shortcut < $1[0].shortcut }
        return Report(entries: entries, duplicates: dups, items: items)
    }

    /// When ISOLVER_MENU_AUDIT is set: audits the menu bar in three states and exits (0 = no repeated key
    /// equivalents in any state, 2 = repeats, 3 = no menu bar, 4 = no Spot window appeared). The states are
    /// `launch` (no window), `spotWindow` (a new untitled Spot document, key: the state users work in, with
    /// the window-dependent items such as Close, Save…, Show All Tabs and Enter Full Screen) and
    /// `browserTab` (the same window after View ▸ Browser, ⌘2). The report is a JSON object keyed by state.
    @MainActor public static func runIfRequested() {
        guard let out = ProcessInfo.processInfo.environment["ISOLVER_MENU_AUDIT"], !out.isEmpty else { return }
        Task { @MainActor in
            try? await Task.sleep(for: .seconds(2))
            guard let main = NSApp.mainMenu else {
                FileHandle.standardError.write(Data("menu audit: no main menu\n".utf8))
                try? Data("3\n".utf8).write(to: URL(fileURLWithPath: out + ".exit"))
                exit(3)
            }
            var reports: [String: Report] = [:]
            @MainActor func snapshot(_ state: String, note: String? = nil) {
                populate(main)
                var r = audit(main, includeAppKitItems: state != "launch")
                r.note = note
                reports[state] = r
                print("menu audit [\(state)]: \(r.entries.count) key equivalents, \(r.duplicates.count) repeated")
                for d in r.duplicates { print("  \(d[0].shortcut): " + d.map(\.path).joined(separator: " | ")) }
            }
            @MainActor func finish(_ code: Int32) -> Never {
                let enc = JSONEncoder()
                enc.outputFormatting = [.prettyPrinted, .sortedKeys]
                try? enc.encode(reports).write(to: URL(fileURLWithPath: out))
                // The exit status for `open -W` launches, which do not pass it on (menu_audit.sh).
                try? Data("\(code)\n".utf8).write(to: URL(fileURLWithPath: out + ".exit"))
                // Leave no untitled window to be restored at the next launch.
                for d in NSDocumentController.shared.documents { d.close() }
                exit(code)
            }
            snapshot("launch")

            // A Spot window, key. Dismiss a launch open panel first, if the system showed one.
            NSApp.modalWindow.map { _ in NSApp.abortModal() }
            for w in NSApp.windows where w is NSOpenPanel { w.close() }
            NSApp.activate()
            NSDocumentController.shared.newDocument(nil)
            var window: NSWindow?
            for _ in 0..<60 {
                if let k = NSApp.keyWindow, k.windowController?.document != nil { window = k; break }
                // Launched from a shell the app may not be active: make the document window key ourselves.
                if let w = NSApp.windows.first(where: { $0.windowController?.document != nil && $0.isVisible }) {
                    NSApp.activate()
                    w.makeKeyAndOrderFront(nil)
                }
                try? await Task.sleep(for: .milliseconds(100))
            }
            // Focus-stealing prevention can keep a shell-launched app inactive: audit the visible Spot window
            // anyway (the key equivalents are the same; only the enabled states then reflect no key window).
            var note: String? = nil
            if window == nil, let w = NSApp.windows.first(where: { $0.windowController?.document != nil && $0.isVisible }) {
                window = w
                note = "the Spot window is open but the app could not be activated, so it is not key"
            }
            guard window != nil else {
                let ws = NSApp.windows.map { "\(type(of: $0)) '\($0.title)' visible=\($0.isVisible) doc=\($0.windowController?.document != nil)" }
                FileHandle.standardError.write(Data(("menu audit: no Spot window became key; windows: "
                    + ws.joined(separator: ", ") + "\n").utf8))
                finish(4)
            }
            try? await Task.sleep(for: .milliseconds(700))   // SwiftUI updates the commands after focus
            snapshot("spotWindow", note: note)

            if let (m, i) = find(in: main, key: "2", modifiers: .command) {
                m.performActionForItem(at: i)
                try? await Task.sleep(for: .milliseconds(700))
                snapshot("browserTab", note: note)
            }
            finish(reports.values.allSatisfy(\.ok) ? 0 : 2)
        }
    }

    /// The menu and index of the item with this key equivalent (first match, depth first).
    @MainActor static func find(in menu: NSMenu, key: String, modifiers: NSEvent.ModifierFlags) -> (NSMenu, Int)? {
        for (i, item) in menu.items.enumerated() {
            if let (k, m) = shortcut(of: item), k == key, m == modifiers { return (menu, i) }
            if let s = item.submenu, let r = find(in: s, key: key, modifiers: modifiers) { return r }
        }
        return nil
    }
}
