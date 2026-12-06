#!/bin/sh
# Builds iSolver.app (gui.md §6.2 U1): engine xcframework first (EngineKit needs it to resolve), then the
# Xcode project into <repo>/build/xcode.
#   CONFIG (default Debug)  JOBS (default 8)  ISOLVER_SKIP_ENGINE_BUILD=1 skips the engine
# The app ends up at build/xcode/Build/Products/$CONFIG/iSolver.app.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
[ "${ISOLVER_SKIP_ENGINE_BUILD:-0}" = 1 ] || "$here/build-engine.sh"
xcodebuild -project "$here/../iSolver.xcodeproj" -scheme iSolver -configuration "${CONFIG:-Debug}" \
  -derivedDataPath "$repo/build/xcode" -jobs "${JOBS:-8}" ISOLVER_SKIP_ENGINE_BUILD=1 build
