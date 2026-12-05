# postflop-solver reference data and PoC timing harness

Status: 2026-12-05, branch `pfs-ref`. Tools and the exact `.pfsref` field definitions:
`tools/pfs_baseline/README.md`.

## What was built

- `tools/pfs_baseline/dump_ref.rs`: a postflop-solver (pfs) example program that solves one spot
  through pfs's public API and writes a `.pfsref` file: spot config, hand lists, exploitability trace,
  final exploitability, root EVs, per-hand EVs and equities, and (full dumps) the average strategy of
  every decision node, with all turn/river cards dealt.
- `make_refs.sh` (+ `build_pfs.sh`): clean pfs clone at `9d1509f` (refuses a modified/instrumented
  checkout), builds our examples, generates S1/S2/S3, validates each with `check_ref.py`, and files
  outputs <= 2 MB under `tests/data/pfs_ref/` and larger ones under `bench/data/pfs_ref/` (gitignored).
- `check_ref.py`: independent validator. It expands the range strings itself, checks hand lists and
  their order (and against `bench/data/srp_btn_bb_QsJh2h.txt`), strategy sums, the EV identities,
  equity sums, trace order and preorder node paths.
- `poc_flop.rs` + `poc_baseline.sh` + `poc_aggregate.py`: the PLAN §0 baseline matrix (S3/S4 ×
  QsJh2d/QsJh2h × fp32/compressed × N runs, interleaved), crossing times at 1/0.5/0.3% pot, ms/iter,
  pfs memory estimate, max RSS and peak footprint, `raw.csv` + `summary.csv` (medians).

## Decisions

- **Separate timing program instead of extending `profile_flop.rs`.** `profile_flop` calls
  `prof_counters`, which only exists in the instrumented build. The PoC baseline must use an
  unmodified pfs, so `poc_flop.rs` is a separate example and `build_pfs.sh` refuses modified clones.
- **CLI flags for `dump_ref`, env vars for `poc_flop`** (the latter matches `profile_flop`).
- **S1/S2 run a fixed 4000 iterations instead of a % target.** Both are cheap (0.4 s and 4.7 s), so a
  tighter reference costs nothing: ~0.001% pot, far below any cross-check tolerance, and the
  iteration count is reproducible. 4000 is below pfs's next average-strategy reset at 4096. Each also
  has a trace every 10 iterations, for iteration-level comparisons with our DCFR.
- **S3 stops at 0.3% pot** (the PoC target), checked every 10 iterations, trace every 10.
- **ev line** = `pot/2 + compute_current_ev()[p]`, written directly from pfs rather than derived from
  hand_ev; the checker verifies it equals the normalized-weight average of hand_ev, which pins the
  hand_ev normalization down independently.
- **Floats** use Rust's shortest round-trip formatting (exponent form outside [1e-4, 1e7)), which
  keeps pure strategies as `0`/`1` and files small.
- **Chance traversal** uses `possible_cards()` and deals every card in it (isomorphic ones included;
  pfs's `strategy()` already un-swaps hand order). Cards outside it are skipped; there are none
  besides the board on S1/S2.

## Measurements (indicative; machine shared with two other agents)

References (12 threads, fp32):

| Spot | Iterations | Exploitability | Solve time | ms/iter | File | Decision nodes |
|---|---|---|---|---|---|---|
| S1 river | 4000 | 0.00184 chips = 0.00092% pot | 0.38 s | 0.09 | 154 KB, tests/data | 20 |
| S2 turn | 4000 | 0.000735 chips = 0.00061% pot | 4.67 s | 1.17 | 4.5 MB, bench/data | 1352 (8 turn, 1344 river) |
| S3 flop | 170 | 0.163 chips = 0.296% pot | 48.0 s | 282 | 22 KB, tests/data | summary only |

Whole `make_refs.sh` (all three, including build check, best responses and dumps): 61 s wall.
Root EVs: S1 OOP 93.629 / IP 106.371 (pot 200); S2 55.957 / 64.043 (pot 120); S3 21.377 / 33.623
(pot 55). Hand counts OOP/IP: S1 347/458, S2 354/466, S3 372/483. Max |sum of strategy - 1| over
unblocked hands: 1.4e-7. S3 memory: pfs estimate 2.88 GiB fp32 (1.47 GiB compressed); the rainbow
flop has no isomorphism, hence ~1.7× PLAN §3a's 1.7 GiB on QsJh2h.

S3 exploitability trace (% pot): 10: 79.8, 20: 26.8, 30: 7.0, 40: 3.3, 50: 1.95, 60: 1.35,
70: 1.46 (average-strategy reset at 64), 80: 0.89, 100: 0.59, 110: 0.51, 120: 0.45, 170: 0.296.

PoC smoke test (`SPOTS=S3 FLOPS=QsJh2d COMPRESS=0 RUNS=1 TARGETS=1`): 1% first reached at iteration
80, 25.5 s of solve time; 319 ms/iter; best response 314 ms per call (excluded); max RSS 2.74 GiB.
The full matrix was not run (shared machine); the orchestrator runs it on an idle machine.

## Deviations

- S2 (4.5 MB) exceeds the 2 MB commit limit and is generated into `bench/data/pfs_ref/`; consumers
  must run `make_refs.sh <pfs_dir> S2` (about 5 s plus the build) or skip.
- S1/S2 use a fixed iteration count rather than the 0.01% / 0.05% targets suggested in the brief
  (they reach 20-80× lower exploitability for seconds of work).

## Open questions

- **Crossing granularity.** Crossing times are measured at 10-iteration checks, like pfs's `solve()`.
  On S3 that is ~3 s of granularity against ~25 s to 1%. `CHECK_EVERY=1` gives exact crossings (best
  response is excluded from the timings, so only wall time grows, ~2×). We should use the same check
  interval for our solver, or both exact.
- **Exploitability is not monotone** in pfs (resets at powers of 4, e.g. S3 1.35% at 60 → 1.46% at 70).
  We report the first crossing, which is what a user stopping at the target experiences.
- **pfs's average strategy is not reach-weighted** (cumulative strategy += current strategy). Our DCFR
  will likely differ, so per-iteration traces are comparable in shape, not value; EVs and strategies
  at low exploitability are the real cross-check. Equilibria need not be unique, so strategy
  comparisons need tolerances, or comparison through EVs.
- S2 could fit in git if strategies were stored with fewer digits, but the agreed format requires
  round-trip f32.
