#!/bin/sh
# The ES-MCCFR throughput matrix of docs/design/mc4.md §3: one run per configuration.
#   bench/mccfr_bench_matrix.sh <mccfr_bench binary> "<thread counts>" [seconds] [warmup] [blueprint warmup]
# Prints each run's report; grep RESULT for the key=value lines.
set -eu
B=$1
THREADS=$2
S=${3:-8}
W=${4:-2}
WB=${5:-5}
# Before each run: the load and the busiest other processes, so a contaminated number can be spotted.
others() {
  if [ "$(uname)" = Darwin ]; then ps -Ao pcpu,comm -r | sed -n 2,4p; else ps -eo pcpu,args --sort=-pcpu | sed -n 2,4p | cut -c1-100; fi
}
run() { echo "== $*"; uptime; others; "$B" "$@"; }
for t in $THREADS; do
  run --game kuhn2 --threads "$t" --seconds "$S" --warmup "$W"
  run --game leduc --threads "$t" --seconds "$S" --warmup "$W"
  run --game nlhe --profile pushfold --seats 2 --stack 10 --threads "$t" --seconds "$S" --warmup "$W" --pass-every 1
  run --game nlhe --profile pushfold --seats 6 --stack 10 --threads "$t" --seconds "$S" --warmup "$W" --pass-every 1
  run --game nlhe --seats 6 --threads "$t" --seconds "$S" --warmup "$W" --pass-every 16
  run --game nlhe --seats 9 --threads "$t" --seconds "$S" --warmup "$W" --pass-every 16
  run --game nlhe --seats 2 --postflop --buckets 1000 --threads "$t" --seconds "$S" --warmup "$WB" --pass-every 16
  run --game nlhe --seats 6 --postflop --buckets 200 --threads "$t" --seconds "$S" --warmup "$WB" --pass-every 16
  run --game nlhe --seats 6 --postflop --buckets 1000 --threads "$t" --seconds "$S" --warmup "$WB" --pass-every 16
  # Deterministic mode (batch 1,024) on three of them.
  run --game nlhe --profile pushfold --seats 2 --stack 10 --threads "$t" --seconds "$S" --warmup "$W" --pass-every 1 --mode deterministic
  run --game nlhe --seats 6 --threads "$t" --seconds "$S" --warmup "$W" --pass-every 16 --mode deterministic
  run --game nlhe --seats 6 --postflop --buckets 1000 --threads "$t" --seconds "$S" --warmup "$WB" --pass-every 16 --mode deterministic
done
# Cost of the average pass (6-max preflop-only, all threads of the last count): none and every iteration.
for p in 0 1; do
  run --game nlhe --seats 6 --threads "$t" --seconds "$S" --warmup "$W" --pass-every "$p"
done
