// StrategyGrid (gui.md §2.6, §5.2; C6 §5): the 13x13 class grid drawn in one Canvas with manual hit
// testing. The Canvas reads only the GridRenderModel; hover, pin, selection and focus live in
// GridInteraction, a tiny observable read by a separate overlay, so hovering never redraws the cells.
import AppKit
import CoreText
import SwiftUI
import SuiteCore

/// Hover / pin / selection state of one grid (gui.md §3.5 HoverModel).
@Observable
public final class GridInteraction {
    /// The class under the pointer (nil when outside).
    public var hovered: HandClass?
    /// Clicked class; the detail panels show it while nothing is hovered.
    public var pinned: HandClass?
    /// ⇧/⌘-click multi-selection (copy, export, later locking).
    public var selection: Set<HandClass> = []
    /// Keyboard focus cell (arrow keys).
    public var focused: HandClass?
    /// ⌥ held: hover changes are ignored so the detail stays put.
    public var frozen = false

    public init(hovered: HandClass? = nil, pinned: HandClass? = nil) {
        self.hovered = hovered; self.pinned = pinned
    }

    /// The class the detail panels should show: hover, then keyboard focus, then the pin.
    public var detailClass: HandClass? { hovered ?? focused ?? pinned }

    /// Esc: unpin, then clear the selection (gui.md §2.12). Returns false when there was nothing to clear.
    @discardableResult public func clear() -> Bool {
        if pinned != nil || focused != nil { pinned = nil; focused = nil; return true }
        if !selection.isEmpty { selection = []; return true }
        return false
    }
}

/// Geometry shared by the Canvas, the overlay and hit testing.
nonisolated public struct GridGeometry: Sendable, Equatable {
    public var size: CGSize
    public var spacing: CGFloat
    public init(size: CGSize, spacing: CGFloat = 1) { self.size = size; self.spacing = spacing }
    public var cell: CGSize { CGSize(width: size.width / 13, height: size.height / 13) }
    public func rect(_ k: HandClass) -> CGRect {
        let c = cell
        return CGRect(x: CGFloat(k.column) * c.width, y: CGFloat(k.row) * c.height, width: c.width, height: c.height)
            .insetBy(dx: spacing / 2, dy: spacing / 2)
    }
    /// The class under `p`, nil outside the grid.
    public func hit(_ p: CGPoint) -> HandClass? {
        guard p.x >= 0, p.y >= 0, p.x < size.width, p.y < size.height, size.width > 0, size.height > 0 else { return nil }
        let col = min(12, Int(p.x / cell.width)), row = min(12, Int(p.y / cell.height))
        return HandClass(row: row, column: col)
    }
    /// Label font size: 11 pt at a 44 pt cell (100% zoom), scaled with the cell, 7...18 pt.
    public var labelSize: CGFloat { min(18, max(7, min(cell.width, cell.height) * 0.25)) }
}

public struct StrategyGrid: View {
    let model: GridRenderModel
    let interaction: GridInteraction
    let onActivate: ((HandClass) -> Void)?
    @Environment(\.colorScheme) private var scheme
    @FocusState private var focused: Bool

    /// - Parameters:
    ///   - model: cells to draw (GridRenderModel.make); recompute it only when the node, view or filter changes.
    ///   - interaction: hover / pin / selection / focus state, shared with the detail panels.
    ///   - onActivate: double-click or Return on a cell (e.g. open the combo detail).
    public init(model: GridRenderModel, interaction: GridInteraction, onActivate: ((HandClass) -> Void)? = nil) {
        self.model = model; self.interaction = interaction; self.onActivate = onActivate
    }

    public var body: some View {
        GeometryReader { proxy in
            let geo = GridGeometry(size: proxy.size)
            ZStack(alignment: .topLeading) {
                GridCanvas(model: model, style: .forScheme(scheme)).equatable()
                GridOverlay(interaction: interaction, geometry: geo)
                    .allowsHitTesting(false)
            }
            .contentShape(Rectangle())
            .onContinuousHover(coordinateSpace: .local) { phase in
                guard !interaction.frozen else { return }
                switch phase {
                case .active(let p):
                    let k = geo.hit(p)
                    if interaction.hovered != k { interaction.hovered = k }
                case .ended:
                    if interaction.hovered != nil { interaction.hovered = nil }
                }
            }
            .gesture(SpatialTapGesture(count: 2).onEnded { v in
                if let k = geo.hit(v.location) { onActivate?(k) }
            }.exclusively(before: SpatialTapGesture().onEnded { v in
                guard let k = geo.hit(v.location) else { return }
                click(k, flags: NSEvent.modifierFlags)
            }))
            .accessibilityElement(children: .contain)
            .accessibilityLabel("Hand grid, \(model.seatTitle)")
            .accessibilityChildren { accessibilityCells(geo) }
        }
        .aspectRatio(1, contentMode: .fit)
        .focusable()
        .focused($focused)
        .focusEffectDisabled()
        .onKeyPress(keys: [.upArrow, .downArrow, .leftArrow, .rightArrow]) { press in
            move(press.key)
            return .handled
        }
        .onKeyPress(.return) {
            if let k = interaction.focused { interaction.pinned = k; onActivate?(k) }
            return .handled
        }
        .onModifierKeysChanged(mask: .option) { _, new in
            interaction.frozen = new.contains(.option)
        }
    }

