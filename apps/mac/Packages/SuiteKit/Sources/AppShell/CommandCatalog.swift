// The v0.1 menu bar as data (gui.md §2.12): every app command with its menu, shortcut, version tag and
// Pio equivalent. The menus (ISolverCommands), the Keyboard Shortcuts window (⌘/) and the shortcut tests
// read this one table, so a shortcut cannot be in a menu without being in the cheat sheet or vice versa.
import SwiftUI

/// A key of a shortcut.
public enum ShortcutKey: Hashable, Sendable {
    case char(Character)
    case up, down, left, right, delete, escape, space, `return`

    public var keyEquivalent: KeyEquivalent {
        switch self {
        case .char(let c): KeyEquivalent(c)
        case .up: .upArrow
        case .down: .downArrow
        case .left: .leftArrow
        case .right: .rightArrow
        case .delete: .delete
        case .escape: .escape
        case .space: .space
        case .return: .return
        }
    }
    public var glyph: String {
        switch self {
        case .char(let c): String(c).uppercased()
        case .up: "↑"
        case .down: "↓"
        case .left: "←"
        case .right: "→"
        case .delete: "⌫"
        case .escape: "⎋"
        case .space: "Space"
        case .return: "↩"
        }
    }
}

public struct Shortcut: Hashable, Sendable, CustomStringConvertible {
    public var key: ShortcutKey
    public var modifiers: EventModifiers
    public init(_ key: ShortcutKey, _ modifiers: EventModifiers = .command) { self.key = key; self.modifiers = modifiers }
    public static func cmd(_ c: Character) -> Shortcut { Shortcut(.char(c), .command) }

    /// "⌥⌘↑" in the macOS order ⌃⌥⇧⌘.
    public var description: String {
        var s = ""
        if modifiers.contains(.control) { s += "⌃" }
        if modifiers.contains(.option) { s += "⌥" }
        if modifiers.contains(.shift) { s += "⇧" }
        if modifiers.contains(.command) { s += "⌘" }
        return s + key.glyph
    }
    /// Bare keys (no ⌘/⌃/⌥) are handled by the focused view, never bound in the menu bar, so typing in a text
    /// field is never stolen (they are listed in menu titles and the cheat sheet).
    public var isBareKey: Bool { modifiers.intersection([.command, .control, .option]).isEmpty }
    public static func == (a: Shortcut, b: Shortcut) -> Bool { a.key == b.key && a.modifiers == b.modifiers }
    public func hash(into h: inout Hasher) { h.combine(key); h.combine(modifiers.rawValue) }
}

public enum MenuName: String, CaseIterable, Sendable {
    case app = "iSolver", file = "File", edit = "Edit", view = "View", navigate = "Navigate", tree = "Tree"
    case solver = "Solver", analysis = "Analysis", favorites = "Favorites", window = "Window", help = "Help"
}

/// Every app command of the menu bar (system items such as Quit, Undo or Close are not listed, except where
/// the cheat sheet should show them).
public enum AppCommand: String, CaseIterable, Sendable, Identifiable {
    // File
    case newSpot, newFromTemplate, openFile, saveSpot, saveSolution, editSpotAsNew, loadRange, saveRangeAs
    case exportNodeCSV, exportGridImage
    // Edit
    case copyNodeTable
    // View
    case tabTree, tabBrowser
    case viewStrategy, viewStrategyEV, viewEV, viewEquity, viewEQR, viewRange, viewCompareEV
    case gridActor, gridOOP, gridIP, gridBoth, cycleGridPlayer
    case unitsChips, unitsPot, unitsBB, cycleUnits
    case showFoldedHands, cellFull, cellFillHeight
    case panelNode, panelComboDetail, panelDock
    case zoomIn, zoomOut
    // Navigate
    case back, forward, upOneNode, root, takeAction
    case nextRank, previousRank, nextSuit, previousSuit
    case outerNextRank, outerPreviousRank, outerNextSuit, outerPreviousSuit
    case chooseCard, goToNode, refreshValues, clearSelection
    // Tree
    case buildTree, treeEditor, copyConfig, pasteConfig
    // Solver
    case go, stop, resetSolution, perfBackground, perfBalanced, perfMax, backendHybrid, backendCPU, showLog
    // Analysis
    case runouts, rangeExplorer, nodeLocking, compareNodes, solveSubtree, roundStrategies, console
    // Favorites
    case addFavorite
    // Window
    case library, jobQueue
    // Help
    case help, keyboardShortcuts, numbersHelp

    public var id: String { rawValue }

