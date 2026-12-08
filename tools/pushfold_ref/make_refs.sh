#!/usr/bin/env bash
# Usage: make_refs.sh <pushfold_ref binary> [--portfolio <clone>] [--charts <dir> [--chart-pfrefs <dir>]]
#                     [--threads N] [--no-fixtures]
# Regenerates the exact push/fold references (docs/design/mc5.md §4):
#   * tests/data/pushfold_ref/{hu,3max}_*.pfref: our exact solver (V1 heads-up configs; V5 three-handed configs in
#     both terminal models), from the gs_equity tables ($GPUSOLVER_EQUITY_DIR or the per-user cache, verified by
#     sha256; three-way tables must be there: `gs_equity_tables generate` makes them);
#   * with --portfolio <clone>: tests/data/pushfold_ref/portfolio_*.pfref, the portfolio's CFR+ solvers run in a
#     scratch clone pinned at e5e558b (portfolio_run.sh) and evaluated on the portfolio's own tables;
#   * with --charts <dir>: the M1a charts (heads-up and 3-handed, 5-25 bb, no ante; CSV, text grids, summaries);
#     --chart-pfrefs <dir> also keeps one .pfref per depth there (about 3 MB in all; not committed).
# Then check_pfref.py on the fixtures.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
bin=${1:?usage: make_refs.sh <pushfold_ref> [--portfolio <clone>] [--charts <dir>] [--threads N]}
shift
portfolio="" charts="" chart_pfrefs="" threads=0 fixtures=1
while [ $# -gt 0 ]; do
  case "$1" in
    --portfolio) portfolio=$2; shift 2 ;;
    --charts) charts=$2; shift 2 ;;
    --chart-pfrefs) chart_pfrefs=$2; shift 2 ;;
    --threads) threads=$2; shift 2 ;;
    --no-fixtures) fixtures=0; shift ;;
    *) echo "make_refs: unknown option $1" >&2; exit 2 ;;
  esac
done
out="$root/tests/data/pushfold_ref"
mkdir -p "$out"
T=(--threads "$threads")
# Heads-up: 10,000 DCFR iterations (NashConv <= 3e-8 bb). Three-handed: DCFR up to 30,000 iterations, stopping
# at the first check (every 500) at or below 1e-7 bb (preflop_scope.md §6's reference gate). Every run stops
# early: at most 4,000 iterations for the fixtures, 12,500 for the charts (true game 23 bb; mc5.md §12).
HU=(--iterations 10000 --quiet)
TW=(--iterations 30000 --check-every 500 --target 1e-7 --quiet)

if [ "$fixtures" = 1 ]; then
  for S in 5 10 15 20; do
    "$bin" solve --seats 2 --stack "$S" "${HU[@]}" "${T[@]}" --out "$out/hu_${S}bb.pfref" | tail -1
  done
  "$bin" solve --seats 2 --stack 10 --ante 0.125 "${HU[@]}" "${T[@]}" --out "$out/hu_10bb_ante.pfref" | tail -1
  for m in true_game independent_classes; do
    "$bin" solve --seats 3 --stack 5 --ante 0.125 --model $m "${TW[@]}" "${T[@]}" --out "$out/3max_${m}_5bb_ante.pfref" | grep solved
    "$bin" solve --seats 3 --stack 10 --ante 0.125 --model $m "${TW[@]}" "${T[@]}" --out "$out/3max_${m}_10bb_ante.pfref" | grep solved
    "$bin" solve --seats 3 --stacks BTN=8,SB=5,BB=3 --ante 0.125 --model $m "${TW[@]}" "${T[@]}" --out "$out/3max_${m}_8_5_3_ante.pfref" | grep solved
    "$bin" solve --seats 3 --stacks BTN=3,SB=5,BB=8 --ante 0.125 --model $m "${TW[@]}" "${T[@]}" --out "$out/3max_${m}_3_5_8_ante.pfref" | grep solved
    "$bin" solve --seats 3 --stack 10 --model $m "${TW[@]}" "${T[@]}" --out "$out/3max_${m}_10bb.pfref" | grep solved
  done
fi

if [ -n "$portfolio" ]; then
  tmp=$(mktemp -d "${TMPDIR:-/tmp}/pfrun.XXXXXX")
  gen="$portfolio/pushfold/shared/src/generated"
  # 10,000 CFR+ iterations each (the portfolio's tests use 1,000-2,000).
  "$here/portfolio_run.sh" "$portfolio" "$tmp" 10000 10000 hu:5:0 hu:10:0 hu:15:0 hu:20:0 hu:10:0.125 \
    3:5:5:5:0.125 3:10:10:10:0.125 3:8:5:3:0.125 3:3:5:8:0.125 3:10:10:10:0
  imp() { "$bin" import-portfolio "$tmp/$1.json" --portfolio-tables "$gen" --no-ev "${T[@]}" --out "$out/$2" | head -1; }
  imp hu_5bb_a0 portfolio_hu_5bb.pfref
  imp hu_10bb_a0 portfolio_hu_10bb.pfref
  imp hu_15bb_a0 portfolio_hu_15bb.pfref
  imp hu_20bb_a0 portfolio_hu_20bb.pfref
  imp hu_10bb_a0.125 portfolio_hu_10bb_ante.pfref
  imp 3max_5_5_5_a0.125 portfolio_3max_independent_classes_5bb_ante.pfref
  imp 3max_10_10_10_a0.125 portfolio_3max_independent_classes_10bb_ante.pfref
  imp 3max_8_5_3_a0.125 portfolio_3max_independent_classes_8_5_3_ante.pfref
  imp 3max_3_5_8_a0.125 portfolio_3max_independent_classes_3_5_8_ante.pfref
  imp 3max_10_10_10_a0 portfolio_3max_independent_classes_10bb.pfref
  rm -rf "$tmp"
fi

if [ -n "$charts" ]; then
  # M1a: equal stacks 5-25 bb in 1 bb steps, blinds 0.5/1, no ante (the user's game), rake-free.
  P=()
  [ -n "$chart_pfrefs" ] && P=(--pfref-dir "$chart_pfrefs") && mkdir -p "$chart_pfrefs"
  "$bin" chart --seats 2 --depths 5:25:1 --iterations 10000 "${T[@]}" --out-dir "$charts" ${P[@]+"${P[@]}"}
  for m in true_game independent_classes; do
    "$bin" chart --seats 3 --depths 5:25:1 --model $m --iterations 30000 --check-every 500 --target 1e-7 "${T[@]}" \
      --out-dir "$charts" ${P[@]+"${P[@]}"}
  done
fi

python3 "$here/check_pfref.py" "$out"
