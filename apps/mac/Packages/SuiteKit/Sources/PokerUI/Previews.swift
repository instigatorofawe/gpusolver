// Previews of every PokerUI component on the C7 fixtures (MockSolution data), light and dark.
#if DEBUG
import SwiftUI
import SuiteCore
import SuiteCoreTesting

enum PreviewData {
    static let root = try! Fixtures.nav("nav_root.json")
    static let facing = try! Fixtures.nav("nav_X_B18.json")
    static let turn = try! Fixtures.nav("nav_X_B18_C_D8d.json")
    static let chance = try! Fixtures.chance("chance_X_B18_C.json")
    static let line = try! Fixtures.line("line_X_B18_C_D8d_X.json")
    static let running = try! Fixtures.progress("progress_running.json")
    static func grid(_ nav: NavSnapshot, _ mode: GridMode, weight: CellWeightMode = .none) -> GridRenderModel {
        GridRenderModel.make(node: nav.node, seat: nav.node.header.actor ?? 0, mode: mode,
                             options: GridOptions(weightMode: weight))
    }
}

#Preview("StrategyGrid · Strategy") {
    StrategyGrid(model: PreviewData.grid(PreviewData.root, .strategy), interaction: GridInteraction())
        .frame(width: 600, height: 600).padding()
}
#Preview("StrategyGrid · Strategy+EV, fill height, dark") {
    StrategyGrid(model: PreviewData.grid(PreviewData.facing, .strategyEV, weight: .fillHeight), interaction: GridInteraction())
        .frame(width: 600, height: 600).padding().preferredColorScheme(.dark)
}
#Preview("StrategyGrid · EV + legend") {
    let m = PreviewData.grid(PreviewData.turn, .ev)
    VStack {
        StrategyGrid(model: m, interaction: GridInteraction())
        if let s = m.heatScale { HeatLegend(scale: s) { NumberFormat().ev($0) } }
    }
    .frame(width: 520, height: 560).padding()
}
#Preview("StrategyGrid · Equity / Range") {
    HStack {
        StrategyGrid(model: PreviewData.grid(PreviewData.root, .equity), interaction: GridInteraction())
        StrategyGrid(model: GridRenderModel.make(node: PreviewData.root.node, seat: 1, mode: .range), interaction: GridInteraction())
    }
    .frame(width: 900, height: 450).padding()
}
#Preview("RangeGrid · painting") {
    @Previewable @State var w = Array(PreviewData.root.node.reach.row(0))
    RangeGrid(weights: $w, board: PreviewData.root.node.header.board, brush: RangeBrush(weight: 0.5))
        .frame(width: 520, height: 520).padding()
}
#Preview("CardPicker · turn") {
    CardPicker(chance: PreviewData.chance, selected: Card("8d")) { _ in }.padding()
}
#Preview("BoardSlots") {
    VStack(alignment: .leading) {
        BoardSlots(cards: PreviewData.turn.node.header.board, highlighted: 4) { _ in }
        BoardSlots(cards: [Card("Qs")!, Card("Jh")!, Card("2h")!], fourColor: true, size: .large)
    }
    .padding()
}
#Preview("LineView") {
    LineView(line: PreviewData.line, seats: PreviewData.root.node.seats, resolvedPath: "X/B18/C/D8c/X") { _, _ in }
        .frame(width: 900, height: 140)
}
#Preview("ActionSummary") {
    @Previewable @State var filter: Set<Int> = []
    ActionSummary(items: ActionSummaryItem.items(PreviewData.turn.node), pot: PreviewData.turn.node.header.pot, filter: $filter)
        .padding().frame(width: 700)
}
#Preview("ComboDetail · AKs") {
    let n = PreviewData.root.node
    ComboDetail(detail: HandMath.classDetail(n, seat: 0, handClass: HandClass(index: 1)), actions: n.header.actions,
                pot: n.header.pot, caption: "at r:0 · OOP to act")
        .frame(width: 760, height: 360)
}
#Preview("Sparkline") {
    let p = PreviewData.running
    Sparkline(values: p.traceValue.map(Double.init), xs: p.traceIteration.map(Double.init), target: 0.3)
        .frame(width: 240, height: 48).padding()
}
#endif
