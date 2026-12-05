#!/usr/bin/env bash
# Usage: tools/poc/run_poc.sh [--quick] [--dry-run] [--resume results/<run>]
# PoC benchmark (docs/PLAN.md section 0): postflop-solver (fp32 and compressed, custom-alloc build) against
# our bench/solve (cpu and hybrid) on S3/S4 x QsJh2d/QsJh2h, time to 1/0.5/0.3% pot. See tools/poc/README.md.
# Builds pfs's poc_flop in PFS_DIR (tools/pfs_baseline/build_pfs.sh) unless PFS_BIN is given, then runs
# tools/poc/poc_run.py, which writes results/poc_<date>/{report.md,summary.csv,speedups.csv,raw.csv,...}.
#
# Main env (defaults in brackets; full list in README.md):
#   SOLVE_BIN [build/bench/solve]   PFS_DIR [~/.cache/gpusolver/postflop-solver]   PFS_BIN [built from PFS_DIR]
#   OUT [results/poc_<date>]   SPOTS [S3 S4]   FLOPS [QsJh2d QsJh2h]   CONTENDERS [pfs-fp32 pfs-c16 cpu hybrid]
#   RUNS [3]   TARGETS [1,0.5,0.3]   CHECK_EVERY [10]   FINE_RATIO [1.5]   LOAD_MAX [2.5]   ALLOW_BATTERY [0]
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)

resume=0
for a in "$@"; do
  case "$a" in
    -h|--help) sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    --resume) resume=1 ;;
  esac
done

contenders=${CONTENDERS:-pfs-fp32 pfs-c16 cpu hybrid}
if [ -z "${PFS_BIN:-}" ] && [[ "$contenders" == *pfs* ]] && [ "$resume" = 0 ]; then
  PFS_DIR=${PFS_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/gpusolver/postflop-solver}
  mkdir -p "$(dirname "$PFS_DIR")"
  echo "run_poc: building postflop-solver poc_flop (custom-alloc) in $PFS_DIR" >&2
  CUSTOM_ALLOC=1 "$root/tools/pfs_baseline/build_pfs.sh" "$PFS_DIR" poc_flop
  export PFS_DIR PFS_BIN="$PFS_DIR/target-custom-alloc/release/examples/poc_flop" PFS_BUILD=custom-alloc
fi
exec python3 "$here/poc_run.py" "$@"
