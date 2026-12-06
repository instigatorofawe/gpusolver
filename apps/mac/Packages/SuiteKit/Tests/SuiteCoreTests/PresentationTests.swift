import Foundation
import Testing
@testable import SuiteCore
import SuiteCoreTesting

/// C4 Pio form: every vector's display path <-> pio id, in both directions.
@Suite struct PioNodeIDTests {
    @Test(arguments: ["S3_QsJh2h", "S3_QsJh2d"]) func vectors(spot: String) throws {
        let doc = try #require(try Repo.json("tests/fixtures/path/\(spot).json") as? [String: Any])
        let vectors = try #require(doc["vectors"] as? [[String: String]])
        let spec = try JSONDecoder().decode(SpotDocument.self, from: Repo.data("schemas/examples/\(spot).ispot")).spot
        let stacks = spec.players.map { Int64($0.stack) }
        for v in vectors {
            let d = try #require(NodePath(v["display"]!))
            #expect(PioNodeID.pio(d) == v["pio"]!, "\(d)")
            #expect(PioNodeID.canonical(v["pio"]!, stacks: stacks) == d, "\(v["pio"]!)")
        }
    }

    @Test func examples() {
        #expect(PioNodeID.pio(.root) == "r:0")
        #expect(PioNodeID.pio("X/B18/C/D8d/X/X/D3d/X/B68") == "r:0:c:b18:c:8d:c:c:3d:c:b86")
        #expect(PioNodeID.pio("BB:X/BTN:B18") == "r:0:c:b18")
        #expect(PioNodeID.canonical("c:b18:c:8d") == "X/B18/C/D8d")   // r:0 optional
        #expect(PioNodeID.canonical("r:0:b18:b54") == "B18/R54")
        #expect(PioNodeID.canonical("r:0:b18:b975", stacks: [975, 975]) == "B18/A975")
        #expect(PioNodeID.canonical("r:0:b18:b975") == "B18/R975")
        #expect(PioNodeID.canonical("r:0:c:b18:c:8d:b30", stacks: [975, 975]) == "X/B18/C/D8d/B12")
        for bad in ["r:0:x", "r:0::c", "r:0:b", "r:0:b018", "r:0:b18:b10", "r:0:8x", "r"] {
            #expect(PioNodeID.canonical(bad) == nil, "\(bad)")
        }
        #expect(PioNodeID.parse(" X/B18 ") == "X/B18")
        #expect(PioNodeID.parse("r:0:c") == "X")
        #expect(PioNodeID.display("X/B18", form: .pio) == "r:0:c:b18")
        #expect(PioNodeID.display("X/B18", form: .canonical) == "X/B18")
    }
}

@Suite struct PaletteTests {
    func action(_ kind: ActionKind, _ to: Int64, _ f: Double) -> ActionDescriptor {
        ActionDescriptor(kind: kind, seat: 0, streetTo: to, totalCommit: to, potFraction: f, bucket: .none,
                         token: "", pioToken: "", label: "")
    }

    /// C6 §1 table, both presets.
    @Test func tableAndKeys() {
        let p = ActionPalette.classic
        #expect(p.color(.fold).hex == "#3B78C9")
        #expect(p.color(.allIn).hex == "#4A0A12")
        #expect(ActionPalette(preset: .colorBlind).color(.betLE80).hex == "#D55E00")
        #expect(PaletteKey.shade(potFraction: 0.25) == .betLE25)        // upper bound inclusive
        #expect(PaletteKey.shade(potFraction: 0.2501) == .betLE50)
        #expect(PaletteKey.shade(potFraction: 0.75) == .betLE80)
        #expect(PaletteKey.shade(potFraction: 1.25) == .betLE125)
        #expect(PaletteKey.shade(potFraction: 1.5) == .betOver)
        #expect(p.color(for: action(.bet, 41, 0.75)).hex == "#D13A33")
        #expect(p.color(for: action(.raise, 123, 1.0)).hex == "#A8212B")
        #expect(p.color(for: action(.call, 18, 0)).hex == "#2C8048")
    }

    /// Colour depends on (kind, pot fraction), never on the position in the list.
    @Test func positionIndependent() {
        let p = ActionPalette.classic
        let a = [action(.check, 0, 0), action(.bet, 41, 0.75), action(.bet, 91, 1.0)]
        let b = [action(.bet, 91, 1.0), action(.bet, 41, 0.75), action(.check, 0, 0)]
        #expect(p.colors(for: a) == p.colors(for: b).reversed())
    }

