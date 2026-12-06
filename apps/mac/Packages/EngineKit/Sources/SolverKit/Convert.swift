// C1 -> SuiteCore conversions. Every per-hand vector is copied once through its data pointer
// (__dataUnsafe), never element by element; strings and small vectors are copied directly.
internal import GpusolverAPI
import SuiteCore

typealias API = gs.api

enum Convert {
    static func floats(_ v: API.FloatVec) -> [Float] {
        let n = Int(v.size())
        guard n > 0, let p = v.__dataUnsafe() else { return [] }
        return Array(UnsafeBufferPointer(start: p, count: n))
    }
    static func doubles(_ v: API.DoubleVec) -> [Double] {
        let n = Int(v.size())
        guard n > 0, let p = v.__dataUnsafe() else { return [] }
        return Array(UnsafeBufferPointer(start: p, count: n))
    }
    static func bytes(_ v: API.U8Vec) -> [UInt8] {
        let n = Int(v.size())
        guard n > 0, let p = v.__dataUnsafe() else { return [] }
        return Array(UnsafeBufferPointer(start: p, count: n))
    }
    static func i64(_ v: API.I64Vec) -> [Int64] {
        let n = Int(v.size())
        guard n > 0, let p = v.__dataUnsafe() else { return [] }
        return Array(UnsafeBufferPointer(start: p, count: n))
    }
    static func i32(_ v: API.I32Vec) -> [Int32] {
        let n = Int(v.size())
        guard n > 0, let p = v.__dataUnsafe() else { return [] }
        return Array(UnsafeBufferPointer(start: p, count: n))
    }
    static func strings(_ v: API.StringVec) -> [String] { v.map { String($0) } }

    static func error(_ s: API.Status) -> SolverError? {
        let raw = s.code.rawValue
        guard raw != 0 else { return nil }
        return SolverError(SolverError.Code(rawValue: raw) ?? .internal, String(s.message), location: String(s.location))
    }
    static func check(_ s: API.Status) throws(SolverError) {
        if let e = error(s) { throw e }
    }

    static func street(_ s: API.Street) -> Street { Street(rawValue: s.rawValue) ?? .flop }
    static let kinds: [NodeKind] = [.decision, .chance, .terminalFold, .terminalShowdown]
    static let actionKinds: [ActionKind] = [.fold, .check, .call, .bet, .raise, .allIn]
    static let buckets: [SizeBucket] = [.none, .small, .medium, .large, .overbet, .allIn]
    static let states: [JobState] = [.empty, .building, .ready, .running, .stopping, .stopped, .finished, .failed, .closed]
    static let perfs: [PerformanceProfile] = [.background, .balanced, .max]
    static let saveModes: [SaveMode] = [.full, .standard, .noRivers, .noTurns]
    static let cardStates: [CardState] = [.dealt, .isomorphic, .dead]

    static func path(_ s: std.string) -> NodePath { NodePath(String(s)) ?? .root }

    static func action(_ a: API.Action) -> ActionDescriptor {
        ActionDescriptor(kind: actionKinds[Int(a.kind.rawValue)], seat: Int(a.seat), streetTo: a.street_to,
                         totalCommit: a.total_commit, potFraction: a.pot_fraction, bucket: buckets[Int(a.bucket.rawValue)],
                         token: String(a.token), pioToken: String(a.pio_token), label: String(a.label))
    }

    static func header(_ h: API.NodeHeader) -> NodeHeaderSnapshot {
        NodeHeaderSnapshot(path: path(h.path), pioID: String(h.pio_id), kind: kinds[Int(h.kind.rawValue)],
                           street: street(h.street), actor: h.actor >= 0 ? Int(h.actor) : nil,
                           board: i32(h.board).map { Card(index: UInt8($0)) }, pot: h.pot, stacks: i64(h.stacks),
                           committed: i64(h.committed), actions: h.actions.map(action),
                           actionFrequencies: doubles(h.action_freq), taken: h.taken >= 0 ? Int(h.taken) : nil)
    }

    static func matrix(_ v: API.FloatVec, rows: Int) -> HandMatrix {
        let f = floats(v)
        return f.count == rows * Combo.count && rows > 0 ? HandMatrix(rows: rows, values: f) : .empty
    }

