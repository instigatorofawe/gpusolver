#!/usr/bin/env bash
# Usage: portfolio_run.sh <portfolio_clone> <out_dir> <iterations_hu> <iterations_3way> [config ...]
# Runs the portfolio's heads-up and three-handed push/fold CFR+ solvers (pushfold/{headsup,threeway}) in a
# scratch clone pinned at e5e558b and writes one JSON file per configuration into <out_dir> (class-level
# strategies and the reported exploitability; `pushfold_ref import-portfolio` turns them into .pfref files).
# The clone is the only place anything is built or written: the two drivers of tools/pushfold_ref/portfolio/
# are copied into its examples/ directories (untracked files; the portfolio's own sources are not touched),
# cargo builds offline into the clone's target/. Never point it at a working checkout.
# Configs: hu:<S>:<ante> or 3:<bu>:<sb>:<bb>:<ante> (stacks in bb excluding the ante; sb = 0.5).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
clone=${1:?usage: portfolio_run.sh <clone> <out_dir> <iters_hu> <iters_3way> [config ...]}
out=${2:?out dir}
it_hu=${3:?iterations hu}
it_3=${4:?iterations 3way}
shift 4
commit=$(git -C "$clone" rev-parse --short=7 HEAD)
[ "$commit" = "e5e558b" ] || echo "portfolio_run: clone is at $commit, not the pinned e5e558b" >&2
pf="$clone/pushfold"
mkdir -p "$pf/headsup/examples" "$pf/threeway/examples" "$out"
cp "$here/portfolio/headsup_dump.rs" "$pf/headsup/examples/gs_dump_headsup.rs"
cp "$here/portfolio/threeway_dump.rs" "$pf/threeway/examples/gs_dump_threeway.rs"
(cd "$pf" && cargo build --release --offline -p pushfold-headsup --example gs_dump_headsup \
  && cargo build --release --offline -p pushfold-threeway --example gs_dump_threeway) >&2
bin="$pf/target/release/examples"
for c in "$@"; do
  IFS=: read -r kind a b d e <<<"$c"
  if [ "$kind" = hu ]; then
    name="hu_${a}bb_a${b}"
    "$bin/gs_dump_headsup" "$a" 0.5 "$b" "$it_hu" "$commit" >"$out/$name.json"
  else
    name="3max_${a}_${b}_${d}_a${e}"
    "$bin/gs_dump_threeway" "$a" "$b" "$d" 0.5 "$e" "$it_3" "$commit" >"$out/$name.json"
  fi
  echo "portfolio_run: $name" >&2
done
