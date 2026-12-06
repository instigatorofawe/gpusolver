// swift-tools-version: 6.2
// SuiteKit: the pure-Swift modules of iSolver (docs/design/gui.md §3.2). No module here enables C++
// interop; the engine wrapper (SolverKit) and the composition root live in ../EngineKit, so this package
// builds, tests and previews without the engine xcframework.
import PackageDescription

let ui: [SwiftSetting] = [.defaultIsolation(MainActor.self)]

let package = Package(
    name: "SuiteKit",
    platforms: [.macOS(.v26)],
    products: [
        .library(name: "SuiteCore", targets: ["SuiteCore"]),
        .library(name: "SuiteCoreTesting", targets: ["SuiteCoreTesting"]),
        .library(name: "PokerUI", targets: ["PokerUI"]),
        .library(name: "SpotSetupFeature", targets: ["SpotSetupFeature"]),
        .library(name: "BrowserFeature", targets: ["BrowserFeature"]),
        .library(name: "LibraryFeature", targets: ["LibraryFeature"]),
        .library(name: "NodeLockFeature", targets: ["NodeLockFeature"]),
        .library(name: "ConsoleFeature", targets: ["ConsoleFeature"]),
        .library(name: "JobsFeature", targets: ["JobsFeature"]),
        .library(name: "StudyFeature", targets: ["StudyFeature"]),
        .library(name: "AppShell", targets: ["AppShell"]),
        .executable(name: "GridBench", targets: ["GridBench"]),
    ],
    targets: [
        // Value types, protocols, codecs. No UI, no engine.
        .target(name: "SuiteCore"),
        // MockEngine / MockSolution over the C7 fixtures (apps/mac/Fixtures, linked in as resources).
        .target(name: "SuiteCoreTesting", dependencies: ["SuiteCore"], resources: [.copy("Fixtures")]),
        // SuiteCoreTesting only for #Preview code inside `#if DEBUG` (check_imports.sh rule 4).
        .target(name: "PokerUI", dependencies: ["SuiteCore", "SuiteCoreTesting"], swiftSettings: ui),
        .target(name: "SpotSetupFeature", dependencies: ["PokerUI", "SuiteCore"], swiftSettings: ui),
        .target(name: "BrowserFeature", dependencies: ["PokerUI", "SuiteCore"], swiftSettings: ui),
        .target(name: "LibraryFeature", dependencies: ["SuiteCore"], swiftSettings: ui),
        .target(name: "NodeLockFeature", dependencies: ["PokerUI", "SuiteCore"], swiftSettings: ui),
        .target(name: "ConsoleFeature", dependencies: ["PokerUI", "SuiteCore"], swiftSettings: ui),
        .target(name: "JobsFeature", dependencies: ["PokerUI", "SuiteCore"], swiftSettings: ui),
        .target(name: "StudyFeature", dependencies: ["BrowserFeature", "PokerUI", "SuiteCore"], swiftSettings: ui),
        // U1 app shell: scenes, Spot window, menus and shortcut catalog, cheat sheet, Settings, the .ispot /
        // .isol documents and the AppKit bridges (SplitContainer, WindowCloseGuard, MenuAudit). Pure Swift:
        // the engine is injected (`any EngineProvider`), so it builds and tests without the xcframework
        // (deviation U1-1, gui.md Appendix B). The Xcode app target (apps/mac/iSolver) is a thin @main.
        .target(name: "AppShell",
                dependencies: ["SuiteCore", "SuiteCoreTesting", "PokerUI", "SpotSetupFeature", "BrowserFeature"],
                resources: [.copy("Templates")],   // symlink to schemas/examples (built-in spot templates)
                swiftSettings: ui),
        // Canvas redraw benchmark (gui.md §3.10): `swift run -c release GridBench`.
        .executableTarget(name: "GridBench", dependencies: ["PokerUI", "SuiteCore"], swiftSettings: ui),
        .testTarget(name: "SuiteCoreTests", dependencies: ["SuiteCore", "SuiteCoreTesting"]),
        .testTarget(name: "PokerUITests", dependencies: ["PokerUI", "SuiteCore", "SuiteCoreTesting"], swiftSettings: ui),
        .testTarget(name: "AppShellTests", dependencies: ["AppShell", "SuiteCore", "SuiteCoreTesting"], swiftSettings: ui),
    ]
)
