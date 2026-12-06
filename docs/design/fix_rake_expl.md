# Fix: exploitability with rake (progress, summary/root, saved metrics)

Branch `fix/rake-expl`. Found in P2 acceptance; present on main before this fix.

## Bug

`HuBackend::measure()` (src/session/hu_backend.cpp) and `solfile::summary_root()` (src/gsol/gsol.cpp)
computed exploitability as `(br[0] + br[1]) / 2`. With rake the game is not zero-sum, so this short form is
too low by half the expected rake (nodeview.md §5, gsol_format.md §4.5). On
tests/fixtures/spot/pio_options.normalized.json (5%, cap 3) it was about -2.57% pot. That value went to the
progress board, the log, `--target` (the solve stopped at the first measurement), the saved provenance
metrics, `summary/root` and `isolver info`. On a smaller raked river spot the short form was about 1.5 chips
low but still positive: the target stopped the solve while the real exploitability was 2.24% pot, above a
1% target.

## Fix

Both places now compute `Solver::exploitability()` from the best response they already have: unraked
`(br0 + br1) / 2` (unchanged), raked `((br0 - cur0) + (br1 - cur1)) / 2` with `cur = Solver::current_values()`.
That is one extra average-strategy traversal per seat, with rake only, and no second best response.
`measure()` caches the value per iteration next to `br_` (new member `expl_chips_` in hu_backend.hpp). MES
(`br + pot / 2`) and every unraked number are unchanged.

## Tests

- `api_hu_raked_exploitability` (tests/api/test_hu_backend.cpp): a raked river spot through JobCore with
  target 1% pot. Checks: stop reason "accuracy reached" after the first measurement, every trace value >= 0,
  metric == `Solver::exploitability()` / `_pct()` at the same iteration (1e-9), the real exploitability within
  the target, and the short form lower by more than 0.25 chips.
- `api_gsol_e7a_summary_raked` (tests/api/test_gsol_e7a.cpp): `summary_root()` on a raked RefSolver. Checks:
  `exploitability_chips` / `_pct` exactly equal `Solver::exploitability()` / `_pct()` and are >= 0, the MES - EV
  identity of nodeview.md §5 holds, and the EVs sum to less than the pot.
- `isolver_solve_raked` (tests/cli): `isolver solve` on pio_options.normalized.json (12-node tree, ~0.3 s).
  With `--target 0.5`: "accuracy reached", no negative exploitability in the summary or `info`, and saved
  `exploitability_pct` in [0, 0.5]. A second solve with `-v --max-iters 10 --target 0` checks the
  per-measurement log line ("t=... exploitable for ...", the value the progress shows) and the "Results:" line
  are not negative (about 0.22 chips; the short form gave -1.19 chips). The default output has no progress
  line to check: isolver prints progress only after >= 1 s and the per-measurement lines only with `-v`.
- All three fail on the old code and pass with the fix.

## Goldens and fixtures

Nothing needs regenerating. tests/fixtures/gsol (golden_river, golden_turn) are unraked (`rake.pct` 0), and
tools/gsol_golden already uses `Solver::exploitability()`. tests/fixtures/api come from the stub backend on an
unraked spot. tests/fixtures/jobstate has no metrics.

## Docs

nodeview.md §5, gsol_format.md §4.5 and solve_backend.hpp already describe the correct definition. One stale
line, which is not part of this fix: nodeview.md §5 (line 114) still says "Payoffs are not rake-aware
yet (E15 adds rake …)". `api_values_raked` shows the value evaluator follows rake, so the integrator may want
to drop that sentence.

## Verification

macOS arm64 (`ctest --preset macos`) and Linux arm64 (Docker gpusolver-dev:24.04, clang 18, Release), also
rerun after the review fix to isolver_solve_raked: all tests pass, with gpusolver_schema_validate skipped on
both, as on main. Linux x86-64 was not run; the change
has no platform-specific code. The new tests take about 0.3 s each.
