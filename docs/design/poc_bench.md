# PoC benchmark driver (tools/poc)

Status: 2026-12-05. Implements the measurement side of PLAN §0; usage in `tools/poc/README.md`.

## 1. What it measures

Per (spot, flop, contender): solve seconds at the first exploitability check at or below each target
(1 / 0.5 / 0.3% of the starting pot), the iteration and check gap of that crossing, ms/iteration,
best-response ms per call, setup time, each solver's own memory figure, peak RSS / footprint and
real / user / sys time from `/usr/bin/time -l`. Contenders: pfs fp32 and 16-bit compressed (custom-alloc build, 12 threads), ours `cpu`
and `hybrid` with isomorphism (pfs always merges isomorphic chances, so `--iso` is the like-for-like
setting; `ISO=0` exists for experiments). Spots S3 / S4 on QsJh2d / QsJh2h.

## 2. Decisions

- **One check rule for everyone**, the one of `tools/pfs_baseline/poc_flop.rs`: every `CHECK_EVERY` (10)
  iterations, plus every iteration while the last exploitability is within `FINE_RATIO` (1.5) x the next
  unreached target. Crossings are then exact to the iteration in practice (`gap` = 1), so time-to-target
  does not depend on check granularity. Best-response time is excluded from solve time for both sides;
  setup (tree build, allocation, GPU pipeline creation) is reported separately (`build_s`) and excluded.
  That split rests on each binary's own timers, so the driver checks it from outside (section 4, item 6): it
  reports `unaccounted_s` = wall - (`build_s` + `solve_s` + best-response time) per run and warns when ours
  exceeds pfs's, and it reports speedups including setup (`t + build_s`) next to the headline ones. pfs
  allocates in setup but first-touches its storage in the first iterations; whether our arena is
  pre-faulted in setup is the solver's choice, and the incl.-setup speedup shows its effect.
- **Fresh process per run, interleaved runs.** Run 1 of every config, then run 2, ..., so slow drifts
  (thermal, background load) spread over all contenders instead of biasing one; the contender order is
  rotated by one position each run so no contender always follows the same predecessor. Each config gets
  `WARMUP` (1) discarded short runs right before its first timed run (binary in page cache, Metal shader
  cache, rayon start-up).
- **Median, min kept (and 2026-12-06/07 default measurement policy).** `tools/poc/poc_run.py` defaults to
  `RUNS=3`, which is the **PoC record's setting**: for full PoC runs, the driver takes the median over 3 runs
  as the headline (robust to one disturbed run) and keeps the min in parentheses and in `speedups.csv`
  (`*_min`) as the "best achievable" view. A target not reached in some run makes the median `n/r` (not
  reached), never a silently shorter median. **Project-wide default for new measurements (user decision
  2026-12-06/07, PLAN.md §6):** pass `RUNS=1` (**one run per configuration by default**), and use repeated or
  interleaved runs only when close to a decision threshold, when a number fails or looks disturbed, or when a
  regression is suspected (`pfs_box.md` used 3 interleaved rounds on S3 and 1 run on S4).
- **Best pfs per target.** PLAN §0 says "best of fp32 and compressed": we pick the faster median per
  (spot, flop, target), and name it in the verdict table.
- **Machine guards.** Before each timed run the driver waits until the 1-minute load average is below
  `LOAD_MAX` (2.5; an idle M4 Pro sits around 1-2). It gives up after `LOAD_TIMEOUT` and flags the row
  (`ok+loadtimeout`) rather than stall a multi-hour run. The wait doubles as a cool-down after heavy runs,
  which matters on a laptop chassis. It also waits until the thermal pressure level is at most `THERM_MAX`
  (0): `pmset -g therm` prints only "No ... recorded" notes on Apple Silicon, so the level comes from
  `notifyutil -g com.apple.system.thermalpressurelevel` (0 nominal .. 4), read before and after every run
  (a run with level > 0 is flagged `+thermal`). Contention during a run shows in `cpu_util` = (user + sys) /
  real from `/usr/bin/time` (pfs S3: ~10.8 of 12 cores). Each row records load, power source and thermal
  state; the run is refused on battery (`ALLOW_BATTERY=1` overrides, with a warning), Low Power Mode warns, and
  `meta.json` records commits (gpusolver and pfs), binary sha256 / mtime, machine model, macOS version and
  the top CPU consumers at start.
