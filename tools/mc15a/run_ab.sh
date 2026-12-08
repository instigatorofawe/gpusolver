#!/usr/bin/env bash
# MC15a A/B runs (docs/design/mc15a.md §2): one run per configuration, 16 threads, seed 1.
#
#   tools/mc15a/run_ab.sh BUILD_DIR REF_DIR OUT_DIR [S1|S2|S3 ...]
#
# REF_DIR holds S1.pfsref, S2.pfsref, S3.pfsref (S2 is generated, bench/data/pfs_ref). Before each run the
# script waits until the box is quiet (polling every 3 minutes): no compiler, test runner or solver binary,
# and no other process at more than 50% of a core over a one-second sample (any user, any binary). It records
# the load average and the busiest processes in the run's log. Logs: OUT_DIR/<spot>_<label>.log.
set -euo pipefail
build=$1 refs=$2 out=$3
shift 3
spots=${*:-S1 S2 S3}
bin=$build/bench/pcs_es_ab
mkdir -p "$out"

busy() {  # compilers, test runners, solver / benchmark binaries, or any process busy right now
  local named
  named=$(ps -eo args | grep -E '(^|/)(clang\+\+|clang|cc1plus|cicc|nvcc|ninja|make|ctest|solve|solve_ref|mccfr_bench|pcs_es_ab|gpusolver_tests|gs_[a-z_]+_tests)( |$)' |
    grep -v grep | head -1)
  if [[ -n $named ]]; then echo "$named"; return; fi
  # Second frame of top: CPU over the last second (the first frame averages since boot).
  top -b -n 2 -d 1 -w 200 | awk '/^ *PID/ { f++; next } f == 2 && $9 + 0 > 50 && $12 != "top" { print $1, $9 "%", $12; exit }'
}

run() {  # spot label args...
  local spot=$1 label=$2
  shift 2
  local log=$out/${spot}_${label}.log
  if [[ -s $log ]] && grep -q '^RESULT' "$log"; then echo "skip $log"; return; fi
  while [[ -n $(busy) ]]; do echo "waiting: $(busy | cut -c1-80)"; sleep 180; done
  {
    echo "# $(date -Is) $(uptime)"
    top -b -n1 -w 160 | sed -n '7,11p' | sed 's/^/# /'
  } > "$log"
  "$bin" --ref "$refs/$spot.pfsref" --threads 16 --label "$label" "$@" >> "$log" 2>&1
  echo "# end $(date -Is) $(uptime)" >> "$log"
  grep '^RESULT' "$log"
}

for s in $spots; do
  case $s in
    S1)
      run S1 fw --method fw --seconds 60
      run S1 es --method es --seed 1 --seconds 60
      ;;
    S2)
      run S2 fw --method fw --seconds 30
      run S2 pcs_r1 --method pcs --river-cards 1 --seed 1 --seconds 120
      run S2 pcs_r4 --method pcs --river-cards 4 --seed 1 --seconds 120
      run S2 pcs_r12 --method pcs --river-cards 12 --seed 1 --seconds 120
      run S2 pcs_r4_lin --method pcs --river-cards 4 --seed 1 --seconds 120 --dcfr 1,1,1,0
      run S2 es --method es --seed 1 --seconds 600
      # The epoch discount sweeps the whole table: with E = T it ran every 16,384 iterations (mc15a.md §3.4).
      run S2 es_e23 --method es --seed 1 --seconds 600 --epoch 8388608
      ;;
    S3)
      run S3 fw --method fw --seconds 240
      run S3 pcs_1x1 --method pcs --turn-cards 1 --river-cards 1 --seed 1 --seconds 600
      run S3 pcs_4x4 --method pcs --turn-cards 4 --river-cards 4 --seed 1 --seconds 600
      run S3 pcs_8x8 --method pcs --turn-cards 8 --river-cards 8 --seed 1 --seconds 600
      run S3 pcs_16x16 --method pcs --turn-cards 16 --river-cards 16 --seed 1 --seconds 600
      run S3 pcs_8x8_lin --method pcs --turn-cards 8 --river-cards 8 --seed 1 --seconds 600 --dcfr 1,1,1,0
      # Fix round (mc15a.md §10): sampling the top chance level only (turns), every river below.
      run S3 pcs_16x48 --method pcs --turn-cards 16 --seed 1 --seconds 600
      run S3 es --method es --seed 1 --seconds 900
      run S3 es_e24 --method es --seed 1 --seconds 900 --epoch 16777216
      ;;
  esac
done
