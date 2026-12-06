// Tab 2 scaffold (U1): Pio's large browser layout (gui.md §2.5) assembled from PokerUI components inside
// the three autosaving SplitContainers: line view on top; grid, node panel and view buttons in the centre;
// action summary, combo detail and the dock below. U4a / U4b replace the content with BrowserFeature
// (BrowserModel, node field, vertical browsing, view column, context menus); the splits stay.
import AppKit
import SwiftUI
import PokerUI
import SuiteCore

struct BrowserTabScaffold: View {
    let ws: Workspace

    var body: some View {
        if let nav = ws.nav {
            SplitContainer(.vertical, autosaveName: "browser.main", panes: [
                SplitPane(minimum: 90, holdingPriority: 260) {
                    LineView(line: nav.line, seats: nav.node.seats, resolvedPath: nav.node.resolvedPath,
                             display: display, onSelectAction: { p, a in ws.take(a, at: p) },
                             onSelectChance: { p in ws.cardPickerPath = p },
                             onSelectNode: { p in ws.go(to: p) })
                },
                SplitPane(minimum: 320) {
                    SplitContainer(.horizontal, autosaveName: "browser.centre", panes: [
                        SplitPane(minimum: 360) { GridArea(ws: ws, nav: nav) },
                        SplitPane(minimum: 220, holdingPriority: 260, canCollapse: true, isCollapsed: !ws.panels.node) {
                            NodePanel(ws: ws, node: nav.node)
                        },
                        SplitPane(minimum: 170, holdingPriority: 270) { ViewColumn(ws: ws) },
                    ])
                },
                SplitPane(minimum: 140, holdingPriority: 255) {
                    SplitContainer(.horizontal, autosaveName: "browser.bottom", panes: [
                        SplitPane(minimum: 320) { SummaryAndDetail(ws: ws, node: nav.node) },
                        SplitPane(minimum: 200, canCollapse: true, isCollapsed: !ws.panels.dock) { Dock(ws: ws) },
                    ])
                },
            ])
            .background(BrowserKeys(ws: ws))
            .popover(item: Binding(get: { ws.cardPickerPath.map(IdentifiedPath.init) },
                                   set: { ws.cardPickerPath = $0?.path })) { p in
                CardPickerPopover(ws: ws, path: p.path)
            }
        } else {
            ContentUnavailableView {
                Label(ws.isBrowseMode ? "Opening the solution…" : "No tree yet", systemImage: "square.grid.3x3")
            } description: {
                Text(ws.isBrowseMode ? "" : "Build the tree (⌘B) to browse it; the unsolved tree shows uniform strategies.")
            } actions: {
                if !ws.isBrowseMode { Button("Build Tree") { ws.perform(.buildTree) }.disabled(!ws.can(.buildTree)) }
            }
        }
    }

    var display: ValueDisplay {
        PreferencesStore.shared.current.display(units: ws.units, bigBlind: ws.spot?.game.bb ?? 2)
    }
}

struct IdentifiedPath: Identifiable { let path: NodePath; var id: String { path.string } }

/// Bare keys of the browser (gui.md §2.5, deviation U1-4): 1–9 take an action, ⌫ goes up one node, Esc
/// clears the selection, Space cycles the units.
///
/// They are read by a local NSEvent monitor scoped to this window, not by SwiftUI `onKeyPress`: the panes sit
/// in separate NSHostingControllers inside SplitContainer, so a key the focused view (e.g. the grid) does not
/// handle never reaches a SwiftUI ancestor across that boundary, and a focusable sibling never gets focus.
/// The monitor sees the key before the responder chain and passes it on (returns the event) unless the
/// browser takes it: never while a text view is first responder (`NSText`, field editors) or
/// `Workspace.textInputActive`, with a sheet attached, or for another window (popovers and alerts are
/// their own windows). U4a reuses this pattern for its own bare keys.
enum BrowserKey: Equatable {
    case takeAction(Int)   // 0-based
    case up, clear, cycleUnits

    /// The browser key of a key press; nil for anything with ⌘ ⌥ ⌃ ⇧ or another key.
    static func from(characters: String?, modifiers: NSEvent.ModifierFlags) -> BrowserKey? {
        guard modifiers.intersection([.command, .option, .control, .shift]).isEmpty,
              let c = characters, c.unicodeScalars.count == 1, let u = c.unicodeScalars.first else { return nil }
        switch u.value {
        case 0x31...0x39: return .takeAction(Int(u.value) - 0x31)
        case 0x7F, 0x08: return .up          // ⌫ (forward delete is 0xF728, not mapped)
        case 0x1B: return .clear
        case 0x20: return .cycleUnits
        default: return nil
        }
    }