    /// Click pins; ⇧/⌘-click toggles membership of the multi-selection.
    func click(_ k: HandClass, flags: NSEvent.ModifierFlags) {
        if flags.contains(.command) || flags.contains(.shift) {
            if interaction.selection.contains(k) { interaction.selection.remove(k) } else { interaction.selection.insert(k) }
        } else {
            interaction.pinned = interaction.pinned == k ? nil : k
            interaction.selection = []
        }
        focused = true
    }

    func move(_ key: KeyEquivalent) {
        let k = interaction.focused ?? interaction.pinned ?? HandClass(index: 0)
        var r = k.row, c = k.column
        switch key {
        case .upArrow: r = max(0, r - 1)
        case .downArrow: r = min(12, r + 1)
        case .leftArrow: c = max(0, c - 1)
        case .rightArrow: c = min(12, c + 1)
        default: break
        }
        interaction.focused = HandClass(row: r, column: c)
    }

    @ViewBuilder func accessibilityCells(_ geo: GridGeometry) -> some View {
        ForEach(model.cells) { cell in
            let r = geo.rect(cell.handClass)
            Rectangle()
                .frame(width: r.width, height: r.height)
                .position(x: r.midX, y: r.midY)
                .accessibilityLabel(cell.accessibilityText)
                .accessibilityAddTraits(.isButton)
                .accessibilityAction { interaction.pinned = cell.handClass }
        }
    }
}

/// The cells. Equatable on the model, so SwiftUI skips it when only interaction state changes.
struct GridCanvas: View, Equatable {
    let model: GridRenderModel
    let style: GridStyle

    var body: some View {
        Canvas(rendersAsynchronously: false) { ctx, size in
            GridPainter.paint(model, style: style, in: &ctx, size: size)
        }
        .accessibilityHidden(true)
    }
}

/// Drawing of the cells, also used by GridBench and image export.
public enum GridPainter {
    public static func paint(_ model: GridRenderModel, style: GridStyle, in ctx: inout GraphicsContext, size: CGSize) {
        let geo = GridGeometry(size: size)
        ctx.fill(Path(CGRect(origin: .zero, size: size)), with: .color(Color(style.gridLine)))
        let labelSize = geo.labelSize
        let numberSize = max(6, geo.labelSize * 0.8)
        let wide = geo.cell.width >= 64
        var texts: [TextRun] = []
        texts.reserveCapacity(2 * model.cells.count)
        for cell in model.cells {
            let r = geo.rect(cell.handClass)
            var labelBackground = style.background
            var c = ctx
            let alpha: Double = cell.dimmed ? 0.25 : 1
            c.opacity = alpha
            switch cell.state {
            case .blocked:
                c.fill(Path(r), with: .color(Color(style.background)))
                var hatch = Path()
                let step: CGFloat = 5
                var x = r.minX - r.height
                while x < r.maxX {
                    hatch.move(to: CGPoint(x: x, y: r.maxY))
                    hatch.addLine(to: CGPoint(x: x + r.height, y: r.minY))
                    x += step
                }
                c.drawLayer { l in
                    l.clip(to: Path(r))
                    l.stroke(hatch, with: .color(Color(style.hatch)), lineWidth: 1)
                }
            case .notInRange:
                c.fill(Path(r), with: .color(Color(style.notInRange)))
                labelBackground = style.notInRange
            case .normal:
                c.fill(Path(r), with: .color(Color(style.background)))
                let h = r.height * min(max(cell.fill, 0), 1)
                let filled = CGRect(x: r.minX, y: r.maxY - h, width: r.width, height: h)
                if let heat = cell.heat {
                    c.fill(Path(filled), with: .color(Color(heat)))
                    if cell.fill >= 0.8 { labelBackground = heat }
                } else {
                    var x = filled.minX
                    for band in cell.bands where band.fraction > 0 {
                        let w = filled.width * band.fraction
                        var bc = c
                        if band.dimmed { bc.opacity *= 0.25 }
                        bc.fill(Path(CGRect(x: x, y: filled.minY, width: w + 0.25, height: filled.height)),
                                with: .color(Color(band.color)))
                        x += w
                    }
                    if cell.fill >= 0.8, let first = cell.bands.first(where: { $0.fraction > 0 }) {
                        labelBackground = first.color
                    }
                }
            }
            let ink = labelBackground.legibleText
            texts.append(TextRun(text: cell.label, size: labelSize, bold: true, color: ink,
                                 point: CGPoint(x: r.minX + 3, y: r.minY + 2), anchor: .topLeading, alpha: alpha))
            if let corner = cell.corner, r.width >= 36 {
                let cornerInk: RGB
                if let heat = cell.heat, cell.fill >= 0.5 { cornerInk = heat.legibleText }
                else if let last = cell.bands.last(where: { $0.fraction > 0 }), cell.fill >= 0.8 { cornerInk = last.color.legibleText }
                else { cornerInk = ink }
                texts.append(TextRun(text: corner, size: numberSize, bold: false, color: cornerInk,
                                     point: CGPoint(x: r.maxX - 3, y: r.maxY - 2), anchor: .bottomTrailing, alpha: alpha))
            } else if wide, let line = cell.actionLine, cell.corner == nil {
                texts.append(TextRun(text: line, size: numberSize, bold: false, color: ink,
                                     point: CGPoint(x: r.minX + 3, y: r.maxY - 2), anchor: .bottomLeading, alpha: alpha))
            }
        }
        TextLineCache.shared.draw(texts, in: &ctx)
    }
}

