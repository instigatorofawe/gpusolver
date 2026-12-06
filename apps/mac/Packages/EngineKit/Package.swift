// swift-tools-version: 6.2
// EngineKit: the engine side of iSolver (docs/design/gui.md §3.2, §3.9). Split from SuiteKit because a
// missing local binaryTarget makes SwiftPM reject the whole package, and SuiteKit must build, test and
// preview without the engine xcframework (deviation D-W0-1, gui.md Appendix C).
//
// Only SolverKit (and the SolverKitSmoke binding test) enable C++ interop. SolverKit imports GpusolverAPI
// with `internal import`, so its public surface is pure Swift and AppComposition / the app need no interop.
// Build the xcframework first: apps/mac/scripts/build-engine.sh.
import PackageDescription

let cxx: [SwiftSetting] = [.interoperabilityMode(.Cxx)]   // C++20 via cxxLanguageStandard

let package = Package(
    name: "EngineKit",
    platforms: [.macOS(.v26)],
    products: [
        .library(name: "SolverKit", targets: ["SolverKit"]),
        .library(name: "AppComposition", targets: ["AppComposition"]),
        .executable(name: "SolverKitSmoke", targets: ["SolverKitSmoke"]),
    ],
    dependencies: [.package(path: "../SuiteKit")],
    targets: [
        .binaryTarget(name: "GpusolverAPI", path: "../../../../build/xcf/GpusolverAPI.xcframework"),
        // CxxEngine / CxxJob / CxxSolution: C1 -> SuiteCore conversions, typed errors, watermark queries.
        .target(name: "SolverKit",
                dependencies: ["GpusolverAPI", .product(name: "SuiteCore", package: "SuiteKit")],
                swiftSettings: cxx + [.unsafeFlags(["-enable-library-evolution"])]),
        // Composition root: picks the engine (real or mock) and hands protocols to the features.
        .target(name: "AppComposition",
                dependencies: ["SolverKit",
                               .product(name: "SuiteCore", package: "SuiteKit"),
                               .product(name: "SuiteCoreTesting", package: "SuiteKit"),
                               .product(name: "SpotSetupFeature", package: "SuiteKit"),
                               .product(name: "BrowserFeature", package: "SuiteKit")],
                swiftSettings: [.defaultIsolation(MainActor.self)]),
        // C1 binding smoke test (gui.md §6 C1): calls every factory, navigate, cancel_before and copies a
        // vector through __dataUnsafe, directly on the C++ API, then the same through SolverKit.
        .executableTarget(name: "SolverKitSmoke",
                          dependencies: ["GpusolverAPI", "SolverKit",
                                         .product(name: "SuiteCore", package: "SuiteKit")],
                          swiftSettings: cxx),
    ],
    cxxLanguageStandard: .cxx20
)
