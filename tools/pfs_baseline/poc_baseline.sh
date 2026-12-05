#!/usr/bin/env bash
# Usage: poc_baseline.sh <pfs_dir> [out_dir]     (default out_dir: results/pfs_poc_<date>, gitignored)
# PoC baseline timing matrix for postflop-solver (docs/PLAN.md section 0), using poc_flop.rs in a clean
# pfs clone at 9d1509f (cloned into <pfs_dir> if absent). By default pfs is built with its
# custom-alloc feature, as Desktop Postflop ships it (see build_pfs.sh). For every (spot, flop,
# storage) config it solves to the tightest target and records the solve time (best-response time
# excluded) at which exploitability first reached each target (% of pot). Check rule (poc_flop.rs):
# every CHECK_EVERY iterations, and every iteration while within FINE_RATIO x the next target.
# Each config gets WARMUP discarded runs of WARMUP_ITERS iterations right before its first timed run.
# Timed runs are interleaved across configs (run 1 of every config, then run 2, ...). Writes
#   <out_dir>/raw.csv      one row per timed run
#   <out_dir>/summary.csv  median over runs per config (plus min of the crossing times)
# and keeps each run's log in <out_dir>/logs/.
#
# Env (defaults in brackets):
#   SPOTS [S3 S4]   FLOPS [QsJh2d QsJh2h]   COMPRESS ["0 1"]   RUNS [3]   THREADS [12]
#   TARGETS [1,0.5,0.3]   MAX_ITERS [5000]   CHECK_EVERY [10]   FINE_RATIO [1.5]
#   CUSTOM_ALLOC [1]   WARMUP [1]   WARMUP_ITERS [10]
# Smoke test: SPOTS=S3 FLOPS=QsJh2d COMPRESS=0 RUNS=1 TARGETS=1 poc_baseline.sh <pfs_dir>
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
pfs=${1:?usage: poc_baseline.sh <pfs_dir> [out_dir]}
out=${2:-$root/results/pfs_poc_$(date +%Y%m%d_%H%M%S)}
SPOTS=${SPOTS:-S3 S4}
FLOPS=${FLOPS:-QsJh2d QsJh2h}
COMPRESS=${COMPRESS:-0 1}
RUNS=${RUNS:-3}
THREADS=${THREADS:-12}
TARGETS=${TARGETS:-1,0.5,0.3}
MAX_ITERS=${MAX_ITERS:-5000}
CHECK_EVERY=${CHECK_EVERY:-10}
FINE_RATIO=${FINE_RATIO:-1.5}
CUSTOM_ALLOC=${CUSTOM_ALLOC:-1}
WARMUP=${WARMUP:-1}
WARMUP_ITERS=${WARMUP_ITERS:-10}

CUSTOM_ALLOC=$CUSTOM_ALLOC "$here/build_pfs.sh" "$pfs" poc_flop
if [ "$CUSTOM_ALLOC" = 1 ]; then
  bin="$pfs/target-custom-alloc/release/examples/poc_flop"
  pfs_build=custom-alloc
else
  bin="$pfs/target/release/examples/poc_flop"
  pfs_build=default
fi
check_rule="every${CHECK_EVERY}+fine${FINE_RATIO}"
mkdir -p "$out/logs"
raw="$out/raw.csv"

# Spot trees (pot 55, stack 975, SRP ranges, thresholds 1.5/0.15/0.1 are poc_flop defaults).
spot_env() {  # sets the array SPOT_ENV
  case "$1" in
    S3) SPOT_ENV=(FLOP_BET=33% FLOP_RAISE=none LATER_BET=75% LATER_RAISE=3x) ;;
    S4) SPOT_ENV=("FLOP_BET=33%, 75%" FLOP_RAISE=3x "LATER_BET=50%, 100%" LATER_RAISE=3x) ;;
    *) echo "poc_baseline: unknown spot $1" >&2; exit 1 ;;
  esac
}

IFS=, read -r -a tlist <<<"$TARGETS"
for i in "${!tlist[@]}"; do tlist[$i]=$(tr -d ' ' <<<"${tlist[$i]}"); done
header="spot,flop,compress,pfs_build,check_rule,threads,run,iters,solve_s,ms_per_iter,final_pct,br_calls"
header+=",br_ms_per_call,mem_est_bytes,max_rss_bytes,peak_footprint_bytes"
for t in "${tlist[@]}"; do header+=",t_$t,it_$t,gap_$t"; done
echo "$header" >"$raw"

for run in $(seq 1 "$RUNS"); do
  for spot in $SPOTS; do
    spot_env "$spot"
    for flop in $FLOPS; do
      for c in $COMPRESS; do
        if [ "$run" = 1 ]; then
          for w in $(seq 1 "$WARMUP"); do
            echo "poc_baseline: warm-up $w/$WARMUP $spot $flop compress=$c ($WARMUP_ITERS iterations, discarded)" >&2
            env "${SPOT_ENV[@]}" FLOP="$flop" COMPRESS="$c" TARGETS="$TARGETS" MAX_ITERS="$WARMUP_ITERS" \
              CHECK_EVERY="$WARMUP_ITERS" FINE_RATIO=0 RAYON_NUM_THREADS="$THREADS" \
              "$bin" >"$out/logs/${spot}_${flop}_c${c}_warmup$w.log" 2>&1
          done
        fi
        log="$out/logs/${spot}_${flop}_c${c}_run${run}.log"
        echo "poc_baseline: run $run/$RUNS $spot $flop compress=$c" >&2
        env "${SPOT_ENV[@]}" FLOP="$flop" COMPRESS="$c" TARGETS="$TARGETS" MAX_ITERS="$MAX_ITERS" \
          CHECK_EVERY="$CHECK_EVERY" FINE_RATIO="$FINE_RATIO" RAYON_NUM_THREADS="$THREADS" \
          /usr/bin/time -l "$bin" >"$log" 2>&1
        res=$(grep '^RESULT ' "$log" | tail -1)
        [ -n "$res" ] || { echo "poc_baseline: no RESULT in $log" >&2; exit 1; }
        get() { tr ' ' '\n' <<<"$res" | sed -n "s/^$1=//p"; }
        keys="threads iters solve_s ms_per_iter final_pct br_calls br_ms_per_call mem_est_bytes"
        for t in "${tlist[@]}"; do keys+=" t_$t it_$t gap_$t"; done
        for k in $keys; do
          [ -n "$(get "$k")" ] || { echo "poc_baseline: no '$k' in RESULT of $log" >&2; exit 1; }
        done
        rss=$(awk '/maximum resident set size/ {print $1}' "$log")
        foot=$(awk '/peak memory footprint/ {print $1}' "$log")
        row="$spot,$flop,$c,$pfs_build,$check_rule,$(get threads),$run,$(get iters),$(get solve_s)"
        row+=",$(get ms_per_iter),$(get final_pct),$(get br_calls),$(get br_ms_per_call),$(get mem_est_bytes)"
        row+=",${rss:-},${foot:-}"
        for t in "${tlist[@]}"; do row+=",$(get "t_$t"),$(get "it_$t"),$(get "gap_$t")"; done
        echo "$row" >>"$raw"
        echo "  $(get iters) iters, $(get ms_per_iter) ms/iter, final $(get final_pct)% pot" >&2
      done
    done
  done
done

python3 "$here/poc_aggregate.py" "$raw" "$out/summary.csv"
