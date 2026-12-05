# PoC benchmark: our solver vs postflop-solver (PLAN §0)

`run_poc.sh` times postflop-solver ("pfs", the engine of Desktop Postflop) and our `bench/solve` on the
PoC spots and writes a report: time to 1% / 0.5% / 0.3% pot exploitability, ms/iteration, memory,
speedups, and a correctness cross-check of the root game values. Python 3 standard library only. Design
decisions: [docs/design/poc_bench.md](../../docs/design/poc_bench.md).

| Contender | What runs |
|---|---|
| `pfs-fp32` | `tools/pfs_baseline/poc_flop` (custom-alloc build, as Desktop Postflop ships), 12 threads, fp32 storage |
| `pfs-c16` | same, 16-bit compressed storage (`COMPRESS=1`) |
| `cpu` | `build/bench/solve --backend cpu --iso` |
| `hybrid` | `build/bench/solve --backend hybrid --iso` |
| `ref` | `build/bench/solve --backend ref` (single-threaded RefSolver; not in the default set) |

Matrix: spots S3 (small flop tree) and S4 (large) x flops QsJh2d (rainbow) and QsJh2h (two-tone), pot 55,
stack 975, SRP ranges, thresholds 1.5 / 0.15 / 0.1 (`poc_common.py`). Every contender uses the same check
rule: exploitability every `CHECK_EVERY` (10) iterations, and every iteration while the last value is within
`FINE_RATIO` (1.5) x the next unreached target; times are solve time only (best response and setup excluded).

## Running the authoritative benchmark

1. Build our solver in Release (see the top-level README) so `build/bench/solve` is current; commit first
   (the report records the commit and flags a dirty checkout or a binary older than the commit).
2. Prepare the machine: AC power (the driver refuses to run on battery), close other apps and agents,
   disable sleep for the duration (`caffeinate -dims` in another terminal, or run under it as below), lid
   open on a laptop, no Low Power Mode. Let the machine sit idle for a minute.
3. Run:

   ```sh
   caffeinate -dims tools/poc/run_poc.sh                # full matrix, 3 runs per config
   tools/poc/run_poc.sh --quick                         # smoke test: S3 only, 1 run, 1% target
   tools/poc/run_poc.sh --dry-run                       # print the commands, run nothing
   tools/poc/run_poc.sh --resume results/poc_<date>     # finish an interrupted run (redoes failed runs)
   ```

   The first call clones and builds pfs in `PFS_DIR` (needs network and cargo; ~1 min).
4. Read `results/poc_<date>/report.md` (also printed at the end). Exit code: 0 ok, 1 setup error,
   3 a run failed, 4 a correctness check failed.

**Duration.** The full matrix is 48 timed runs plus 16 short warm-ups. pfs dominates: S3 takes ~176 ms/iter
(QsJh2d, idle machine), so ~0.5-1 min per run to 0.3% including best-response checks; S4 is ~5x the work
per iteration (867 ms/iter on QsJh2h, more on the rainbow flop) and a few hundred iterations, i.e. roughly
5-10 min per pfs run. With the load wait after heavy runs (the 1-minute load average needs ~1.5 min to fall
below 2.5 after a 12-thread run), expect **about 2-4 hours** for the full matrix. `--quick` took 6.4 min on a shared machine, most of it
load waits (50-90 s before each run, ~10-16 s per pfs run); `LOAD_MAX=0` skips the waits for a fast smoke test. These are estimates from per-iteration costs; the report's `wall_s` column in `raw.csv` gives the
real numbers.

Memory: pfs S4 fp32 needs ~12 GiB on QsJh2h and more on QsJh2d; runs are sequential, so 48 GiB is ample.

## Configuration (environment variables)

