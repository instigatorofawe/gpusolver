// iSolver: the thin app target (gui.md §3.2). Everything lives in the packages: AppShell (scenes, menus,
// windows; SuiteKit) and AppComposition (engine choice; EngineKit). ISOLVER_MOCK_ENGINE=1 runs on the
// MockEngine fixtures.
import AppComposition
import AppKit
import AppShell
import SuiteCore
import SwiftUI

@main
struct ISolverApp: App {
    @NSApplicationDelegateAdaptor(ISolverAppDelegate.self) private var appDelegate
    private let engine = ISolverApp.makeEngine()

    var body: some Scene {
        ISolverScenes(engine: engine)
    }

    /// The real engine; if it cannot be created (engine not registered, no Metal device), the fixture-backed
    /// mock, with a warning on stderr (I1 replaces this with an error window).
    static func makeEngine() -> any EngineProvider {
        do {
            return try AppComposition.engine()
        } catch {
            FileHandle.standardError.write(Data("iSolver: \(error.message); using the mock engine\n".utf8))
            do { return try AppComposition.engine(.mock) } catch { fatalError("no engine: \(error.message)") }
        }
    }
}
