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
    ],
    targets: [
        // Value types, protocols, codecs. No UI, no engine.
        .target(name: "SuiteCore"),
        // MockEngine / MockSolution over the C7 fixtures (apps/mac/Fixtures, linked in as resources).
        .target(name: "SuiteCoreTesting", dependencies: ["SuiteCore"], resources: [.copy("Fixtures")]),
        .target(name: "PokerUI", dependencies: ["SuiteCore"], swiftSettings: ui),
        .target(name: "SpotSetupFeature", dependencies: ["PokerUI", "SuiteCore"], swiftSettings: ui),
        .target(name: "BrowserFeature", dependencies: ["PokerUI", "SuiteCore"], swiftSettings: ui),
        .target(name: "LibraryFeature", dependencies: ["SuiteCore"], swiftSettings: ui),
        .target(name: "NodeLockFeature", dependencies: ["PokerUI", "SuiteCore"], swiftSettings: ui),
        .target(name: "ConsoleFeature", dependencies: ["PokerUI", "SuiteCore"], swiftSettings: ui),
        .target(name: "JobsFeature", dependencies: ["PokerUI", "SuiteCore"], swiftSettings: ui),
        .target(name: "StudyFeature", dependencies: ["BrowserFeature", "PokerUI", "SuiteCore"], swiftSettings: ui),
        .testTarget(name: "SuiteCoreTests", dependencies: ["SuiteCore", "SuiteCoreTesting"]),
    ]
)
