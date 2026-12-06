// RangeGrid (gui.md §2.4, §5.2): 1326 weights shown and painted as a 13x13 grid. One Canvas; a drag paints
// every class it crosses with the brush weight. Each class shows the mean weight of its live combos as a
// bottom-aligned fill (height = weight), so partial weights read at a glance.
import SwiftUI
import SuiteCore

/// The painting brush (range editor toolbar): the weight a stroke writes.
nonisolated public struct RangeBrush: Hashable, Sendable {
    public var weight: Float
    public init(weight: Float = 1) { self.weight = min(max(weight, 0), 1) }
    public static let full = RangeBrush(weight: 1)
    public static let erase = RangeBrush(weight: 0)
}

/// Pure range-painting helpers (unit-tested; the view only routes gestures here).
nonisolated public enum RangePaint {
    /// Mean weight of each class over its live combos (169 values; 0 for fully blocked classes).
    public static func classWeights(_ w: [Float], board: [Card]) -> [Double] {
        let m = HandMath.cardMask(board)
        return (0..<HandClass.count).map { k in
            var sum = 0.0, n = 0
            for c in HandClass.combos[k] where !Combo(index: c).blocked(by: m) { sum += Double(w[c]); n += 1 }
            return n > 0 ? sum / Double(n) : 0
        }
    }
    /// Sets every live, unlocked combo of `k` to `weight`; returns whether anything changed.
    @discardableResult
    public static func paint(_ w: inout [Float], _ k: HandClass, weight: Float, board: [Card], locked: HandMask = HandMask()) -> Bool {
        let m = HandMath.cardMask(board)
        var changed = false
        for c in HandClass.combos[k.index] where !Combo(index: c).blocked(by: m) && !locked.contains(c) {
            if w[c] != weight { w[c] = weight; changed = true }
        }
        return changed
    }
    /// Weighted combos in the range (board-blocked combos excluded).
    public static func comboCount(_ w: [Float], board: [Card]) -> Double {
        let m = HandMath.cardMask(board)
        var s = 0.0
        for c in 0..<Combo.count where !Combo(index: c).blocked(by: m) { s += Double(w[c]) }
        return s
    }
}

public struct RangeGrid: View {
    @Binding var weights: [Float]
    let board: [Card]
    let brush: RangeBrush
    let locked: HandMask
    let isEditable: Bool
    let tint: RGB
    let onStrokeEnded: (([Float], [Float]) -> Void)?

    @State private var strokeStart: [Float]?
    @State private var lastPainted: HandClass?
    @State private var hovered: HandClass?
    @Environment(\.colorScheme) private var scheme

    /// - Parameters:
    ///   - weights: 1326 weights in engine combo order; painting writes through the binding.
    ///   - board: dealt cards; blocked combos are not painted and blocked classes are hatched.
    ///   - brush: weight written by a stroke (a click on a class already at the brush weight clears it).
    ///   - locked: combos a stroke must not change (v0.2 suit-level locks).
    ///   - isEditable: false = read-only preview (setup previews, Range view).
    ///   - tint: fill colour of the weight bars.
    ///   - onStrokeEnded: (before, after) once per stroke, for undo registration.
    public init(weights: Binding<[Float]>, board: [Card] = [], brush: RangeBrush = .full, locked: HandMask = HandMask(),
                isEditable: Bool = true, tint: RGB = RGB(hex: "#E5A33B")!,
                onStrokeEnded: (([Float], [Float]) -> Void)? = nil) {
        precondition(weights.wrappedValue.count == Combo.count, "RangeGrid needs 1326 weights")
        self._weights = weights; self.board = board; self.brush = brush; self.locked = locked
        self.isEditable = isEditable; self.tint = tint; self.onStrokeEnded = onStrokeEnded
    }

