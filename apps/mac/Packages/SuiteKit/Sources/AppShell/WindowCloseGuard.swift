// WindowCloseGuard (gui.md D25, §3.5; U1 AppKit bridge): DocumentGroup has no should-close hook, so closing
// a Spot window whose job holds an unsaved solve (Running / Stopping, or Stopped / Finished and not saved)
// asks "Save Solution…" ("Stop and Save…" while running), "Don't Save" or "Cancel". The guard finds the hosting NSWindow through an NSViewRepresentable and puts a
// proxy in front of the window's delegate: `windowShouldClose` asks, every other delegate message goes to
// the original (SwiftUI's) delegate. Quit asks the same question for every such window
// (ISolverAppDelegate.applicationShouldTerminate).
import AppKit
import SwiftUI

public enum CloseDecision: Sendable { case save, discard, cancel }

/// The close logic of one window (testable without SwiftUI).
@MainActor
public final class CloseGuardCoordinator: NSObject, NSWindowDelegate {
    /// True when closing would lose a solve.
    public var needsConfirmation: () -> Bool
    /// Saves the solution (e.g. a save panel then Job.save); true on success.
    public var save: () async -> Bool
    /// Asks the user; the default shows a sheet on the window. Tests inject an answer.
    public var ask: (NSWindow, @escaping @MainActor (CloseDecision) -> Void) -> Void
    /// Name for the alert ("QsJh2h SRP").
    public var documentName: () -> String
    /// The solve is still running: the alert offers "Stop and Save…" (and `save` stops first).
    public var isRunning: () -> Bool = { false }

    public private(set) weak var window: NSWindow?
    /// SwiftUI's delegate; read by the (nonisolated) forwarding overrides, written only on the main thread.
    nonisolated(unsafe) private weak var original: NSWindowDelegate?
    private var bypass = false

    public init(needsConfirmation: @escaping () -> Bool = { false }, save: @escaping () async -> Bool = { false },
                documentName: @escaping () -> String = { "this spot" },
                ask: ((NSWindow, @escaping @MainActor (CloseDecision) -> Void) -> Void)? = nil) {
        self.needsConfirmation = needsConfirmation
        self.save = save
        self.documentName = documentName
        self.ask = ask ?? CloseGuardCoordinator.sheet
        super.init()
    }

    /// Puts the proxy in front of the window's delegate (again, if something replaced it).
    public func install(on window: NSWindow) {
        if self.window === window, window.delegate === self { return }
        self.window = window
        if window.delegate !== self { original = window.delegate }
        window.delegate = self
        CloseGuardRegistry.shared.register(self)
    }

    public func windowShouldClose(_ sender: NSWindow) -> Bool {
        if bypass || !needsConfirmation() {
            bypass = false
            return original?.windowShouldClose?(sender) ?? true
        }
        ask(sender) { [weak self] decision in self?.resolve(decision, window: sender) }
        return false
    }

    func resolve(_ d: CloseDecision, window: NSWindow) {
        switch d {
        case .cancel: break
        // performClose is ignored while the alert sheet is still attached: close on the next turn.
        case .discard: Task { @MainActor in self.closeBypassing(window) }
        case .save:
            Task { @MainActor in if await self.save() { self.closeBypassing(window) } }
        }
    }

    /// Closes without asking again (the document may still ask about its own unsaved edits). For document
    /// windows performClose reaches windowShouldClose asynchronously (NSDocument's close check), so the
    /// bypass is consumed by the next windowShouldClose rather than reset here.
    public func closeBypassing(_ window: NSWindow) {
        bypass = true
        window.performClose(nil)
    }

    // Forward every other NSWindowDelegate message to the original delegate.
    nonisolated public override func responds(to s: Selector!) -> Bool {
        super.responds(to: s) || (original?.responds(to: s) ?? false)
    }
    nonisolated public override func forwardingTarget(for s: Selector!) -> Any? {
        if let o = original, o.responds(to: s) { return o }
        return super.forwardingTarget(for: s)
    }

    /// The window is still open, so quitting would lose its solve: shown (a background tab counts as
    /// visible) or minimized (a miniaturized window reports isVisible == false).
    public static func isOpen(_ w: NSWindow?) -> Bool {
        guard let w else { return false }
        return w.isVisible || w.isMiniaturized
    }

