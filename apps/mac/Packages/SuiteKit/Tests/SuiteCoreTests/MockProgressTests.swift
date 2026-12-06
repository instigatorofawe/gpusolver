import Foundation
import Testing
import SuiteCore
import SuiteCoreTesting

/// SuiteCoreTesting: the simulated job publishes what the real job does (C1 Progress, C8 states).
@Suite struct MockProgressTests {
    @Test func simulatedProgress() async throws {
        let engine = try MockEngine(iterationsPerSecond: 2_000, buildSeconds: 0)
        let spec = try JSONDecoder().decode(SpotDocument.self, from: Repo.data("schemas/examples/S3_QsJh2h.ispot")).spot
        let job = try engine.makeJob()
        try job.build(spec, EngineOptions())
        var p = job.progress(logCursor: 0)
        #expect(p.state == .ready)
        #expect(p.log.contains("Build tree OK!"))
        #expect(p.memoryBytes > 0)
        try job.go(SolveTargets(targetMetric: 0.01))
        try await Task.sleep(for: .milliseconds(120))
        p = job.progress(logCursor: p.logCursor)
        #expect(p.state == .running)
        #expect(p.iteration >= 100)
        #expect(p.metric("exploitability_pct") != nil && p.metric("exploitability_chips") != nil)
        #expect(p.metric("mes_seat0")!.value >= p.metric("ev_seat0")!.value)
        #expect(p.etaSeconds != nil)
        #expect(!p.traceValue.isEmpty && p.traceValue.count == p.traceIteration.count)
        #expect(p.traceValue == p.traceValue.sorted(by: >))       // exploitability decreases
        #expect(p.log.contains { $0.contains("exploitability_pct") })
        #expect(p.valuesIteration == 0)
        try job.stop()
        p = job.progress(logCursor: 0)
        #expect(p.state == .stopped && p.valuesIteration == p.iteration && p.stopReason == "user")
        let it = p.iteration
        let nav = try await job.solution!.navigate(NodeRequest(path: .root))
        #expect(nav.node.iteration == it)
        try job.go(SolveTargets(targetMetric: 0.01, maxIterations: Int(it) + 20))
        try await Task.sleep(for: .milliseconds(60))
        p = job.progress(logCursor: 0)
        #expect(p.state == .finished && p.iteration == it + 20 && p.stopReason == "max iterations")
        #expect(p.elapsedSeconds > 0)
    }
}
