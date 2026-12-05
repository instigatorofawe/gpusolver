#!/usr/bin/env bash
# Usage: [CUSTOM_ALLOC=0|1] build_pfs.sh <pfs_dir> [example ...]
# Makes a clean postflop-solver clone at 9d1509f in <pfs_dir> if absent, refuses an instrumented or
# modified checkout, pins its dependencies with our lockfile (pfs.Cargo.lock, built with --locked),
# copies our example programs into it and builds them (release, native CPU).
#   CUSTOM_ALLOC=0 (default): features "rayon"               -> <pfs_dir>/target/release/examples/
#   CUSTOM_ALLOC=1:           features "rayon custom-alloc"  -> <pfs_dir>/target-custom-alloc/release/examples/
# custom-alloc is the build Desktop Postflop ships (its src-tauri/Cargo.toml enables it). It needs the
# unstable allocator_api, which we unlock on the stable toolchain with RUSTC_BOOTSTRAP=1. The two
# variants use separate target directories so they do not rebuild each other.
# postflop-solver is AGPL-3.0: it is cloned and built outside this repo; nothing of it is copied here.
set -euo pipefail
PFS_COMMIT=9d1509f
here=$(cd "$(dirname "$0")" && pwd)
dir=${1:?usage: build_pfs.sh <pfs_dir> [example ...]}
shift
examples=("$@")
[ ${#examples[@]} -eq 0 ] && examples=(dump_ref poc_flop)
CUSTOM_ALLOC=${CUSTOM_ALLOC:-0}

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

# 9d1509f has no Cargo.lock in git (it is gitignored there), so a fresh clone would resolve the newest
# dependency versions; pin them to the versions our references and timings were made with.
cp "$here/pfs.Cargo.lock" "$dir/Cargo.lock"
for ex in "${examples[@]}"; do
  cp "$here/$ex.rs" "$dir/examples/$ex.rs"
done
# bincode 2.0 final broke the default feature, and newer rustc denies one lint: build without bincode
# and allow it (see README.md).
features=rayon
target=target
envs=(RUSTFLAGS="-C target-cpu=native -A dangerous_implicit_autorefs")
case "$CUSTOM_ALLOC" in
  0) ;;
  1) features="rayon custom-alloc"; target=target-custom-alloc; envs+=(RUSTC_BOOTSTRAP=1) ;;
  *) echo "build_pfs: CUSTOM_ALLOC must be 0 or 1" >&2; exit 1 ;;
esac
args=()
for ex in "${examples[@]}"; do args+=(--example "$ex"); done
log="$dir/build-$target.log"
# pfs itself emits lint warnings on current rustc; they go to the log, ours must be clean.
if ! (cd "$dir" && env "${envs[@]}" cargo build --release --locked --target-dir "$target" \
  --no-default-features --features "$features" "${args[@]}") >"$log" 2>&1; then
  tail -40 "$log" >&2
  echo "build_pfs: build failed (log: $log)" >&2
  exit 1
fi
if grep -q -- '--> examples/' "$log"; then
  echo "build_pfs: warnings in our examples (see $log)" >&2
fi
