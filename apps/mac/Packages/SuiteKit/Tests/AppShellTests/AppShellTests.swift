import AppKit
import Foundation
import SwiftUI
import Testing
import UniformTypeIdentifiers
@testable import AppShell
import SuiteCore
import SuiteCoreTesting

/// U1: command catalog, menu audit, documents, AppKit bridges, workspace on MockEngine.
@MainActor @Suite struct CommandCatalogTests {
    @Test func noRepeatedShortcuts() {
        var seen: [Shortcut: AppCommand] = [:]
        for c in AppCommand.allCases {
            guard let s = c.shortcut else { continue }
            #expect(seen[s] == nil, "\(s) used by \(seen[s]!) and \(c)")
            seen[s] = c
        }
    }
    /// System items the menu bar already has (DocumentGroup, Settings, Window, Edit).
    @Test func noClashWithSystemItems() {
        let system: Set<String> = ["⌘N", "⌘O", "⌘S", "⇧⌘S", "⌥⇧⌘S", "⌘W", "⌘Q", "⌘H", "⌥⌘H", "⌘M", "⌘,", "⌘Z", "⇧⌘Z",
                                   "⌘X", "⌘C", "⌘V", "⌘A", "⌃⌘F", "⌘P"]
        for c in AppCommand.allCases where !c.isSystemProvided {
            guard let s = c.shortcut else { continue }
            #expect(!system.contains(s.description), "\(c) takes system shortcut \(s)")
        }
    }
    @Test func bareKeysAreNotMenuEquivalents() {
        // ⌫, 1–9, Esc, Space go through the browser's key handling, never the menu bar.
        for c in [AppCommand.upOneNode, .clearSelection, .takeAction] {
            if let s = c.shortcut { #expect(s.isBareKey, "\(c)") }
        }
        #expect(AppCommand.cycleUnits.extraKeys?.contains("Space") == true)   // Space in the browser, ⌃⌘U in the menu
        #expect(AppCommand.viewStrategy.shortcut != nil && !AppCommand.viewStrategy.shortcut!.isBareKey)
    }
    @Test func everyCommandHasAMenuAndTitle() {
        for c in AppCommand.allCases {
            #expect(!c.title.isEmpty)
            #expect(AppCommand.inMenu(c.menu).contains(c))
        }
        #expect(AppCommand.tabTree.shortcut == .cmd("1") && AppCommand.tabBrowser.shortcut == .cmd("2"))
        #expect(AppCommand.go.shortcut == .cmd("r") && AppCommand.stop.shortcut == .cmd("."))
        #expect(AppCommand.keyboardShortcuts.shortcut == .cmd("/"))
    }
    @Test func cheatSheetListsEveryShortcut() {
        let sheet = CheatSheet()
        let listed = MenuName.allCases.flatMap { sheet.rows($0) }
        for c in AppCommand.allCases where c.shortcut != nil {
            #expect(listed.contains { $0.title == c.title }, "\(c)")
        }
        #expect(listed.contains { $0.keys == "⌘," })
    }
}

@MainActor @Suite struct MenuAuditTests {
    func item(_ t: String, _ k: String, _ m: NSEvent.ModifierFlags = .command) -> NSMenuItem {
        let i = NSMenuItem(title: t, action: nil, keyEquivalent: k)
        i.keyEquivalentModifierMask = m
        return i
    }
    func bar(_ menus: [(String, [NSMenuItem])]) -> NSMenu {
        let main = NSMenu(title: "Main")
        for (t, items) in menus {
            let top = NSMenuItem(title: t, action: nil, keyEquivalent: "")
            let sub = NSMenu(title: t)
            items.forEach(sub.addItem)
            top.submenu = sub
            main.addItem(top)
        }
        return main
    }
    @Test func findsDuplicatesAcrossMenus() {
        let m = bar([("File", [item("Save Solution…", "s", [.command, .option])]),
                     ("View", [item("Strategy", "1", [.command, .option]), item("Sneaky", "s", [.command, .option])])])
        let r = MenuAudit.audit(m)
        #expect(r.entries.count == 3)
        #expect(r.duplicates.count == 1)
        #expect(Set(r.duplicates[0].map(\.path)) == ["File > Save Solution…", "View > Sneaky"])
        #expect(r.duplicates[0][0].shortcut == "⌥⌘S")
    }
    @Test func upperCaseMeansShift() {
        let m = bar([("A", [item("x", "R")]), ("B", [item("y", "r", [.command, .shift])]), ("C", [item("z", "r")])])
        let r = MenuAudit.audit(m)
        #expect(r.duplicates.count == 1 && r.duplicates[0].count == 2)
        #expect(r.duplicates[0][0].shortcut == "⇧⌘R")
    }
    @Test func cleanMenuPasses() {
        let m = bar([("Navigate", [item("Back", "[" ), item("Forward", "]"), item("Up", String(UnicodeScalar(0xF700)!), [.command])])])
        let r = MenuAudit.audit(m)
        #expect(r.ok && r.entries.count == 3)
        #expect(r.entries[2].shortcut == "⌘↑")
    }
}

@MainActor @Suite struct DocumentTests {
    @Test func templatesAreBundled() throws {
        let all = SpotTemplates.all
        #expect(all.map(\.id).contains("S3_QsJh2h"))
        #expect(SpotTemplates.defaultDocument.spot.start.board == "QsJh2h")
    }
    @Test func roundTripIsLossless() throws {
        for t in SpotTemplates.all {
            let original = try Data(contentsOf: t.url)
            let d = try SpotFile.decode(original)
            let again = try SpotFile.decode(SpotFile.encode(d))
            #expect(again == d, "\(t.id)")
        }
        #expect(throws: CocoaError.self) { try SpotFile.decode(Data("{\"x\":1}".utf8)) }
    }
    @Test func updateRegistersUndoAndRedo() {
        let f = SpotFile()
        let um = UndoManager()
        um.groupsByEvent = false
        let pot = f.document.spot.start.pot
        um.beginUndoGrouping()
        f.update(actionName: "Pot", undoManager: um) { $0.spot.start.pot = 99 }
        um.endUndoGrouping()
        #expect(f.document.spot.start.pot == 99)
        #expect(um.canUndo && um.undoActionName == "Pot")
        um.undo()
        #expect(f.document.spot.start.pot == pot)
        #expect(um.canRedo)
        um.redo()
        #expect(f.document.spot.start.pot == 99)
        // A no-op edit registers nothing.
        let fresh = UndoManager()
        f.update(actionName: "None", undoManager: fresh) { _ in }
        #expect(!fresh.canUndo)
    }
    @Test func utTypes() {
        // Conformance comes from the app's Info.plist (exported types), so only the identifiers are checked here.
        #expect(UTType.ispot.identifier == "local.gpusolver.spot")
        #expect(UTType.isol.identifier == "local.gpusolver.solution")
        #expect(SolutionFile.writableContentTypes.isEmpty)
    }
}

@MainActor @Suite(.serialized) struct AppKitBridgeTests {   // shares CloseGuardRegistry
    func window() -> NSWindow {
        let w = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 400, height: 300), styleMask: [.titled, .closable],
                         backing: .buffered, defer: true)
        w.isReleasedWhenClosed = false
        return w
    }

    final class Delegate: NSObject, NSWindowDelegate {
        var resized = 0
        var asked = 0
        func windowDidResize(_ n: Notification) { resized += 1 }
        func windowShouldClose(_ s: NSWindow) -> Bool { asked += 1; return true }
    }

    @Test func closeGuardAsksOnlyWithUnsavedSolve() async throws {
        let w = window()
        let original = Delegate()
        w.delegate = original
        var unsaved = true
        var answers: [CloseDecision] = [.cancel, .discard]
        var askedCount = 0
        let g = CloseGuardCoordinator(needsConfirmation: { unsaved }, ask: { _, done in
            askedCount += 1
            done(answers.removeFirst())
        })
        g.install(on: w)
        #expect(w.delegate === g)
        // Forwarding: other delegate messages still reach SwiftUI's (here: our) delegate.
        #expect(g.responds(to: #selector(NSWindowDelegate.windowDidResize(_:))))
        _ = g.perform(#selector(NSWindowDelegate.windowDidResize(_:)), with: Notification(name: NSWindow.didResizeNotification))
        #expect(original.resized == 1)
        // Cancel keeps the window; Don't Save closes it (bypassing the guard, still asking the original).
        w.makeKeyAndOrderFront(nil)
        #expect(g.windowShouldClose(w) == false)
        #expect(askedCount == 1 && w.isVisible)
        #expect(g.windowShouldClose(w) == false)   // .discard → performClose bypassing, on the next turn
        #expect(askedCount == 2)
        for _ in 0..<50 where w.isVisible { try await Task.sleep(for: .milliseconds(10)) }
        #expect(original.asked == 1 && !w.isVisible)     // closed without asking again
        #expect(askedCount == 2)
        // Nothing to lose: no question.
        unsaved = false
        #expect(g.windowShouldClose(w) == true)
        #expect(askedCount == 2)
        w.close()
    }

    @Test func quitReviewStopsOnCancel() async {
        let w = window()
        w.orderFront(nil)
        var saved = 0
        let g = CloseGuardCoordinator(needsConfirmation: { true }, save: { saved += 1; return true })
        g.install(on: w)
        #expect(CloseGuardRegistry.shared.pending.contains { $0 === g })
        #expect(await CloseGuardRegistry.shared.reviewForTermination { _ in .cancel } == false)
        #expect(await CloseGuardRegistry.shared.reviewForTermination { _ in .save } == true)
        #expect(saved >= 1)
        w.close()
        #expect(!CloseGuardRegistry.shared.pending.contains { $0 === g })
    }

    @Test func splitContainerAutosaves() async throws {
        let name = "test.split.\(UUID().uuidString)"
        let key = AutosavingSplitViewController.defaultsKey(name)
        defer { UserDefaults.standard.removeObject(forKey: key) }
        let c = AutosavingSplitViewController(autosaveName: name, vertical: true)
        c.setPanes([SplitPane(minimum: 50) { Text("a") }, SplitPane(minimum: 50) { Text("b") }])
        let w = window()
        w.contentViewController = c
        w.setContentSize(NSSize(width: 600, height: 300))
        w.orderFront(nil)
        c.view.layoutSubtreeIfNeeded()
        #expect(c.splitViewItems.count == 2)
        #expect(c.splitView.autosaveName == name)
        c.splitView.setPosition(220, ofDividerAt: 0)
        c.splitView.adjustSubviews()
        // NSSplitView writes its frames on resize; force it as a divider drag would.
        NotificationCenter.default.post(name: NSSplitView.didResizeSubviewsNotification, object: c.splitView)
        // AppKit writes the frames on a later run-loop turn.
        for _ in 0..<20 where UserDefaults.standard.object(forKey: key) == nil { try await Task.sleep(for: .milliseconds(50)) }
        let saved = UserDefaults.standard.array(forKey: key) as? [String]
        #expect(saved?.count == 2, "\(String(describing: UserDefaults.standard.object(forKey: key))) w=\(c.splitView.subviews.map(\.frame))")
        // A new controller with the same name restores the position.
        let c2 = AutosavingSplitViewController(autosaveName: name, vertical: true)
        let w2 = window()
        w2.contentViewController = c2
        w2.setContentSize(NSSize(width: 600, height: 300))
        c2.setPanes([SplitPane(minimum: 50) { Text("a") }, SplitPane(minimum: 50) { Text("b") }])
        c2.view.layoutSubtreeIfNeeded()
        #expect(abs(c2.splitView.subviews[0].frame.width - 220) < 2)
        // Swapping content keeps the items.
        c2.setPanes([SplitPane(minimum: 50) { Text("c") }, SplitPane(minimum: 50) { Text("d") }])
        #expect(c2.splitViewItems.count == 2)
        w.close(); w2.close()
    }
}

