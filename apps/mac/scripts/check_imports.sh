#!/bin/sh
# Import rules of the iSolver Swift modules (gui.md §3.2, contract C3). Exit 1 on a violation.
#   1. Only SolverKit (and the SolverKitSmoke binding test) import GpusolverAPI / enable C++ interop.
#   2. SolverKit imports GpusolverAPI with `internal import` (its public surface stays pure Swift).
#   3. SuiteCore imports no UI framework and no other iSolver module.
#   4. Feature modules, PokerUI, AppShell and GridBench never import SolverKit or AppComposition; SuiteCoreTesting is for
#      tests, previews and AppComposition only (features and PokerUI may import it only inside an
#      `#if DEBUG` block, for #Preview code; other library modules never).
#   5. Only AppComposition imports SolverKit.
# Every rule matches all import forms: access levels (`public import`, `internal import`, ...), attributes
# (`@preconcurrency import`, `@testable import`, `@_exported import`, ...) and kind imports
# (`import struct SwiftUI.Color`).
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
suite="$here/Packages/SuiteKit"
engine="$here/Packages/EngineKit"
fail=0
bad() { echo "check_imports: $*" >&2; fail=1; }

# Prefix of any import declaration, up to and including the space before the module name.
P='^[[:space:]]*(@[A-Za-z_]+(\([^)]*\))?[[:space:]]+)*((public|package|internal|fileprivate|private)[[:space:]]+)?import[[:space:]]+((typealias|struct|class|enum|protocol|let|var|func)[[:space:]]+)?'
# imports <file> <module regex>: prints matching import lines (with line numbers); status 0 if any.
imports() { grep -nE "$P($2)([.[:space:]]|\$)" "$1"; }

# Lines importing SuiteCoreTesting outside an `#if DEBUG` block (nesting-aware; `#else` of `#if DEBUG`
# counts as outside).
undebug_testing() {
  awk -v pat="$P(SuiteCoreTesting)([.[:space:]]|\$)" '
    /^[[:space:]]*#if[[:space:]]/ { d++; dbg[d] = ($0 ~ /^[[:space:]]*#if[[:space:]]+DEBUG[[:space:]]*(\/\/.*)?$/) ; next }
    /^[[:space:]]*#elseif[[:space:]]/ || /^[[:space:]]*#else([[:space:]]|$)/ { if (d > 0) dbg[d] = 0; next }
    /^[[:space:]]*#endif/ { if (d > 0) d--; next }
    $0 ~ pat { ok = 0; for (i = 1; i <= d; i++) if (dbg[i]) ok = 1; if (!ok) { print NR ": " $0; found = 1 } }
    END { exit found ? 0 : 1 }' "$1"
}

for f in $(find "$suite" "$engine" -name '*.swift' -not -path '*/.build/*' -not -name Package.swift); do
  case "$f" in
    */Sources/SolverKit/*|*/Sources/SolverKitSmoke/*) ;;
    *) imports "$f" GpusolverAPI >/dev/null && bad "$f imports GpusolverAPI (only SolverKit may)";;
  esac
  case "$f" in
    */Sources/SolverKit/*)
      imports "$f" GpusolverAPI | grep -vE '^[0-9]+:[[:space:]]*internal[[:space:]]+import[[:space:]]+GpusolverAPI([.[:space:]]|$)' &&
        bad "$f: SolverKit must use 'internal import GpusolverAPI'";;
  esac
  case "$f" in
    */Sources/SuiteCore/*)
      imports "$f" 'SwiftUI|AppKit|UIKit|Charts|PokerUI|SolverKit|SuiteCoreTesting|AppComposition|GpusolverAPI|[A-Za-z]+Feature' &&
        bad "$f: SuiteCore must not import UI or other iSolver modules";;
    */Sources/PokerUI/*|*/Sources/*Feature/*|*/Sources/AppShell/*|*/Sources/GridBench/*)
      imports "$f" 'SolverKit|AppComposition|GpusolverAPI' &&
        bad "$f: UI modules depend on SuiteCore protocols only"
      undebug_testing "$f" && bad "$f: SuiteCoreTesting may only be imported inside '#if DEBUG' (previews)";;
    */Sources/SolverKit/*)
      imports "$f" SuiteCoreTesting && bad "$f: SolverKit must not import SuiteCoreTesting";;
  esac
  case "$f" in
    */Sources/AppComposition/*|*/Sources/SolverKit/*|*/Sources/SolverKitSmoke/*) ;;
    *) imports "$f" SolverKit && bad "$f imports SolverKit (only AppComposition may)";;
  esac
done

# Interop flags: only the SolverKit and SolverKitSmoke targets in EngineKit, none in SuiteKit.
grep -n 'interoperabilityMode' "$suite/Package.swift" && bad "SuiteKit enables C++ interop"
n=$(grep -c 'swiftSettings: cxx' "$engine/Package.swift" || true)
[ "$n" -eq 2 ] || bad "EngineKit: expected exactly 2 targets with C++ interop (SolverKit, SolverKitSmoke), found $n"

[ $fail -eq 0 ] && echo "check_imports: ok"
exit $fail
