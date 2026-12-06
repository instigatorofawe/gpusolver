// Workspace (gui.md §3.5): the per-window model of a Spot window. U1 provides the frame every later
// package plugs into: tab and view state, the job with its 10 Hz progress poll (ProgressModel), the
// solution source, a minimal navigation history, unsaved-solve tracking for the close guard, and the
// command routing of the menu bar (`can` / `perform`). U3 (setup), U4a (navigation) and U4b (views) replace
// the scaffold tabs and extend this model; menus already route here.
import AppKit
import Foundation
import Observation
import SwiftUI
import UniformTypeIdentifiers
import PokerUI
import SuiteCore

/// Tiny observable for the 10 Hz progress ticks, so they invalidate only the toolbar readout, stats and
/// sparkline (gui.md §3.5).
@MainActor @Observable
public final class ProgressModel {
    public private(set) var snapshot = ProgressSnapshot()
    public private(set) var log: [String] = []
    public var state: JobState { snapshot.state }
    public var exploitability: Double? { snapshot.metric("exploitability_pct")?.value }

    func apply(_ p: ProgressSnapshot) {
        if !p.log.isEmpty { log.append(contentsOf: p.log) }
        if p != snapshot { snapshot = p }
    }
    func reset() { snapshot = ProgressSnapshot(); log = [] }
}

@MainActor @Observable
public final class Workspace {
    public enum Tab: String, Hashable, Sendable, CaseIterable { case tree, browser }
    public struct Panels: Hashable, Sendable {
        public var node = true
        public var comboDetail = true
        public var dock = true
    }

    public let engine: any EngineProvider
    /// The `.isol` this window browses (read-only Tree tab), nil for a spot document.
    public private(set) var solutionURL: URL?
    public var isBrowseMode: Bool { solutionURL != nil }
    /// The spot document of an edit-mode window.
    public weak var file: SpotFile?
    public weak var undoManager: UndoManager?

    // View state (restored per window through @SceneStorage by SpotWindow)
    public var tab: Tab = .tree
    public var viewMode: ViewMode = .strategy
    public var gridSelection: GridSelection = .actor
    public var units: Units = Preferences.current().units
    public var showFoldedHands = false
    public var cellWeight: CellWeightMode = Preferences.current().cellWeight
    public var panels = Panels()
    public var zoom: Double = 1
    public var performance: PerformanceProfile = .balanced
    public var backend = "hybrid"
    /// A text field of this window has focus: arrow and bare-key navigation is off (gui.md §2.8).
    public var textInputActive = false
    public var showLog = false
    public var cardPickerPath: NodePath?
    public var statusMessage: String?

    // Job
    public private(set) var job: (any SolveJob)?
    public let progress = ProgressModel()
    /// The solve since the last Build / Go has been saved to an .isol.
    public private(set) var solutionSaved = false

    // Browsing
    public private(set) var source: (any SolutionSource)?
    public private(set) var nav: NavSnapshot?
    public private(set) var navigating = false
    public private(set) var history: [NodePath] = [.root]
    public private(set) var historyIndex = 0
    public var path: NodePath { history[historyIndex] }
    public let grid = GridInteraction()
    public var actionFilter: Set<Int> = []

    private var poller: Task<Void, Never>?
    private var navTask: Task<Void, Never>?
    private var lastState: JobState = .empty

    public init(engine: any EngineProvider, file: SpotFile? = nil, solutionURL: URL? = nil) {
        self.engine = engine
        self.file = file
        self.solutionURL = solutionURL
        if solutionURL != nil { tab = .browser }
        let d = UserDefaults.standard
        performance = PerformanceProfile(rawValue: d.string(forKey: Pref.performance) ?? "") ?? .balanced
        backend = d.string(forKey: Pref.backend) ?? "hybrid"
    }

    // MARK: Job