    public var title: String {
        switch self {
        case .newSpot: "New Spot"
        case .newFromTemplate: "New from Template"
        case .openFile: "Open…"
        case .saveSpot: "Save Spot"
        case .saveSolution: "Save Solution…"
        case .editSpotAsNew: "Edit Spot as New…"
        case .loadRange: "Load Range"
        case .saveRangeAs: "Save Range As…"
        case .exportNodeCSV: "Node as CSV…"
        case .exportGridImage: "Grid Image…"
        case .copyNodeTable: "Copy Node Table"
        case .tabTree: "Tree Building & Calculation"
        case .tabBrowser: "Browser"
        case .viewStrategy: "Strategy"
        case .viewStrategyEV: "Strategy + EV"
        case .viewEV: "EV"
        case .viewEquity: "Equity"
        case .viewEQR: "EQR"
        case .viewRange: "Range"
        case .viewCompareEV: "Compare EV"
        case .gridActor: "Actor"
        case .gridOOP: "OOP"
        case .gridIP: "IP"
        case .gridBoth: "Both"
        case .cycleGridPlayer: "Cycle Grid Player"
        case .unitsChips: "Chips"
        case .unitsPot: "% Pot"
        case .unitsBB: "Big Blinds"
        case .cycleUnits: "Cycle Units"
        case .showFoldedHands: "Show Folded Hands"
        case .cellFull: "Full Cell"
        case .cellFillHeight: "Fill Height = Weight"
        case .panelNode: "Node Panel"
        case .panelComboDetail: "Combo Detail"
        case .panelDock: "Dock"
        case .zoomIn: "Zoom In"
        case .zoomOut: "Zoom Out"
        case .back: "Back"
        case .forward: "Forward"
        case .upOneNode: "Up One Node"
        case .root: "Root"
        case .takeAction: "Take Action 1–9"
        case .nextRank: "Next Rank"
        case .previousRank: "Previous Rank"
        case .nextSuit: "Next Suit"
        case .previousSuit: "Previous Suit"
        case .outerNextRank: "Outer Card: Next Rank"
        case .outerPreviousRank: "Outer Card: Previous Rank"
        case .outerNextSuit: "Outer Card: Next Suit"
        case .outerPreviousSuit: "Outer Card: Previous Suit"
        case .chooseCard: "Choose Card…"
        case .goToNode: "Go to Node…"
        case .refreshValues: "Refresh Values"
        case .clearSelection: "Clear Pin / Filters"
        case .buildTree: "Build Tree"
        case .treeEditor: "Tree Editor…"
        case .copyConfig: "Copy Config"
        case .pasteConfig: "Paste Config"
        case .go: "Go"
        case .stop: "Stop"
        case .resetSolution: "Reset Solution"
        case .perfBackground: "Background"
        case .perfBalanced: "Default"
        case .perfMax: "Max"
        case .backendHybrid: "hybrid (CPU + GPU)"
        case .backendCPU: "cpu"
        case .showLog: "Show Log"
        case .runouts: "Runouts (Hotness)"
        case .rangeExplorer: "Range Explorer"
        case .nodeLocking: "Node Locking…"
        case .compareNodes: "Compare Nodes…"
        case .solveSubtree: "Solve Subtree from Here…"
        case .roundStrategies: "Round Strategies…"
        case .console: "Console"
        case .addFavorite: "Add Current Node"
        case .library: "Library"
        case .jobQueue: "Job Queue"
        case .help: "iSolver Help"
        case .keyboardShortcuts: "Keyboard Shortcuts"
        case .numbersHelp: "What the Numbers Mean"
        }
    }

    public var menu: MenuName {
        switch self {
        case .newSpot, .newFromTemplate, .openFile, .saveSpot, .saveSolution, .editSpotAsNew, .loadRange, .saveRangeAs,
             .exportNodeCSV, .exportGridImage: .file
        case .copyNodeTable: .edit
        case .tabTree, .tabBrowser, .viewStrategy, .viewStrategyEV, .viewEV, .viewEquity, .viewEQR, .viewRange,
             .viewCompareEV, .gridActor, .gridOOP, .gridIP, .gridBoth, .cycleGridPlayer, .unitsChips, .unitsPot,
             .unitsBB, .cycleUnits, .showFoldedHands, .cellFull, .cellFillHeight, .panelNode, .panelComboDetail,
             .panelDock, .zoomIn, .zoomOut: .view
        case .back, .forward, .upOneNode, .root, .takeAction, .nextRank, .previousRank, .nextSuit, .previousSuit,
             .outerNextRank, .outerPreviousRank, .outerNextSuit, .outerPreviousSuit, .chooseCard, .goToNode,
             .refreshValues, .clearSelection: .navigate
        case .buildTree, .treeEditor, .copyConfig, .pasteConfig: .tree
        case .go, .stop, .resetSolution, .perfBackground, .perfBalanced, .perfMax, .backendHybrid, .backendCPU,
             .showLog: .solver
        case .runouts, .rangeExplorer, .nodeLocking, .compareNodes, .solveSubtree, .roundStrategies, .console: .analysis
        case .addFavorite: .favorites
        case .library, .jobQueue: .window
        case .help, .keyboardShortcuts, .numbersHelp: .help
        }
    }

