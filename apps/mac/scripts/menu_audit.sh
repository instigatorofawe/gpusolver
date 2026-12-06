#!/bin/sh
# Menu-bar audit of the built app (gui.md §2.12, U1-6): launches iSolver on the mock engine with
# ISOLVER_MENU_AUDIT. The app audits the menu bar at launch, with a new Spot window key, and in its Browser
# tab, writes every key equivalent to a JSON report keyed by state and exits 2 when one is used twice.
# The app is launched through `open` so that it activates and its Spot window becomes key (a binary started
# from a shell is often not activated); `open -W` does not pass the exit status on, so the app also writes it
# to <report>.exit.
#   APP (default <repo>/build/xcode/Build/Products/Debug/iSolver.app)  OUT (default <repo>/build/menu_audit.json)
set -eu
repo=$(cd "$(dirname "$0")/../../.." && pwd)
app="${APP:-$repo/build/xcode/Build/Products/Debug/iSolver.app}"
out="${OUT:-$repo/build/menu_audit.json}"
case "$out" in /*) ;; *) out="$PWD/$out" ;; esac
rm -f "$out" "$out.exit"
open -n -W --env ISOLVER_MOCK_ENGINE=1 --env ISOLVER_MENU_AUDIT="$out" "$app"
status=$(cat "$out.exit" 2>/dev/null || echo 5)
echo "menu_audit: report in $out (exit $status)"
exit "$status"
