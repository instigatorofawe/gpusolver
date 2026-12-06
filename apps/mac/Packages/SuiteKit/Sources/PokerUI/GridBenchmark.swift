// GridBench (gui.md §3.10): time a full redraw of the StrategyGrid Canvas at 2x. Gate: median <= 5 ms.
// Renders the grid's cell layer (GridPainter, the same code the Canvas runs) through ImageRenderer, which
// also rasterizes, so the number is an upper bound of the on-screen Canvas cost.
import Foundation
import SwiftUI
import SuiteCore

public enum GridBenchmark {
    public struct Result: Sendable, CustomStringConvertible {
        public var samplesMs: [Double]
        public var median: Double { percentile(0.5) }
        public var p95: Double { percentile(0.95) }
        public var min: Double { samplesMs.min() ?? 0 }
        public func percentile(_ q: Double) -> Double {
            let s = samplesMs.sorted()
            guard !s.isEmpty else { return 0 }
            return s[Swift.min(s.count - 1, Int((Double(s.count - 1) * q).rounded()))]
        }
        public var description: String {
            String(format: "GridBench: %d redraws, median %.2f ms, p95 %.2f ms, min %.2f ms", samplesMs.count, median, p95, min)
        }
    }

    /// `coldTextCache` empties the shaped-text cache before every render (the cost of a first draw at a new
    /// size; a node change re-shapes only its new value strings).
    /// Renders `model` `iterations` times at `side` x `side` points and `scale`, after `warmup` untimed renders.
    public static func run(model: GridRenderModel, side: CGFloat = 572, scale: CGFloat = 2, iterations: Int = 40,
                           warmup: Int = 5, scheme: ColorScheme = .dark, coldTextCache: Bool = false) -> Result {
        let style = GridStyle.forScheme(scheme)
        var samples: [Double] = []
        for i in 0..<(warmup + iterations) {
            let renderer = ImageRenderer(content:
                GridCanvas(model: model, style: style).frame(width: side, height: side)
                    .environment(\.colorScheme, scheme))
            renderer.scale = scale
            if coldTextCache { TextLineCache.shared.removeAll() }
            let t0 = DispatchTime.now().uptimeNanoseconds
            let image = renderer.cgImage
            _ = image?.dataProvider?.data   // make sure the pixels exist before the clock stops
            let dt = Double(DispatchTime.now().uptimeNanoseconds - t0) / 1e6
            precondition(image != nil, "ImageRenderer produced no image")
            if i >= warmup { samples.append(dt) }
        }
        return Result(samplesMs: samples)
    }

    /// A busy synthetic model: every class in range, four actions with mixed bands, corner values and action
    /// lines (worst case for text drawing).
    public static func syntheticModel(mode: GridMode = .strategyEV) -> GridRenderModel {
        let palette = ActionPalette.classic
        let keys: [PaletteKey] = [.allIn, .betLE125, .betLE50, .check]
        let cells = (0..<HandClass.count).map { i -> GridCell in
            let k = HandClass(index: i)
            let a = Double((i * 37) % 100) / 100, b = Double((i * 53) % 100) / 100 * (1 - a)
            let c = (1 - a - b) / 2
            let fr = [a, b, c, 1 - a - b - c]
            let bands = fr.enumerated().map { GridBand(action: $0.offset, fraction: $0.element, color: palette.color(keys[$0.offset]), dimmed: false) }
            return GridCell(handClass: k, label: k.description, state: .normal, bands: bands, heat: nil, fill: 1,
                            corner: mode == .strategyEV ? String(format: "%.2f", Double(i) * 0.37) : nil,
                            actionLine: "A975 0.\(Int(a * 100)) B91 0.\(Int(b * 100)) X 0.\(Int(c * 100))", dimmed: false,
                            accessibilityText: k.description)
        }
        return GridRenderModel(mode: mode, cells: cells, heatScale: nil, seatTitle: "OOP (BB) to act", combos: 1000,
                               weightMode: .none)
    }
}
