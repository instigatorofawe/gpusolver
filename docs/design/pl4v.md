# PL4v: validation of the exact PLO engine (PV2-PV4)

Package PL4v of the PLO roadmap (plo_scope.md §8.2; validation ladder §6, stages PV2, PV3 and PV4). Branch
`pl/pl4v` from main 8013fb98, 2026-12-11. Engine under test: Engine B, `OmahaSolver` (pl4.md §2.5) and the
`hu_postflop_omaha` API engine (pl4.md §11), both on main.

PL4v adds validation only: fixtures, an LP reference, an f64 reference evaluator, full-range runs and symmetry
checks. No engine source changes unless a bug is found (then: a fix, a regression test and a note in §7). Hold'em
engines are not touched (no hold'em source, no shared header changes).

## 1. Scope

| Item (plo_scope.md PL4v row, §6) | This package | Where |
|---|---|---|
| PV2a clairvoyance fixtures (Chen & Ankenman 2006): closed-form solutions checked to tight tolerance | yes: PLO4 and PLO5, bettor out of position and in position, pot-sized and half-pot bets, a mixed and a pure (bluff-everything) regime | `tests/plo_validation.hpp`, `tests/test_plo_validation.cpp` |
| PV2b LP tool: exact sequence-form LP for small PLO river spots, compared with the CFR engine | yes: a small dense two-phase simplex in C++ (no new dependency, §3.2), river roots, unraked, ≤ 50 hands per player; CI fixtures and a CLI | same, `bench/plo_validate.cpp` (`plo_validate lp`) |
| PV3 full-range exact river (178,365 hands, 2 sizes) | yes: CI-sized version in `gpusolver_tests`; full range by `plo_validate river` on the box (curve, f64 reference, zero-sum, nuts never fold, suit permutation) | same |
| PV3 "f32 cpu vs f64 reference" | yes: an independent f64 evaluator of a fixed profile on river roots (§3.3) | `tests/plo_validation.hpp` |
| PV4 exact turn roots (full range) | yes: CI-sized symmetry and estimate checks; full range by `plo_validate turn` on the box (curve, memory vs estimate, thread-count bitwise determinism) | same |
| Suit-symmetry checks | yes: across solves (a suit permutation of board and ranges) and inside one solve (boards with an absent-suit symmetry) | same |
| Suit isomorphism as an optimization | **no** (pl4.md §11.9 item 1; not this package) | |

The `hu_postflop_omaha` API engine reports `OmahaSolver`'s numbers bitwise (pl4.md §11.10 B5), so the
fixtures run on `OmahaSolver` directly; one fixture also goes through the API (§4 V9) to tie the two.

## 2. Contracts and data formats

Everything is test and tool code. Nothing is added to the library or the API.

### 2.1 `tests/plo_validation.hpp` (header-only, namespace `gs::plo_valid`)

Shared by `gpusolver_tests` and `bench/plo_validate`:

```cpp
// Dense LP: minimize c.z subject to A z = b, z >= 0 (two-phase tableau simplex, §3.2).
struct LpResult { bool ok; std::string error; double objective; std::vector<double> z; int pivots; };
LpResult solve_lp(const DenseMatrix& A, std::vector<double> b, const std::vector<double>& c,
                  const std::vector<int>& basis_hint);      // per row: a unit slack column, or -1 (artificial)

// Exact equilibrium of a river-root OmahaSolver spot (unraked) by the sequence-form LP (§3.1), one LP per player.
struct RiverLp {
  double value[2];                                   // game value per player, chips relative to half the pot
  std::vector<std::vector<float>> strategy;          // [decision node] num_actions x num_hands(actor), action-major
  int pivots[2]; double seconds; size_t rows, cols;  // diagnostics
};
RiverLp solve_river_lp(const ActionTree&, const std::vector<Card>& board, const std::array<HandSet, 2>&, Variant);
void load_profile(OmahaSolver&, const std::vector<std::vector<float>>& strategy);  // set_average_strategy per node

// f64 reference evaluation of a river-root profile (§3.3).
struct F64Values { std::array<double, 2> br, cur; std::array<std::vector<double>, 2> ev; };
F64Values f64_river_values(const OmahaSolver&);   // the solver's average strategy, evaluated in f64

// Clairvoyance game (§3.4).
struct Clairvoyance { TreeConfig cfg; std::vector<Card> board; std::array<HandSet, 2> hands;
                      int bettor; double s, v; /* closed form: */ double bluff_freq, call_freq, value_bettor;
                      std::vector<uint8_t> nut; /* bettor hand i is a nut hand */ };
Clairvoyance make_clairvoyance(Variant, int bettor, int bet_pct, double v);
void load_closed_form(OmahaSolver&, const Clairvoyance&);

// Suit permutations (§3.5).
Card permute(Card, const std::array<uint8_t, 4>& pi);
HandSet permute(const HandSet&, const std::array<uint8_t, 4>& pi, std::vector<int>* to_new);
```

Units throughout are the engine's (solver.hpp): values in chips relative to having put in half the starting
pot, so the game values of the two players sum to 0 without rake; "% pot" is 100 × chips / starting pot.

### 2.2 `bench/plo_validate` (CLI, one line `RESULT ...` per run, like `plo_solve`)

```
plo_validate lp    [--k 4] [--board B] [--hands N] [--pot P] [--stack S] [--bet ..] [--raise ..] [--iters N] [--seed S]
plo_validate clairvoyance [--k 4] [--bettor 0|1] [--bet-pct 100] [--v 0.5] [--iters N]
plo_validate river [--board B] [--hands 0] [--bet "50%,pot"] [--raise pot] [--iters N] [--check-every N]
                   [--threads T] [--f64-ref] [--suit-perm] [--self-sym]
plo_validate turn  [--board B] [--hands 0] [--bet pot] [--raise pot] [--iters N] [--check-every N]
                   [--threads T] [--determinism T2]
plo_validate --smoke   (CTest plo_validate_smoke: every subcommand at toy size)
```

Every run prints the load average (getloadavg) at the start and the end, the peak RSS, and for `turn` the
engine's `estimate_memory` against `memory_bytes()` and the RSS. `--hands 0` = every live hand, weight 1.

## 3. Algorithms

### 3.1 Sequence-form LP for a river root (Koller, Megiddo & von Stengel 1996)

A river root has no public chance node; the chance move is the deal of the two private hands, with
probability w_i w_j / N for compatible (card-disjoint) hands, N = Σ w_i w_j over compatible pairs (the engine's
normalization, recomputed here by an O(n0 n1) loop). Player p's sequences are (hand, template sequence): the
empty sequence and one per (p's decision node, action) on the path. Realization plans: x[i][∅] = 1 and, at each
of p's decision nodes n with parent sequence σ, x[i][σ] = Σ_a x[i][σ·a]. The payoff matrix
A[(i,σ0),(j,σ1)] = Σ over terminals z whose last sequences are (σ0, σ1) of w_i w_j / N × u0(z, i, j), with
u0 = `ActionTree::payoff(z, 0)` at folds and payoff × sign(rank_i − rank_j) at showdowns, ranks by
`evaluate_omaha` / `evaluate_hand` per hand (not the engine's rank groups, subset bins or kernels).

LP for player 0: maximize Σ_j q_(j,root) over x ≥ 0 and free q (one per row of player 1's constraint matrix F)
subject to E x = e and F^T q − A^T x ≤ 0. Its optimum is the game value v0* and x is a maximin plan. The same
LP with the roles swapped (matrix −A^T) gives v1* and player 1's plan; duality requires v0* + v1* = 0, a check
on the LP code itself. Plans become behaviour strategies by x[σ·a] / x[σ] (uniform where x[σ] = 0: unreached
by the player's own play, so irrelevant to its guaranteed value).

Raked trees are not zero-sum; the LP fixtures are unraked (rake is covered by PV1's K = 2 comparison with
RefSolver, pl4.md §7.1 G4).

### 3.2 The LP solver: a small dense simplex (decision)

No LP solver is installed on the Mac or the box (no scipy, HiGHS, GLPK, CBC or lp_solve; only numpy on the box),
and plo_scope.md §6 wanted an offline Python tool with scipy / HiGHS "not a build dependency". Conservative
default taken: **a small dense two-phase tableau simplex in C++ in the test tree**, about 150 lines, no new
dependency, runs in CI. Standard form min c·z, A z = b ≥ 0, z ≥ 0; free q split as q⁺ − q⁻; the inequality
rows get slacks, which start in the basis (b = 0 there), so only the E rows need artificials. Pricing:
Dantzig's most negative reduced cost, switching to Bland's rule after 50 consecutive degenerate pivots (the
sequence-form LP is highly degenerate: most right-hand sides are 0) and back after a non-degenerate pivot;
pivot tolerance 1e-9, optimality tolerance 1e-11 (payoffs are scaled to pot units, entries ≤ 1e2). Cost
O(rows × columns) per pivot: about 1-10 s for 50 hands per player on the 45-node tree, milliseconds at CI size.

The LP result is not trusted on its own: (a) LP0 and LP1 must agree (v0* + v1* = 0 within 1e-9 pot), and (b)
the LP profile loaded into the engine must have exploitability ≤ 1e-6 pot by the engine's best response, which
was itself checked against an independent brute force (pl4.md §7.1 G6). An LP bug and an engine bug would have
to coincide to pass both.

### 3.3 f64 reference evaluator for river roots (PV3)

`f64_river_values` walks the tree with f64 reach rows, the solver's average strategy widened to f64 and f64
terminal sums, and returns both players' best-response values, current values and per-hand values. Terminals:
fold = payoff × compatible opponent reach by inclusion-exclusion over dense f64 tables of subset sums indexed by
the subset's cards in base 52 (|S| = 1..K−1) plus an identical-hand map; showdown = a sweep over hands sorted by
`evaluate_omaha` rank with the same tables filled as the sweep goes. Its code shares nothing with
`SubsetIndex`, `OmahaRiverRanks`, `k_fold` / `k_showdown` or the solver's walk; it uses the same algorithmic
idea (inclusion-exclusion) as the engine, whose O(n²) equivalence is G1 / G6. K ≤ 4 (PLO5's 52⁴ table is
58 MB; PV3 is PLO4). Cost about 0.5 s per terminal at full range.

PLAN §5's criterion for a faster backend against the reference on a fixed profile is 1e-4 relative; here the
gate is the stronger absolute form in §4.

### 3.4 Clairvoyance fixture

River board Ah Kd 8c 5s 2h (no flush possible). Bettor X's hands draw from cards {Ac, As} ∪ FX, FX =
{9c, 9d, Tc, Td, Jc, Jd}; caller Y's from {Kc, Ks} ∪ FY, FY = {Qc, Qd, Qs, Jh}. X's nut hands are Ac As plus
K − 2 cards of FX (trip aces or better), X's air hands are K cards of FX (at most one pair, no straight), Y's
hands are Kc Ks plus K − 2 cards of FY (trip kings, no straight). Every X hand is card-disjoint from every Y hand,
so there is no card removal, and the test asserts nut > every Y > air with `evaluate_omaha`. Weights: nut hands
1, air hands scaled so the nut fraction is v. Tree: pot-limit, pot 100, stack 1000, X has one bet size s (100%
or 50% of the pot), no raises; Y has no bet. If X is in position, X acts after Y's only action (check).

Closed form for v < (1 + s) / (1 + 2s): X bets every nut hand and bluffs with a fraction s / (1 + s) × v / (1 − v)
of its air (so bluffs are s / (1 + 2s) of the betting range: 1/3 at s = 1); Y calls with frequency 1 / (1 + s)
(1/2 at s = 1). X's game value (share of the pot) is v P (1 + 2s) / (1 + s), Y's is P minus that; per hand, X's
nut hands are worth P (1 + 2s) / (1 + s), its air 0, every Y hand P − X's value. For v ≥ (1 + s) / (1 + 2s) X bets
everything and Y always folds (value P to X). In the mixed regime only the range-level frequencies are unique;
the engine gives strategically identical hands identical strategies (same regrets), so per-hand frequencies
are checked too.

### 3.5 Suit symmetry

**Across solves.** For a suit permutation π, the spot (π(board), π(ranges)) is the same game. Checks: (a) a
fixed profile mapped through π (hand i of the original ↔ hand π(i)) gives the same best-response values,
current values and per-hand root EVs to f32 rounding; (b) two independently trained solves have exploitability
and per-hand EVs equal within tolerance (not bits: hand order and summation order differ). PV3: on exploitability
and per-hand EV.

**Inside one solve.** A board whose suits leave two suits absent (river Ah Kh 7h 4d 2d; turn Ah Kh 7d 2d), with
hand sets closed under the swap σ of the two absent suits (full ranges are), is invariant under σ: hand h and
σ(h) must get the same strategy at every decision node (on a turn root: river board b ↔ σ(b)) and the same root
EV. Checked to a tolerance after training (the two hands' sums run in different orders).

### 3.6 Full-range runs (PV3, PV4)

`plo_validate river` (178,365 hands per side, pot-limit "50%,pot" / raise "pot", pot 100, stack 1000, board
Th8h4s3c2h, PV3's "2 sizes"), `plo_validate turn` (full range, Jc8d5d2s, "pot" / "pot", pot 100, stack 400). One run
per configuration. Correctness runs are niced, without the measure lock; a run whose timings are reported as
timings takes ~/gpusolver/.measure.lock. Curves: exploitability every `--check-every` iterations with the
elapsed time and load average.

## 4. Gates (numeric)

Thresholds marked "calibrated" are set from the first measurement with a margin (the fixtures are deterministic;
plo_scope.md §6's 20-seed rule applies to sampled engines).

| Id | Check | Threshold |
|---|---|---|
| V1 | Clairvoyance, closed form loaded into the engine (PLO4, PLO5; bettor OOP / IP; s = 1 with v = 1/2, s = 1/2 with v = 0.6, s = 1 with v = 0.8 pure): exploitability, game values, per-hand EVs | exploitability ≤ 1e-6 pot; values and per-hand EVs within 1e-6 pot of the closed form |
| V2 | Clairvoyance, DCFR from scratch (same fixtures): exploitability, range-level and per-hand bluff and call frequencies, game value | calibrated, at most 1e-3 % pot after 2,000 iterations; frequencies within 1e-2; value within 1e-4 pot; nuts never check (frequency ≤ 1e-4) |
| V3 | LP self-check on random PLO4 / PLO5 / hold'em (K = 2) river spots, 10-24 hands per side with card removal, the 45-node pot-limit tree "50%,pot" / "pot" | v0* + v1* within 1e-9 pot |
| V4 | LP profile in the engine | exploitability ≤ 1e-6 pot; current value within 1e-6 pot of v0* |
| V5 | DCFR vs LP (same spots, 2,000 iterations) | v0* inside the engine's best-response bracket [−br1, br0] ± 1e-6 pot; \|cur0 − v0*\| ≤ 2 × exploitability + 1e-6 pot; exploitability ≤ 0.01% pot (calibrated) |
| V6 | PV3 CI size: PLO4 river 3,000 random hands per side, 300 iterations: f64 reference vs engine on the trained profile | BR and current values within 1e-6 pot; per-hand EVs within 1e-5 pot; exploitability ≤ 0.5% pot; zero-sum \|cur0 + cur1\| ≤ 1e-6 pot; nut hands' fold frequency ≤ 1e-5 at every node facing a bet |
| V7 | Suit symmetry across solves (PLO4 river 2,000 hands, turn root 200 hands): (a) fixed profile mapped; (b) independent training, 200 / 100 iterations | (a) BR and current values within 1e-6 pot, per-hand EVs within 1e-5 pot; (b) exploitability within 1e-3 relative + 1e-5 % pot, per-hand EVs within 0.1% pot (calibrated) |
| V8 | Suit symmetry inside one solve (river and turn boards with two absent suits, hand sets closed under σ) | per-hand strategies within 1e-3 and per-hand EVs within 1e-4 pot after 200 / 60 iterations (calibrated) |
| V9 | API tie-in: a clairvoyance spot through `hu_postflop_omaha` (spot JSON, job, iterate) reports the same exploitability as `OmahaSolver` | equal bits (as pl4.md B5) |
| V10 | PV3 full range (box, `plo_validate river --f64-ref --suit-perm`): convergence curve; f64 reference; zero-sum; nuts never fold; suit permutation | ≤ 0.3% pot (curve recorded); V6's tolerances; V7 (b)'s |
| V11 | PV4 full range (box, `plo_validate turn --determinism 7`): convergence curve, memory, thread-count determinism | ≤ 0.5% pot if reached inside the 15-minute budget, else the curve is recorded and the long run is a documented follow-up; `memory_bytes()` = estimate (exact bins) and peak RSS within ±10% of `memory_bytes()` + inputs; fingerprints at T and T2 threads equal bits |
| N1 | Hold'em untouched | no source outside `tests/`, `bench/`, `docs/` changed (git diff --stat) |

## 5. Test plan

- `tests/test_plo_validation.cpp` (globbed into `gpusolver_tests`, prefix `plo_valid_`): V1-V9 at CI size, a few
  seconds each in Release. The longest (V6, V7) are listed for the sanitizer fast-subset skip list if they exceed
  its budget.
- `bench/plo_validate.cpp`, `plo_validate_smoke` in CTest: every subcommand at toy size.
- Full-range runs (V10, V11) on the box with the commands of §6, results in §7.
- Full `ctest` on the box (linux-clang). The Mac builds and runs `gpusolver_tests plo_` (no GUI, Metal or API
  source changes, so the GUI suite is not affected).

## 6. Risks

1. **Simplex robustness**: a hand-written dense simplex on a degenerate LP could cycle or lose precision. Bland's
   fallback guarantees termination; the duality check (V3) and the engine's exploitability of the LP profile (V4)
   catch a wrong optimum. Size is bounded (≤ 50 hands per player) by the tool.
2. **Within-solve symmetry under f32**: h and σ(h) see different summation orders, and regret matching can amplify
   one-ulp differences (PLAN §5). The tolerances are calibrated, and the fixed-profile check (V7 a) is the exact one.
3. **Full-range turn root memory and time**: about 6.6-8 GB and seconds per iteration on a shared box; the run is
   kept under 15 minutes and stopped there (curve recorded), the longer convergence run is a follow-up.
4. **Box load**: other packages build on the box; full-range timings are reported with the load average and are
   not gates.

## 7. Results

(Filled in after the runs.)
