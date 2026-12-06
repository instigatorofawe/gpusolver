// Decodes the C7 fixtures (apps/mac/Fixtures/api/*.json, written by tools/dump_fixtures; JSON form in
// apps/mac/Fixtures/README.md) into SuiteCore snapshots. The Wire* types mirror the C1 structs field for
// field (snake_case keys), so a fixture that decodes here also matches what SolverKit copies from C++.
import Foundation
import SuiteCore

public enum FixtureCodec {
    public static var decoder: JSONDecoder {
        let d = JSONDecoder()
        d.keyDecodingStrategy = .convertFromSnakeCase
        return d
    }

    // MARK: Wire mirrors of C1
    public struct WireStatus: Codable, Sendable {
        public var code: String
        public var message: String
        public var location: String
    }
    public struct WireAction: Codable, Sendable {
        public var kind: String, seat: Int, streetTo: Int64, totalCommit: Int64, potFraction: Double
        public var bucket: String, token: String, pioToken: String, label: String
    }
    public struct WireHeader: Codable, Sendable {
        public var path: String, pioId: String, kind: String, street: String, actor: Int
        public var board: [Int], pot: Int64, stacks: [Int64], committed: [Int64]
        public var actions: [WireAction], actionFreq: [Double], taken: Int
    }
    public struct WireSeat: Codable, Sendable { public var index: Int, id: String, role: String }
    public struct WireNodeView: Codable, Sendable {
        public var status: WireStatus, header: WireHeader, seats: [WireSeat], resolvedPath: String
        public var iteration: UInt32, valuesIteration: UInt32, valuesStale: Bool, valuesEstimated: Bool
        public var present: [UInt8], reach: [Float], strategy: [Float], ev: [Float], equity: [Float], eqr: [Float]
        public var actionEv: [Float], matchups: [Float]
        public var seatCombos: [Double], seatEv: [Double], seatEquity: [Double], seatEqr: [Double]
        public var actionFreq: [Double], actionFreqReal: [Double], actionCombos: [Double], actionEvAvg: [Double]
        public var madeCategory: [UInt8], drawFlags: [UInt16]
    }
    public struct WireNav: Codable, Sendable { public var status: WireStatus, line: [WireHeader], node: WireNodeView }
    public struct WireLine: Codable, Sendable { public var status: WireStatus, nodes: [WireHeader] }
    public struct WireCard: Codable, Sendable { public var card: Int, state: String, representative: Int }
    public struct WireChance: Codable, Sendable {
        public var status: WireStatus, path: String, street: String, cards: [WireCard]
    }
    public struct WireMetric: Codable, Sendable { public var id: String, value: Double, atIteration: UInt32 }
    public struct WireProgress: Codable, Sendable {
        public var seq: UInt64, state: String, iteration: UInt32, phase: String
        public var elapsedS: Double, msPerIteration: Double, etaS: Double, metrics: [WireMetric]
        public var traceIteration: [Float], traceSeconds: [Float], traceValue: [Float]
        public var valuesIteration: UInt32, memoryBytes: UInt64, backend: String, threads: Int, perf: String
        public var stopReason: String, error: WireStatus, log: [String], logCursor: UInt64
    }
    public struct WireCaps: Codable, Sendable {
        public var exactValues: Bool, exploitability: Bool, nodeLocking: Bool, treeEditing: Bool, resumable: Bool
        public var isomorphism: Bool, runouts: Bool, multiway: Bool, preflop: Bool, maxSeats: Int, saveModes: UInt32
    }
    public struct WireMetricDef: Codable, Sendable { public var id: String, label: String, unit: String, lowerIsBetter: Bool }
    public struct WireEngineInfo: Codable, Sendable {
        public var id: String, name: String, version: String, caps: WireCaps, metrics: [WireMetricDef]
        public var primaryMetric: String, optionsSchemaJson: String
    }

    public struct Failure: Error, CustomStringConvertible {
        public var description: String
    }

    // MARK: Conversions
    public static func error(_ s: WireStatus) -> SolverError? {
        guard s.code != "ok" else { return nil }
        return SolverError(SolverError.Code(fixtureName: s.code) ?? .internal, s.message, location: s.location)
    }

    static func street(_ s: String) throws -> Street {
        switch s {
        case "preflop": .preflop
        case "flop": .flop
        case "turn": .turn
        case "river": .river
        default: throw Failure(description: "bad street \(s)")
        }
    }

