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
struct DenseMatrix { int rows, cols; std::vector<double> a; double& at(int r, int c); };
struct LpResult { bool ok; std::string error; double objective; std::vector<double> z; int pivots; };
LpResult solve_lp(const DenseMatrix& A, const std::vector<double>& b, const std::vector<double>& c,
                  std::vector<int> basis_hint,              // per row: a unit slack column, or -1 (artificial)
                  std::vector<double> b_pert = {});         // the perturbed rhs the pivoting follows (empty: b)

// Exact equilibrium of an unraked river-root spot by the sequence-form LP (§3.1), one LP per player; the tree,
// board, hand sets and variant are read from the solver (never its strategies or values).
struct RiverLp {
  std::array<double, 2> value;                       // game value per player, chips relative to half the pot
  std::vector<std::vector<float>> strategy;          // [decision node] num_actions x num_hands(actor), action-major
  std::array<int, 2> pivots, rows, cols; double seconds; std::string error;  // diagnostics; error empty on success
};
RiverLp solve_river_lp(const OmahaSolver&);
void load_profile(OmahaSolver&, const std::vector<std::vector<float>>& strategy);  // set_average_strategy per node

// f64 reference evaluation of a river-root profile (§3.3).
struct F64Values { std::array<double, 2> br, cur, game_value; std::array<std::vector<double>, 2> ev; };
F64Values f64_river_values(const OmahaSolver&);   // the solver's average strategy, evaluated in f64

// Clairvoyance game (§3.4).
struct Clairvoyance { TreeConfig cfg; std::vector<Card> board; std::array<HandSet, 2> hands;
                      int bettor; double s, v; bool mixed;
                      /* closed form: */ double bluff_freq, call_freq, value_bettor, ev_nut, ev_air, ev_caller;
                      std::vector<uint8_t> nut; /* bettor hand i is a nut hand */ };
Clairvoyance make_clairvoyance(Variant, int bettor, int bet_pct, double v);
void load_closed_form(OmahaSolver&, const Clairvoyance&);

// Suit permutations (§3.5) and other helpers.
using SuitPerm = std::array<uint8_t, 4>;           // suit s -> pi[s] (c, d, h, s = 0..3)
Card permute(Card, const SuitPerm& pi);
HoleCards permute(const HoleCards&, const SuitPerm& pi);
HandSet permute(const HandSet&, const SuitPerm& pi, std::vector<int>* to_new = nullptr);
std::vector<int> hand_map(const HandSet&, const SuitPerm& pi);      // position of pi(hand i) in the set, or -1
void map_profile(OmahaSolver& a, OmahaSolver& b, const SuitPerm& pi,
                 const std::array<std::vector<int>, 2>& to_new);    // a's average strategy into b's permuted spot
std::vector<int> nut_hands(const OmahaSolver&, int p, std::span<const Card> board);
uint64_t state_hash(OmahaSolver&);  // FNV-1a over regret and cumulative rows and the BR values (determinism)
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
rows get slacks, which start in the basis (b = 0 there), so only the E rows need artificials. The sequence-form
LP is highly degenerate (almost every right-hand side is 0), so the pivoting follows a **perturbed right-hand
side**: realization-plan rows Σ children − parent = δ, value rows relaxed by δ, δ ∈ [1e-9, 1e-8] per row from a
fixed xorshift sequence (both keep the LP feasible). With no degenerate pivots Dantzig's most-negative reduced
cost cannot cycle; the tableau carries B⁻¹b for the unperturbed b beside it, and the result is the final basis's
solution for the original b (an error if it is not feasible there; it never was). Bland's rule takes over for good
after 50 consecutive degenerate pivots (a guard; not reached in the runs of §7). Pivot tolerance 1e-9, optimality
tolerance 1e-10 (payoffs in pot units); tableau round-off below 1e-15 is flushed to keep rows sparse. Cost: 0.02-0.25
s at CI size (12-20 hands per side), 15-55 s at 40-50 hands per side on the 45-node tree (§7.1).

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
Th8h4s3c2h, PV3's "2 sizes"), `plo_validate turn` (194,580 hands per side, Jc8d5d2s, plo_scope.md §2.5's PL1 menu on
an SRP turn: bet 75%, raise pot, pot 75, stack 965; 146 nodes, 8.26 GB of strategies). One run per configuration. Correctness runs are niced, without the measure lock; a run whose timings are reported as
timings takes ~/gpusolver/.measure.lock. Curves: exploitability every `--check-every` iterations with the
elapsed time and load average.

