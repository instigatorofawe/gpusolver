#!/bin/sh
# Builds build/xcf/GpusolverAPI.xcframework (engine always Release, gui.md §3.9). Used by the Xcode
# pre-build phase (output declared, skipped when up to date by Xcode) and by smoke.sh.
#   BUILD_DIR (default <repo>/build/xcf-build)  JOBS (default 8)
set -eu
repo=$(cd "$(dirname "$0")/../../.." && pwd)
build="${BUILD_DIR:-$repo/build/xcf-build}"
gen=""
[ -f "$build/CMakeCache.txt" ] || ! command -v ninja >/dev/null || gen="-G Ninja"
# shellcheck disable=SC2086
cmake -S "$repo" -B "$build" $gen -DCMAKE_BUILD_TYPE=Release -DGPUSOLVER_BUILD_API=ON \
  -DGPUSOLVER_XCF_OUTPUT_DIR="$repo/build/xcf" >/dev/null
cmake --build "$build" --target gpusolver_xcframework -j "${JOBS:-8}"
echo "build-engine: $repo/build/xcf/GpusolverAPI.xcframework"
