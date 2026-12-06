// HeatLegend and Sparkline (gui.md §5.2): the value-map scale under a grid, and the exploitability trace
// in the calculation column and the toolbar.
import SwiftUI
import SuiteCore

public struct HeatLegend: View {
    let scale: HeatScale
    let label: (Double) -> String

    /// - Parameters:
    ///   - scale: the grid's heat scale (GridRenderModel.heatScale).
    ///   - label: formats a scale value (e.g. `NumberFormat.ev`), used for the ends and the centre.
    public init(scale: HeatScale, label: @escaping (Double) -> String) { self.scale = scale; self.label = label }

    public var body: some View {
        VStack(spacing: 2) {
            LinearGradient(stops: (0...8).map { i in
                let t = Double(i) / 8
                return Gradient.Stop(color: Color(scale.color(atPosition: t)), location: t)
            }, startPoint: .leading, endPoint: .trailing)
            .frame(height: 8)
            .clipShape(Capsule())
            HStack {
                Text(label(scale.lower))
                Spacer()
                if scale.kind == .diverging { Text(label(scale.centre)); Spacer() }
                Text(label(scale.upper))
            }
            .font(.caption2.monospacedDigit())
            .foregroundStyle(.secondary)
        }
        .accessibilityElement(children: .ignore)
        .accessibilityLabel("Scale from \(label(scale.lower)) to \(label(scale.upper))")
    }
}

/// Pure geometry of a sparkline (unit-tested).
nonisolated public enum SparklineGeometry {
    /// Points in a unit square (y up = 1) for the series; log y for positive data when `logScale`.
    public static func points(xs: [Double], ys: [Double], logScale: Bool) -> [CGPoint] {
        let n = min(xs.count, ys.count)
        guard n > 0 else { return [] }
        let useLog = logScale && ys.prefix(n).allSatisfy { $0 > 0 }
        let ty = ys.prefix(n).map { useLog ? log10($0) : $0 }
        let x0 = xs.prefix(n).min()!, x1 = xs.prefix(n).max()!
        let y0 = ty.min()!, y1 = ty.max()!
        return (0..<n).map { i in
            CGPoint(x: x1 > x0 ? (xs[i] - x0) / (x1 - x0) : 0.5,
                    y: y1 > y0 ? (ty[i] - y0) / (y1 - y0) : 0.5)
        }
    }
}

public struct Sparkline: View {
    let xs: [Double]
    let ys: [Double]
    let target: Double?
    let logScale: Bool
    let tint: Color

    /// - Parameters:
    ///   - values: the series (e.g. Progress.traceValue, exploitability % pot).
    ///   - xs: x positions (e.g. Progress.traceIteration); nil = evenly spaced.
    ///   - target: a horizontal reference line (the accuracy target), drawn when inside the range.
    ///   - logScale: log y axis (exploitability spans decades).
    public init(values: [Double], xs: [Double]? = nil, target: Double? = nil, logScale: Bool = true, tint: Color = .accentColor) {
        self.ys = values
        self.xs = xs ?? values.indices.map(Double.init)
        self.target = target; self.logScale = logScale; self.tint = tint
    }

    public var body: some View {
        Canvas { ctx, size in
            let n = min(xs.count, ys.count)
            let pts = SparklineGeometry.points(xs: Array(xs.prefix(n)) + (target != nil ? [xs.prefix(n).last ?? 0] : []),
                                               ys: Array(ys.prefix(n)) + (target.map { [$0] } ?? []),
                                               logScale: logScale)
            guard pts.count >= 2 || (pts.count >= 1 && target == nil) else { return }
            let series = target == nil ? pts : Array(pts.dropLast())
            func map(_ p: CGPoint) -> CGPoint { CGPoint(x: p.x * size.width, y: (1 - p.y) * (size.height - 2) + 1) }
            if let t = pts.last, target != nil {
                var line = Path()
                line.move(to: CGPoint(x: 0, y: map(t).y)); line.addLine(to: CGPoint(x: size.width, y: map(t).y))
                ctx.stroke(line, with: .color(.secondary.opacity(0.6)), style: StrokeStyle(lineWidth: 1, dash: [3, 3]))
            }
            var path = Path()
            for (i, p) in series.enumerated() { i == 0 ? path.move(to: map(p)) : path.addLine(to: map(p)) }
            ctx.stroke(path, with: .color(tint), style: StrokeStyle(lineWidth: 1.5, lineJoin: .round))
            if let last = series.last {
                let q = map(last)
                ctx.fill(Path(ellipseIn: CGRect(x: q.x - 2.5, y: q.y - 2.5, width: 5, height: 5)), with: .color(tint))
            }
        }
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(ys.last.map { "Trend, latest \(String(format: "%.3g", $0))" } ?? "No data")
    }
}
