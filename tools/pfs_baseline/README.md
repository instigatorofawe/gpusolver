# postflop-solver baseline profiling

Reproduces the numbers in `docs/PLAN.md` §3a. postflop-solver is AGPL-3.0. We only build and profile it
outside this repo, and no code from it is copied here. The files in this directory are our own harness and
scripts.

## Steps

```sh
S=$(mktemp -d)
git clone https://github.com/b-inary/postflop-solver $S/pfs && git -C $S/pfs checkout 9d1509f
python3 tools/pfs_baseline/instrument.py $S/pfs      # attribution-only edits (harness needs prof_counters); ~0.3% timing impact
cp tools/pfs_baseline/profile_flop.rs $S/pfs/examples/

# bincode 2.0 final broke the default feature, and newer rustc denies one lint: build without bincode and allow it.
cd $S/pfs && RUSTFLAGS="-C target-cpu=native -C force-frame-pointers=yes -A dangerous_implicit_autorefs" \
  CARGO_PROFILE_RELEASE_DEBUG=line-tables-only \
  cargo build --release --no-default-features --features rayon --example profile_flop
```

`profile_flop` environment variables:

| Var | Default | Meaning |
|---|---|---|
| `FLOP` | `QsJh2h` | Flop cards |
| `FLOP_BET` / `FLOP_RAISE` | `33%, 75%` / `3x` | Flop sizes (`none` = no raises) |
| `LATER_BET` / `LATER_RAISE` | `50%, 100%` / `3x` | Turn and river sizes |
| `ITERS` | 200 | Iterations |
| `COMPRESS` | 0 | 1 = 16-bit compressed storage |
| `TARGET_PCT` | – | Stop at this exploitability (% pot), checked every 10 iterations |
| `PROF_COUNT` | – | Count terminal evaluations (instrumented build only; adds ~15% overhead) |
| `DUMP_RANGES` | – | Write the hole-card lists to this path and exit (used for `bench/data/*.txt`) |
| `RAYON_NUM_THREADS` | all | Thread count |

Profile and aggregate:

```sh
xctrace record --template 'Time Profiler' --output run.trace --env ITERS=30 --launch -- $S/pfs/target/release/examples/profile_flop
xctrace export --input run.trace --xpath '/trace-toc/run[@number="1"]/data/table[@schema="time-profile"]' > tp.xml
python3 tools/pfs_baseline/tp_aggregate.py tp.xml    # CPU time by solver phase
python3 tools/pfs_baseline/tp_alloc.py tp.xml        # allocator / mem* time by caller
```