    static func path(_ s: String) throws -> NodePath {
        guard let p = NodePath(s) else { throw Failure(description: "bad path \(s)") }
        return p
    }

    static func cards(_ v: [Int]) throws -> [Card] {
        try v.map {
            guard (0..<52).contains($0) else { throw Failure(description: "bad card \($0)") }
            return Card(index: UInt8($0))
        }
    }

    static func matrix(_ v: [Float], rows: Int) throws -> HandMatrix {
        if v.isEmpty { return .empty }
        guard v.count == rows * Combo.count else {
            throw Failure(description: "matrix has \(v.count) values, expected \(rows) x 1326")
        }
        return HandMatrix(rows: rows, values: v)
    }

    public static func header(_ h: WireHeader) throws -> NodeHeaderSnapshot {
        guard let kind = NodeKind(rawValue: h.kind) else { throw Failure(description: "bad kind \(h.kind)") }
        let actions = try h.actions.map { a -> ActionDescriptor in
            guard let k = ActionKind(rawValue: a.kind), let b = SizeBucket(rawValue: a.bucket) else {
                throw Failure(description: "bad action \(a.kind)/\(a.bucket)")
            }
            return ActionDescriptor(kind: k, seat: a.seat, streetTo: a.streetTo, totalCommit: a.totalCommit,
                                    potFraction: a.potFraction, bucket: b, token: a.token, pioToken: a.pioToken,
                                    label: a.label)
        }
        return NodeHeaderSnapshot(path: try path(h.path), pioID: h.pioId, kind: kind, street: try street(h.street),
                                  actor: h.actor >= 0 ? h.actor : nil, board: try cards(h.board), pot: h.pot,
                                  stacks: h.stacks, committed: h.committed, actions: actions,
                                  actionFrequencies: h.actionFreq, taken: h.taken >= 0 ? h.taken : nil)
    }

    public static func node(_ v: WireNodeView) throws -> NodeSnapshot {
        if let e = error(v.status) { throw e }
        let h = try header(v.header)
        let seats = v.seats.count
        let actions = h.actions.count
        guard v.present.count == seats * Combo.count else { throw Failure(description: "present has \(v.present.count)") }
        let present = (0..<seats).map { s in
            HandMask((0..<Combo.count).filter { v.present[s * Combo.count + $0] != 0 })
        }
        return NodeSnapshot(
            header: h, seats: v.seats.map { SeatInfo(index: $0.index, id: $0.id, role: $0.role) },
            resolvedPath: try path(v.resolvedPath), iteration: v.iteration, valuesIteration: v.valuesIteration,
            valuesStale: v.valuesStale, valuesEstimated: v.valuesEstimated, present: present,
            reach: try matrix(v.reach, rows: seats), strategy: try matrix(v.strategy, rows: actions),
            ev: try matrix(v.ev, rows: seats), equity: try matrix(v.equity, rows: seats),
            eqr: try matrix(v.eqr, rows: seats), actionEV: try matrix(v.actionEv, rows: actions),
            matchups: try matrix(v.matchups, rows: seats), seatCombos: v.seatCombos, seatEV: v.seatEv,
            seatEquity: v.seatEquity, seatEQR: v.seatEqr, actionFrequencies: v.actionFreq,
            actionFrequenciesReal: v.actionFreqReal, actionCombos: v.actionCombos, actionAverageEV: v.actionEvAvg)
    }

    public static func nav(_ r: WireNav) throws -> NavSnapshot {
        if let e = error(r.status) { throw e }
        return NavSnapshot(line: try r.line.map(header), node: try node(r.node))
    }

    public static func chance(_ c: WireChance) throws -> ChanceSnapshot {
        if let e = error(c.status) { throw e }
        let outcomes = try c.cards.map { w -> CardOutcome in
            guard let st = CardState(rawValue: w.state) else { throw Failure(description: "bad card state \(w.state)") }
            return CardOutcome(card: Card(index: UInt8(w.card)), state: st,
                               representative: w.representative >= 0 ? Card(index: UInt8(w.representative)) : nil)
        }
        return ChanceSnapshot(path: try path(c.path), street: try street(c.street), cards: outcomes)
    }