## 4. Gates (numeric)

Thresholds marked "calibrated" are set from the first measurement with a margin (the fixtures are deterministic;
plo_scope.md §6's 20-seed rule applies to sampled engines).

| Id | Check | Threshold |
|---|---|---|
| V1 | Clairvoyance, closed form loaded into the engine (PLO4, PLO5; bettor OOP / IP; s = 1 with v = 1/2, s = 1/2 with v = 0.6, s = 1 with v = 0.8 pure): exploitability, game values, per-hand EVs | exploitability ≤ 1e-6 pot; values and per-hand EVs within 1e-6 pot of the closed form |
| V2 | Clairvoyance, DCFR from scratch (same fixtures): exploitability, range-level and per-hand bluff and call frequencies, game value | ≤ 0.02% pot after 4,000 iterations (calibrated, §7.1; planned: 1e-3 % pot after 2,000); range-level frequencies within 5e-3, per-hand spread ≤ 1e-6; value within 1e-4 pot; nuts never check (frequency ≤ 1e-4) |
| V3 | LP self-check on random PLO4 / PLO5 / hold'em (K = 2) river spots, 12-20 hands per side with card removal, three of the eight spots with hands held by both players (the identical-hand term), pot-limit "50%,pot" / "pot" trees (33-45 nodes); and the LP on the V1 clairvoyance fixtures | v0* + v1* within 1e-9 pot; clairvoyance: LP value within 1e-9 pot of the closed form, range-level frequencies within 1e-6 (mixed regime) |
| V4 | LP profile in the engine | exploitability ≤ 1e-6 pot; current value within 1e-6 pot of v0* |
| V5 | DCFR vs LP (same spots, 2,000 iterations) | v0* inside the engine's best-response bracket [−br1, br0] ± 1e-6 pot; \|cur0 − v0*\| ≤ 2 × exploitability + 1e-6 pot; exploitability ≤ 0.01% pot (calibrated) |
| V6 | PV3 CI size: PLO4 river 3,000 random hands per side, 300 iterations: f64 reference vs engine on the trained profile | BR and current values within 1e-7 pot; per-hand EVs within 2e-6 pot (tightened from 1e-6 / 1e-5 after §7.1); exploitability ≤ 0.5% pot; zero-sum \|cur0 + cur1\| ≤ 1e-6 pot; nut hands' fold frequency ≤ 1e-5 at every node facing a bet |
| V7 | Suit symmetry across solves (PLO4 river 2,000 hands, turn root 200 hands): (a) fixed profile mapped; (b) independent training, 200 / 100 iterations | (a) BR and current values within 1e-6 pot, per-hand EVs within 2e-6 pot; (b) exploitability within 1e-6 relative, per-hand EVs within 1e-5 pot (tightened from 1e-3 / 0.1% pot: observed bitwise equal, §7.1) |
| V8 | Suit symmetry inside one solve (river and turn boards with two absent suits, hand sets closed under σ) | per-hand strategies within 1e-5 and per-hand EVs within 1e-6 pot after 200 / 60 iterations (tightened from 1e-3 / 1e-4 pot: observed bitwise equal) |
| V9 | API tie-in: a clairvoyance spot through `hu_postflop_omaha` (spot JSON listing the hands, job, 4,000 iterations) reports the same exploitability as `OmahaSolver` on the fixture's hand sets; the closed-form value lies in the job's best-response bracket (`mes_seat0`, pot − `mes_seat1`) | equal bits; bracket ± 1e-6 pot |
| V10 | PV3 full range (box, `plo_validate river --f64-ref --suit-perm`): convergence curve; f64 reference; zero-sum; nuts never fold; suit permutation | ≤ 0.3% pot (curve recorded); V6's tolerances; V7 (b)'s |
| V11 | PV4 full range (box, `plo_validate turn --determinism 7`, plo_scope.md's PL1 menu on an SRP turn: pot 75, stack 965, bet 75%, raise pot): convergence curve, memory, thread-count determinism | ≤ 0.5% pot if reached inside the 15-minute budget, else the curve is recorded and the long run is a documented follow-up; `memory_bytes()` = estimate (exact bins) and peak RSS within ±10% of `memory_bytes()` + inputs; state hashes (regrets, cumulative strategies, best-response values) at T and T2 threads equal |
| N1 | Hold'em untouched | no source outside `tests/`, `bench/`, `docs/` changed (git diff --stat) |

## 5. Test plan

- `tests/test_plo_validation.cpp` (globbed into `gpusolver_tests`, prefix `plo_valid_`): V1-V8 at CI size;
  `tests/api/test_api_pl4v.cpp` (prefix `api_pl4v_`): V9. Each under 1 s in Release (§7.2), so none needs the
  sanitizer fast-subset skip list.
- `bench/plo_validate.cpp`, `plo_validate_smoke` in CTest: every subcommand at toy size.
- Full-range runs (V10, V11) on the box with the commands of §6, results in §7.
- Full `ctest` on the box (linux-clang). The Mac builds and runs `gpusolver_tests plo_` (no GUI, Metal or API
  source changes, so the GUI suite is not affected).

## 6. Risks

1. **Simplex robustness**: a hand-written dense simplex on a degenerate LP could cycle or lose precision. Bland's
   fallback guarantees termination; the duality check (V3) and the engine's exploitability of the LP profile (V4)
   catch a wrong optimum. Size is bounded (≤ 50 hands per player) by the tool. (Happened: §7.3.)
2. **Within-solve symmetry under f32**: h and σ(h) see different summation orders, and regret matching can amplify
   one-ulp differences (PLAN §5). The tolerances are calibrated, and the fixed-profile check (V7 a) is the exact one.
3. **Full-range turn root memory and time**: about 6.6-8 GB and seconds per iteration on a shared box; the run is
   kept under 15 minutes and stopped there (curve recorded), the longer convergence run is a follow-up.
4. **Box load**: other packages build on the box; full-range timings are reported with the load average and are
   not gates.

## 7. Results (2026-12-11)

No engine bug was found; no engine, API or hold'em source changed (N1). Commits on `pl/pl4v`: e8092245 (design),
4e8a2e1a (fixtures, LP, f64 reference, symmetry, CLI), 0f67f015, then the LP-vs-closed-form test, formatting and
this record.

### 7.1 Gates

| Gate | Result |
|---|---|
| V1 | `plo_valid_clairvoyance_closed_form`, 12 fixtures (PLO4 30 / 6 hands, PLO5 26 / 4; bettor OOP and IP; s = 1 v = 1/2, s = 1/2 v = 0.6, s = 1 v = 0.8): exploitability of the closed-form profile ≤ 1.7e-8 pot, game values within 2.4e-8 pot of the closed form, per-hand EVs within 1.0e-7 pot. **Pass** |
| V2 | `plo_valid_clairvoyance_cfr`, 4,000 iterations: exploitability 0.0043-0.0100% pot (mixed), 1.7e-6% (pure); bluff and call frequencies within 3.1e-4 of 1/2, 1/2 (s = 1) and 1/2, 2/3 (s = 1/2); per-hand spread 0 (identical hands get bitwise identical strategies); value bets 1.000000; values within 3e-8 pot. Calibration: 2,000 iterations gave 0.008-0.026% pot, so the planned 1e-3 % pot after 2,000 was not met: DCFR's average restarts at powers of 4 (curve 4,000: 0.0100, 8,000: 0.0075, 16,000: 0.0027, 20,000: 0.0090, 32,000: 0.0019% pot on PLO4 s = 1), so the gate is 0.02% pot at 4,000. The tight check of the closed form is V1. **Pass** |
| V3 | `plo_valid_lp_vs_cfr`: v0* + v1* within 1.4e-12 chips (pot 100) on PLO4 12 / 16 / 20 hands, PLO5 12, hold'em 16 hands per side, and on three spots where the players share hands (PLO4 16 of 16, PLO5 8 of 12, hold'em 10 of 16; §7.5); `plo_valid_lp_clairvoyance`: LP value equal to the closed form to 1e-12 on all 12 fixtures, bluff and call frequencies within 4e-9 of the closed form. **Pass** |
| V4 | LP profile in the engine: exploitability 3.2e-9 to 1.3e-8 pot, current value within 1.1e-8 pot of v0*. **Pass** |
| V5 | DCFR 2,000 iterations: v0* inside [−br1, br0] on every spot; exploitability 7e-8 to 1.4e-5 pot (gate 1e-4 pot = 0.01%). **Pass** |
| V6 | `plo_valid_river_f64_reference` (PLO4 Th8h4s3c2h, 3,000 × 3,000, 300 iterations, 0.015-0.021% pot): engine vs f64 reference BR values within 6.8e-10 pot, current values within 7.9e-10 pot, per-hand EVs within 1.9e-7 pot; zero-sum 1.3e-9 pot; nut fold frequency 0 at all 14 nodes facing a bet. **Pass** |
| V7 | `plo_valid_suit_permutation_across_solves`: (a) river and turn, fixed profile mapped: BR / current values within 2.2e-9 pot, per-hand EVs within 3.1e-7 pot; (b) trained independently: exploitability **bitwise equal** (0.03808217% / 0.04954173% river on Mac / box, 0.10745892% / 0.13571963% turn; the hand samples differ between the platforms' standard libraries), per-hand EVs within 2.3e-15 pot. **Pass** |
| V8 | `plo_valid_suit_symmetry_within_solve`: river AhKh7h4d2d (about 2,900 hands per side, 200 iterations, 17,000 hand pairs) and turn AhKh7d2d (about 290 per side, 60 iterations, 176,000-181,000 (hand, instance) pairs): strategies and root EVs of h and σ(h) **bitwise equal**. **Pass** |
| V9 | `api_pl4v_clairvoyance_through_api`: the spot JSON's hand lists give the fixture's colex ids; after 4,000 iterations the job's `exploitability_pct` 0.00996852% equals OmahaSolver's bit for bit; closed-form 75.0 inside [74.991590, 75.011528]. **Pass** |
| V10 | §7.3: ≤ 0.3% pot between iterations 50 and 75; f64 reference, zero-sum, nuts never fold, suit permutation all pass. **Pass** |
| V11 | §7.3: ≤ 0.5% pot between iterations 62 and 72 (0.176% at 100); estimate = build = 9,121.1 MB; peak RSS 9,161.6 MB = 1.001 × (build + inputs) (corrected in the fix pass, §7.5); 16 and 7 threads give equal state hashes after 2 iterations. **Pass** |
| N1 | `git diff --stat 8013fb98..HEAD`: only `tests/`, `bench/`, `docs/` (6 files, all new but `bench/CMakeLists.txt`, +9 lines there). **Pass** |

Reading. Two engine properties showed up that the plan had not counted on: (1) suit symmetry holds **bit for bit**
both across solves and inside one solve, although the hand order (colex ids) changes under a suit permutation: the
terminal kernels sum f32 terms in f64, and those sums are exact in any order at these sizes, so every f32 result
rounds identically; (2) identical hands get bitwise identical strategies (V2's per-hand spread 0). The gates keep a
margin (V7, V8) rather than demanding bits, since a later kernel (PL4k: f32 bins, lanes) may legitimately break
exactness while staying symmetric to rounding.

### 7.2 Suites

- Box (linux-clang Release, CPU build, `ctest -j4`, niced, load 8-20 from other packages): **138/138 passed, 0
  failed**, 20 skipped by their data or option gates (as on main), 548 s; `gpusolver_tests` 386 s;
  `plo_validate_smoke` 0.15 s. `gpusolver_tests plo_valid api_pl4v`: 8/8 (now 9/9 with `plo_valid_lp_clairvoyance`).
- Mac (Apple clang Release, Metal build, GUI off): `gpusolver_tests plo_ api_pl4` 80/80 before, `plo_valid
  api_pl4v` 9/9 after the last test was added (each case under 0.7 s; LP 0.62 s, the rest 0.12-0.31 s);
  `plo_validate --smoke` exit 0. No GUI, Metal, API or engine source changed, so the GUI suite was not rerun.
- Mac ASan + UBSan (RelWithDebInfo, `GPUSOLVER_SANITIZE=address,undefined`): `gpusolver_tests plo_valid api_pl4v`
  9/9 in 8.8 s and `plo_validate --smoke`, no reports. TSan not run (the tests add no threading of their own; the
  engine's thread pool is covered by `plo_engine_river_pass_bitwise` in the TSan label).

### 7.3 Full-range runs (box, one run each; load average recorded)

Ryzen 7 9700X, linux-clang Release. **PV3 river** (`plo_validate river --threads 16 --iters 300 --check-every 25
--f64-ref --suit-perm`, under the measure lock, load 7.9-11.2 from other packages; 178,365 hands per side, 45 nodes,
253 MB):

| Iterations | 25 | 50 | 75 | 100 | 150 | 200 | 250 | 300 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Exploitability (% pot) | 2.4913 | 0.4091 | 0.1963 | 0.1039 | 0.0479 | 0.0303 | 0.0200 | 0.0144 |

42.0 ms per iteration at 16 threads (the exploitability evaluation 0.04 s); zero-sum −8.5e-11 pot; nut fold
frequency at most 4.7e-14 (the first iteration's uniform strategy, discounted away); **f64 reference** on the final
profile: BR values within 2.5e-10 pot, current values within 2.3e-10 pot, per-hand EVs within 2.4e-7 pot, 1.2 s;
**suit permutation** (c→h, d→c, h→s, s→d): the permuted solve's curve is identical at every checkpoint and the
per-hand EVs are equal (max difference 0). Peak RSS 562 MB (two solvers; printed as 549 before the unit fix of §7.5).

Self-symmetry river, full range (`plo_validate river --board AhKh7h4d2d --threads 8 --iters 300 --check-every 100
--self-sym --f64-ref`, niced, no lock, load 12-13): 0.0846 / 0.0252 / 0.0117% pot at 100 / 200 / 300; h vs σ(h)
strategies within 8.2e-15, root EVs equal; f64 reference within 3.5e-10 pot (values) and 2.0e-7 pot (per-hand EVs);
nut fold 5.2e-15.

**PV4 turn** (`plo_validate turn --pot 75 --stack 965 --bet 75% --raise pot --threads 16 --iters 100
--check-every 10 --determinism 7 --det-iters 2`, under the measure lock, load 9.6-19.7 from other packages;
194,580 hands per side, 146 nodes, 48 river cards):

| Iterations | 12 | 22 | 32 | 42 | 52 | 62 | 72 | 82 | 92 | 100 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Exploitability (% pot) | 24.50 | 8.738 | 2.555 | 1.326 | 0.801 | 0.543 | 0.362 | 0.261 | 0.210 | 0.176 |

5.73 s per iteration at 16 threads (load 18-20; plo_scope.md §4.2.3 planned 0.60-1.5 s per iteration with optimized
kernels: PL4k), 4.7-6.2 s per exploitability evaluation. Memory: `estimate_memory` (bins bound) = exact = built =
9,121.1 MB (strategies 8,260.0 MB: plo_scope.md priced PL1 at 6.6 GB from 4,244 action instances, this tree has more
pot-limit raise lines), inputs 28 MB, peak RSS 9,161.6 MB (ratio 1.001; the run printed 8,946.9 MB and 0.978 before the unit fix of §7.5). Determinism: state hash 85bdd8ebd9ed9ac8 at
16 and at 7 threads after 2 iterations (regrets, cumulative strategies and best-response values of 8.3 GB of rows).

**LP tool at its size limit** (`plo_validate lp`, niced, 4,000 DCFR iterations): PLO4 50 × 50 (1,600 × 3,200 per
LP, 15,550 + 12,461 pivots, 52 s), PLO5 40 × 40 (14 s), hold'em 50 × 50 (55 s): duality within 3.6e-13 pot, LP
profile exploitability 2.6e-9 to 7.5e-9 pot, v0* inside the DCFR bracket at 2,000 and 4,000 iterations (exploitability
1.2e-6 to 4.3e-6 pot at 4,000).

### 7.3.1 Commands

```sh
cd ~/gpusolver/wf/pl4v
flock ~/gpusolver/.measure.lock build/bench/plo_validate river --threads 16 --iters 300 --check-every 25 --f64-ref --suit-perm
nice -n 10 build/bench/plo_validate river --board AhKh7h4d2d --threads 8 --iters 300 --check-every 100 --self-sym --f64-ref
flock ~/gpusolver/.measure.lock build/bench/plo_validate turn --pot 75 --stack 965 --bet 75% --raise pot --threads 16 \
    --iters 100 --check-every 10 --determinism 7 --det-iters 2
nice -n 10 build/bench/plo_validate lp --hands 50 --seed 3 --iters 4000 --check-every 2000
build/bench/plo_validate clairvoyance --iters 32000 --check-every 4000
```

### 7.4 LP solver history (the risk of §6 item 1)

The first simplex (Dantzig with a temporary switch to Bland after 50 degenerate pivots, optimality tolerance 1e-12)
solved 4-8 hands per side and failed above: at 10 hands round-off of 1e-11 in reduced costs and column entries was
read as unboundedness, and with Bland's rule kept for good the 10-hand LP ran past 2,000,000 pivots. The perturbed
right-hand side of §3.2 (with tolerances 1e-9 / 1e-10) solves 10-50 hands per side in 1,000-18,000 pivots, and the
original-rhs solution of its final basis was feasible on every spot. This was a tool bug, not an engine one; the
checks that caught it are V3's (the run reported an error instead of a value).

### 7.5 Fix pass (review findings)

1. **Peak RSS unit (Linux).** `peak_rss_mb()` divided `ru_maxrss` by 1e3, but Linux reports KiB (1,024 bytes), so
   the printed figure was in units of 1.024 MB while every other figure is bytes / 1e6. Now `ru_maxrss × 1024 / 1e6`
   on Linux (macOS reports bytes, unchanged). The two full-range figures above are corrected by that factor rather
   than rerun (one run per configuration): turn 8,946.9 → 9,161.6 MB, ratio 0.978 → 1.001 (the process held
   slightly more than the built size plus inputs, well inside V11's ±10%); river 549 → 562 MB. Check on the box
   (`plo_validate river --iters 2 --threads 4`): the tool now prints 219.1 MB and `/usr/bin/time -v` reports a
   maximum RSS of 213,928 KiB = 219.1 MB.
2. **LP fixtures with shared hands.** The five V3 spots drew both players' hands independently from about 178k
   (PLO4) or 1M+ (PLO5) combos, so no hand was ever held by both players and the LP, the only reference
   independent of the engine's inclusion-exclusion design, never saw the identical-hand term. `plo_valid_lp_vs_cfr`
   gains three spots where player 1 holds player 0's hands with new weights: PLO4 Th8h4s3c2h 16 of 16 (identical
   lists), PLO5 Qc9d6s4h3c 8 of 12, hold'em Kh9h4c2d7h 10 of 16. Results: duality within 1.3e-12 chips, LP profile
   exploitability ≤ 1.4e-8 pot, DCFR (2,000 iterations) 2.5e-6 to 3.1e-5 pot with v0* inside the bracket; the test
   takes 1.0 s on the Mac. **Mutation check** (scratch edit, reverted): with the fold terminal's identical-hand
   term (`kSameSign<K> * reach[sj]` in `fold_impl`) removed, all three new spots fail V4 and V5 (LP profile
   exploitability 0.018-0.045 pot), and the five old spots still pass. Removing the rake path's identical-hand
   term is not caught by the LP (unraked only, §8 item 6).
3. **`plo_validate river --self-sym`** now rejects a board that is not invariant under the clubs ↔ spades swap
   with a usage error (exit 2) instead of an uncaught `std::invalid_argument` from the solver; `main` also turns
   any other exception into a message and exit 2.
4. **§2.1** lists the header's actual signatures (`solve_river_lp(const OmahaSolver&)`, `solve_lp`'s `b_pert`,
   `std::array` diagnostics, `F64Values::game_value`, and the helpers `hand_map`, `map_profile`, `nut_hands`,
   `state_hash`).

## 8. Decisions taken by default

1. **LP solver: a small dense simplex in C++** instead of plo_scope.md's offline Python tool on scipy / HiGHS (none
   installed; no new dependency). It runs in CI. A HiGHS cross-check of `plo_validate lp` on the same spots is a
   possible follow-up if an external solver is ever installed.
2. **f64 reference = an independent f64 evaluator of a fixed profile** (BR, current values, per-hand EVs), not an
   f64 build of the engine: PV3's "f32 cpu vs f64 reference" read as PLAN §5's fixed-profile comparison. An f64
   training run would need an engine template change (out of scope: no engine behaviour changes).
3. **PV4's tree = plo_scope.md's PL1 menu on an SRP turn** (pot 75, stack 965, bet 75%, raise pot), 8.26 GB of
   strategies (the plan's 6.6 GB figure counted fewer actions).
4. **Thresholds tightened where the engine is exact** (V6-V8) but kept above zero; V2 loosened to what DCFR
   delivers at 4,000 iterations (the closed form itself is checked to 1e-6 pot by V1).
5. **The clairvoyance fixtures use explicit hands without card removal** (disjoint card sets), so the closed form
   applies exactly; card removal is the LP fixtures' job, including hands held by both players (the identical-hand
   term of the fold terminals, §7.5). The rake path's identical-hand term is outside the LP (item 6).
6. **Raked spots are not in the LP** (not zero-sum); rake stays covered by PV1's K = 2 comparison (pl4.md G4).

## 9. Not done here (follow-ups)

1. **PV3's "CI (small) / nightly"**: the CI size runs in `gpusolver_tests`; a nightly job running §7.3.1's river
   command is a CI configuration change (the workflows are not touched here).
2. **PV4 on a quiet box** and with PL4k's kernels: the 5.7 s per iteration above was measured at load 18-20; the
   200-iteration curve (about 20-25 minutes at that speed) exceeds the 15-minute budget and is a follow-up
   (`--iters 200 --check-every 20`, measure lock).
3. **PLO5 / PLO6 full-range rivers**: beyond the box's memory at full range (pl4.md §11.8); the LP and clairvoyance
   fixtures cover PLO5 at small size.
4. **Flop roots** are not in PV2-PV4; the engine's flop root is covered by pl4.md's brute-force and determinism
   tests.
