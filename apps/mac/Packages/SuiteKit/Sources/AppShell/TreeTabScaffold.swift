// Tab 1 scaffold (U1): a read-only summary of the spot and the calculation column (Build / Go / Stop, stats,
// sparkline, log). U3 replaces it with SpotSetupFeature's editor (gui.md §2.3); browse mode keeps a
// read-only view with "Edit Spot as New…".
import SwiftUI
import PokerUI
import SuiteCore

struct TreeTabScaffold: View {
    let ws: Workspace
    @Environment(\.newDocument) private var newDocument

    var body: some View {
        HStack(alignment: .top, spacing: 0) {
            ScrollView { SpotSummary(ws: ws).padding() }
                .frame(minWidth: 420, maxWidth: .infinity)
            Divider()
            CalculationColumn(ws: ws)
                .frame(width: 360)
        }
    }
}

struct SpotSummary: View {
    let ws: Workspace
    @Environment(\.newDocument) private var newDocument

    var spec: SpotSpec? {
        if let s = ws.spot { return s }
        guard let json = ws.source?.info.spotJSON else { return nil }
        return try? JSONDecoder().decode(SpotSpec.self, from: Data(json.utf8))
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            if ws.isBrowseMode {
                HStack {
                    Label("Browse mode: this solution is read-only.", systemImage: "lock")
                    Spacer()
                    Button("Edit Spot as New…") {
                        if let d = ws.spotDocumentForNew() { newDocument { SpotFile(document: d) } }
                    }
                    .disabled(!ws.can(.editSpotAsNew))
                }
                .padding(8).background(RoundedRectangle(cornerRadius: 6).fill(Color.secondary.opacity(0.12)))
            }
            if let s = spec {
                let f = NumberFormat()
                Text(ws.file?.document.name ?? "Spot").font(.title2.bold())
                BoardSlots(cards: Card.parseList(s.start.board) ?? [], size: .large)
                Grid(alignment: .leading, horizontalSpacing: 16, verticalSpacing: 6) {
                    GridRow { Text("Pot").foregroundStyle(.secondary); Text(f.amount(s.start.pot)) }
                    ForEach(s.players, id: \.id) { p in
                        GridRow { Text("\(p.role ?? "") \(p.id) stack").foregroundStyle(.secondary); Text(f.amount(p.stack)) }
                    }
                    GridRow { Text("Big blind").foregroundStyle(.secondary); Text(f.amount(s.game.bb)) }
                }
                ForEach(s.players, id: \.id) { p in
                    VStack(alignment: .leading, spacing: 4) {
                        Text("\(p.role ?? "") (\(p.id)) range").font(.headline)
                        Text(s.ranges[p.id] ?? "").font(.callout.monospaced()).textSelection(.enabled)
                            .lineLimit(6).foregroundStyle(.secondary)
                    }
                }
                if case .sizes(let t) = s.tree {
                    VStack(alignment: .leading, spacing: 4) {
                        Text("Bet sizes").font(.headline)
                        ForEach([("Flop", t.sizes.flop), ("Turn", t.sizes.turn), ("River", t.sizes.river)], id: \.0) { street, list in
                            ForEach(list ?? [], id: \.seat) { e in
                                Text("\(street) \(e.seat): bet \(e.bet ?? "–"), raise \(e.raise ?? "–")")
                                    .font(.callout.monospaced()).foregroundStyle(.secondary)
                            }
                        }
                    }
                }
                Text("The spot editor (ranges, board, sizes, options) arrives with U3.")
                    .font(.caption).foregroundStyle(.tertiary)
            } else {
                ProgressView("Opening…")
            }
        }
        .frame(maxWidth: .infinity, alignment: .leading)
    }
}

struct CalculationColumn: View {
    let ws: Workspace
    var body: some View {
        let p = ws.progress.snapshot
        let f = NumberFormat()
        VStack(alignment: .leading, spacing: 10) {
            Text("Calculation").font(.headline)
            HStack {
                Button("Build Tree") { ws.perform(.buildTree) }.disabled(!ws.can(.buildTree))
                Button("Go") { ws.perform(.go) }.disabled(!ws.can(.go)).keyboardShortcut(.defaultAction)
                Button("Stop") { ws.perform(.stop) }.disabled(!ws.can(.stop))
            }
            Grid(alignment: .leading, horizontalSpacing: 12, verticalSpacing: 4) {
                GridRow { Text("State").foregroundStyle(.secondary); Text(p.state.rawValue) }
                GridRow { Text("Iteration").foregroundStyle(.secondary); Text(f.iteration(p.iteration)).monospacedDigit() }
                if let x = ws.progress.exploitability {
                    GridRow { Text("Exploitability").foregroundStyle(.secondary)
                        Text("\(f.exploitabilityPercent(x)) (\(f.exploitabilityChips(p.metric("exploitability_chips")?.value ?? 0)) chips)").monospacedDigit() }
                }
                GridRow { Text("Elapsed").foregroundStyle(.secondary); Text(f.duration(p.elapsedSeconds)) }
                if p.etaSeconds != nil { GridRow { Text("ETA").foregroundStyle(.secondary); Text(f.eta(p.etaSeconds)) } }
                if p.memoryBytes > 0 { GridRow { Text("Memory").foregroundStyle(.secondary); Text(f.bytes(p.memoryBytes)) } }
                if !p.backend.isEmpty { GridRow { Text("Backend").foregroundStyle(.secondary); Text("\(p.backend), \(p.threads) threads") } }
            }
            .font(.callout)
            Sparkline(values: p.traceValue.map(Double.init), xs: p.traceIteration.map(Double.init),
                      target: ws.targets.targetMetric)
                .frame(height: 60)
                .padding(6)
                .background(RoundedRectangle(cornerRadius: 6).fill(Color.secondary.opacity(0.08)))
            Text("Log").font(.headline)
            LogView(lines: ws.progress.log)
        }
        .padding()
    }
}

struct LogView: View {
    let lines: [String]
    var body: some View {
        ScrollViewReader { proxy in
            ScrollView {
                LazyVStack(alignment: .leading, spacing: 1) {
                    ForEach(Array(lines.enumerated()), id: \.offset) { i, l in
                        Text(l).font(.caption.monospaced()).textSelection(.enabled).id(i)
                    }
                }
                .frame(maxWidth: .infinity, alignment: .leading)
            }
            .onChange(of: lines.count) { _, n in if n > 0 { proxy.scrollTo(n - 1, anchor: .bottom) } }
        }
    }
}