    static func sheet(_ window: NSWindow, _ done: @escaping @MainActor (CloseDecision) -> Void) {
        let running = (window.delegate as? CloseGuardCoordinator)?.isRunning() ?? false
        alert(for: nil, running: running).beginSheetModal(for: window) { r in
            MainActor.assumeIsolated { done(decision(r)) }
        }
    }
    static func alert(for name: String?, running: Bool = false) -> NSAlert {
        let a = NSAlert()
        if running {
            a.messageText = name.map { "Stop the solve of “\($0)” and save it before closing?" }
                ?? "Stop the solve and save it before closing?"
            a.informativeText = "The solve is still running. Without saving, it has to be solved again."
        } else {
            a.messageText = name.map { "Save the solution of “\($0)” before closing?" } ?? "Save the solution before closing?"
            a.informativeText = "The solve is not saved. Without saving, it has to be solved again."
        }
        a.addButton(withTitle: running ? "Stop and Save…" : "Save Solution…")
        a.addButton(withTitle: "Cancel")
        a.addButton(withTitle: "Don’t Save")
        a.buttons[2].hasDestructiveAction = true
        return a
    }
    static func decision(_ r: NSApplication.ModalResponse) -> CloseDecision {
        switch r {
        case .alertFirstButtonReturn: .save
        case .alertThirdButtonReturn: .discard
        default: .cancel
        }
    }
}

/// Every installed guard (weak), for the quit check.
@MainActor
public final class CloseGuardRegistry {
    public static let shared = CloseGuardRegistry()
    private var guards: [WeakGuard] = []
    struct WeakGuard { weak var value: CloseGuardCoordinator? }

    func register(_ g: CloseGuardCoordinator) {
        guards.removeAll { $0.value == nil || $0.value === g }
        guards.append(WeakGuard(value: g))
    }
    /// Guards of open windows that would lose a solve. A minimized window (isVisible == false) or one in a
    /// background tab still counts: quitting would lose its solve as well.
    public var pending: [CloseGuardCoordinator] {
        guards.compactMap(\.value).filter { CloseGuardCoordinator.isOpen($0.window) && $0.needsConfirmation() }
    }

    /// Quit: asks per window (Save Solution… / Don't Save / Cancel); Cancel stops the quit.
    public func reviewForTermination(ask: ((CloseGuardCoordinator) async -> CloseDecision)? = nil) async -> Bool {
        for g in pending {
            let d: CloseDecision
            if let ask { d = await ask(g) } else {
                if let w = g.window {
                    if w.isMiniaturized { w.deminiaturize(nil) }
                    w.makeKeyAndOrderFront(nil)
                }
                d = CloseGuardCoordinator.decision(
                    CloseGuardCoordinator.alert(for: g.documentName(), running: g.isRunning()).runModal())
            }
            switch d {
            case .cancel: return false
            case .discard: continue
            case .save: if !(await g.save()) { return false }
            }
        }
        return true
    }
}

/// Attach to a Spot window's content: `.background(WindowCloseGuard(coordinator))`.
public struct WindowCloseGuard: NSViewRepresentable {
    let coordinator: CloseGuardCoordinator
    public init(_ coordinator: CloseGuardCoordinator) { self.coordinator = coordinator }

    public func makeNSView(context: Context) -> WindowFinder {
        let v = WindowFinder()
        v.onWindow = { [coordinator] w in coordinator.install(on: w) }
        return v
    }
    public func updateNSView(_ v: WindowFinder, context: Context) {
        if let w = v.window { coordinator.install(on: w) }   // re-install if the delegate was replaced
    }

    public final class WindowFinder: NSView {
        var onWindow: ((NSWindow) -> Void)?
        public override func viewDidMoveToWindow() {
            super.viewDidMoveToWindow()
            if let w = window { onWindow?(w) }
        }
    }
}

/// App delegate for the quit check (`@NSApplicationDelegateAdaptor(ISolverAppDelegate.self)` in the app).
@MainActor
public final class ISolverAppDelegate: NSObject, NSApplicationDelegate {
    public override init() { super.init() }

    public func applicationWillFinishLaunching(_ notification: Notification) {
        Pref.register()
    }

    public func applicationDidFinishLaunching(_ notification: Notification) {
        MenuAudit.runIfRequested()
    }

    public func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        guard !CloseGuardRegistry.shared.pending.isEmpty else { return .terminateNow }
        Task { @MainActor in
            let ok = await CloseGuardRegistry.shared.reviewForTermination()
            sender.reply(toApplicationShouldTerminate: ok)
        }
        return .terminateLater
    }
}