- **Robustness.** Each run has a timeout (killed as a process group); a failed or malformed run is recorded
  (`fail`, `timeout`, `noresult`, `badresult`) and the matrix continues; `raw.csv` is appended after every
  run, and `--resume DIR` redoes only the missing / failed runs with the original configuration. Failed
  attempts stay in `raw.csv` (the later row for the same run wins; the report lists earlier ones as
  superseded history), and `--resume` refuses if either binary's sha256 changed since the run started
  (`FORCE_MIXED=1` overrides; the hash is recorded per row and the report flags `MIXED BINARIES`).
  `RESULT` lines are validated: all contract keys present and well-formed (a malformed value makes the run
  `badresult`, never a crash), and flop, backend, iso, compress, check rule and threads must echo what was
  asked (a solver that ignored a flag would otherwise be compared on a different problem). pfs must report
  `alloc=custom` (`poc_flop.rs` prints `cfg!(feature = "custom-alloc")`), so a default-allocator build is
  never labelled as Desktop Postflop's engine (`PFS_ALLOC=system` to benchmark one on purpose).
- **Criteria with a margin.** "cpu beats pfs" and "hybrid beats cpu" are YES only when they hold in every
  cell for median and min-of-runs times, each both as solve time `t` and as `t + build_s`, and hybrid vs
  cpu needs `MIN_GAIN` (1.10x): PLAN §0 asks for a meaningful GPU gain, and 3 runs on a laptop cannot
  resolve 1-2%. Setup-inclusive gating is there because solvers split first-touch / setup work
  differently: pfs fp32 allocates lazily and pays ~1 s of page faults (2.8 GiB) in iteration 1 on S3, i.e.
  inside `solve_s`; a backend that pre-faults its arena or creates and touches Metal buffers in setup would
  otherwise get that time excluded from its headline. "Best pfs" is chosen per statistic (the variant with
  the lower median need not have the lower min or setup-inclusive time).
- **Machine-state flags gate the criteria.** Runs that started after a load-wait timeout (`+loadtimeout`),
  ran under thermal pressure (`+thermal`) or have `cpu_util` more than `CPU_DROP` (25%) below their
  config's median (contention during the run, which the start-time load guard cannot see; only for configs
  with >= 2 runs and a median of >= 2 busy cores) are kept in the statistics but mark the criteria NOT
  verified.
- **Measured memory is the max of peak RSS and peak footprint.** The hybrid backend's Metal allocations
  that are not mapped into the CPU count in the footprint but can be missing from RSS.
- **Python stdlib only**, a shell entry point that builds pfs via `tools/pfs_baseline/build_pfs.sh`
  (`CUSTOM_ALLOC=1`) and execs the Python driver. All configuration is environment variables (matching
  `poc_baseline.sh`), plus `--quick` (S3, 1 run, 1% target), `--dry-run` and `--resume`.

## 3. Solver interface

Ours: the `bench/solve` contract (flags as `bench/solve_ref.cpp` plus `--backend`, `--threads`,
`--iso`/`--no-iso`, `--targets`, `--max-iters`, `--check-every`, `--fine-ratio`, `--chunk`, `--ring`, and
since `eng_gpu_br.md`: `--check-rule predict|fine` (default `predict`; `tools/poc/poc_run.py` pins
`--check-rule fine` so PoC comparisons keep their rule), `--predict-safety S` (default `0.5`), `--cpu-eval`
(force CPU evaluation on CUDA), `--compare-eval` (evaluate every check on both paths); last stdout line
`RESULT key=value ...`, which since `eng_gpu_br.md` also includes `check_rule`, `wall_s` (solve plus best
responses), `w_<target>` (wall time including checks to each target), `gpu_eval`, and with `--compare-eval`
`eval_cmp_br` / `eval_cmp_expl` / `eval_cmp_ev`). The driver always passes the full spot explicitly (board,
pot, stack, all six size strings, thresholds, both ranges), so it does not depend on the CLI's defaults.

**Optional keys `ev_oop`, `ev_ip`** (added by this track; not in the original contract): the root game
values in chips under the final average strategies, i.e. the state when the run stops (first check at or
below the tightest target, or max-iters), in the pfs `.pfsref` convention `ev p = pot/2 + compute_current_ev()[p]`,
so `ev_oop + ev_ip = pot`. Without them the report marks the EV cross-check `SKIP`, the correctness
verdict says `INCOMPLETE (EV cross-check skipped for ...)`, the criteria are marked not verified, and the
driver exits 5 (`ALLOW_NO_EV=1` turns that into 0 for a timing-only run). **Request to the M4 track /
orchestrator: make `ev_oop` / `ev_ip` required keys of the `bench/solve` contract** (RefSolver's
`game_value` already uses this convention). Two further contract points the benchmark relies on: `solve_s`
must include everything the iterations need, including waiting for GPU work they submitted (no GPU work in
flight when the clock stops); and `build_s` must not contain solver iterations.
`tools/pfs_baseline/poc_flop.rs` now prints them (computed after the loop, outside `solve_s`; verified
against `tests/data/pfs_ref/S3.pfsref`: 21.376917 / 33.623085 at iteration 170, identical), and
`tools/poc/mock_solve.py` emits them.

