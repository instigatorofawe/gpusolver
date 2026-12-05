#!/usr/bin/env bash
# Usage: build_pfs.sh <pfs_dir> [example ...]
# Makes a clean postflop-solver clone at 9d1509f in <pfs_dir> if absent, refuses an instrumented or
# modified checkout, copies our example programs into it and builds them (release, native CPU).
# postflop-solver is AGPL-3.0: it is cloned and built outside this repo; nothing of it is copied here.
set -euo pipefail
PFS_COMMIT=9d1509f
here=$(cd "$(dirname "$0")" && pwd)
dir=${1:?usage: build_pfs.sh <pfs_dir> [example ...]}
shift
examples=("$@")
[ ${#examples[@]} -eq 0 ] && examples=(dump_ref poc_flop)

if [ ! -d "$dir/.git" ]; then
  git clone -q https://github.com/b-inary/postflop-solver "$dir"
  git -C "$dir" checkout -q "$PFS_COMMIT"
fi
head=$(git -C "$dir" rev-parse --short=7 HEAD)
[ "$head" = "$PFS_COMMIT" ] || { echo "build_pfs: $dir is at $head, expected $PFS_COMMIT" >&2; exit 1; }
# Only untracked example files may differ from upstream (instrument.py edits src/: not allowed here).
if [ -n "$(git -C "$dir" status --porcelain --untracked-files=no)" ]; then
  echo "build_pfs: $dir has local modifications (instrumented?); use a clean clone" >&2
  exit 1
fi

for ex in "${examples[@]}"; do
  cp "$here/$ex.rs" "$dir/examples/$ex.rs"
done
# bincode 2.0 final broke the default feature, and newer rustc denies one lint: build without bincode
# and allow it (see README.md).
args=()
for ex in "${examples[@]}"; do args+=(--example "$ex"); done
# pfs itself emits lint warnings on current rustc; they go to the log, ours must be clean.
if ! (cd "$dir" && RUSTFLAGS="-C target-cpu=native -A dangerous_implicit_autorefs" \
  cargo build --release --no-default-features --features rayon "${args[@]}") >"$dir/build.log" 2>&1; then
  tail -40 "$dir/build.log" >&2
  echo "build_pfs: build failed (log: $dir/build.log)" >&2
  exit 1
fi
if grep -q -- '--> examples/' "$dir/build.log"; then
  echo "build_pfs: warnings in our examples (see $dir/build.log)" >&2
fi
