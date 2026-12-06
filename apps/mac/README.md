# iSolver (macOS app)

Design: `docs/design/gui.md` (§3.2 modules, §6.2 packages; deviations in Appendix B).

| Path | What |
|---|---|
| `Packages/SuiteKit` | pure Swift: SuiteCore, SuiteCoreTesting (MockEngine), PokerUI, AppShell, features, GridBench |
| `Packages/EngineKit` | SolverKit (C++ interop), AppComposition, SolverKitSmoke; needs the engine xcframework |
| `iSolver.xcodeproj`, `iSolver/` | thin app target: `@main` over `AppShell.ISolverScenes`, Info.plist, xcconfig |

Build and run:

```sh
apps/mac/scripts/build-app.sh                       # engine xcframework, then xcodebuild into build/xcode
ISOLVER_MOCK_ENGINE=1 open build/xcode/Build/Products/Debug/iSolver.app   # MockEngine fixtures
apps/mac/scripts/menu_audit.sh                      # fails on a key equivalent used twice
(cd apps/mac/Packages/SuiteKit && swift test && swift run -c release GridBench)
apps/mac/scripts/smoke.sh                           # import rules, SuiteKit tests, engine, binding smoke
```

Signing is ad-hoc by default. For a stable Apple Development identity create the git-ignored
`iSolver/Local.xcconfig` (see the comment in `iSolver/iSolver.xcconfig`).