    public var body: some View {
        GeometryReader { proxy in
            let geo = GridGeometry(size: proxy.size)
            let classWeights = RangePaint.classWeights(weights, board: board)
            let style = GridStyle.forScheme(scheme)
            let blocked = HandMath.liveMask(board: board)
            Canvas { ctx, size in
                paint(&ctx, geo: GridGeometry(size: size), weights: classWeights, style: style, live: blocked)
                if let h = hovered {
                    ctx.stroke(Path(geo.rect(h).insetBy(dx: 1, dy: 1)), with: .color(.white), lineWidth: 2)
                }
            }
            .contentShape(Rectangle())
            .onContinuousHover { phase in
                if case .active(let p) = phase { hovered = geo.hit(p) } else { hovered = nil }
            }
            .gesture(DragGesture(minimumDistance: 0).onChanged { v in
                stroke(at: v.location, geo: geo, start: v.startLocation)
            }.onEnded { _ in endStroke() }, isEnabled: isEditable)
            .accessibilityElement(children: .contain)
            .accessibilityLabel("Range grid, \(NumberFormat().combos(RangePaint.comboCount(weights, board: board))) combos")
            .accessibilityChildren {
                ForEach(0..<HandClass.count, id: \.self) { i in
                    let r = geo.rect(HandClass(index: i))
                    Rectangle().frame(width: r.width, height: r.height).position(x: r.midX, y: r.midY)
                        .accessibilityLabel("\(HandClass(index: i)): weight \(NumberFormat().percent(classWeights[i]))")
                }
            }
        }
        .aspectRatio(1, contentMode: .fit)
    }

    func stroke(at p: CGPoint, geo: GridGeometry, start: CGPoint) {
        guard let k = geo.hit(p) else { return }
        if strokeStart == nil {
            strokeStart = weights
            lastPainted = nil
        }
        guard k != lastPainted else { return }
        lastPainted = k
        var w = weights
        // A click (no drag yet) on a class already at the brush weight toggles it off.
        let isFirst = geo.hit(start) == k && p == start
        let current = RangePaint.classWeights(w, board: board)[k.index]
        let target: Float = isFirst && abs(current - Double(brush.weight)) < 1e-6 && brush.weight > 0 ? 0 : brush.weight
        if RangePaint.paint(&w, k, weight: target, board: board, locked: locked) { weights = w }
    }

    func endStroke() {
        if let before = strokeStart, before != weights { onStrokeEnded?(before, weights) }
        strokeStart = nil
        lastPainted = nil
    }

    func paint(_ ctx: inout GraphicsContext, geo: GridGeometry, weights: [Double], style: GridStyle, live: HandMask) {
        ctx.fill(Path(CGRect(origin: .zero, size: geo.size)), with: .color(Color(style.gridLine)))
        let font = Font.system(size: geo.labelSize, weight: .semibold)
        for i in 0..<HandClass.count {
            let k = HandClass(index: i)
            let r = geo.rect(k)
            let anyLive = HandClass.combos[i].contains { live.contains($0) }
            ctx.fill(Path(r), with: .color(Color(anyLive ? style.notInRange : style.background)))
            if !anyLive {
                ctx.drawLayer { l in
                    l.clip(to: Path(r))
                    var hatch = Path()
                    var x = r.minX - r.height
                    while x < r.maxX {
                        hatch.move(to: CGPoint(x: x, y: r.maxY)); hatch.addLine(to: CGPoint(x: x + r.height, y: r.minY)); x += 5
                    }
                    l.stroke(hatch, with: .color(Color(style.hatch)), lineWidth: 1)
                }
            }
            let w = weights[i]
            if w > 0 {
                let h = r.height * w
                ctx.fill(Path(CGRect(x: r.minX, y: r.maxY - h, width: r.width, height: h)), with: .color(Color(tint)))
            }
            let under = w >= 0.8 ? tint : style.notInRange
            ctx.draw(Text(k.description).font(font).foregroundStyle(Color(under.legibleText)),
                     at: CGPoint(x: r.minX + 3, y: r.minY + 2), anchor: .topLeading)
            if w > 0 && w < 1 && r.width >= 36 {
                ctx.draw(Text(String(format: "%.2f", w)).font(.system(size: geo.labelSize * 0.75).monospacedDigit())
                    .foregroundStyle(Color(tint.legibleText)), at: CGPoint(x: r.maxX - 3, y: r.maxY - 2), anchor: .bottomTrailing)
            }
        }
    }
}