    public static func progress(_ p: WireProgress) throws -> ProgressSnapshot {
        var s = ProgressSnapshot()
        guard let st = JobState(rawValue: p.state), let perf = PerformanceProfile(rawValue: p.perf) else {
            throw Failure(description: "bad state \(p.state) / perf \(p.perf)")
        }
        s.seq = p.seq; s.state = st; s.iteration = p.iteration; s.phase = p.phase; s.elapsedSeconds = p.elapsedS
        s.msPerIteration = p.msPerIteration; s.etaSeconds = p.etaS >= 0 ? p.etaS : nil
        s.metrics = p.metrics.map { Metric(id: $0.id, value: $0.value, atIteration: $0.atIteration) }
        s.traceIteration = p.traceIteration; s.traceSeconds = p.traceSeconds; s.traceValue = p.traceValue
        s.valuesIteration = p.valuesIteration; s.memoryBytes = p.memoryBytes; s.backend = p.backend
        s.threads = p.threads; s.performance = perf; s.stopReason = p.stopReason; s.error = error(p.error)
        s.log = p.log; s.logCursor = p.logCursor
        return s
    }

    public static func engineInfo(_ e: WireEngineInfo) -> EngineInfo {
        var caps = Capabilities()
        caps.exactValues = e.caps.exactValues; caps.exploitability = e.caps.exploitability
        caps.nodeLocking = e.caps.nodeLocking; caps.treeEditing = e.caps.treeEditing
        caps.resumable = e.caps.resumable; caps.isomorphism = e.caps.isomorphism; caps.runouts = e.caps.runouts
        caps.multiway = e.caps.multiway; caps.preflop = e.caps.preflop; caps.maxSeats = e.caps.maxSeats
        let modes: [(UInt32, SaveMode)] = [(0, .full), (1, .standard), (2, .noRivers), (3, .noTurns)]
        caps.saveModes = Set(modes.filter { e.caps.saveModes & (1 << $0.0) != 0 }.map(\.1))
        return EngineInfo(id: e.id, name: e.name, version: e.version, capabilities: caps,
                          metrics: e.metrics.map { MetricDef(id: $0.id, label: $0.label, unit: $0.unit,
                                                             lowerIsBetter: $0.lowerIsBetter) },
                          primaryMetric: e.primaryMetric, optionsSchemaJSON: e.optionsSchemaJson)
    }
}

/// The bundled fixture files (apps/mac/Fixtures, linked into this module as resources).
public enum Fixtures {
    public static var directory: URL {
        Bundle.module.resourceURL!.appendingPathComponent("Fixtures/api", isDirectory: true)
    }
    public static func data(_ name: String) throws -> Data {
        try Data(contentsOf: directory.appendingPathComponent(name))
    }
    public static func decode<T: Decodable>(_ type: T.Type, _ name: String) throws -> T {
        try FixtureCodec.decoder.decode(T.self, from: data(name))
    }
    public static func nav(_ name: String) throws -> NavSnapshot { try FixtureCodec.nav(decode(FixtureCodec.WireNav.self, name)) }
    public static func progress(_ name: String) throws -> ProgressSnapshot {
        try FixtureCodec.progress(decode(FixtureCodec.WireProgress.self, name))
    }
    public static func chance(_ name: String) throws -> ChanceSnapshot {
        try FixtureCodec.chance(decode(FixtureCodec.WireChance.self, name))
    }
    public static func line(_ name: String) throws -> [NodeHeaderSnapshot] {
        let l = try decode(FixtureCodec.WireLine.self, name)
        if let e = FixtureCodec.error(l.status) { throw e }
        return try l.nodes.map(FixtureCodec.header)
    }
    public static func engineInfo() throws -> EngineInfo {
        FixtureCodec.engineInfo(try decode(FixtureCodec.WireEngineInfo.self, "engines.json"))
    }
    /// Every node fixture by path ("nav_*.json" except error cases).
    public static func navByPath() throws -> [NodePath: NavSnapshot] {
        let files = try FileManager.default.contentsOfDirectory(atPath: directory.path)
            .filter { $0.hasPrefix("nav_") && !$0.contains("error") && !$0.contains("ready") }
        var out: [NodePath: NavSnapshot] = [:]
        for f in files {
            let n = try nav(f)
            out[n.node.header.path] = n
        }
        return out
    }
}
