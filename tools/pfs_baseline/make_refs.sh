#!/usr/bin/env bash
# Usage: make_refs.sh <pfs_dir> [spot ...]     (spots: S1 S2 S3 R1 R2; default all)
# Regenerates the postflop-solver reference files (.pfsref, format in README.md).
# <pfs_dir> is a clean postflop-solver clone at 9d1509f; it is cloned there if absent.
# Outputs <= 2 MB go to tests/data/pfs_ref/ (committed), larger ones to bench/data/pfs_ref/ (gitignored).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
pfs=${1:?usage: make_refs.sh <pfs_dir> [spot ...]}
shift
spots=("$@")
[ ${#spots[@]} -eq 0 ] && spots=(S1 S2 S3 R1 R2)

# References do not depend on the allocator: use the default (stable) build.
CUSTOM_ALLOC=0 "$here/build_pfs.sh" "$pfs" dump_ref
bin="$pfs/target/release/examples/dump_ref"
small="$root/tests/data/pfs_ref"
large="$root/bench/data/pfs_ref"
mkdir -p "$small" "$large"
limit=$((2 * 1024 * 1024))

# Shared spot definitions (see README.md). Ranges default to the SRP BTN-vs-BB ranges of
# tests/test_data.hpp; thresholds default to 1.5 / 0.15 / 0.1.
spot_args() {  # sets the array ARGS
  case "$1" in
    # River: 4000 iterations (just below pfs's 4^6 = 4096 average-strategy reset), ~0.001% pot.
    S1) ARGS=(--board QsJh2h8d3c --pot 200 --stack 900 --river '33%,75%;3x' \
             --max-iters 4000 --trace 10 --full 1) ;;
    # Turn: 4000 iterations, ~0.0006% pot.
    S2) ARGS=(--board QsJh2h8d --pot 120 --stack 940 --turn '75%;3x' --river '75%;3x' \
             --max-iters 4000 --trace 10 --full 1) ;;
    # Flop small tree, rainbow: run to 0.3% pot, summary only, trace every 10 iterations.
    S3) ARGS=(--board QsJh2d --pot 55 --stack 975 --flop '33%;-' --turn '75%;3x' --river '75%;3x' \
             --max-iters 2000 --target-pct 0.3 --trace 10 --full 0) ;;
    # Raked river (E15, docs/design/rake.md): S1's tree, rake 5% capped at 30 chips (the cap binds in pots
    # above 600), 1000 iterations.
    R1) ARGS=(--board QsJh2h8d3c --pot 200 --stack 900 --river '33%,75%;3x' --rake 0.05,30 \
             --max-iters 1000 --trace 10 --full 1) ;;
    # Raked turn: narrower ranges and no river raise so that the full dump stays under 2 MB; rake 4%
    # without a cap; 400 iterations.
    R2) ARGS=(--board QsJh2h8d --pot 120 --stack 940 --turn '75%;3x' --river '75%;-' --rake 0.04,inf \
             --oop '99-22,AJs-A2s,KJs-K9s,QJs-Q9s,J9s+,T8s+,97s+,86s+,75s+,64s+,54s,AJo,KJo,QJo' \
             --ip 'AA-22,AKs-A2s,KQs-KTs,QJs-QTs,JTs,T9s,98s,87s,76s,65s,AKo-ATo,KQo,KJo,QJo' \
             --max-iters 400 --trace 10 --full 1) ;;
    *) echo "make_refs: unknown spot $1" >&2; exit 1 ;;
  esac
}

for s in "${spots[@]}"; do
  spot_args "$s"
  tmp=$(mktemp "${TMPDIR:-/tmp}/pfsref.XXXXXX")
  start=$(date +%s)
  "$bin" --spot "$s" "${ARGS[@]}" --out "$tmp"
  secs=$(( $(date +%s) - start ))
  size=$(wc -c <"$tmp" | tr -d ' ')
  rm -f "$small/$s.pfsref" "$large/$s.pfsref"
  if [ "$size" -le "$limit" ]; then dest="$small/$s.pfsref"; else dest="$large/$s.pfsref"; fi
  mv "$tmp" "$dest"
  chmod 644 "$dest"
  python3 "$here/check_ref.py" "$dest"
  echo "make_refs: $s -> ${dest#$root/} ($size bytes, ${secs}s wall incl. best-response and dump)"
done