    /// Applies the key to `ws`; false = not taken (the event goes on to the responder chain).
    @MainActor func apply(to ws: Workspace, numberKeys: Bool = true, isRepeat: Bool = false) -> Bool {
        guard ws.tab == .browser, !ws.textInputActive, ws.nav != nil else { return false }
        switch self {
        case .takeAction(let i):
            guard numberKeys, ws.can(.takeAction), let h = ws.nav?.node.header, h.actions.indices.contains(i)
            else { return false }
            // A held key or a press while the next node loads would act on the old node: swallow it.
            if !isRepeat && !ws.navigating { ws.take(actionIndex: i) }
            return true
        case .up:
            guard ws.can(.upOneNode) else { return false }
            ws.perform(.upOneNode)
            return true
        case .clear:
            guard ws.can(.clearSelection) else { return false }
            ws.perform(.clearSelection)
            return true
        case .cycleUnits:
            guard !isRepeat else { return true }
            ws.perform(.cycleUnits)
            return true
        }
    }
}

/// Installs the browser's key monitor while the browser is in a window (`.background(BrowserKeys(ws:))`).
struct BrowserKeys: NSViewRepresentable {
    let ws: Workspace

    func makeNSView(context: Context) -> MonitorView {
        let v = MonitorView()
        v.ws = ws
        return v
    }
    func updateNSView(_ v: MonitorView, context: Context) { v.ws = ws }
    static func dismantleNSView(_ v: MonitorView, coordinator: ()) { v.removeMonitor() }

    final class MonitorView: NSView {
        weak var ws: Workspace?
        private var monitor: Any?

        override func viewDidMoveToWindow() {
            super.viewDidMoveToWindow()
            removeMonitor()
            guard window != nil else { return }
            monitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { [weak self] e in
                nonisolated(unsafe) let event = e   // local monitors run on the main thread
                let taken = MainActor.assumeIsolated { self?.take(event) ?? false }
                return taken ? nil : e
            }
        }
        func removeMonitor() {
            if let m = monitor { NSEvent.removeMonitor(m) }
            monitor = nil
        }

        /// True when the browser took the key (the event is then consumed).
        func take(_ e: NSEvent) -> Bool {
            guard e.type == .keyDown, let ws, let w = window, e.window === w, w.attachedSheet == nil,
                  !(w.firstResponder is NSText),
                  let key = BrowserKey.from(characters: e.charactersIgnoringModifiers, modifiers: e.modifierFlags)
            else { return false }
            let numberKeys = UserDefaults.standard.object(forKey: Pref.numberKeys) as? Bool ?? true
            return key.apply(to: ws, numberKeys: numberKeys, isRepeat: e.isARepeat)
        }
    }
}

struct GridArea: View {
    let ws: Workspace
    let nav: NavSnapshot

    var seat: Int {
        switch ws.gridSelection {
        case .seat(let s): s
        case .actor, .all: nav.node.header.actor ?? 0
        }
    }

    var body: some View {
        let prefs = PreferencesStore.shared.current
        var opts = prefs.gridOptions(units: ws.units, bigBlind: ws.spot?.game.bb ?? 2, filter: ws.actionFilter)
        let _ = (opts.weightMode = ws.cellWeight)
        let model = GridRenderModel.make(node: nav.node, seat: seat, mode: GridMode(ws.viewMode), options: opts)
        let f = NumberFormat()
        VStack(alignment: .leading, spacing: 6) {
            HStack {
                Text(model.seatTitle).font(.headline)
                Text(ws.viewMode.rawValue.replacingOccurrences(of: "_", with: " ").capitalized).foregroundStyle(.secondary)
                Spacer()
                Text("\(f.combos(model.combos)) combos").foregroundStyle(.secondary).monospacedDigit()
            }
            StrategyGrid(model: model, interaction: ws.grid)
                .scaleEffect(ws.zoom, anchor: .topLeading)
            if let s = model.heatScale {
                HeatLegend(scale: s) { v in
                    switch model.mode {
                    case .ev: f.ev(v, units: ws.units, pot: Double(nav.node.header.pot), bb: ws.spot?.game.bb ?? 2)
                    case .equity: f.percent(v)
                    case .eqr: f.eqr(v)
                    default: f.percent(v)
                    }
                }
                .frame(maxWidth: 360)
            }
        }
        .padding(8)
    }
}

struct NodePanel: View {
    let ws: Workspace
    let node: NodeSnapshot
    var body: some View {
        let f = NumberFormat()
        let display = PreferencesStore.shared.current.display(units: ws.units, bigBlind: ws.spot?.game.bb ?? 2)
        VStack(alignment: .leading, spacing: 8) {
            Text("Node").font(.headline)
            BoardSlots(cards: node.header.board, size: .small)
            Text("Pot \(f.amount(Double(node.header.pot)))   Stacks " + node.header.stacks.map { f.amount(Double($0)) }.joined(separator: " / "))
                .font(.callout)
            Grid(alignment: .leading, horizontalSpacing: 10, verticalSpacing: 3) {
                GridRow { Text(""); Text("EV"); Text("Eq"); Text("EQR") }.foregroundStyle(.secondary)
                ForEach(node.seats, id: \.index) { s in
                    let sum = HandMath.summary(node, seat: s.index)
                    GridRow {
                        Text(s.role)
                        Text(sum.ev.map { display.ev($0, pot: node.header.pot) } ?? "–")
                        Text(sum.equity.map(f.percent) ?? "–")
                        Text(sum.eqr.map(f.eqr) ?? "–")
                    }
                    .monospacedDigit()
                }
            }
            .font(.callout)
            if node.valuesIteration > 0 {
                HStack {
                    Text("values @ it \(f.iteration(node.valuesIteration))" + (node.valuesStale ? " (stale)" : ""))
                        .font(.caption).foregroundStyle(.secondary)
                    if node.valuesStale { Button("Refresh") { ws.perform(.refreshValues) }.controlSize(.small) }
                }
            }
            Spacer()
        }
        .padding(8)
    }
}