    static func node(_ v: API.NodeView) throws(SolverError) -> NodeSnapshot {
        try check(v.status)
        let h = header(v.header)
        let seats = v.seats.map { SeatInfo(index: Int($0.index), id: String($0.id), role: String($0.role)) }
        let present = bytes(v.present)
        let masks = (0..<seats.count).map { s in
            HandMask((0..<Combo.count).filter { s * Combo.count + $0 < present.count && present[s * Combo.count + $0] != 0 })
        }
        let n = seats.count, a = h.actions.count
        return NodeSnapshot(
            header: h, seats: seats, resolvedPath: path(v.resolved_path), iteration: v.iteration,
            valuesIteration: v.values_iteration, valuesStale: v.values_stale, valuesEstimated: v.values_estimated,
            present: masks, reach: matrix(v.reach, rows: n), strategy: matrix(v.strategy, rows: a),
            ev: matrix(v.ev, rows: n), equity: matrix(v.equity, rows: n), eqr: matrix(v.eqr, rows: n),
            actionEV: matrix(v.action_ev, rows: a), matchups: matrix(v.matchups, rows: n),
            seatCombos: doubles(v.seat_combos), seatEV: doubles(v.seat_ev), seatEquity: doubles(v.seat_equity),
            seatEQR: doubles(v.seat_eqr), actionFrequencies: doubles(v.action_freq),
            actionFrequenciesReal: doubles(v.action_freq_real), actionCombos: doubles(v.action_combos),
            actionAverageEV: doubles(v.action_ev_avg))
    }

    static func capabilities(_ c: API.Capabilities) -> Capabilities {
        var o = Capabilities()
        o.exactValues = c.exact_values; o.exploitability = c.exploitability; o.nodeLocking = c.node_locking
        o.treeEditing = c.tree_editing; o.resumable = c.resumable; o.isomorphism = c.isomorphism
        o.runouts = c.runouts; o.multiway = c.multiway; o.preflop = c.preflop; o.maxSeats = Int(c.max_seats)
        o.saveModes = Set(saveModes.enumerated().filter { c.save_modes & (1 << UInt32($0.offset)) != 0 }.map(\.element))
        return o
    }

    static func engineInfo(_ e: API.EngineInfo) -> EngineInfo {
        EngineInfo(id: String(e.id), name: String(e.name), version: String(e.version), capabilities: capabilities(e.caps),
                   metrics: e.metrics.map { MetricDef(id: String($0.id), label: String($0.label), unit: String($0.unit),
                                                      lowerIsBetter: $0.lower_is_better) },
                   primaryMetric: String(e.primary_metric), optionsSchemaJSON: String(e.options_schema_json))
    }

    static func progress(_ p: API.Progress) -> ProgressSnapshot {
        var s = ProgressSnapshot()
        s.seq = p.seq; s.state = states[Int(p.state.rawValue)]; s.iteration = p.iteration; s.phase = String(p.phase)
        s.elapsedSeconds = p.elapsed_s; s.msPerIteration = p.ms_per_iteration; s.etaSeconds = p.eta_s >= 0 ? p.eta_s : nil
        s.metrics = p.metrics.map { Metric(id: String($0.id), value: $0.value, atIteration: $0.at_iteration) }
        s.traceIteration = floats(p.trace_iteration); s.traceSeconds = floats(p.trace_seconds)
        s.traceValue = floats(p.trace_value); s.valuesIteration = p.values_iteration; s.memoryBytes = p.memory_bytes
        s.backend = String(p.backend); s.threads = Int(p.threads); s.performance = perfs[Int(p.perf.rawValue)]
        s.stopReason = String(p.stop_reason); s.error = error(p.error); s.log = strings(p.log); s.logCursor = p.log_cursor
        return s
    }

    static func options(_ o: EngineOptions) -> API.EngineOptions {
        var r = API.EngineOptions()
        r.engine_id = std.string(o.engineID)
        r.threads = Int32(o.threads)
        r.perf = API.Performance(rawValue: UInt8(perfs.firstIndex(of: o.performance)!))!
        r.engine_json = std.string(o.engineJSON)
        return r
    }

    static func query(_ r: NodeRequest, epoch: UInt64) -> API.NodeQuery {
        var q = API.NodeQuery()
        q.path = std.string(r.path.string)
        q.fields = r.fields.rawValue
        q.epoch = epoch
        q.allow_stale_values = r.allowStaleValues
        q.with_line = r.withLine
        return q
    }

    static func spotJSON(_ spec: SpotSpec) throws(SolverError) -> String {
        do {
            return try CanonicalJSON.canonicalize(encoding: spec)
        } catch {
            throw SolverError(.invalidArgument, "spot does not encode: \(error)")
        }
    }
}
