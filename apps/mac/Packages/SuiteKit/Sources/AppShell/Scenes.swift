// The app's scenes (gui.md §2.2): Spot windows for `.ispot` documents, browse-mode windows for `.isol`
// solutions (DocumentGroup(viewing:), D24), the Keyboard Shortcuts window (⌘/), the numbers help, and
// Settings (⌘,). The Xcode app target's @main returns `ISolverScenes(engine:)`; later scenes (Library v0.2,
// Node Locking / Console / Job Queue v0.3, Study v0.4+) are added here.
import SwiftUI
import SuiteCore

public struct ISolverScenes: Scene {
    let engine: any EngineProvider

    /// - Parameter engine: the engine every window uses (AppComposition picks the real one or the mock).
    public init(engine: any EngineProvider) { self.engine = engine }

    public var body: some Scene {
        DocumentGroup(newDocument: { SpotFile() }) { cfg in
            SpotWindow(file: cfg.document, engine: engine)
        }
        .commands { ISolverCommands() }
        .defaultSize(width: 1400, height: 900)

        DocumentGroup(viewing: SolutionFile.self) { cfg in
            SolutionWindow(url: cfg.fileURL, filename: cfg.document.filename, engine: engine)
        }
        .defaultSize(width: 1400, height: 900)

        Window("Keyboard Shortcuts", id: "shortcuts") { CheatSheet() }
            .commandsRemoved()   // listed in the Help menu (⌘/), not the Window menu
            .defaultSize(width: 620, height: 720)

        Window("What the Numbers Mean", id: "numbers") { NumbersHelp() }
            .commandsRemoved()
            .defaultSize(width: 620, height: 520)

        Settings { SettingsView() }
    }
}