    public var shortcut: Shortcut? {
        switch self {
        case .newSpot: .cmd("n")
        case .newFromTemplate: Shortcut(.char("n"), [.command, .shift])
        case .openFile: .cmd("o")
        case .saveSpot: .cmd("s")
        case .saveSolution: Shortcut(.char("s"), [.command, .option])
        case .exportNodeCSV: Shortcut(.char("e"), [.command, .shift])
        case .tabTree: .cmd("1")
        case .tabBrowser: .cmd("2")
        case .viewStrategy: Shortcut(.char("1"), [.command, .option])
        case .viewStrategyEV: Shortcut(.char("2"), [.command, .option])
        case .viewEV: Shortcut(.char("3"), [.command, .option])
        case .viewEquity: Shortcut(.char("4"), [.command, .option])
        case .viewEQR: Shortcut(.char("5"), [.command, .option])
        case .viewRange: Shortcut(.char("6"), [.command, .option])
        case .viewCompareEV: Shortcut(.char("7"), [.command, .option])
        case .cycleGridPlayer: Shortcut(.char("g"), [.command, .option])
        case .cycleUnits: Shortcut(.char("u"), [.command, .control])
        case .zoomIn: .cmd("+")
        case .zoomOut: .cmd("-")
        case .back: .cmd("[")
        case .forward: .cmd("]")
        case .upOneNode: Shortcut(.delete, [])
        case .root: Shortcut(.up, [.command, .option])
        case .takeAction: Shortcut(.char("1"), [])
        case .nextRank: Shortcut(.up, .command)
        case .previousRank: Shortcut(.down, .command)
        case .nextSuit: Shortcut(.right, .command)
        case .previousSuit: Shortcut(.left, .command)
        case .outerNextRank: Shortcut(.up, [.command, .shift])
        case .outerPreviousRank: Shortcut(.down, [.command, .shift])
        case .outerNextSuit: Shortcut(.right, [.command, .shift])
        case .outerPreviousSuit: Shortcut(.left, [.command, .shift])
        case .chooseCard: .cmd("k")
        case .goToNode: .cmd("l")
        case .refreshValues: Shortcut(.char("r"), [.command, .shift])
        case .clearSelection: Shortcut(.escape, [])
        case .buildTree: .cmd("b")
        case .treeEditor: Shortcut(.char("e"), [.command, .option])
        case .copyConfig: Shortcut(.char("c"), [.command, .shift])
        case .pasteConfig: Shortcut(.char("v"), [.command, .shift])
        case .go: .cmd("r")
        case .stop: .cmd(".")
        case .runouts: Shortcut(.char("h"), [.command, .shift])
        case .rangeExplorer: Shortcut(.char("x"), [.command, .shift])
        case .nodeLocking: Shortcut(.char("l"), [.command, .shift])
        case .console: Shortcut(.char("c"), [.command, .option])
        case .addFavorite: .cmd("d")
        case .library: Shortcut(.char("l"), [.command, .option])
        case .jobQueue: Shortcut(.char("j"), [.command, .option])
        case .keyboardShortcuts: .cmd("/")
        default: nil
        }
    }

    /// Additional keys handled by the browser when it has focus (not menu key equivalents).
    public var extraKeys: String? {
        switch self {
        case .takeAction: "1 … 9"
        case .cycleUnits: "Space (browser)"
        case .chooseCard: "type a card, e.g. 8d (at a chance node)"
        default: nil
        }
    }

    /// The release that brings the command; the menu shows later items disabled, never hidden (gui.md §2.12).
    public var version: String {
        switch self {
        case .exportNodeCSV, .exportGridImage, .copyNodeTable, .viewEQR, .viewCompareEV, .gridBoth, .treeEditor,
             .runouts, .rangeExplorer, .addFavorite, .library: "v0.2"
        case .nodeLocking, .compareNodes, .solveSubtree, .roundStrategies, .console, .jobQueue: "v0.3"
        default: "v0.1"
        }
    }

    /// PioSolver's key where ours differs (deviation register, gui.md §2.14).
    public var pioEquivalent: String? {
        switch self {
        case .nextRank, .previousRank: "Ctrl+↑ / Ctrl+↓"
        case .nextSuit, .previousSuit: "Ctrl+→ / Ctrl+←"
        case .runouts: "Ctrl+H"
        case .tabTree, .tabBrowser: "tabs (Browser is Pio's first tab)"
        default: nil
        }
    }

    /// Commands whose shortcut is a bare key: shown in the menu title, handled by the focused browser.
    public var menuTitle: String {
        if let s = shortcut, s.isBareKey { return "\(title)  (\(s.key.glyph)\(self == .takeAction ? "–9" : ""))" }
        return title
    }

    public static func inMenu(_ m: MenuName) -> [AppCommand] { allCases.filter { $0.menu == m } }
}
