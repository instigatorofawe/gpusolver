import AppKit
import Foundation
import SwiftUI
import Testing
@testable import PokerUI
import SuiteCore
import SuiteCoreTesting

/// Pixel access for ImageRenderer snapshots.
struct Bitmap {
    let width: Int, height: Int
    var data: [UInt8]
    init(_ image: CGImage) {
        width = image.width; height = image.height
        data = [UInt8](repeating: 0, count: width * height * 4)
        let cs = CGColorSpace(name: CGColorSpace.sRGB)!
        data.withUnsafeMutableBytes { buf in
            let ctx = CGContext(data: buf.baseAddress, width: width, height: height, bitsPerComponent: 8,
                                bytesPerRow: width * 4, space: cs, bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
            ctx.draw(image, in: CGRect(x: 0, y: 0, width: width, height: height))
        }
    }
    /// Pixel at (x, y) with y down, as RGB.
    func rgb(_ x: Int, _ y: Int) -> RGB {
        let i = (y * width + x) * 4
        return RGB(r: Double(data[i]) / 255, g: Double(data[i + 1]) / 255, b: Double(data[i + 2]) / 255)
    }
}

func close(_ a: RGB, _ b: RGB, tol: Double = 4.0 / 255) -> Bool {
    abs(a.r - b.r) <= tol && abs(a.g - b.g) <= tol && abs(a.b - b.b) <= tol
}

@MainActor
func render<V: View>(_ view: V, side: CGFloat, scheme: ColorScheme, scale: CGFloat = 2) -> CGImage {
    let r = ImageRenderer(content: view.frame(width: side, height: side).environment(\.colorScheme, scheme))
    r.scale = scale
    return r.cgImage!
}

/// Writes PNGs for review when ISOLVER_SNAPSHOT_DIR is set (light and dark, gui.md §6.5).
@MainActor
func writeSnapshot(_ image: CGImage, _ name: String) {
    guard let dir = ProcessInfo.processInfo.environment["ISOLVER_SNAPSHOT_DIR"] else { return }
    let rep = NSBitmapImageRep(cgImage: image)
    try? FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
    try? rep.representation(using: .png, properties: [:])?.write(to: URL(fileURLWithPath: dir).appendingPathComponent(name + ".png"))
}

@MainActor
@Suite struct GridRenderModelTests {
    let root = try! Fixtures.nav("nav_root.json").node
    let facing = try! Fixtures.nav("nav_X_B18.json").node

    @Test func strategyCellsFollowC6() throws {
        let m = GridRenderModel.make(node: root, seat: 0, mode: .strategy)
        #expect(m.cells.count == 169 && m.mode == .strategy)
        let palette = ActionPalette.classic
        let colors = palette.colors(for: root.header.actions)
        let grid = HandMath.classGrid(root, seat: 0)
        for (cell, agg) in zip(m.cells, grid) {
            switch cell.state {
            case .normal:
                // Band order is Pio's: the bet (index 1) before the check (index 0).
                #expect(cell.bands.map(\.action) == [1, 0])
                #expect(cell.bands.map(\.color) == [colors[1], colors[0]])
                #expect(abs(cell.bands.map(\.fraction).reduce(0, +) - 1) < 1e-6)
                #expect(cell.fill == 1)   // default weight mode: Pio's full cell
                #expect(cell.accessibilityText.hasPrefix("\(cell.label): bet 18 "))
            case .notInRange: #expect(!agg.inRange)
            case .blocked: #expect(agg.isBlocked)
            }
        }
        #expect(m.cells.contains { $0.state == .notInRange })
        #expect(m.seatTitle == "OOP (BB) to act")
    }

