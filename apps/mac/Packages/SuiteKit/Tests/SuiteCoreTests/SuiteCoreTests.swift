import Foundation
import Testing
@testable import SuiteCore
import SuiteCoreTesting

@Suite struct CardsTests {
    @Test func cardAndComboNumbering() throws {
        #expect(Card("2c")!.index == 0)
        #expect(Card("As")!.index == 51)
        #expect(Card("Qs")!.description == "Qs")
        #expect(Combo(Card("2c")!, Card("2d")!).index == 0)
        #expect(Combo(Card("Ah")!, Card("As")!).index == 1325)
        for c in Combo.all { #expect(Combo(c.cards.high, c.cards.low) == c) }
    }
    @Test func handClassGridOrder() {
        #expect(HandClass(combo: Combo(Card("Ac")!, Card("Ad")!)).description == "AA")
        #expect(HandClass(combo: Combo(Card("Ac")!, Card("Kc")!)).index == 1)
        #expect(HandClass(combo: Combo(Card("Ac")!, Card("Kd")!)).index == 13)
        #expect(HandClass(index: 168).description == "22")
        #expect(HandClass(index: 1).description == "AKs")
        #expect(HandClass(index: 13).description == "AKo")
        #expect(HandClass.combos.map(\.count).reduce(0, +) == 1326)
        for k in 0..<169 { #expect(HandClass.combos[k].count == HandClass(index: k).comboCount) }
    }
}

@Suite struct NodePathTests {
    @Test func grammar() {
        for good in ["-", "X", "X/B18/C/D8d", "BB:X/BTN:B18", "X/X/D8d/X/X/D3d", "B18/R54/A975", "DAhKs"] {
            #expect(NodePath(good) != nil, "\(good)")
            #expect(NodePath(steps: NodePath.parse(good)!).string == good)
        }
        for bad in ["", "/", "X//C", "B", "B018", "D8d8d", "D8x", "x", "Q", ":X", "X/", "B-1"] {
            #expect(NodePath(bad) == nil, "\(bad)")
        }
        let p: NodePath = "X/B18/C/D8d"
        #expect(p.parent == "X/B18/C")
        #expect(p.dealtCards == [Card("8d")!])
        #expect(NodePath.root.parent == nil)
    }

    /// C4 vectors (tests/fixtures/path, generated from the engine tree): every display and resolved path
    /// parses and prints back unchanged; the resolved path differs only in dealt cards of equal rank.
    @Test(arguments: ["S3_QsJh2h", "S3_QsJh2d"]) func vectors(spot: String) throws {
        let doc = try #require(try Repo.json("tests/fixtures/path/\(spot).json") as? [String: Any])
        let vectors = try #require(doc["vectors"] as? [[String: String]])
        #expect(vectors.count > 1000)
        for v in vectors {
            let d = try #require(NodePath(v["display"]!)), r = try #require(NodePath(v["resolved"]!))
            #expect(NodePath(steps: d.steps) == d)
            #expect(d.steps.count == r.steps.count)
            #expect(d.dealtCards.map(\.rank) == r.dealtCards.map(\.rank))
            #expect(v["pio"]!.hasPrefix("r:0"))
        }
    }
}

@Suite struct CanonicalJSONTests {
    @Test func vectors() throws {
        let vs = try #require(try Repo.json("tests/fixtures/spot/vectors.json") as? [[String: Any]])
        for v in vs {
            let input = try JSONSerialization.data(withJSONObject: v["in"]!)
            #expect(try CanonicalJSON.canonicalize(input) == v["out"] as! String)
        }
    }

    /// C2: decode an .ispot golden, encode it, canonicalize: equals the committed canonical form.
    @Test(arguments: ["S3_QsJh2h", "S3_QsJh2d", "S4_QsJh2h"]) func spotDocRoundTrip(name: String) throws {
        let doc = try JSONDecoder().decode(SpotDocument.self, from: Repo.data("schemas/examples/\(name).ispot"))
        let canonical = try String(contentsOf: Repo.url("tests/fixtures/spot/\(name).canonical.json"), encoding: .utf8)
        #expect(try CanonicalJSON.canonicalize(encoding: doc) == canonical.trimmingCharacters(in: .whitespacesAndNewlines))
        guard case .sizes(let t) = doc.spot.tree else { Issue.record("sizes tree expected"); return }
        #expect(t.dont3bet == false && t.addAllinSPR == 1.5)
        #expect(doc.spot.game.rake != nil)
    }

    /// E4: a spot normalized by the C++ adapter (per-seat add_allin / dont_3bet, donk "none", Pio options)
    /// decodes and re-encodes to the same canonical bytes.
    @Test func normalizedPioOptionsRoundTrip() throws {
        let text = try String(contentsOf: Repo.url("tests/fixtures/spot/pio_options.normalized.json"), encoding: .utf8)
        let spot = try JSONDecoder().decode(SpotSpec.self, from: Data(text.utf8))
        #expect(try CanonicalJSON.canonicalize(encoding: spot) == text)
        guard case .sizes(let t) = spot.tree else { Issue.record("sizes tree expected"); return }
        #expect(t.sizes.turn?[1].dont3bet == true && t.sizes.river?[0].addAllin == false)
        #expect(t.sizes.donk?.river == "none")
    }
}

@Suite struct JobStateMachineTests {
    /// C8: same table as the C++ job_state.hpp (tests/fixtures/jobstate/transitions.json).
    @Test func matchesSharedTable() throws {
        let doc = try #require(try Repo.json("tests/fixtures/jobstate/transitions.json") as? [String: Any])
        let states = doc["states"] as! [String], events = doc["events"] as! [String]
        let table = doc["table"] as! [String: [String]]
        #expect(states == JobState.allCases.map(\.rawValue))
        #expect(events == JobEvent.allCases.map(\.rawValue))
        for s in JobState.allCases {
            for (i, e) in JobEvent.allCases.enumerated() {
                let cell = table[s.rawValue]![i]
                let t = JobStateMachine.transition(s, e)
                if cell.hasPrefix("!") {
                    #expect(t.rejection?.fixtureName == String(cell.dropFirst()), "\(s) \(e)")
                    #expect(t.next == s)
                } else {
                    #expect(t.accepted, "\(s) \(e)")
                    #expect(t.next.rawValue == cell, "\(s) \(e)")
                }
            }
        }
        let avail = doc["solution_available"] as! [String: Bool]
        for s in JobState.allCases { #expect(JobStateMachine.solutionAvailable(s) == avail[s.rawValue]) }
    }
}

@Suite struct FixtureTests {
    /// C7: every fixture decodes into SuiteCore snapshots with consistent shapes.
    @Test func decodeAll() throws {
        let info = try Fixtures.engineInfo()
        #expect(info.id == "hu_postflop")
        #expect(info.capabilities.saveModes.contains(.standard))
        let navs = try Fixtures.navByPath()
        #expect(navs.count >= 3)
        for (path, n) in navs {
            let node = n.node
            #expect(node.header.path == path)
            #expect(n.line.last?.path == path || n.line.isEmpty)
            #expect(node.present.count == node.seats.count)
            if node.header.kind == .decision {
                #expect(node.strategy.rows == node.header.actions.count)
                #expect(node.reach.rows == node.seats.count)
            }
        }
        let root = try Fixtures.nav("nav_root.json").node
        #expect(root.header.path.isRoot)
        #expect(root.header.actions.map(\.token) == ["X", "B18"])
        let ready = try Fixtures.nav("nav_root_ready.json").node
        #expect(ready.iteration == 0)
        let chance = try Fixtures.chance("chance_X_B18_C.json")
        #expect(chance.cards.count == 52)
        #expect(chance.cards.filter { $0.state == .dead }.count == 3)
        let iso = try #require(chance.cards.first { $0.card == Card("8d")! })
        #expect(iso.state == .isomorphic && iso.representative == Card("8c")!)
        let line = try Fixtures.line("line_X_B18_C_D8d_X.json")
        #expect(line.last?.path == "X/B18/C/D8d/X")
        for name in ["progress_ready.json", "progress_running.json", "progress_finished.json"] {
            _ = try Fixtures.progress(name)
        }
        #expect(try Fixtures.progress("progress_finished.json").state == .finished)
        #expect(throws: SolverError.self) { try Fixtures.nav("nav_error_not_found.json") }
    }
}

@Suite struct MockEngineTests {
    @Test func conformsAndRuns() async throws {
        let engine: any EngineProvider = try MockEngine(iterationsPerSecond: 100_000, buildSeconds: 0)
        let doc = try JSONDecoder().decode(SpotDocument.self, from: Repo.data("schemas/examples/S3_QsJh2h.ispot"))
        #expect(await engine.check(doc.spot).isValid)
        let job = try engine.makeJob()
        #expect(job.solution == nil)
        #expect(throws: SolverError.self) { try job.go(SolveTargets()) }
        try job.build(doc.spot, EngineOptions())
        #expect(job.progress(logCursor: 0).state == .ready)
        let sol = try #require(job.solution)
        let nav = try await sol.navigate(NodeRequest(path: .root))
        #expect(nav.node.header.actions.count == 2)
        await #expect(throws: SolverError.self) { try await sol.navigate(NodeRequest(path: "F")) }
        try job.go(SolveTargets(targetMetric: 0.3, maxIterations: 0, maxSeconds: 0))
        var p = job.progress(logCursor: 0)
        for _ in 0..<200 where p.state == .running {
            try await Task.sleep(for: .milliseconds(10))
            p = job.progress(logCursor: 0)
        }
        #expect(p.state == .finished)
        #expect(p.log.contains("Finished: accuracy reached."))
        #expect(job.progress(logCursor: p.logCursor).log.isEmpty)
        _ = try await job.save(to: URL(fileURLWithPath: "/dev/null"), mode: .standard)
        job.close()
        #expect(throws: SolverError.self) { try job.build(doc.spot, EngineOptions()) }
    }

    @Test func buildFailureReachesFailed() async throws {
        let engine = try MockEngine(iterationsPerSecond: 100_000, buildSeconds: 0)
        var spec = try JSONDecoder().decode(SpotDocument.self, from: Repo.data("schemas/examples/S3_QsJh2h.ispot")).spot
        spec.start.board = "QsQs2h"
        let job = try engine.makeJob()
        try job.build(spec, EngineOptions())   // accepted; the build then fails
        let p = job.progress(logCursor: 0)
        #expect(p.state == .failed)
        #expect(p.error?.code == .invalidArgument)
        #expect(p.error?.location == "/start/board")
        #expect(job.solution == nil)
        #expect(throws: SolverError.self) { try job.go(SolveTargets()) }
        spec.start.board = "QsJh2h"
        try job.build(spec, EngineOptions())   // Failed -> Building is allowed
        #expect(job.progress(logCursor: 0).state == .ready)
    }
}
