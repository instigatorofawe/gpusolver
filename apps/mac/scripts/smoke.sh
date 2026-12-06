#!/bin/sh
# W0 smoke: import rules, SuiteKit tests, xcframework, EngineKit build and the C1 binding smoke run.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
"$here/check_imports.sh"
(cd "$here/../Packages/SuiteKit" && swift test)
[ "${SKIP_ENGINE_BUILD:-0}" = 1 ] || "$here/build-engine.sh"
(cd "$here/../Packages/EngineKit" && swift build && swift run SolverKitSmoke "$repo/schemas/examples/S3_QsJh2h.ispot")
