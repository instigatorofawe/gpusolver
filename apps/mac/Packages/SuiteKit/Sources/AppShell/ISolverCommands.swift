// The v0.1 menu bar (gui.md §2.12) built from AppCommand. Each Spot window publishes its Workspace with
// `.focusedSceneValue(\.workspace, …)`; items read it and are disabled, never hidden, when they do not
// apply (or belong to a later version). Bare keys (⌫, 1–9, Esc, Space) are not bound here: the focused
// browser handles them, so typing in a text field is never taken over; the menu titles show them.
import SwiftUI
import SuiteCore

extension FocusedValues {
    @Entry public var workspace: Workspace?
}

extension AppCommand {
    /// Provided by DocumentGroup (New, Open…, Save); listed in the cheat sheet, not bound twice.
    var isSystemProvided: Bool { self == .newSpot || self == .openFile || self == .saveSpot }
}

struct CommandShortcut: ViewModifier {
    let command: AppCommand
    func body(content: Content) -> some View {
        if let s = command.shortcut, !s.isBareKey, !command.isSystemProvided {
            content.keyboardShortcut(s.key.keyEquivalent, modifiers: s.modifiers)
        } else {
            content
        }
    }
}

public struct ISolverCommands: Commands {
    @FocusedValue(\.workspace) private var ws: Workspace?
    @Environment(\.openWindow) private var openWindow
    @Environment(\.newDocument) private var newDocument

    public init() {}

    public var body: some Commands {
        // File
        // Two DocumentGroups make SwiftUI's New a submenu ("New > New Document"); replace it with
        // New Spot (⌘N) as in gui.md §2.12 (Open… and Open Recent stay with the document controller).
        CommandGroup(replacing: .newItem) {
            Button(AppCommand.newSpot.title) { newDocument { SpotFile() } }
                .keyboardShortcut("n", modifiers: .command)
            Menu("New from Template") {
                ForEach(SpotTemplates.all) { t in
                    Button(t.title) {
                        if let d = try? SpotTemplates.load(t.url) { newDocument { SpotFile(document: d) } }
                    }
                }
            }
        }
        // DocumentGroup owns the Save group (Save, Save As…, Duplicate, Rename…, Revert), and items added
        // `after: .saveItem` do not appear; the import/export slot follows it.
        CommandGroup(replacing: .importExport) {
            Divider()
            item(.saveSolution)
            Button(AppCommand.editSpotAsNew.title) {
                if let d = ws?.spotDocumentForNew() { newDocument { SpotFile(document: d) } }
            }
            .disabled(!(ws?.can(.editSpotAsNew) ?? false))
            Divider()
            Menu(AppCommand.loadRange.title) { Text("Ranges folder (U3)") }.disabled(true)
            item(.saveRangeAs)
            Menu("Export") {
                item(.exportNodeCSV)
                item(.exportGridImage)
            }
        }
        // Edit
        CommandGroup(after: .pasteboard) {
            Divider()
            item(.copyNodeTable)
        }
        // View
        CommandGroup(before: .toolbar) {
            item(.tabTree)
            item(.tabBrowser)
            Divider()
            ForEach([AppCommand.viewStrategy, .viewStrategyEV, .viewEV, .viewEquity, .viewEQR, .viewRange, .viewCompareEV]) { item($0) }
            Divider()
            Menu("Grid Player") {
                ForEach([AppCommand.gridActor, .gridOOP, .gridIP, .gridBoth]) { item($0) }
            }
            item(.cycleGridPlayer)
            Menu("Units") {
                ForEach([AppCommand.unitsChips, .unitsPot, .unitsBB]) { item($0) }
            }
            item(.cycleUnits)
            item(.showFoldedHands)
            Menu("Cell Weight") {
                item(.cellFull)
                item(.cellFillHeight)
            }
            Menu("Panels") {
                ForEach([AppCommand.panelNode, .panelComboDetail, .panelDock]) { item($0) }
            }
            Divider()
            item(.zoomIn)
            item(.zoomOut)
            Divider()
        }
        CommandMenu("Navigate") {
            ForEach(AppCommand.inMenu(.navigate)) { c in
                item(c)
                if c == .takeAction || c == .outerPreviousSuit || c == .forward { Divider() }
            }
        }
        CommandMenu("Tree") {
            ForEach(AppCommand.inMenu(.tree)) { item($0) }
            Divider()
            Menu("Templates") {
                ForEach(SpotTemplates.all) { t in
                    Button(t.title) {
                        if let d = try? SpotTemplates.load(t.url) { newDocument { SpotFile(document: d) } }
                    }
                }
            }
        }
        CommandMenu("Solver") {
            item(.go)
            item(.stop)
            item(.resetSolution)
            Divider()
            Menu("Performance") { ForEach([AppCommand.perfBalanced, .perfBackground, .perfMax]) { item($0) } }
            Menu("Backend") { ForEach([AppCommand.backendHybrid, .backendCPU]) { item($0) } }
            Divider()
            item(.showLog)
        }
        CommandMenu("Analysis") {
            ForEach(AppCommand.inMenu(.analysis)) { item($0) }
        }
        CommandMenu("Favorites") {
            item(.addFavorite)
        }
        // Window
        CommandGroup(after: .windowArrangement) {
            Divider()
            item(.library)
            item(.jobQueue)
        }
        // Help
        CommandGroup(replacing: .help) {
            Button(AppCommand.help.title) { openWindow(id: "numbers") }
            Button(AppCommand.keyboardShortcuts.title) { openWindow(id: "shortcuts") }
                .modifier(CommandShortcut(command: .keyboardShortcuts))
            Button(AppCommand.numbersHelp.title) { openWindow(id: "numbers") }
        }
    }

    /// One menu item: a checkmark toggle for selection-like commands, else a button.
    @ViewBuilder func item(_ c: AppCommand) -> some View {
        let enabled = ws?.can(c) ?? false
        if let on = ws?.isOn(c) {
            Toggle(c.menuTitle, isOn: Binding(get: { on }, set: { _ in ws?.perform(c) }))
                .modifier(CommandShortcut(command: c))
                .disabled(!enabled)
        } else {
            Button(c.menuTitle + (c.version == "v0.1" ? "" : " (\(c.version))")) { ws?.perform(c) }
                .modifier(CommandShortcut(command: c))
                .disabled(!enabled)
        }
    }
}
