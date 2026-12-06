// AppComposition: the composition root (gui.md §3.2). The only place that names concrete engines; features
// receive `any EngineProvider`. No C++ interop here: SolverKit's public surface is pure Swift.
import Foundation
import SolverKit
import SuiteCore
import SuiteCoreTesting
import SpotSetupFeature
import BrowserFeature

public enum EngineChoice: Sendable {
    case real(engineID: String)
    case mock
}

public enum AppComposition {
    /// ISOLVER_MOCK_ENGINE=1 (UI tests, previews on machines without the engine) selects the mock.
    public static var defaultChoice: EngineChoice {
        ProcessInfo.processInfo.environment["ISOLVER_MOCK_ENGINE"] == "1" ? .mock : .real(engineID: "hu_postflop")
    }

    public static func engine(_ choice: EngineChoice = defaultChoice) throws(SolverError) -> any EngineProvider {
        switch choice {
        case .real(let id):
            guard let e = CxxEngine(engineID: id) else { throw SolverError(.notFound, "engine \(id) is not registered") }
            return e
        case .mock:
            do { return try MockEngine() } catch { throw SolverError(.internal, "mock fixtures: \(error)") }
        }
    }
}