## 4. Correctness checks

The benchmark is only meaningful if both solvers solve the same game to the stated accuracy, so the
report checks, per (spot, flop), and counts failures (exit code 4; missing EVs: exit 5, see section 3):

1. Every run of every contender reached the tightest target (`final_pct` is the solver's own best
   response).
2. `ev_oop + ev_ip = pot` within 0.1% of the pot.
3. Pairwise game-value agreement. Let `e` be a profile's exploitability in chips (pfs definition: mean over
   both players of the best-response gain, game values zero-sum after removing pot/2). Then player OOP's
   value `u` under the profile lies in `[-BR_ip, BR_oop]`, an interval of width `2e`, and so does the
   equilibrium value. Two profiles a, b must therefore satisfy `|u_a - u_b| <= 2 (e_a + e_b)`. This is
   checked for every pair of runs of every pair of contenders (pfs vs ours, fp32 vs compressed, cpu vs
   hybrid), with `1e-4 x pot` slack for f32 rounding. At 0.3% pot on pot 55 the bound is ~0.66 chips
   (2.2 chips at 1%): rigorous but loose, about 100x wider than real differences.
4. Empirical EV tolerance, default `EV_TOL_PCT` = 0.1% pot (0.055 chips; 0 = off): every pair must also
   agree that closely at the tightest target, else FAIL. For scale, on S3 QsJh2d pfs's `ev_oop` is 21.3853
   at 1% pot (fp32 and compressed agree to 2e-4 chips) and 21.3769 at 0.3% pot (0.015% pot apart); on
   QsJh2h fp32 and compressed at 1% differ by 0.005 chips. A different game (sizes, ranges, isomorphism,
   payoffs) moves the root value by far more.
5. Iterations to each target (WARN, does not change the exit code): ours vs pfs-fp32 (c16 if fp32 is
   absent) and cpu vs hybrid, relative difference above `ITER_TOL` (15%). Our cpu path runs pfs's exact
   DCFR (M3 matches it bit for bit in f64), so a larger gap means a different tree or a best response that
   under-reports exploitability, both of which would inflate the speedups while possibly staying inside
   the EV checks. pfs fp32 vs compressed is not compared (compression changes the trajectory).
6. Time accounting (WARN): `unaccounted_s` (section 2) of ours above pfs's by more than max(0.5 s, 5% of
   its solve time), or negative for anyone (reported times exceed the process wall time). pfs's closes to
   0.12-0.20 s on S3 (start-up, EV computation, freeing, exit). This catches time outside every timed
   part (e.g. GPU work drained at exit) but not time moved between timed parts, which cancels out.
7. Best response, hybrid vs cpu (WARN): both compute the same best response on the same tree, so hybrid's
   `br_ms_per_call` above cpu's by more than `BR_TOL` (15%, and > 1 ms) is warned. That is the signature
   of solve time hidden in the best-response timer, e.g. a GPU pipeline that has not drained when the
   solve clock stops and is waited for when the best response reads the arena; it would inflate every
   hybrid speedup while check 6 stays clean. Moving work into `build_s` is covered by the setup-inclusive
   criteria (section 2).

The verdict section prints a "Cross-checks" line under the PoC criteria; any FAIL, INCOMPLETE, WARN or
failed run appends "the criteria above are NOT verified".

Not checked here: strategies node by node (M3's `.pfsref` cross-checks cover semantics on S1-S3) and an
independent exploitability of our final strategy by pfs's best response (would need a strategy exchange
format).

## 5. Testing

`tools/poc/test_poc.py`: unit tests (RESULT parsing, ranges identical to `tests/test_data.hpp` and
`poc_flop.rs`, RESULT validation), the full matrix as a dry run (interleaving, rotation, exact command
lines), end-to-end runs against `mock_solve.py` / `mock_poc_flop` (quick mode, failures and `--resume`
with history and the binary-change refusal, EV mismatch by bound and by `EV_TOL_PCT` -> exit 4, missing
EVs -> INCOMPLETE / exit 5, iteration and accounting warnings, solve time moved into the best response
(`MOCK_BR_SHIFT`) or into setup (`MOCK_BUILD_S`), load-timeout runs, `MIN_GAIN`, malformed RESULT, pfs alloc
mismatch, unreached target). The mock sleeps for the times it reports (scaled by `MOCK_TIME_SCALE`), so
the accounting check sees an honest solver. With `PFS_DIR` or `PFS_BIN` set, a real pfs smoke run (S3 QsJh2d, 1 run, 1% target: crossing at iteration 77, 0.976% pot, as in
`docs/design/pfs_ref.md`).
