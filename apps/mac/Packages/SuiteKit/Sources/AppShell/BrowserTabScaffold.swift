// Tab 2 scaffold (U1): Pio's large browser layout (gui.md §2.5) assembled from PokerUI components inside
// the three autosaving SplitContainers: line view on top; grid, node panel and view buttons in the centre;
// action summary, combo detail and the dock below. U4a / U4b replace the content with BrowserFeature
// (BrowserModel, node field, vertical browsing, view column, context menus); the splits stay.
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
        Preferences.current().display(units: ws.units, bigBlind: ws.spot?.game.bb ?? 2)
    }
}

struct IdentifiedPath: Identifiable { let path: NodePath; var id: String { path.string } }

/// Bare keys of the browser (gui.md §2.5): 1–9 take an action, ⌫ goes up, Esc clears, Space cycles units.
struct BrowserKeys: View {
    let ws: Workspace
    @AppStorage(Pref.numberKeys) private var numberKeys = true
    var body: some View {
        Color.clear
            .focusable()
            .focusEffectDisabled()
            .onKeyPress(phases: .down) { press in
                guard !ws.textInputActive, press.modifiers.isEmpty else { return .ignored }
                switch press.key {
                case .delete: ws.perform(.upOneNode); return .handled
                case .escape: ws.perform(.clearSelection); return .handled
                case .space: ws.perform(.cycleUnits); return .handled
                default:
                    if numberKeys, let d = Int(press.characters), (1...9).contains(d) {
                        ws.take(actionIndex: d - 1)
                        return .handled
                    }
                    return .ignored
                }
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
        let prefs = Preferences.current()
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
        let display = Preferences.current().display(units: ws.units, bigBlind: ws.spot?.game.bb ?? 2)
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
                              display: Preferences.current().display(units: ws.units, bigBlind: ws.spot?.game.bb ?? 2),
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
                    display: Preferences.current().display(units: ws.units, bigBlind: ws.spot?.game.bb ?? 2),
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