struct ViewColumn: View {
    @Bindable var ws: Workspace
    var body: some View {
        VStack(alignment: .leading, spacing: 6) {
            Text("View").font(.headline)
            ForEach([AppCommand.viewStrategy, .viewStrategyEV, .viewEV, .viewEquity, .viewEQR, .viewRange, .viewCompareEV]) { c in
                Button { ws.perform(c) } label: {
                    HStack {
                        Image(systemName: ws.isOn(c) == true ? "largecircle.fill.circle" : "circle")
                        Text(c.title)
                        Spacer()
                        Text(c.shortcut?.description ?? "").foregroundStyle(.tertiary).font(.caption)
                    }
                }
                .buttonStyle(.plain)
                .disabled(!ws.can(c))
            }
            Divider()
            Picker("Grid", selection: Binding(get: { ws.gridSelection }, set: { ws.gridSelection = $0 })) {
                Text("Actor").tag(GridSelection.actor)
                Text("OOP").tag(GridSelection.seat(0))
                Text("IP").tag(GridSelection.seat(1))
            }
            Picker("Units", selection: $ws.units) {
                Text("chips").tag(Units.chips); Text("% pot").tag(Units.pot); Text("bb").tag(Units.bb)
            }
            .pickerStyle(.segmented)
            Toggle("Folded hands", isOn: $ws.showFoldedHands)
            Spacer()
        }
        .padding(8)
    }
}

struct SummaryAndDetail: View {
    let ws: Workspace
    let node: NodeSnapshot
    var body: some View {
        VStack(alignment: .leading, spacing: 6) {
            if node.header.kind == .decision {
                ActionSummary(items: ActionSummaryItem.items(node), pot: node.header.pot,
                              display: PreferencesStore.shared.current.display(units: ws.units, bigBlind: ws.spot?.game.bb ?? 2),
                              filter: Binding(get: { ws.actionFilter }, set: { ws.actionFilter = $0 }))
            }
            if ws.panels.comboDetail {
                ScrollView { DetailPane(ws: ws, node: node) }
            }
        }
        .padding(8)
    }
}

/// Reads the hover state, so only this pane redraws while hovering.
struct DetailPane: View {
    let ws: Workspace
    let node: NodeSnapshot
    var body: some View {
        let seat: Int = { if case .seat(let s) = ws.gridSelection { return s }; return node.header.actor ?? 0 }()
        let k = ws.grid.detailClass
        ComboDetail(detail: k.map { HandMath.classDetail(node, seat: seat, handClass: $0) },
                    actions: seat == node.header.actor ? node.header.actions : [], pot: node.header.pot,
                    display: PreferencesStore.shared.current.display(units: ws.units, bigBlind: ws.spot?.game.bb ?? 2),
                    caption: "at \(PioNodeID.pio(node.header.path))", frozen: ws.grid.frozen)
    }
}

struct Dock: View {
    let ws: Workspace
    @State private var tab = "log"
    var body: some View {
        VStack(alignment: .leading) {
            Picker("Dock", selection: $tab) {
                Text("Log").tag("log")
                Text("Range Explorer (v0.2)").tag("explorer")
                Text("Runouts (v0.2)").tag("runouts")
            }
            .pickerStyle(.segmented).labelsHidden()
            if tab == "log" { LogView(lines: ws.progress.log) } else {
                Text("Arrives in v0.2.").foregroundStyle(.secondary).frame(maxWidth: .infinity, maxHeight: .infinity)
            }
        }
        .padding(8)
    }
}

struct CardPickerPopover: View {
    let ws: Workspace
    let path: NodePath
    @State private var chance: ChanceSnapshot?
    var body: some View {
        Group {
            if let chance {
                CardPicker(chance: chance, selected: ws.path.steps.count > path.steps.count ? NodePath(steps: Array(ws.path.steps.prefix(path.steps.count + 1))).dealtCards.last : nil) { card in
                    ws.cardPickerPath = nil
                    ws.go(to: path.appending(.deal([card])))
                }
            } else {
                ProgressView().frame(width: 200, height: 120)
            }
        }
        .padding()
        .task {
            chance = try? await ws.source?.chance(path)
        }
    }
}