    @Test func relativeShadingAndOverrides() {
        var p = ActionPalette(shading: .relative)
        let three = [action(.bet, 6, 0.11), action(.bet, 22, 0.40), action(.bet, 34, 0.62)]
        #expect(p.colors(for: three).map(\.hex) == ["#F09A7A", "#D13A33", "#7A1420"])
        #expect(p.colors(for: [action(.raise, 54, 1.0)]).map(\.hex) == ["#D13A33"])   // lone: middle shade
        p = ActionPalette(overrides: ["bet.le80": RGB(hex: "#000001")!, "bet:33%": RGB(hex: "#000002")!])
        #expect(p.color(for: action(.bet, 41, 0.75)).hex == "#000001")
        #expect(p.color(for: action(.bet, 18, 0.327)).hex == "#000002")
    }

    /// C6 §1 contrast, as corrected by U2 (gui_presentation.md §1): a light-to-dark ramp cannot be 3:1
    /// against both backgrounds; each swatch is >= 3:1 against at least one theme background, and the label
    /// colour (black or white) reaches 4.5:1 on every swatch.
    @Test(arguments: PalettePreset.allCases) func contrast(preset: PalettePreset) {
        let light = RGB(hex: "#FFFFFF")!, dark = RGB(hex: "#1E1E1E")!
        for (k, c) in preset.colors {
            #expect(max(c.contrast(with: light), c.contrast(with: dark)) >= 3, "\(k) \(c)")
            #expect(c.contrast(with: c.legibleText) >= 4.5, "\(k) \(c)")
        }
        // Ramp shades are ordered light to dark.
        let ramp = PaletteKey.ramp.map { preset.colors[$0]!.luminance } + [preset.colors[.allIn]!.luminance]
        #expect(ramp == ramp.sorted(by: >))
    }

    @Test func bandOrderPio() {
        let acts = [action(.check, 0, 0), action(.bet, 41, 0.75), action(.bet, 91, 1.0), action(.allIn, 975, 10)]
        #expect(BandOrder.aggressiveFirst.permutation(acts) == [3, 2, 1, 0])
        #expect(BandOrder.engine.permutation(acts) == [0, 1, 2, 3])
        let facing = [action(.fold, 0, 0), action(.call, 18, 0), action(.raise, 54, 0.75)]
        #expect(BandOrder.aggressiveFirst.permutation(facing) == [2, 1, 0])
    }

    @Test func heatScales() {
        let s = HeatScale.fitting([-10, 2, 4], kind: .diverging)
        #expect(s.lower == -10 && s.upper == 10)
        #expect(s.color(0).hex == HeatScale.divergingStops[2].hex)
        #expect(s.color(-10).hex == HeatScale.divergingStops[0].hex)
        #expect(s.color(99).hex == HeatScale.divergingStops[4].hex)
        let e = HeatScale.fitting([0.3, 0.9], kind: .diverging, centre: 0.5)
        #expect(abs(e.lower - 0.1) < 1e-12 && abs(e.upper - 0.9) < 1e-12)
        let q = HeatScale.fitting([0, 1], kind: .sequential)
        #expect(q.color(0).hex == HeatScale.sequentialStops[0].hex && q.color(1).hex == HeatScale.sequentialStops[3].hex)
        #expect(HeatScale.fitting([], kind: .sequential).position(3) == 1)
    }
}

@Suite struct NumberFormatTests {
    let f = NumberFormat(locale: Locale(identifier: "en_US"))

    /// C6 §4 table.
    @Test func table() {
        #expect(f.ev(41.25) == "41.25")
        #expect(f.ev(41.25, units: .pot, pot: 110) == "37.5%")
        #expect(f.ev(41.26, units: .bb, bb: 2) == "20.63 bb")
        #expect(f.amount(27.5) == "27.5")
        #expect(f.amount(Int64(975)) == "975")
        #expect(f.amount(1200.0) == "1,200")
        #expect(f.amount(18, units: .pot, pot: 55) == "33%")
        #expect(f.percent(0.4467) == "44.7%")
        #expect(f.eqr(1.12) == "112%")
        #expect(f.combos(93.14) == "93.1")
        #expect(f.exploitabilityPercent(0.28412) == "0.284%")
        #expect(f.exploitabilityPercent(1.5429) == "1.54%")
        #expect(f.exploitabilityChips(0.16) == "0.16")
        #expect(f.iteration(1240) == "1,240")
        #expect(f.bytes(1_825_361_101) == "1.7 GiB")
        #expect(f.bytes(512) == "512 B")
        #expect(f.duration(0.123) == "0.12 s")
        #expect(f.duration(65) == "1 m 05 s")
        #expect(f.eta(118) == "~2 m")
        #expect(f.flagged("41.25", estimated: true) == "≈41.25")
    }

