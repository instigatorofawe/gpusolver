#!/bin/sh
# Import rules of the iSolver Swift modules (gui.md §3.2, contract C3). Exit 1 on a violation.
#   1. Only SolverKit (and the SolverKitSmoke binding test) import GpusolverAPI / enable C++ interop.
#   2. SolverKit imports GpusolverAPI with `internal import` (its public surface stays pure Swift).
#   3. SuiteCore imports no UI framework and no other iSolver module.
#   4. Feature modules and PokerUI never import SolverKit or AppComposition; SuiteCoreTesting is for
#      tests, previews and AppComposition only (features may use it in #Preview code under #if DEBUG).
#   5. Only AppComposition imports SolverKit.
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
suite="$here/Packages/SuiteKit"
engine="$here/Packages/EngineKit"
fail=0
bad() { echo "check_imports: $*" >&2; fail=1; }

for f in $(find "$suite" "$engine" -name '*.swift' -not -path '*/.build/*' -not -name Package.swift); do
  case "$f" in
    */Sources/SolverKit/*|*/Sources/SolverKitSmoke/*) ;;
    *) grep -nE '^[[:space:]]*(@_implementationOnly |internal |public |package )?import[[:space:]]+GpusolverAPI' "$f" >/dev/null &&
         bad "$f imports GpusolverAPI (only SolverKit may)";;
  esac
  case "$f" in
    */Sources/SolverKit/*)
      grep -nE '^[[:space:]]*(public |@_exported )?import[[:space:]]+GpusolverAPI' "$f" >/dev/null &&
        bad "$f: SolverKit must use 'internal import GpusolverAPI'";;
  esac
  case "$f" in
    */Sources/SuiteCore/*)
      grep -nE '^[[:space:]]*import[[:space:]]+(SwiftUI|AppKit|UIKit|PokerUI|SolverKit|SuiteCoreTesting|[A-Za-z]+Feature)\b' "$f" &&
        bad "$f: SuiteCore must not import UI or other iSolver modules";;
    */Sources/PokerUI/*|*/Sources/*Feature/*)
      grep -nE '^[[:space:]]*import[[:space:]]+(SolverKit|AppComposition|GpusolverAPI)\b' "$f" &&
        bad "$f: UI modules depend on SuiteCore protocols only";;
  esac
  case "$f" in
    */Sources/AppComposition/*|*/Sources/SolverKit/*|*/Sources/SolverKitSmoke/*) ;;
    *) grep -nE '^[[:space:]]*import[[:space:]]+SolverKit\b' "$f" && bad "$f imports SolverKit (only AppComposition may)";;
  esac
done

# Interop flags: only the SolverKit and SolverKitSmoke targets in EngineKit, none in SuiteKit.
grep -n 'interoperabilityMode' "$suite/Package.swift" && bad "SuiteKit enables C++ interop"
n=$(grep -c 'swiftSettings: cxx' "$engine/Package.swift" || true)
[ "$n" -eq 2 ] || bad "EngineKit: expected exactly 2 targets with C++ interop (SolverKit, SolverKitSmoke), found $n"

[ $fail -eq 0 ] && echo "check_imports: ok"
exit $fail
