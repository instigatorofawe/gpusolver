// The Spot window (gui.md §2.2, §2.5): two tabs as a toolbar segmented control (⌘1 / ⌘2), Go / Stop and a
// progress readout in the toolbar, a status bar, per-window state restoration (@SceneStorage), the close
// guard for unsaved solves, and the Workspace published to the menu bar.
import SwiftUI
import PokerUI
import SuiteCore

/// Edit mode: an `.ispot` document.
struct SpotWindow: View {
    @ObservedObject var file: SpotFile
    @State private var ws: Workspace
    @State private var closeGuard = CloseGuardCoordinator()
    @Environment(\.undoManager) private var undoManager

    init(file: SpotFile, engine: any EngineProvider) {
        self.file = file
        _ws = State(initialValue: Workspace(engine: engine, file: file))
    }

    var body: some View {
        SpotWindowContent(ws: ws)
            .navigationTitle(file.document.name ?? "Spot")
            .background(WindowCloseGuard(closeGuard))
            .onAppear {
                ws.file = file
                ws.undoManager = undoManager
                closeGuard.needsConfirmation = { [ws] in ws.closeNeedsConfirmation }
                closeGuard.isRunning = { [ws] in ws.isSolving }
                closeGuard.save = { [ws] in await ws.stopAndSaveInteractively() }
                closeGuard.documentName = { [file] in file.document.name ?? "this spot" }
            }
            .onChange(of: undoManager) { _, u in ws.undoManager = u }
    }
}

/// Browse mode: an `.isol` opened in place (D24); the Tree tab is read-only.
struct SolutionWindow: View {
    let url: URL?
    let filename: String
    @State private var ws: Workspace

    init(url: URL?, filename: String, engine: any EngineProvider) {
        self.url = url
        self.filename = filename
        _ws = State(initialValue: Workspace(engine: engine, solutionURL: url))
    }

    var body: some View {
        SpotWindowContent(ws: ws)
            .navigationTitle(filename)
            .task { await ws.openSolution() }
    }
}

struct SpotWindowContent: View {
    @Bindable var ws: Workspace
    @SceneStorage("spot.tab") private var savedTab = ""
    @SceneStorage("spot.viewMode") private var savedMode = ""
    @SceneStorage("spot.path") private var savedPath = ""

    var body: some View {
        VStack(spacing: 0) {
            Group {
                switch ws.tab {
                case .tree: TreeTabScaffold(ws: ws)
                case .browser: BrowserTabScaffold(ws: ws)
                }
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            Divider()
            StatusBar(ws: ws)
        }
        .toolbar { SpotToolbar(ws: ws) }
        .focusedSceneValue(\.workspace, ws)
        .onAppear(perform: restore)
        .onChange(of: ws.tab) { _, t in savedTab = t.rawValue }
        .onChange(of: ws.viewMode) { _, m in savedMode = m.rawValue }
        .onChange(of: ws.path) { _, p in savedPath = p.string }
        .onDisappear { ws.shutdown() }
        .frame(minWidth: 960, minHeight: 640)
    }

    /// Per-window restoration (gui.md §2.12): tab, view mode, node path.
    func restore() {
        if let t = Workspace.Tab(rawValue: savedTab), !ws.isBrowseMode { ws.tab = t }
        if let m = ViewMode(rawValue: savedMode) { ws.viewMode = m }
        if let p = NodePath(savedPath), !p.isRoot { ws.go(to: p, record: true) }
    }
}

struct SpotToolbar: ToolbarContent {
    @Bindable var ws: Workspace
    var body: some ToolbarContent {
        ToolbarItem(placement: .principal) {
            Picker("Tab", selection: $ws.tab) {
                Text("Tree building & calculation").tag(Workspace.Tab.tree)
                Text("Browser").tag(Workspace.Tab.browser)
            }
            .pickerStyle(.segmented)
            .labelsHidden()
            .help("⌘1 / ⌘2")
        }
        ToolbarItemGroup(placement: .primaryAction) {
            Button { ws.perform(.go) } label: { Label("Go", systemImage: "play.fill") }
                .disabled(!ws.can(.go)).help("Go (⌘R)")
            Button { ws.perform(.stop) } label: { Label("Stop", systemImage: "stop.fill") }
                .disabled(!ws.can(.stop)).help("Stop (⌘.)")
            ProgressReadout(progress: ws.progress)
        }
    }
}

/// "it 412 · 0.27%" plus a sparkline; reads only the ProgressModel.
struct ProgressReadout: View {
    let progress: ProgressModel
    var body: some View {
        let p = progress.snapshot
        let f = NumberFormat()
        HStack(spacing: 6) {
            Text(p.state == .empty ? "–" : "it \(f.iteration(p.iteration))").monospacedDigit()
            if let x = progress.exploitability { Text(f.exploitabilityPercent(x)).monospacedDigit() }
            Sparkline(values: p.traceValue.map(Double.init), xs: p.traceIteration.map(Double.init))
                .frame(width: 70, height: 18)
        }
        .font(.callout)
        .foregroundStyle(.secondary)
        .accessibilityElement(children: .combine)
    }
}

struct StatusBar: View {
    let ws: Workspace
    @AppStorage(Pref.nodeIDForm) private var form = PioNodeID.Form.pio.rawValue
    var body: some View {
        HStack(spacing: 10) {
            Text(ws.progress.state.rawValue.capitalized).foregroundStyle(.secondary)
            if ws.navigating { ProgressView().controlSize(.small) }
            if let m = ws.statusMessage { Text(m).lineLimit(1) }
            Spacer()
            if ws.source != nil {
                let id = PioNodeID.display(ws.path, form: PioNodeID.Form(rawValue: form) ?? .pio)
                Text("Node").foregroundStyle(.secondary)
                Text(id).monospaced().textSelection(.enabled)
                Button {
                    NSPasteboard.general.clearContents()
                    NSPasteboard.general.setString(id, forType: .string)
                } label: { Image(systemName: "doc.on.doc") }
                .buttonStyle(.borderless).help("Copy node id")
            }
        }
        .font(.callout)
        .padding(.horizontal, 10).padding(.vertical, 4)
    }
}