| Var | Default | Meaning |
|---|---|---|
| `SOLVE_BIN` | `build/bench/solve` | our solver CLI |
| `PFS_DIR` | `~/.cache/gpusolver/postflop-solver` | pfs clone, built by `tools/pfs_baseline/build_pfs.sh` (`CUSTOM_ALLOC=1`) |
| `PFS_BIN` | built from `PFS_DIR` | use this `poc_flop` binary instead (no build) |
| `OUT` | `results/poc_<date>` (`poc_quick_<date>`) | output directory (`results/` is gitignored); must not hold a run |
| `SPOTS` / `FLOPS` | `S3 S4` / `QsJh2d QsJh2h` | matrix (`--quick`: `S3`) |
| `CONTENDERS` | `pfs-fp32 pfs-c16 cpu hybrid` | any of the table above |
| `RUNS` | 3 (`--quick`: 1) | timed runs per config (median reported, min kept) |
| `TARGETS` | `1,0.5,0.3` (`--quick`: `1`) | % of the starting pot; tokens name the RESULT keys |
| `MAX_ITERS` / `CHECK_EVERY` / `FINE_RATIO` | 5000 / 10 / 1.5 | stop / check rule (same for all contenders) |
| `PFS_THREADS` | 12 | `RAYON_NUM_THREADS` for pfs |
| `OURS_THREADS` | (solver default: all cores) | `--threads` for ours |
| `ISO` | 1 | `--iso` / `--no-iso` for ours (pfs always uses isomorphism) |
| `SOLVE_ARGS`, `SOLVE_ARGS_CPU`, `SOLVE_ARGS_HYBRID` | | extra arguments for ours (e.g. `--chunk 8 --ring 4`) |
| `WARMUP` / `WARMUP_ITERS` | 1 / 10 | discarded runs before each config's first timed run |
| `LOAD_MAX` / `LOAD_TIMEOUT` | 2.5 / 600 | wait for 1-min load < `LOAD_MAX` before each timed run (0 = no wait); after `LOAD_TIMEOUT` s run anyway, flagged `ok+loadtimeout` |
| `COOLDOWN` | 0 | extra seconds of sleep before each load check |
| `RUN_TIMEOUT` | 7200 | seconds per run before it is killed (`timeout`) |
| `ALLOW_BATTERY` | 0 | 1 = run on battery with a warning (not authoritative) |
| `EV_TOL_PCT` | | optional extra EV tolerance (% pot) on top of the exploitability bound |

## Output

`results/<run>/`:

- `report.md`: header (commits, binary hashes, machine, power, thermal, load range), the verdict table
  (per spot x flop x target: best pfs time and variant, cpu, hybrid, speedups), per spot x flop result
  tables, the correctness section, failed runs.
- `summary.csv`: per (spot, flop, contender): medians, `t_<target>_min`, `final_pct_max`, max `gap_<target>`,
  EVs and their spread over runs, max load.
- `speedups.csv`: per (spot, flop, target): `cpu_vs_pfs`, `hybrid_vs_pfs`, `hybrid_vs_cpu` (median-based) and
  `*_min` (from min-of-runs times).
- `raw.csv`: one row per timed run (status, wall time, load at start, power, thermal, every RESULT value,
  peak RSS and footprint from `/usr/bin/time -l`, log path). `meta.json`: configuration and machine state.
- `logs/<spot>_<flop>_<contender>_{run<N>,warmup<N>}.{cmd,out,err}`.

Regenerate the report from `raw.csv` after editing the generator: `python3 tools/poc/poc_report.py results/<run>`.

### Reading the report

- **Times** are solve seconds at the first exploitability check at or below the target, median over runs
  (min in parentheses). `n/r` = not reached within `MAX_ITERS` (in some run, if shown as `k/n`).
- **Speedups** are ratios of median times (> 1 = the second-named contender is faster). "Best pfs" is the
  faster of fp32 / compressed **per target** (PLAN §0). The PoC criteria line answers PLAN §0 directly.
- **iters** at each target should be close between pfs and ours (same DCFR); a large difference points at a
  semantics or convergence problem, not speed.
- **mem GiB** is each solver's own estimate (pfs `memory_usage()`, our arena bytes); **RSS** is measured.
- **Correctness**: each contender's final exploitability (its own best response), root game values
  `ev_oop`/`ev_ip` and their sum; then every pair of contenders must agree on `ev_oop` within
  `2 (e_a + e_b)` chips, where `e` is each run's final exploitability in chips (a rigorous bound, see
  docs/design/poc_bench.md). `SKIP` means a solver did not print `ev_oop`/`ev_ip` (optional for ours).
- Check the header: power `AC`, thermal `nominal`, load range low, `0 failed`, no `DIRTY`.

## Testing

```sh
python3 tools/poc/test_poc.py                                   # mock solver and mock pfs, ~5 s
PFS_DIR=/path/to/pfs python3 tools/poc/test_poc.py              # + real pfs smoke run (S3 QsJh2d, 1%), ~30 s
```

`mock_solve.py` implements the `bench/solve` contract (strict flags, check rule, RESULT line with the
optional `ev_oop`/`ev_ip`) with a simulated convergence model and no real work; `mock_poc_flop` does the
same for pfs's `poc_flop`. Point `SOLVE_BIN` / `PFS_BIN` at them to try the driver without either solver;
`MOCK_FAIL`, `MOCK_NO_EV`, `MOCK_EV_BIAS`, `MOCK_SPEED`, `MOCK_SLEEP_SCALE` inject failures and variations
(see the docstring).
