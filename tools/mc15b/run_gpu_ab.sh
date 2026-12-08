#!/usr/bin/env bash
# MC15b GPU A/B runs (docs/design/mc15b.md §3): one run per configuration, seed 1, the engine's default thread
# count (all cores), on the build's GPU device (CUDA on Linux, Metal on macOS), plus the CPU methods of the same
# machine where MC15a has no numbers for it (--cpu).
#
#   tools/mc15b/run_gpu_ab.sh BUILD_DIR REF_DIR OUT_DIR [--cpu] [S2|S3 ...]
#
# REF_DIR holds S2.pfsref and S3.pfsref (headers suffice). S1 is a river root: the hybrid creates no device
# there (it is the CPU engine), so it is not run. Before each run the script waits until no compiler, test runner
# or other gpusolver binary runs and, on Linux, until no other process uses the GPU (polling every 3 minutes),
# then records the load, the busiest processes and nvidia-smi in the run's log. Logs: OUT_DIR/<spot>_<label>.log.
set -euo pipefail
build=$1 refs=$2 out=$3
shift 3
cpu=0
if [[ ${1:-} == --cpu ]]; then cpu=1; shift; fi
spots=${*:-S2 S3}
bin=$build/bench/pcs_es_ab
mkdir -p "$out"
linux=0
[[ $(uname) == Linux ]] && linux=1

busy() {  # compilers, test runners, other packages' solver / benchmark binaries; Linux: other GPU processes
  ps -eo args | grep -E '(^|/)(clang\+\+|clang|cc1plus|nvcc|ninja|ctest|solve|solve_ref|mccfr_bench|pcs_es_ab|pcs_multiflop|gpusolver_tests|gpusolver_cuda_tests|gs_[a-z_]+_tests)( |$)' |
    grep -v grep | head -1
  if ((linux)); then nvidia-smi --query-compute-apps=pid,process_name --format=csv,noheader | head -1; fi
}

run() {  # spot label args...
  local spot=$1 label=$2
  shift 2
  local log=$out/${spot}_${label}.log
  if [[ -s $log ]] && grep -q '^RESULT' "$log"; then echo "skip $log"; return; fi
  while [[ -n $(busy) ]]; do echo "waiting: $(busy | head -1 | cut -c1-80)"; sleep 180; done
  {
    echo "# $(date '+%Y-%m-%dT%H:%M:%S') $(uptime)"
    if ((linux)); then
      top -b -n1 -w 160 | sed -n '7,11p' | sed 's/^/# /'
      nvidia-smi --query-gpu=name,utilization.gpu,memory.used,memory.total,temperature.gpu --format=csv,noheader | sed 's/^/# gpu /'
    else
      ps -Ao pcpu,comm -r | sed -n '2,6p' | sed 's/^/# /'
    fi
  } > "$log"
  "$bin" --ref "$refs/$spot.pfsref" --label "$label" "$@" >> "$log" 2>&1
  echo "# end $(date '+%Y-%m-%dT%H:%M:%S') $(uptime)" >> "$log"
  grep '^RESULT' "$log"
}

for s in $spots; do
  case $s in
    S2)
      ((cpu)) && run S2 fw --method fw --seconds 30
      ((cpu)) && run S2 pcs_r12 --method pcs --river-cards 12 --seed 1 --seconds 120
      run S2 gfw --method gfw --seconds 30
      run S2 gpcs_r4 --method gpcs --river-cards 4 --seed 1 --seconds 120
      run S2 gpcs_r12 --method gpcs --river-cards 12 --seed 1 --seconds 120
      ;;
    S3)
      ((cpu)) && run S3 fw --method fw --seconds 240
      ((cpu)) && run S3 pcs_16x16 --method pcs --turn-cards 16 --river-cards 16 --seed 1 --seconds 600
      ((cpu)) && run S3 pcs_16x48 --method pcs --turn-cards 16 --seed 1 --seconds 600
      run S3 gfw --method gfw --seconds 240
      run S3 gpcs_8x8 --method gpcs --turn-cards 8 --river-cards 8 --seed 1 --seconds 600
      run S3 gpcs_16x16 --method gpcs --turn-cards 16 --river-cards 16 --seed 1 --seconds 600
      run S3 gpcs_32x32 --method gpcs --turn-cards 32 --river-cards 32 --seed 1 --seconds 600
      run S3 gpcs_16x48 --method gpcs --turn-cards 16 --seed 1 --seconds 600
      ;;
  esac
done
