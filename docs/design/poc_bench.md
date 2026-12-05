# PoC benchmark driver (tools/poc)

Status: 2026-12-05. Implements the measurement side of PLAN §0; usage in `tools/poc/README.md`.

## 1. What it measures

Per (spot, flop, contender): solve seconds at the first exploitability check at or below each target
(1 / 0.5 / 0.3% of the starting pot), the iteration and check gap of that crossing, ms/iteration,
best-response ms per call, setup time, each solver's own memory figure, and peak RSS / footprint from
`/usr/bin/time -l`. Contenders: pfs fp32 and 16-bit compressed (custom-alloc build, 12 threads), ours `cpu`
and `hybrid` with isomorphism (pfs always merges isomorphic chances, so `--iso` is the like-for-like
setting; `ISO=0` exists for experiments). Spots S3 / S4 on QsJh2d / QsJh2h.

## 2. Decisions

- **One check rule for everyone**, the one of `tools/pfs_baseline/poc_flop.rs`: every `CHECK_EVERY` (10)
  iterations, plus every iteration while the last exploitability is within `FINE_RATIO` (1.5) x the next
  unreached target. Crossings are then exact to the iteration in practice (`gap` = 1), so time-to-target
  does not depend on check granularity. Best-response time is excluded from solve time for both sides;
  setup (tree build, allocation, GPU pipeline creation) is reported separately (`build_s`) and excluded.
  First-touch page faults of the solver's storage fall inside the timed iterations for both (fresh process
  per run).
- **Fresh process per run, interleaved runs.** Run 1 of every config, then run 2, ..., so slow drifts
  (thermal, background load) spread over all contenders instead of biasing one; the contender order is
  rotated by one position each run so no contender always follows the same predecessor. Each config gets
  `WARMUP` (1) discarded short runs right before its first timed run (binary in page cache, Metal shader
  cache, rayon start-up).
- **Median, min kept.** Median over `RUNS` (3) is the headline (robust to one disturbed run); min is shown
  in parentheses and in `speedups.csv` (`*_min`) as the "best achievable" view. A target not reached in
  some run makes the median `n/r` (not reached), never a silently shorter median.
- **Best pfs per target.** PLAN §0 says "best of fp32 and compressed": we pick the faster median per
  (spot, flop, target), and name it in the verdict table.
- **Machine guards.** Before each timed run the driver waits until the 1-minute load average is below
  `LOAD_MAX` (2.5; an idle M4 Pro sits around 1-2). It gives up after `LOAD_TIMEOUT` and flags the row
  (`ok+loadtimeout`) rather than stall a multi-hour run. The wait doubles as a cool-down after heavy runs,
  which matters on a laptop chassis. Each row records load, power source, and `pmset -g therm` state; the
  run is refused on battery (`ALLOW_BATTERY=1` overrides, with a warning), Low Power Mode warns, and
  `meta.json` records commits (gpusolver and pfs), binary sha256 / mtime, machine model, macOS version and
  the top CPU consumers at start.
- **Robustness.** Each run has a timeout (killed as a process group); a failed or malformed run is recorded
  (`fail`, `timeout`, `noresult`, `badresult`) and the matrix continues; `raw.csv` is appended after every
  run, and `--resume DIR` redoes only the missing / failed runs with the original configuration.
  `RESULT` lines are validated: all contract keys present, and flop, backend, iso, compress and check rule
  must echo what was asked (a solver that ignored a flag would otherwise be compared on a different
  problem).
- **Python stdlib only**, a shell entry point that builds pfs via `tools/pfs_baseline/build_pfs.sh`
  (`CUSTOM_ALLOC=1`) and execs the Python driver. All configuration is environment variables (matching
  `poc_baseline.sh`), plus `--quick` (S3, 1 run, 1% target), `--dry-run` and `--resume`.

## 3. Solver interface

Ours: the `bench/solve` contract (flags as `bench/solve_ref.cpp` plus `--backend`, `--threads`,
`--iso`/`--no-iso`, `--targets`, `--max-iters`, `--check-every`, `--fine-ratio`, `--chunk`, `--ring`; last
stdout line `RESULT key=value ...`). The driver always passes the full spot explicitly (board, pot, stack,
all six size strings, thresholds, both ranges), so it does not depend on the CLI's defaults.

**Optional keys `ev_oop`, `ev_ip`** (added by this track; not in the original contract): the root game
values in chips under the final average strategies, i.e. the state when the run stops (first check at or
below the tightest target, or max-iters), in the pfs `.pfsref` convention `ev p = pot/2 + compute_current_ev()[p]`,
so `ev_oop + ev_ip = pot`. Without them the report marks the EV cross-check `SKIP`; nothing fails.
`tools/pfs_baseline/poc_flop.rs` now prints them (computed after the loop, outside `solve_s`; verified
against `tests/data/pfs_ref/S3.pfsref`: 21.376917 / 33.623085 at iteration 170, identical), and
`tools/poc/mock_solve.py` emits them.

## 4. Correctness checks

The benchmark is only meaningful if both solvers solve the same game to the stated accuracy, so the
report checks, per (spot, flop), and counts failures (exit code 4):

1. Every run of every contender reached the tightest target (`final_pct` is the solver's own best
   response).
2. `ev_oop + ev_ip = pot` within 0.1% of the pot.
3. Pairwise game-value agreement. Let `e` be a profile's exploitability in chips (pfs definition: mean over
   both players of the best-response gain, game values zero-sum after removing pot/2). Then player OOP's
   value `u` under the profile lies in `[-BR_ip, BR_oop]`, an interval of width `2e`, and so does the
   equilibrium value. Two profiles a, b must therefore satisfy `|u_a - u_b| <= 2 (e_a + e_b)`. This is
   checked for every pair of runs of every pair of contenders (pfs vs ours, fp32 vs compressed, cpu vs
   hybrid), with `1e-4 x pot` slack for f32 rounding. At 0.3% pot on pot 55 the bound is ~0.66 chips:
   rigorous but loose; it catches a different game (sizes, ranges, isomorphism, payoffs) or a broken
   best response, not small strategy differences. The report also prints the observed max |delta| in
   % pot, and `EV_TOL_PCT` adds a fixed tolerance for a stricter run. For scale, on S3 QsJh2d pfs's
   `ev_oop` is 21.3853 at 1% pot (fp32 and compressed agree to 2e-4 chips) and 21.3769 at 0.3% pot: real
   solutions sit far inside the bound (about 0.02% pot apart), so `EV_TOL_PCT=0.1` is a reasonable strict
   setting once our solver is in.

Not checked here: strategies node by node (M3's `.pfsref` cross-checks cover semantics on S1-S3) and an
independent exploitability of our final strategy by pfs's best response (would need a strategy exchange
format). Iterations-to-target are shown side by side; with the same DCFR they should be close.

## 5. Testing

`tools/poc/test_poc.py`: unit tests (RESULT parsing, ranges identical to `tests/test_data.hpp` and
`poc_flop.rs`, RESULT validation), the full matrix as a dry run (interleaving, rotation, exact command
lines), end-to-end runs against `mock_solve.py` / `mock_poc_flop` (quick mode, failures and `--resume`,
EV mismatch -> exit 4, missing EVs -> SKIP, unreached target), and with `PFS_DIR` or `PFS_BIN` set a real
pfs smoke run (S3 QsJh2d, 1 run, 1% target: crossing at iteration 77, 0.976% pot, as in
`docs/design/pfs_ref.md`).