    @Test func localeDecimalMark() {
        let de = NumberFormat(locale: Locale(identifier: "de_DE"))
        #expect(de.ev(41.25) == "41,25")
        #expect(de.iteration(1240) == "1.240")
    }
}

/// HandMath (D6): range aggregates equal the engine's NodeView numbers on the C7 fixtures (Swift <-> C++
/// agreement, gui.md §3.10), and class aggregates are consistent with them.
@Suite struct HandMathTests {
    @Test(arguments: ["nav_root.json", "nav_X_B18.json", "nav_X_B18_C_D8d.json"]) func summaryMatchesEngine(file: String) throws {
        let node = try Fixtures.nav(file).node
        let actor = try #require(node.header.actor)
        for s in node.seats.indices {
            let sum = HandMath.summary(node, seat: s)
            #expect(abs(sum.combos - node.seatCombos[s]) < 1e-3 * max(1, node.seatCombos[s]), "\(file) combos")
            if !node.seatEV.isEmpty {
                #expect(abs(sum.ev! - node.seatEV[s]) < 1e-3, "\(file) ev seat \(s): \(sum.ev!) vs \(node.seatEV[s])")
                #expect(abs(sum.equity! - node.seatEquity[s]) < 1e-4, "\(file) equity seat \(s)")
                #expect(abs(sum.eqr! - node.seatEQR[s]) < 1e-3, "\(file) eqr seat \(s)")
            }
            if s == actor {
                for a in node.header.actions.indices {
                    #expect(abs(sum.actionFrequencies[a] - node.actionFrequencies[a]) < 1e-4, "\(file) freq \(a)")
                    #expect(abs(sum.actionCombos[a] - node.actionCombos[a]) < 1e-3 * max(1, node.actionCombos[a]))
                    if !node.actionAverageEV.isEmpty {
                        #expect(abs(sum.actionAverageEV[a] - node.actionAverageEV[a]) < 1e-3, "\(file) aev \(a)")
                    }
                }
            }
        }
    }

    @Test func classGridConsistent() throws {
        let node = try Fixtures.nav("nav_root.json").node
        let actor = node.header.actor!
        let grid = HandMath.classGrid(node, seat: actor)
        #expect(grid.count == 169)
        // Board QsJh2h: QQ has 3 live combos, AA 6, AKs 4; no class fully blocked.
        #expect(grid[HandClass(row: 2, column: 2).index].liveCombos == 3)
        #expect(grid[0].liveCombos == 6)
        #expect(grid.allSatisfy { !$0.isBlocked })
        // Σ class combos = seat combos; Σ class combos x mix = action combos.
        #expect(abs(grid.map(\.combos).reduce(0, +) - node.seatCombos[actor]) < 1e-2)
        for a in node.header.actions.indices {
            let s = grid.filter(\.inRange).map { $0.combos * $0.mix[a] }.reduce(0, +)
            #expect(abs(s - node.actionCombos[a]) < 1e-2)
        }
        for c in grid where c.inRange {
            #expect(abs(c.mix.reduce(0, +) - 1) < 1e-4)
            #expect(c.weight >= 0 && c.weight <= 1)
            #expect(c.ev != nil && c.equity != nil && c.eqr != nil)
        }
        // Detail rows agree with the aggregate.
        let ak = HandClass(index: 1)
        let d = HandMath.classDetail(node, seat: actor, handClass: ak, aggregate: grid[1])
        #expect(d.rows.count == 4)
        let present = d.rows.filter { $0.status == .present }
        #expect(abs(present.map(\.reach).reduce(0, +) - grid[1].combos) < 1e-4)
    }

    @Test func matchupsInclusionExclusion() {
        // Brute force on a random sparse range.
        var r = [Float](repeating: 0, count: Combo.count)
        for c in stride(from: 0, to: Combo.count, by: 7) { r[c] = Float(c % 5) / 4 }
        let board = [Card("Qs")!, Card("Jh")!, Card("2h")!]
        let bm = HandMath.cardMask(board)
        for c in 0..<Combo.count where c % 97 == 0 {
            let fast = HandMath.matchups(opponentReach: r, board: board)[c]
            let cc = Combo(index: c)
            var slow = 0.0
            if !cc.blocked(by: bm) {
                let mask = HandMath.cardMask([cc.cards.high, cc.cards.low])
                for o in 0..<Combo.count where !Combo(index: o).blocked(by: mask) { slow += Double(r[o]) }
            }
            #expect(abs(fast - slow) < 1e-6)
        }
    }
}
