#!/usr/bin/env bash
# MC15b multi-flop sweep (docs/design/mc15b.md §4): one run per configuration, seed 1.
#
#   tools/mc15b/run_multiflop.sh [--gpu] BUILD_DIR OUT_DIR THREADS [K ...]      (default K: 1 4 16 64)
#   tools/mc15b/run_multiflop.sh --paged [--gpu] BUILD_DIR OUT_DIR THREADS [K ...]   (default K: 64)
#
# The game: R2's narrow ranges (tests/data/pfs_ref/R2.pfsref) at S3's pot and stack (55 / 975), the lean tree
# (flop 50%, turn and river 75%, no raises), the first K classes of pcs_multiflop's fixed flop order. Methods:
# full width; PCS with one flop drawn per iteration (local DCFR time): 16 x 16 below it (at K = 16 also with
# global time), 16 x 48 (turns sampled, every river) and "flops sampled, full width below" (mc15a.md §4's
# hypothesis for many-flop trees); ES up to
# K = 16 (its tables are 1.4x the engine's, and K = 64 would not leave the machine room), with a table sweep
# every 2^23 iterations (mc15a.md §3.4: the default epoch of one round measures the sweep, not ES). --gpu adds
# the hybrid (gfw, gpcs16, gpcs16x48, gpcsf) with the device memory split evenly over the K flops (8,000 MiB / K
# each: every hybrid also needs device memory outside its budget, and 11,000 / K left nothing for the last
# flops at K = 64; up to K = 16 every flop fits whole either way). A failed run is logged and the sweep goes on.
# --paged (MC15b fix round) runs only "flops sampled, full width below" with one engine at a time
# (pcs_multiflop --paged: built per draw, loaded from and saved to a host copy of each flop's arena; the
# hybrid with its whole default device share for the drawn flop, no budget), training time 25K + 10 seconds.
# Training time 4K + 10 seconds (full width needs about 2.2 K seconds to reach 0.1% pot on 8 cores of the development Mac).
# Before each run the script waits until no compiler, test runner or other gpusolver binary runs and, on
# Linux, until no other process uses the GPU (polling every 3 minutes, as run_gpu_ab.sh does).
# Logs: OUT_DIR/K<k>_<label>.log, each starting with the load, the busiest processes and (Linux) nvidia-smi.
set -euo pipefail
gpu=0 paged=0
if [[ ${1:-} == --paged ]]; then paged=1; shift; fi
if [[ ${1:-} == --gpu ]]; then gpu=1; shift; fi
build=$1 out=$2 threads=$3
shift 3
if ((paged)); then ks=${*:-64}; else ks=${*:-1 4 16 64}; fi
bin=$build/bench/pcs_multiflop
src=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$out"
common=(--ranges "$src/tests/data/pfs_ref/R2.pfsref" --pot 55 --stack 975 --threads "$threads" --seed 1)

busy() {  # compilers, test runners, other packages' solver / benchmark binaries; Linux: other GPU processes
  ps -eo args | grep -E '(^|/)(clang\+\+|clang|cc1plus|nvcc|ninja|ctest|solve|solve_ref|mccfr_bench|pcs_es_ab|pcs_multiflop|gpusolver_tests|gpusolver_cuda_tests|gs_[a-z_]+_tests)( |$)' |
    grep -v grep | head -1
  if [[ $(uname) == Linux ]]; then nvidia-smi --query-compute-apps=pid,process_name --format=csv,noheader | head -1; fi
}

run() {  # k label args...
  local k=$1 label=$2
  shift 2
  local log=$out/K${k}_${label}.log
  if [[ -s $log ]] && grep -q '^RESULT' "$log"; then echo "skip $log"; return; fi
  while [[ -n $(busy) ]]; do echo "waiting: $(busy | head -1 | cut -c1-80)"; sleep 180; done
  {
    echo "# $(date '+%Y-%m-%dT%H:%M:%S') $(uptime)"
    if [[ $(uname) == Linux ]]; then
      top -b -n1 -w 160 | sed -n '7,11p'
      nvidia-smi --query-gpu=name,utilization.gpu,memory.used,memory.total,temperature.gpu --format=csv,noheader |
        sed 's/^/gpu /'
    else
      ps -Ao pcpu,comm -r | sed -n '2,6p'
    fi | sed 's/^/# /'
  } > "$log"
  local secs=$((4 * k + 10))
  ((paged)) && secs=$((25 * k + 10))
  "$bin" --flops "$k" --label "$label" "${common[@]}" --seconds "$secs" "$@" >> "$log" 2>&1 ||
    echo "# failed: exit $?" >> "$log"
  echo "# end $(date '+%Y-%m-%dT%H:%M:%S') $(uptime)" >> "$log"
  grep '^RESULT' "$log"
}

if ((paged)); then
  for k in $ks; do
    run "$k" pcsf_paged --method pcs --flop-cards 1 --paged
    ((gpu)) && run "$k" gpcsf_paged --method pcs --flop-cards 1 --paged --backend hybrid
  done
  exit 0
fi
for k in $ks; do
  run "$k" fw --method fw
  run "$k" pcs16 --method pcs --flop-cards 1 --turn-cards 16 --river-cards 16
  ((k == 16)) && run "$k" pcs16g --method pcs --flop-cards 1 --turn-cards 16 --river-cards 16 --flop-time global
  run "$k" pcs16x48 --method pcs --flop-cards 1 --turn-cards 16
  run "$k" pcsf --method pcs --flop-cards 1
  if ((gpu)); then
    hyb=(--backend hybrid --gpu-budget $((8000 / k)))
    run "$k" gfw --method fw "${hyb[@]}"
    run "$k" gpcs16 --method pcs "${hyb[@]}" --flop-cards 1 --turn-cards 16 --river-cards 16
    run "$k" gpcs16x48 --method pcs "${hyb[@]}" --flop-cards 1 --turn-cards 16
    run "$k" gpcsf --method pcs "${hyb[@]}" --flop-cards 1
  fi
  ((k <= 16)) && run "$k" es_e23 --method es --epoch $((1 << 23))
done
