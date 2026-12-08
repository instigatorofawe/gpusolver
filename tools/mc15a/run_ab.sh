#!/usr/bin/env bash
# MC15a A/B runs (docs/design/mc15a.md §2): one run per configuration, 16 threads, seed 1.
#
#   tools/mc15a/run_ab.sh BUILD_DIR REF_DIR OUT_DIR [S1|S2|S3|S2scal ...]
#
# REF_DIR holds S1.pfsref, S2.pfsref, S3.pfsref (S2 is generated, bench/data/pfs_ref). S2scal: 5,000
# iterations of S2 at 1 and 16 threads (thread scaling, mc15a.md §10). Before each run the script waits until
# the box has been quiet for three checks a minute apart (polling every 3 minutes while busy): no compiler,
# test runner or solver binary, and no other process above 50% of a core over a one-second sample (any user,
# any binary). It records the load average and the busiest processes in the run's log, samples the other
# processes every 15 s while the run lasts, and if one of them was above 50% of a core in two or more samples
# (busy for about 15 s or longer; single spikes of a system daemon are only noted in the log) it keeps the log
# as <log>.disturbed<N> and repeats the run (at most 3 attempts; the last one is kept either way, marked).
# Logs: OUT_DIR/<spot>_<label>.log.
set -euo pipefail
build=$1 refs=$2 out=$3
shift 3
spots=${*:-S1 S2 S3}
bin=$build/bench/pcs_es_ab
mkdir -p "$out"

busy() {  # compilers, test runners, solver / benchmark binaries, or any process busy right now
  local named
  named=$(ps -eo args | grep -E '(^|/)(clang\+\+|clang|cc1plus|cicc|nvcc|ninja|make|ctest|solve|solve_ref|mccfr_bench|pcs_es_ab|gpusolver_tests|gs_[a-z_]+_tests)( |$)' |
    grep -v grep | head -1 || true)
  if [[ -n $named ]]; then echo "$named"; return; fi
  others 0 | head -1 || true
}

others() {  # processes other than PID $1 above 50% of a core (second frame of top: the last second)
  top -b -n 2 -d 1 -w 200 |
    awk -v me="$1" '/^ *PID/ { f++; next } f == 2 && $9 + 0 > 50 && $1 != me && $12 != "top" { print $1, $9 "%", $12 }' ||
    true
}

quiet() {
  local n=0
  while ((n < 3)); do
    local b
    b=$(busy || true)
    if [[ -n $b ]]; then
      n=0
      echo "waiting: $(cut -c1-80 <<< "$b")"
      sleep 180
    else
      n=$((n + 1))
      if ((n < 3)); then sleep 60; fi
    fi
  done
}

run() {  # spot label args... (THREADS overrides 16)
  local spot=$1 label=$2
  shift 2
  local log=$out/${spot}_${label}.log
  if [[ -s $log ]] && grep -q '^RESULT' "$log"; then echo "skip $log"; return; fi
  local attempt
  for attempt in 1 2 3; do
    quiet
    {
      echo "# $(date -Is) $(uptime)"
      top -b -n1 -w 160 | sed -n '7,11p' | sed 's/^/# /'
    } > "$log"
    : > "$log.watch"
    "$bin" --ref "$refs/$spot.pfsref" --threads "${THREADS:-16}" --label "$label" "$@" >> "$log" 2>&1 &
    local pid=$!
    while kill -0 "$pid" 2> /dev/null; do
      others "$pid" >> "$log.watch"
      sleep 14
    done
    wait "$pid" || true
    echo "# end $(date -Is) $(uptime)" >> "$log"
    local repeated
    repeated=$(awk '{ n[$1]++ } END { for (p in n) if (n[p] >= 2) print p }' "$log.watch")
    if [[ -s $log.watch && -z $repeated ]]; then
      echo "# brief spikes only: $(sort -k3 -u "$log.watch" | head -3 | tr '\n' ';')" >> "$log"
    fi
    if [[ -n $repeated ]]; then
      echo "# disturbed (attempt $attempt): $(sort -k3 -u "$log.watch" | head -3 | tr '\n' ';')" >> "$log"
      if ((attempt < 3)); then
        mv "$log" "$log.disturbed$attempt"
        continue
      fi
    fi
    break
  done
  rm -f "$log.watch"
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
    S2scal)
      for t in 1 16; do
        THREADS=$t run S2 scal_fw_t$t --method fw --max-iters 5000 --check-factor 100000 --seconds 600
        for r in 12 4 1; do
          THREADS=$t run S2 scal_pcs_r${r}_t$t --method pcs --river-cards $r --seed 1 --max-iters 5000 \
            --check-factor 100000 --seconds 600
        done
      done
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
