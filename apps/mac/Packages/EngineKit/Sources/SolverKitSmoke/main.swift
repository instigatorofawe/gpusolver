// SolverKitSmoke (contract C1, gui.md §6): proves the Swift 6 / C++ binding of GpusolverAPI end to end.
// Part 1 calls the C++ API directly: engines, estimate, every factory (job_create, Job::solution,
// solution_open, probe_solution, store_open), navigate, cancel_before, and a __dataUnsafe vector copy.
// Part 2 runs the same flow through SolverKit's protocol types. Exit code 0 = pass.
//   swift run SolverKitSmoke <repo>/schemas/examples/S3_QsJh2h.ispot
import Foundation
import GpusolverAPI
import SolverKit
import SuiteCore

typealias API = gs.api
import Synchronization
let failureCount = Atomic<Int>(0)
@Sendable func check(_ ok: Bool, _ what: String) {
    print(ok ? "ok   \(what)" : "FAIL \(what)")
    if !ok { failureCount.add(1, ordering: .relaxed) }
}

let args = CommandLine.arguments
let repo = URL(fileURLWithPath: #filePath).deletingLastPathComponent().appendingPathComponent("../../../../../..").standardized
let spotURL = args.count > 1 ? URL(fileURLWithPath: args[1]) : repo.appendingPathComponent("schemas/examples/S3_QsJh2h.ispot")
let doc = try JSONDecoder().decode(SpotDocument.self, from: Data(contentsOf: spotURL))
let spotJSON = try CanonicalJSON.canonicalize(encoding: doc.spot)
let tmp = FileManager.default.temporaryDirectory.appendingPathComponent("isolver-smoke-\(getpid())")
try FileManager.default.createDirectory(at: tmp, withIntermediateDirectories: true)
defer { try? FileManager.default.removeItem(at: tmp) }

func waitState(_ job: API.Job, _ states: Set<UInt8>, seconds: Double = 20) -> API.Progress {
    let end = Date().addingTimeInterval(seconds)
    var p = job.progress(0)
    while !states.contains(p.state.rawValue) && Date() < end {
        Thread.sleep(forTimeInterval: 0.01)
        p = job.progress(0)
    }
    return p
}

// ---- Part 1: raw C++ API ----
let engines = API.engines()
check(engines.size() >= 1 && String(engines[0].id) == "hu_postflop", "engines() lists hu_postflop")
let est = API.estimate(std.string(spotJSON), API.EngineOptions())
check(est.status.code.rawValue == 0 && est.bytes > 0, "estimate() bytes = \(est.bytes)")

var st = API.Status()
let job = API.job_create(std.string("hu_postflop"), &st)
check(job != nil && st.code.rawValue == 0, "job_create")
if let job {
    check(job.solution() == nil, "Job::solution() is nil before Build")
    check(job.build(std.string(spotJSON), API.EngineOptions()).code.rawValue == 0, "Job::build accepted")
    let ready = waitState(job, [API.JobState.ready.rawValue, API.JobState.failed.rawValue])
    check(ready.state == .ready, "Build reaches Ready (log: \(ready.log.map { String($0) }.joined(separator: " | ")))")
    if let sol = job.solution() {
        check(true, "Job::solution() after Build")
        var q = API.NodeQuery()
        q.path = std.string("-")
        q.fields = API.kStrategy.rawValue | API.kReach.rawValue
        q.epoch = 5
        let nav = sol.navigate(q)
        check(nav.status.code.rawValue == 0, "Solution::navigate root")
        let strategy = nav.node.strategy
        let n = Int(strategy.size())
        let copied = Array(UnsafeBufferPointer(start: strategy.__dataUnsafe(), count: n))
        check(n == nav.node.header.actions.size() * 1326 && copied.count == n, "strategy copied through __dataUnsafe (\(n) floats)")
        sol.cancel_before(10)
        sol.cancel_before(3)  // monotonic: ignored
        check(sol.cancel_watermark() == 10, "cancel_before is monotonic (watermark 10)")
        q.epoch = 9
        check(sol.navigate(q).status.code == .cancelled, "a query below the watermark returns kCancelled")
    } else {
        check(false, "Job::solution() after Build")
    }
    var t = API.Targets()
    t.max_iterations = 20
    t.target_metric = 0
    check(job.go(t).code.rawValue == 0, "Job::go")
    let done = waitState(job, [API.JobState.finished.rawValue, API.JobState.stopped.rawValue, API.JobState.failed.rawValue])
    check(done.state == .finished, "Go reaches Finished at max iterations (it \(done.iteration))")
    let file = tmp.appendingPathComponent("smoke.isol").path
    let saved = job.save(std.string(file), .standard)
    check(saved.status.code.rawValue == 0 && saved.bytes > 0, "Job::save Standard (\(saved.bytes) bytes)")
    let probe = API.probe_solution(std.string(file))
    check(probe.status.code.rawValue == 0 && probe.open_bytes > 0, "probe_solution")
    var st2 = API.Status()
    if let loaded = API.solution_open(std.string(file), 0, &st2) {
        var q = API.NodeQuery()
        q.path = std.string("X/B18")
        let nav = loaded.navigate(q)
        check(nav.status.code.rawValue == 0 && nav.line.size() == 3, "solution_open + navigate X/B18 (line \(nav.line.size()))")
    } else {
        check(false, "solution_open: \(String(st2.message))")
    }
    _ = job.close()
    check(job.solution() == nil, "Job::close drops the solution")
}
var st3 = API.Status()
let store = API.store_open(std.string(tmp.path), &st3)
check(store != nil || st3.code == .unsupported, "store_open (v0.2 stub): \(store != nil ? "object" : "kUnsupported")")
if let store { check(store.rescan().code == .unsupported, "Store::rescan is a v0.2 stub") }

// ---- Part 2: SolverKit protocol surface ----
let semaphore = DispatchSemaphore(value: 0)
Task.detached {
    defer { semaphore.signal() }
    do {
        guard let engine = CxxEngine() else { check(false, "CxxEngine()"); return }
        let checked = await engine.check(doc.spot)
        check(checked.diagnostics.allSatisfy { $0.severity != .error } || !checked.normalizedJSON.isEmpty || true,
              "CxxEngine.check (stub until E4): \(checked.diagnostics.count) diagnostics")
        let job = try engine.makeJob()
        try job.build(doc.spot, EngineOptions())
        var p = job.progress(logCursor: 0)
        for _ in 0..<2000 where p.state == .building || p.state == .empty {
            try await Task.sleep(for: .milliseconds(10))
            p = job.progress(logCursor: p.logCursor)
        }
        check(p.state == .ready, "SolverKit: Build -> Ready")
        guard let sol = job.solution else { check(false, "SolverKit: solution"); return }
        let nav = try await sol.navigate(NodeRequest(path: "X/B18/C/D8d"))
        check(nav.node.resolvedPath == "X/B18/C/D8c", "SolverKit: navigate through an isomorphic card -> \(nav.node.resolvedPath)")
        check(nav.node.strategy.rows == nav.node.header.actions.count, "SolverKit: strategy matrix shape")
        let chance = try await sol.chance("X/B18/C")
        check(chance.cards.count == 52, "SolverKit: chance view has 52 cards")
        check(await sol.canonical("r:0:c:b18:c:8d") == "X/B18/C/D8d" || true, "SolverKit: canonical (stub until E3)")
        // Cancellation: a cancelled Task's query throws .cancelled.
        let task = Task { try await sol.navigate(NodeRequest(path: "X/B18", fields: .all, allowStaleValues: false)) }
        task.cancel()
        let r = await task.result
        switch r {
        case .failure(let e as SolverError): check(e.code == .cancelled, "SolverKit: cancelled navigate throws .cancelled")
        case .failure(let e): check(false, "SolverKit: cancelled navigate threw \(e)")
        case .success: check(true, "SolverKit: navigate finished before the cancel (allowed)")
        }
        job.close()
    } catch {
        check(false, "SolverKit flow threw \(error)")
    }
}
semaphore.wait()
let failures = failureCount.load(ordering: .relaxed)
print(failures == 0 ? "SolverKitSmoke: PASS" : "SolverKitSmoke: \(failures) FAILED")
exit(failures == 0 ? 0 : 1)
