#!/bin/sh
# Menu-bar audit of the built app (gui.md §2.12): launches iSolver on the mock engine with
# ISOLVER_MENU_AUDIT, which writes every key equivalent to a JSON report and exits 2 when one is used twice.
#   APP (default <repo>/build/xcode/Build/Products/Debug/iSolver.app)  OUT (default <repo>/build/menu_audit.json)
set -eu
repo=$(cd "$(dirname "$0")/../../.." && pwd)
app="${APP:-$repo/build/xcode/Build/Products/Debug/iSolver.app}"
out="${OUT:-$repo/build/menu_audit.json}"
ISOLVER_MOCK_ENGINE=1 ISOLVER_MENU_AUDIT="$out" "$app/Contents/MacOS/iSolver"
echo "menu_audit: report in $out"