    @Test func modesAndFallbacks() {
        let ev = GridRenderModel.make(node: root, seat: 0, mode: .ev)
        #expect(ev.mode == .ev && ev.heatScale?.kind == .diverging)
        #expect(ev.heatScale?.centre == HandMath.summary(root, seat: 0).ev)   // U2-6: the range EV
        #expect(ev.cells.filter { $0.state == .normal }.allSatisfy { $0.heat != nil && $0.corner != nil })
        let eq = GridRenderModel.make(node: root, seat: 0, mode: .equity)
        #expect(eq.heatScale?.centre == 0.5)
        // Strategy for the seat not acting falls back to its range.
        let other = GridRenderModel.make(node: root, seat: 1, mode: .strategy)
        #expect(other.mode == .range && other.heatScale?.kind == .sequential)
        // Strategy+EV puts the class EV in the corner, formatted in the chosen units.
        let sev = GridRenderModel.make(node: root, seat: 0, mode: .strategyEV, options: GridOptions(units: .pot))
        #expect(sev.cells.first { $0.state == .normal }!.corner!.hasSuffix("%"))
        // Fill height = weight in range.
        let fh = GridRenderModel.make(node: facing, seat: 0, mode: .strategy, options: GridOptions(weightMode: .fillHeight))
        let agg = HandMath.classGrid(facing, seat: 0)
        for (c, a) in zip(fh.cells, agg) where c.state == .normal { #expect(c.fill == a.weight) }
    }

    /// U2-6: class EVs are pot shares (>= 0, C5), so a scale centred at 0 put every class in its upper third.
    /// Centred at the range EV, every fixture node uses both halves and most of the scale.
    @Test func evHeatUsesTheScale() throws {
        for name in ["nav_root.json", "nav_X_B18.json", "nav_X_B18_C_D8d.json"] {
            let node = try Fixtures.nav(name).node
            for seat in 0..<node.seats.count {
                let m = GridRenderModel.make(node: node, seat: seat, mode: .ev)
                let scale = try #require(m.heatScale)
                let pos = HandMath.classGrid(node, seat: seat).filter(\.inRange).compactMap(\.ev).map(scale.position)
                let lo = try #require(pos.min()), hi = try #require(pos.max())
                #expect(lo < 0.5 && hi > 0.5, "\(name) seat \(seat): \(lo)...\(hi)")
                #expect(hi - lo >= 0.5, "\(name) seat \(seat): \(lo)...\(hi)")
                #expect(lo < 0.01 || hi > 0.99)   // symmetric around the centre: one end is reached
            }
        }
    }

    @Test func actionNumbersUseNumberFormat() {
        let m = GridRenderModel.make(node: root, seat: 0, mode: .strategy)
        let line = try! #require(m.cells.first { $0.state == .normal && $0.actionLine != nil }?.actionLine)
        #expect(line.contains("0.") && !line.contains(" ."), "\(line)")   // C6 §5: "B18 0.39 X 0.61"
        let de = GridRenderModel.make(node: root, seat: 0, mode: .strategy,
                                      options: GridOptions(format: NumberFormat(locale: Locale(identifier: "de_DE"))))
        let deLine = try! #require(de.cells.first { $0.state == .normal && $0.actionLine != nil }?.actionLine)
        #expect(deLine.contains("0,"), "\(deLine)")
    }

    @Test func actionFilterDims() {
        let m = GridRenderModel.make(node: root, seat: 0, mode: .strategy, options: GridOptions(actionFilter: [1]))
        for c in m.cells where c.state == .normal {
            #expect(c.bands.first { $0.action == 0 }!.dimmed)
            #expect(!c.bands.first { $0.action == 1 }!.dimmed)
            let betShare = c.bands.first { $0.action == 1 }!.fraction
            #expect(c.dimmed == (betShare < 0.005))
        }
    }

    @Test func geometryHitTesting() {
        let g = GridGeometry(size: CGSize(width: 130, height: 130))
        #expect(g.hit(CGPoint(x: 1, y: 1)) == HandClass(index: 0))
        #expect(g.hit(CGPoint(x: 15, y: 2)) == HandClass(index: 1))          // AKs
        #expect(g.hit(CGPoint(x: 2, y: 15)) == HandClass(index: 13))         // AKo
        #expect(g.hit(CGPoint(x: 129.9, y: 129.9)) == HandClass(index: 168)) // 22
        #expect(g.hit(CGPoint(x: -1, y: 5)) == nil && g.hit(CGPoint(x: 5, y: 130)) == nil)
        for k in 0..<169 { #expect(g.hit(CGPoint(x: g.rect(HandClass(index: k)).midX, y: g.rect(HandClass(index: k)).midY)) == HandClass(index: k)) }
    }
}

/// ImageRenderer snapshots (gui.md §3.10 "UI"): the drawn pixels carry the C6 colours, light and dark.
@MainActor
@Suite struct GridSnapshotTests {
    @Test(arguments: [ColorScheme.light, .dark]) func strategyPixels(scheme: ColorScheme) throws {
        let node = try Fixtures.nav("nav_root.json").node
        let m = GridRenderModel.make(node: node, seat: 0, mode: .strategy)
        let side: CGFloat = 520
        let img = render(GridCanvas(model: m, style: .forScheme(scheme)), side: side, scheme: scheme)
        writeSnapshot(img, "strategy_root_\(scheme == .dark ? "dark" : "light")")
        let bmp = Bitmap(img)
        #expect(bmp.width == 1040)
        let geo = GridGeometry(size: CGSize(width: side, height: side))
        let style = GridStyle.forScheme(scheme)
        var checked = 0
        for cell in m.cells {
            let r = geo.rect(cell.handClass)
            // Sample low in the cell, away from the label and the corner text.
            let y = Int((r.maxY - 3) * 2)
            switch cell.state {
            case .notInRange:
                #expect(close(bmp.rgb(Int(r.midX * 2), y), style.notInRange), "\(cell.label)")
                checked += 1
            case .normal:
                // The middle of the first band with at least 30% width has that band's colour.
                var x0 = r.minX
                for b in cell.bands {
                    let w = r.width * b.fraction
                    if b.fraction >= 0.3 {
                        #expect(close(bmp.rgb(Int((x0 + w / 2) * 2), y), b.color), "\(cell.label)")
                        checked += 1
                        break
                    }
                    x0 += w
                }
            case .blocked: break
            }
        }
        #expect(checked > 100)
    }

    @Test(arguments: [GridMode.ev, .equity, .range]) func heatPixels(mode: GridMode) throws {
        let node = try Fixtures.nav("nav_X_B18.json").node
        let m = GridRenderModel.make(node: node, seat: 0, mode: mode)
        let img = render(GridCanvas(model: m, style: .forScheme(.dark)), side: 520, scheme: .dark)
        writeSnapshot(img, "heat_\(mode.rawValue)_dark")
        let bmp = Bitmap(img)
        let geo = GridGeometry(size: CGSize(width: 520, height: 520))
        for cell in m.cells where cell.state == .normal {
            let r = geo.rect(cell.handClass)
            #expect(close(bmp.rgb(Int((r.minX + 6) * 2), Int((r.maxY - 3) * 2)), cell.heat!), "\(cell.label)")
        }
    }

    @Test func componentsRender() throws {
        // Every component renders (light + dark) without crashing; images are written for review.
        let nav = try Fixtures.nav("nav_X_B18_C_D8d.json")
        let n = nav.node
        let line = try Fixtures.line("line_X_B18_C_D8d_X.json")
        let chance = try Fixtures.chance("chance_X_B18_C.json")
        for scheme in [ColorScheme.light, .dark] {
            let suffix = scheme == .dark ? "dark" : "light"
            let views: [(String, AnyView, CGSize)] = [
                ("line", AnyView(LineView(line: line, seats: n.seats, resolvedPath: "X/B18/C/D8c/X") { _, _ in }.strip), CGSize(width: 900, height: 140)),
                ("summary", AnyView(ActionSummary(items: ActionSummaryItem.items(n), pot: n.header.pot, filter: .constant([1]))), CGSize(width: 700, height: 80)),
                ("combo_detail", AnyView(ComboDetail(detail: HandMath.classDetail(n, seat: 0, handClass: HandClass(row: 0, column: 4)),
                                                     actions: n.header.actions, pot: n.header.pot, caption: "at r:0:c:b18:c:8d")), CGSize(width: 760, height: 330)),
                ("card_picker", AnyView(CardPicker(chance: chance, selected: Card("8d")) { _ in }), CGSize(width: 520, height: 160)),
                ("board", AnyView(BoardSlots(cards: n.header.board, highlighted: 4)), CGSize(width: 220, height: 50)),
                ("range_grid", AnyView(RangeGrid(weights: .constant(Array(n.reach.row(1))), board: n.header.board, isEditable: false)), CGSize(width: 520, height: 520)),
                ("sparkline", AnyView(Sparkline(values: [4.1, 2.5, 1.9, 1.5, 0.9, 0.5], target: 0.3)), CGSize(width: 240, height: 48)),
                ("legend", AnyView(HeatLegend(scale: HeatScale.fitting([-20, 40], kind: .diverging)) { NumberFormat().ev($0) }), CGSize(width: 300, height: 30)),
            ]
            for (name, v, size) in views {
                let r = ImageRenderer(content: v.frame(width: size.width, height: size.height)
                    .background(scheme == .dark ? Color(white: 0.12) : .white).environment(\.colorScheme, scheme))
                r.scale = 2
                let img = try #require(r.cgImage, "\(name)")
                #expect(img.width == Int(size.width * 2))
                writeSnapshot(img, "\(name)_\(suffix)")
            }
        }
    }
}

@MainActor
@Suite struct ComponentLogicTests {
    @Test func rangePainting() {
        let board = [Card("Qs")!, Card("Jh")!, Card("2h")!]
        var w = [Float](repeating: 0, count: Combo.count)
        let qq = HandClass(row: 2, column: 2)
        #expect(RangePaint.paint(&w, qq, weight: 1, board: board))
        // Only the 3 QQ combos without the Qs are painted.
        #expect(HandClass.combos[qq.index].filter { w[$0] == 1 }.count == 3)
        #expect(abs(RangePaint.classWeights(w, board: board)[qq.index] - 1) < 1e-9)
        #expect(RangePaint.comboCount(w, board: board) == 3)
        // Locks are respected.
        let aks = HandClass(index: 1)
        let locked = HandMask([HandClass.combos[aks.index][0]])
        RangePaint.paint(&w, aks, weight: 0.5, board: board, locked: locked)
        #expect(w[HandClass.combos[aks.index][0]] == 0)
        #expect(HandClass.combos[aks.index].dropFirst().allSatisfy { w[$0] == 0.5 })
        #expect(!RangePaint.paint(&w, aks, weight: 0.5, board: board, locked: locked))
    }

    @Test func actionFilterToggling() {
        #expect(ActionSummary.toggled([], 1, additive: false) == [1])
        #expect(ActionSummary.toggled([1], 1, additive: false) == [])
        #expect(ActionSummary.toggled([1], 2, additive: false) == [2])
        #expect(ActionSummary.toggled([1], 2, additive: true) == [1, 2])
        #expect(ActionSummary.toggled([1, 2], 2, additive: true) == [1])
    }

    @Test func gridInteractionEsc() {
        let i = GridInteraction()
        i.pinned = HandClass(index: 3)
        i.selection = [HandClass(index: 4)]
        #expect(i.detailClass == HandClass(index: 3))
        i.hovered = HandClass(index: 5)
        #expect(i.detailClass == HandClass(index: 5))
        #expect(i.clear() && i.pinned == nil && !i.selection.isEmpty)
        #expect(i.clear() && i.selection.isEmpty)
        #expect(!i.clear())
    }

    @Test func sparklineGeometry() {
        let p = SparklineGeometry.points(xs: [10, 20, 30], ys: [10, 1, 0.1], logScale: true)
        #expect(p.map(\.x) == [0, 0.5, 1])
        #expect(abs(p[1].y - 0.5) < 1e-12 && p[0].y == 1 && p[2].y == 0)
        #expect(SparklineGeometry.points(xs: [], ys: [], logScale: true).isEmpty)
        let lin = SparklineGeometry.points(xs: [0, 1], ys: [-1, 1], logScale: true)   // non-positive: linear
        #expect(lin.map(\.y) == [0, 1])
    }

    @Test func valueDisplayLabels() {
        let a = ActionDescriptor(kind: .bet, seat: 0, streetTo: 41, totalCommit: 59, potFraction: 0.745, bucket: .medium,
                                 token: "B41", pioToken: "b59", label: "Bet 41")
        #expect(ValueDisplay().label(a, pot: 55) == "Bet 41")
        #expect(ValueDisplay(units: .pot).label(a, pot: 55) == "Bet 75%")
        #expect(ValueDisplay(units: .bb, bigBlind: 2, format: NumberFormat(locale: Locale(identifier: "en_US"))).label(a, pot: 55) == "Bet 20.5 bb")
    }
}

/// GridBench gate (gui.md §3.10): a full StrategyGrid redraw at 2x takes <= 5 ms (median), also with a
/// cold text cache.
@MainActor
@Suite struct GridBenchTests {
    @Test func redrawWithinBudget() {
        for cold in [false, true] {
            let r = GridBenchmark.run(model: GridBenchmark.syntheticModel(mode: .strategyEV), iterations: 20, coldTextCache: cold)
            print(r)
            #expect(r.median <= 5, "\(r)")
        }
    }
}