@MainActor @Suite struct WorkspaceTests {
    func workspace() throws -> (Workspace, SpotFile) {
        let f = SpotFile(document: try SpotTemplates.load(SpotTemplates.all.first { $0.id == "S3_QsJh2h" }!.url))
        let ws = Workspace(engine: try MockEngine(iterationsPerSecond: 300, buildSeconds: 0), file: f)
        return (ws, f)
    }
    func wait(_ ws: Workspace, until: () -> Bool) async {
        for _ in 0..<100 where !until() { try? await Task.sleep(for: .milliseconds(20)) }
    }

    @Test func buildGoStopBrowse() async throws {
        let (ws, file) = try workspace()
        defer { withExtendedLifetime(file) {} }
        #expect(ws.can(.buildTree) && !ws.can(.go) && !ws.can(.stop) && !ws.can(.saveSolution))
        ws.perform(.buildTree)
        await wait(ws) { ws.jobState == .ready && ws.nav != nil }
        #expect(ws.jobState == .ready)
        #expect(ws.nav?.node.header.path == .root)        // unsolved tree browsable (uniform)
        #expect(ws.can(.go) && !ws.hasUnsavedSolve)
        ws.perform(.go)
        await wait(ws) { ws.jobState == .running }
        #expect(ws.can(.stop) && !ws.can(.go))
        ws.perform(.stop)
        await wait(ws) { ws.jobState == .stopped && ws.nav != nil && !ws.navigating }
        #expect(ws.jobState == .stopped)
        #expect(ws.hasUnsavedSolve)
        #expect(ws.can(.saveSolution) && ws.can(.go))
        #expect(!ws.progress.log.isEmpty)
        // Navigation + history.
        ws.tab = .browser
        let first = try #require(ws.nav?.node.header.actions.first)
        ws.take(actionIndex: 0)
        await wait(ws) { ws.nav?.node.header.path != .root && !ws.navigating }
        #expect(ws.path.string == NodePath.root.appending(NodePath.parse(first.token)!.first!).string)
        #expect(ws.can(.back) && ws.can(.upOneNode))
        ws.perform(.back)
        #expect(ws.path.isRoot && ws.can(.forward))
        ws.perform(.forward)
        #expect(!ws.path.isRoot)
        ws.textInputActive = true
        #expect(!ws.can(.upOneNode))                       // typing: browsing keys off
        ws.shutdown()
    }

    @Test func menuStateRouting() throws {
        let (ws, file) = try workspace()
        defer { withExtendedLifetime(file) {} }
        ws.perform(.viewEV)
        #expect(ws.viewMode == .ev && ws.isOn(.viewEV) == true && ws.isOn(.viewStrategy) == false)
        let u = ws.units
        ws.perform(.cycleUnits)
        #expect(ws.units != u)
        ws.perform(.cycleUnits); ws.perform(.cycleUnits)
        #expect(ws.units == u)
        ws.perform(.cycleGridPlayer)
        #expect(ws.gridSelection == .seat(0))
        ws.perform(.tabBrowser)
        #expect(ws.tab == .browser && ws.isOn(.tabBrowser) == true)
        // Later-version items are disabled, never hidden (they stay in AppCommand / the menus).
        for c in [AppCommand.viewCompareEV, .nodeLocking, .library, .runouts] { #expect(!ws.can(c)) }
        #expect(!ws.can(.editSpotAsNew))                   // edit mode
        ws.shutdown()
    }
}