    public var jobState: JobState { progress.state }
    /// A finished or stopped solve that is not saved (Save Solution… applies; rebuilding asks first, §2.2).
    public var hasUnsavedSolve: Bool {
        !isBrowseMode && (jobState == .stopped || jobState == .finished) && !solutionSaved
    }
    /// A solve is running or stopping; closing would discard it as well.
    public var isSolving: Bool { !isBrowseMode && (jobState == .running || jobState == .stopping) }
    /// Closing the window or quitting asks first (D25): an unsaved solve, or one still running (on S4 that
    /// can be many minutes of work).
    public var closeNeedsConfirmation: Bool { hasUnsavedSolve || isSolving }
    /// Asks before Build / Reset Solution discards an unsaved solve (§2.2). nil = an alert on the key
    /// window; tests inject an answer.
    public var confirmDiscard: ((@escaping @MainActor (CloseDecision) -> Void) -> Void)?

    public var spot: SpotSpec? { file?.document.spot }

    var engineOptions: EngineOptions {
        let d = UserDefaults.standard
        let iso = d.object(forKey: Pref.isomorphism) as? Bool ?? true
        return EngineOptions(engineID: engine.info.id, threads: d.integer(forKey: Pref.threads), performance: performance,
                             engineJSON: #"{"backend":"\#(backend)","isomorphism":\#(iso)}"#)
    }
    var targets: SolveTargets {
        let d = UserDefaults.standard
        let t = file?.document.targets
        return SolveTargets(targetMetric: t?.targetMetric ?? (d.object(forKey: Pref.accuracy) as? Double ?? 0.3),
                            maxIterations: t?.maxIterations ?? d.integer(forKey: Pref.maxIterations),
                            maxSeconds: t?.maxSeconds ?? 0)
    }

    public func build() {
        guard let spot else { return }
        do {
            if job == nil { job = try engine.makeJob() }
            source = nil
            nav = nil
            try job!.build(spot, engineOptions)
            solutionSaved = false
            startPolling()
        } catch { report(error) }
    }
    public func go() {
        guard let job else { return }
        do { try job.go(targets); solutionSaved = false; startPolling() } catch { report(error) }
    }
    public func stop() {
        do { try job?.stop(); pollOnce() } catch { report(error) }
    }
    public func refreshValues() {
        do { try job?.requestValuePass(); reloadNode() } catch { report(error) }
    }
    public func setPerformance(_ p: PerformanceProfile) {
        performance = p
        job?.setPerformance(p, threads: nil)
    }

    /// Build / Reset Solution: over an unsaved solve, asks "Save Solution… / Cancel / Discard and Rebuild".
    func buildConfirmingDiscard() {
        guard hasUnsavedSolve else { build(); return }
        let ask = confirmDiscard ?? Workspace.discardAlert
        ask { [weak self] d in
            guard let self else { return }
            switch d {
            case .cancel: break
            case .discard: self.build()
            case .save: Task { @MainActor in if await self.saveSolutionInteractively() { self.build() } }
            }
        }
    }

    static func discardAlert(_ done: @escaping @MainActor (CloseDecision) -> Void) {
        let a = NSAlert()
        a.messageText = "Save the solution before rebuilding?"
        a.informativeText = "Rebuilding the tree discards the current solve, which is not saved."
        a.addButton(withTitle: "Save Solution…")
        a.addButton(withTitle: "Cancel")
        a.addButton(withTitle: "Discard and Rebuild")
        a.buttons[2].hasDestructiveAction = true
        if let w = NSApp.keyWindow, w.attachedSheet == nil {
            a.beginSheetModal(for: w) { r in MainActor.assumeIsolated { done(CloseGuardCoordinator.decision(r)) } }
        } else {
            done(CloseGuardCoordinator.decision(a.runModal()))
        }
    }

    /// Close guard "Stop and Save…": stops a running solve, waits for Stopped, then Save Solution….
    public func stopAndSaveInteractively() async -> Bool {
        if isSolving {
            stop()
            for _ in 0..<600 where !(jobState == .stopped || jobState == .finished || jobState == .failed) {
                try? await Task.sleep(for: .milliseconds(50))
                pollOnce()
            }
        }
        return await saveSolutionInteractively()
    }

    func report(_ e: SolverError) { statusMessage = e.message.isEmpty ? "\(e.code)" : e.message }

    /// Reads progress now (after a command), then keeps the 10 Hz / 1 Hz poll going.
    private func startPolling() {
        pollOnce()
        guard poller == nil else { return }
        poller = Task { @MainActor [weak self] in
            while !Task.isCancelled {
                guard let self, let job = self.job else { return }
                let p = job.progress(logCursor: self.progress.snapshot.logCursor)
                self.progress.apply(p)
                self.stateChanged(p.state)
                let busy = [.building, .running, .stopping].contains(p.state)
                try? await Task.sleep(for: busy ? .milliseconds(100) : .seconds(1))
            }
        }
    }

    private func pollOnce() {
        guard let job else { return }
        let p = job.progress(logCursor: progress.snapshot.logCursor)
        progress.apply(p)
        stateChanged(p.state)
    }

    private func stateChanged(_ s: JobState) {
        guard s != lastState else { return }
        let old = lastState
        lastState = s
        if JobStateMachine.solutionAvailable(s), let sol = job?.solution {
            let fresh = source == nil || old == .running || old == .stopping || old == .building
            source = sol
            if fresh { reloadNode() }
        } else if !JobStateMachine.solutionAvailable(s) {
            source = nil
            nav = nil
        }
        if s == .failed, let e = progress.snapshot.error { report(e) }
    }

    /// Window closing: stop polling and free the arena (gui.md §3.7).
    public func shutdown() {
        poller?.cancel(); poller = nil
        navTask?.cancel()
        job?.close()
        job = nil
        source = nil
    }

    // MARK: Solution files

    /// Browse mode: probe and open the `.isol` off the main actor (D24).
    public func openSolution() async {
        guard let url = solutionURL else { return }
        do throws(SolverError) {
            let probe = try await engine.probe(url)
            statusMessage = "Opening needs \(NumberFormat().bytes(probe.openBytes))"
            source = try await engine.open(url)
            statusMessage = nil
            reloadNode()
        } catch { report(error) }
    }

    /// File ▸ Save Solution… (Standard, v0.1): save panel, Job.save, then the spot document records it.
    @discardableResult
    public func saveSolutionInteractively() async -> Bool {
        guard let job, jobState == .stopped || jobState == .finished else { return false }
        let panel = NSSavePanel()
        panel.allowedContentTypes = [.isol]
        panel.nameFieldStringValue = (file?.document.name ?? "solution").replacingOccurrences(of: "/", with: "-") + ".isol"
        let solutions = libraryRoot.appendingPathComponent("Solutions", isDirectory: true)
        try? FileManager.default.createDirectory(at: solutions, withIntermediateDirectories: true)
        panel.directoryURL = solutions
        guard panel.runModal() == .OK, let url = panel.url else { return false }
        do throws(SolverError) {
            let ref = try await job.save(to: url, mode: .standard)
            solutionSaved = true
            file?.update(actionName: "Save Solution", undoManager: undoManager) { d in
                d.solutions = (d.solutions ?? []) + [SpotDocument.SavedSolution(
                    file: url.path, solutionID: ref.id, mode: ref.mode, metric: progress.exploitability)]
            }
            return true
        } catch {
            report(error)
            return false
        }
    }

    var libraryRoot: URL {
        URL(fileURLWithPath: UserDefaults.standard.string(forKey: Pref.libraryRoot) ?? Preferences.defaultLibraryRoot.path)
    }

    /// Browse mode ▸ Edit Spot as New…: the solution's spot as a new document.
    public func spotDocumentForNew() -> SpotDocument? {
        if let f = file { return f.document }
        guard let json = source?.info.spotJSON, let spec = try? JSONDecoder().decode(SpotSpec.self, from: Data(json.utf8))
        else { return nil }
        return SpotDocument(name: solutionURL?.deletingPathExtension().lastPathComponent, spot: spec)
    }

    // MARK: Navigation (scaffold; U4a replaces it with BrowserModel)

    public func go(to p: NodePath, record: Bool = true) {
        if record {
            history = Array(history.prefix(historyIndex + 1)) + [p]
            historyIndex = history.count - 1
        }
        actionFilter = []
        reloadNode()
    }
    public func back() { if historyIndex > 0 { historyIndex -= 1; reloadNode() } }
    public func forward() { if historyIndex + 1 < history.count { historyIndex += 1; reloadNode() } }
    public func take(_ action: ActionDescriptor, at node: NodePath) {
        go(to: node.appending(NodePath.parse(action.token)?.first ?? .action(seat: nil, .check)))
    }
    public func take(actionIndex i: Int) {
        guard let h = nav?.node.header, h.actions.indices.contains(i) else { return }
        take(h.actions[i], at: h.path)
    }

    public func reloadNode() {
        guard let source else { return }
        let request = NodeRequest(path: path, fields: .all)
        navTask?.cancel()
        navigating = true
        navTask = Task { @MainActor [weak self] in
            do throws(SolverError) {
                let n = try await source.navigate(request)
                guard let self, !Task.isCancelled else { return }
                self.nav = n
                self.navigating = false
                self.statusMessage = nil
                self.grid.pinned = nil
            } catch {
                guard let self, !Task.isCancelled else { return }
                self.navigating = false
                if error.code != .cancelled { self.report(error) }
            }
        }
    }

    // MARK: Menu routing (gui.md §2.12: disabled, never hidden)

    public func can(_ c: AppCommand) -> Bool {
        let s = jobState
        let hasNode = nav != nil
        let browsingKeys = tab == .browser && !textInputActive && hasNode
        switch c {
        case .tabTree, .tabBrowser: return true
        case .saveSolution: return !isBrowseMode && (s == .stopped || s == .finished)
        case .editSpotAsNew: return isBrowseMode && source != nil
        case .viewStrategy, .viewStrategyEV, .viewEV, .viewEquity, .viewRange,
             .gridActor, .gridOOP, .gridIP, .cycleGridPlayer, .unitsChips, .unitsPot, .unitsBB, .cycleUnits,
             .showFoldedHands, .cellFull, .cellFillHeight, .panelNode, .panelComboDetail, .panelDock,
             .zoomIn, .zoomOut, .showLog:
            return true
        case .back: return historyIndex > 0 && source != nil
        case .forward: return historyIndex + 1 < history.count && source != nil
        case .root: return browsingKeys && !path.isRoot
        case .upOneNode: return browsingKeys && !path.isRoot
        case .takeAction: return browsingKeys && !(nav?.node.header.actions.isEmpty ?? true)
        case .goToNode: return source != nil
        case .clearSelection: return tab == .browser && (grid.pinned != nil || !grid.selection.isEmpty || !actionFilter.isEmpty)
        case .refreshValues: return s == .running || s == .stopped || s == .finished
        case .buildTree: return !isBrowseMode && spot != nil && JobStateMachine.transition(s, .build).accepted
        case .go: return !isBrowseMode && job != nil && [.ready, .stopped].contains(s)
        case .stop: return s == .running
        case .resetSolution: return !isBrowseMode && [.stopped, .finished, .ready].contains(s)
        case .perfBackground, .perfBalanced, .perfMax: return !isBrowseMode
        case .backendHybrid, .backendCPU: return !isBrowseMode && ![.building, .running, .stopping].contains(s)
        case .copyConfig: return spot != nil
        case .keyboardShortcuts, .numbersHelp, .help, .newSpot, .newFromTemplate, .openFile, .saveSpot: return true
        // Owned by later packages (U3: ranges, config paste; U4a: vertical browsing, card picker) or versions.
        case .nextRank, .previousRank, .nextSuit, .previousSuit, .outerNextRank, .outerPreviousRank,
             .outerNextSuit, .outerPreviousSuit, .chooseCard, .loadRange, .saveRangeAs, .pasteConfig:
            return false
        default: return false   // v0.2 / v0.3 items: disabled, never hidden
        }
    }

    /// Whether a toggle-like command is currently on (menu checkmarks).
    public func isOn(_ c: AppCommand) -> Bool? {
        switch c {
        case .tabTree: tab == .tree
        case .tabBrowser: tab == .browser
        case .viewStrategy: viewMode == .strategy
        case .viewStrategyEV: viewMode == .strategyEV
        case .viewEV: viewMode == .ev
        case .viewEquity: viewMode == .equity
        case .viewEQR: viewMode == .eqr
        case .viewRange: viewMode == .range
        case .viewCompareEV: viewMode == .compareEV
        case .gridActor: gridSelection == .actor
        case .gridOOP: gridSelection == .seat(0)
        case .gridIP: gridSelection == .seat(1)
        case .gridBoth: gridSelection == .all
        case .unitsChips: units == .chips
        case .unitsPot: units == .pot
        case .unitsBB: units == .bb
        case .showFoldedHands: showFoldedHands
        case .cellFull: cellWeight == .none
        case .cellFillHeight: cellWeight == .fillHeight
        case .panelNode: panels.node
        case .panelComboDetail: panels.comboDetail
        case .panelDock: panels.dock
        case .perfBackground: performance == .background
        case .perfBalanced: performance == .balanced
        case .perfMax: performance == .max
        case .backendHybrid: backend == "hybrid"
        case .backendCPU: backend == "cpu"
        case .showLog: showLog
        default: nil
        }
    }

    public func perform(_ c: AppCommand) {
        guard can(c) else { return }
        switch c {
        case .tabTree: tab = .tree
        case .tabBrowser: tab = .browser
        case .viewStrategy: viewMode = .strategy
        case .viewStrategyEV: viewMode = .strategyEV
        case .viewEV: viewMode = .ev
        case .viewEquity: viewMode = .equity
        case .viewRange: viewMode = .range
        case .gridActor: gridSelection = .actor
        case .gridOOP: gridSelection = .seat(0)
        case .gridIP: gridSelection = .seat(1)
        case .cycleGridPlayer:
            gridSelection = switch gridSelection { case .actor: .seat(0); case .seat(0): .seat(1); default: .actor }
        case .unitsChips: units = .chips
        case .unitsPot: units = .pot
        case .unitsBB: units = .bb
        case .cycleUnits: units = switch units { case .chips: .pot; case .pot: .bb; case .bb: .chips }
        case .showFoldedHands: showFoldedHands.toggle()
        case .cellFull: cellWeight = .none
        case .cellFillHeight: cellWeight = .fillHeight
        case .panelNode: panels.node.toggle()
        case .panelComboDetail: panels.comboDetail.toggle()
        case .panelDock: panels.dock.toggle()
        case .zoomIn: zoom = min(2, zoom + 0.1)
        case .zoomOut: zoom = max(0.6, zoom - 0.1)
        case .back: back()
        case .forward: forward()
        case .root: go(to: .root)
        case .upOneNode: if let p = path.parent { go(to: p) }
        case .clearSelection:
            if !grid.clear() { actionFilter = [] }
        case .refreshValues: refreshValues()
        case .buildTree: buildConfirmingDiscard()
        case .go: go()
        case .stop: stop()
        case .resetSolution: buildConfirmingDiscard()
        case .perfBackground: setPerformance(.background)
        case .perfBalanced: setPerformance(.balanced)
        case .perfMax: setPerformance(.max)
        case .backendHybrid: backend = "hybrid"
        case .backendCPU: backend = "cpu"
        case .showLog: showLog.toggle(); tab = .tree
        case .saveSolution: Task { await saveSolutionInteractively() }
        case .copyConfig:
            if let f = file, let data = try? SpotFile.encode(f.document) {
                NSPasteboard.general.clearContents()
                NSPasteboard.general.setString(String(decoding: data, as: UTF8.self), forType: .string)
                statusMessage = "Config copied"
            }
        default: break   // handled by the scene (new / open / windows) or not yet implemented
        }
    }
}