/// One piece of text for the Core Text pass.
struct TextRun {
    enum Anchor { case topLeading, bottomTrailing, bottomLeading }
    var text: String
    var size: CGFloat
    var bold: Bool
    var color: RGB
    var point: CGPoint
    var anchor: Anchor
    var alpha: Double
}

/// Shaped text lines, cached across redraws. The grid's labels repeat on every redraw (169 classes x two
/// ink colours per size), and shaping them through SwiftUI `Text` costs more than drawing the whole grid,
/// so the painter draws Core Text lines in one `withCGContext` pass instead (GridBench, gui.md §3.10).
final class TextLineCache {
    static let shared = TextLineCache()
    struct Key: Hashable { var text: String; var size: Int; var bold: Bool; var color: RGB }
    struct Line { var line: CTLine; var width: CGFloat; var ascent: CGFloat; var descent: CGFloat }
    private var lines: [Key: Line] = [:]
    private var fonts: [Int: CTFont] = [:]

    func removeAll() { lines.removeAll(keepingCapacity: true) }

    func font(size: Int, bold: Bool) -> CTFont {
        let key = size * 2 + (bold ? 1 : 0)
        if let f = fonts[key] { return f }
        let pt = CGFloat(size) / 4
        let f: NSFont = bold ? .systemFont(ofSize: pt, weight: .semibold) : .monospacedDigitSystemFont(ofSize: pt, weight: .regular)
        fonts[key] = f
        return f
    }

    func line(_ run: TextRun) -> Line {
        let key = Key(text: run.text, size: Int((run.size * 4).rounded()), bold: run.bold, color: run.color)
        if let l = lines[key] { return l }
        if lines.count > 20_000 { lines.removeAll(keepingCapacity: true) }
        let attrs: [NSAttributedString.Key: Any] = [
            .font: font(size: key.size, bold: run.bold),
            .foregroundColor: CGColor(srgbRed: run.color.r, green: run.color.g, blue: run.color.b, alpha: 1),
        ]
        let ct = CTLineCreateWithAttributedString(NSAttributedString(string: run.text, attributes: attrs))
        var ascent: CGFloat = 0, descent: CGFloat = 0, leading: CGFloat = 0
        let w = CGFloat(CTLineGetTypographicBounds(ct, &ascent, &descent, &leading))
        let l = Line(line: ct, width: w, ascent: ascent, descent: descent)
        lines[key] = l
        return l
    }

    func draw(_ runs: [TextRun], in ctx: inout GraphicsContext) {
        let resolved = runs.map { ($0, line($0)) }
        ctx.withCGContext { cg in
            cg.textMatrix = CGAffineTransform(scaleX: 1, y: -1)   // the context is y-down
            for (run, l) in resolved {
                let x: CGFloat, baseline: CGFloat
                switch run.anchor {
                case .topLeading: x = run.point.x; baseline = run.point.y + l.ascent
                case .bottomTrailing: x = run.point.x - l.width; baseline = run.point.y - l.descent
                case .bottomLeading: x = run.point.x; baseline = run.point.y - l.descent
                }
                cg.setAlpha(run.alpha)
                cg.textPosition = CGPoint(x: x, y: baseline)
                CTLineDraw(l.line, cg)
            }
        }
    }
}

/// Hover, pin, selection and focus outlines (C6 §5 states).
struct GridOverlay: View {
    let interaction: GridInteraction
    let geometry: GridGeometry

    var body: some View {
        Canvas { ctx, _ in
            for k in interaction.selection {
                ctx.stroke(Path(geometry.rect(k).insetBy(dx: 1, dy: 1)), with: .color(.accentColor.opacity(0.7)),
                           style: StrokeStyle(lineWidth: 2, dash: [3, 2]))
            }
            if let k = interaction.pinned {
                ctx.stroke(Path(geometry.rect(k).insetBy(dx: 1, dy: 1)), with: .color(.accentColor), lineWidth: 2)
            }
            if let k = interaction.focused, k != interaction.pinned {
                ctx.stroke(Path(geometry.rect(k).insetBy(dx: 1, dy: 1)), with: .color(.accentColor.opacity(0.6)), lineWidth: 1.5)
            }
            if let k = interaction.hovered {
                ctx.stroke(Path(geometry.rect(k).insetBy(dx: 1, dy: 1)), with: .color(.white), lineWidth: 2)
            }
        }
    }
}
