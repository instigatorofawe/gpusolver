#!/usr/bin/env bash
# MC15b multi-flop sweep (docs/design/mc15b.md §4): one run per configuration, seed 1.
#
#   tools/mc15b/run_multiflop.sh [--gpu] BUILD_DIR OUT_DIR THREADS [K ...]      (default K: 1 4 16 64)
#
# The game: R2's narrow ranges (tests/data/pfs_ref/R2.pfsref) at S3's pot and stack (55 / 975), the lean tree
# (flop 50%, turn and river 75%, no raises), the first K classes of pcs_multiflop's fixed flop order. Methods:
# full width; PCS 16 x 16 with one flop drawn per iteration (local DCFR time; at K = 16 also global); ES up to
# K = 16 (its tables are 1.4x the engine's, and K = 64 would not leave the machine room), with a table sweep
# every 2^23 iterations (mc15a.md §3.4: the default epoch of one round measures the sweep, not ES). --gpu adds
# the hybrid (gfw, gpcs16) with the device memory split evenly over the K flops (11,000 MiB / K each). Training
# time 4K + 10 seconds (full width needs about 2.2 K seconds to reach 0.1% pot on 8 cores of the development Mac).
# Logs: OUT_DIR/K<k>_<label>.log, each starting with the load and busiest processes.
set -euo pipefail
gpu=0
if [[ ${1:-} == --gpu ]]; then gpu=1; shift; fi
build=$1 out=$2 threads=$3
shift 3
ks=${*:-1 4 16 64}
bin=$build/bench/pcs_multiflop
src=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$out"
common=(--ranges "$src/tests/data/pfs_ref/R2.pfsref" --pot 55 --stack 975 --threads "$threads" --seed 1)

run() {  # k label args...
  local k=$1 label=$2
  shift 2
  local log=$out/K${k}_${label}.log
  if [[ -s $log ]] && grep -q '^RESULT' "$log"; then echo "skip $log"; return; fi
  {
    echo "# $(date '+%Y-%m-%dT%H:%M:%S') $(uptime)"
    if [[ $(uname) == Linux ]]; then top -b -n1 -w 160 | sed -n '7,11p'; else ps -Ao pcpu,comm -r | sed -n '2,6p'; fi |
      sed 's/^/# /'
  } > "$log"
  "$bin" --flops "$k" --label "$label" "${common[@]}" --seconds $((4 * k + 10)) "$@" >> "$log" 2>&1
  echo "# end $(date '+%Y-%m-%dT%H:%M:%S') $(uptime)" >> "$log"
  grep '^RESULT' "$log"
}

for k in $ks; do
  run "$k" fw --method fw
  run "$k" pcs16 --method pcs --flop-cards 1 --turn-cards 16 --river-cards 16
  ((k == 16)) && run "$k" pcs16g --method pcs --flop-cards 1 --turn-cards 16 --river-cards 16 --flop-time global
  if ((gpu)); then
    run "$k" gfw --method fw --backend hybrid --gpu-budget $((11000 / k))
    run "$k" gpcs16 --method pcs --backend hybrid --gpu-budget $((11000 / k)) --flop-cards 1 --turn-cards 16 \
      --river-cards 16
  fi
  ((k <= 16)) && run "$k" es_e23 --method es --epoch $((1 << 23))
done
