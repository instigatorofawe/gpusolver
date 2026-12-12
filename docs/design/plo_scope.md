# Pot-limit Omaha (PLO): scope and design (abstracted MCCFR first, exact HU subgames as reference)

Status: **scoping document, 2026-12-06; built since 2026-12-09.** Package status: the roadmap table in §8.2 (as of 2026-12-12: PL0-PL6, PL8, PL9 and PL4g done and merged; next PL10, PL11, PL14; PL7, PL12, PL13 deferred). It merges five scout reports (game definition and
tree; hands, evaluation and card removal; engines, memory and GPU; card abstraction, preflop, multiway
and commercial solvers; validation, product and integration). Where the scouts disagreed, the choice and
the reason are stated in place, marked **Resolved:**. PLO is a scoping exercise: nothing here displaces
the NLHE roadmap (S2/S3 GUI waves, v0.2 Pio parity, E14, NLHE preflop MCCFR M0-M5). §8 says where it
slots in.

Builds on preflop_scope.md (the NLHE ES-MCCFR plan; its ids MC0-MC17, M0-M5, T0-T3 and V0-V9 are used
here unchanged), PLAN.md §10 (suite), gui.md (E4b, E6, E7a/b, E8, E12, E14), gsol_format.md (C9),
node_paths.md (C4), rake.md, m4.md, kernels.md.

Scratch experiments the numbers come from (not in the repo):
`/private/tmp/claude-501/s/590796259784/scratchpad/plo/{game-def,hands,engines,abstraction,validation-gui}/`.
Measured on the M4 Pro (12 cores, 8P + 4E, 48 GB) under load (load average 3-10), one thread unless
stated; kernel timings varied up to 2× between runs. Numbers marked *estimate* are first-principles and
good to about ±3×. The Linux box was not used. An adversarial review (same day) re-derived the
Burnside counts, the no-3-flush river count (75,543), the 136-rank bound and the tree counts
independently, corrected several figures (terminal-cost ratios vs NLHE, streaming-BR time, HU preflop
size, grid cell sizes, the PlodAlong stack depth) and split two work packages (PL1m, PL4k).

## 0. Summary and recommendation

**User decision (2026-12-06).** "We'd likely need abstractions then, and monte carlo." The primary PLO
engine is an **abstracted Monte Carlo CFR** solver (card buckets plus sampled chance), in the family of
MonkerSolver and of preflop_scope.md's ES-MCCFR. The exact vector-form engine, generalized from 2 to
4-6 hole cards, keeps two supporting roles: **"Solve exactly"** for heads-up subgames that fit, and the
**ground truth** that measures the abstraction (exact best response of the blueprint in HU subgames).

**Why abstraction, in numbers.**
- A PLO4 player holds one of C(49,4) = 211,876 hands on a flop, against 1,176 in NLHE: 180× per tree
  node. Pot-limit trees are 1.0-1.3× the size of no-limit trees with the same menu (§2.5), so hands,
  not tree shape, drive the cost.
- Sampling cuts time per iteration, not memory: lossless ES on one HU single-raised-pot (SRP) line would
  store about 5.6e12 infoset-actions × 12 B ≈ 67 TB (§4.1.2). Bucketing cuts memory: the same line at
  64 board-local flop buckets and 2,000 turn and river buckets is (20 × 112,320 + 88 × 2,000 + 276 ×
  2,000) × 12 B ≈ 36 MB, and about 100 MB with the blueprint's richer PLO-A menu (§5.4).
- Exact full-range HU solves: river root 0.06 GB, turn root 6.6 GB, SRP flop root 1.1 TB (§4.2).

**PLO support, in stages.**
1. **PLO-A rules and tools:** Omaha evaluator, K-card hand indexing, PLO range syntax, equity calculator
   and range counter (CLI), pot-limit trees. Everything is checked against exact references.
2. **PLO-B exact HU subgames:** full-range river and turn roots, 4-bet-pot and narrowed 3-bet-pot flops,
   saved as `.isol` and browsable in iSolver with grouped hand views.
3. **PLO-C HU PLO blueprint:** the 2-handed game (12 preflop decision nodes, 9 flop roots) on the shared
   ES-MCCFR engine with PLO card abstraction, measured by exact best responses in HU subgames.
4. **PLO-D 6-max PLO blueprint** with up to 3 players postflop (needs NLHE option MC14; §2.6 explains
   why PLO cannot use the NLHE heads-up cap).
5. **PLO-E PLO5 / PLO6** as scaled variants.

**What is exactly solvable** (M4 Pro CPU; time assumes 200 iterations to 0.3% pot as in NLHE S3, not
measured for PLO; menus PL1 = bet 75% + pot raise, PL2 = two bet sizes + pot raise; §4.2):

| Spot | Hands per side | Memory | Time |
|---|---:|---:|---:|
| PLO4 river root, any menu | 178,365 | 0.06 GB | 1-3 s |
| PLO4 turn root, SRP, PL1 | 194,580 | 6.6 GB | 2-5 min |
| PLO4 turn root, SRP, PL2 | 194,580 | 21.9 GB | 7-17 min |
| PLO4 flop, 4-bet pot, realistic ranges | about 8,500 | 1.3-3.9 GB | 1-5 min |
| PLO4 flop, 3-bet pot, 20k hands per side | 20,000 | 38.7 GB | 12-31 min |
| PLO4 flop, SRP, 20k hands / full range | 20,000 / 211,876 | 105 GB / 1.1 TB | not offered |
| PLO5 river root / PLO6 river root | 1.53M / 10.7M | 0.5 / 1.7 GB | 1-2 min / 9-18 min |

The CPU path comes first. A GPU gain for exact PLO is plausible on CUDA and doubtful on Metal, and it is
unproven until a terminal-kernel prototype exists (§4.2.5).

**v1 is:** PLO4 cash, pot-limit, equal stacks (100bb default, 50-200bb legal), blinds 0.5/1, rake as
pct + cap with no flop no drop; stages PLO-A to PLO-C: tools, exact HU river and turn re-solves (plus
4-bet-pot and narrow 3-bet-pot flops), the HU PLO blueprint, PLO hand views in the browser; CPU.
**v1 is not:** 6-max PLO (PLO-D), PLO5/6 (PLO-E), hi-lo (PLO8, Big O), bomb pots, double board,
straddles, ICM, no-limit Omaha, fixed-limit, GPU exact PLO, 16-bit storage by default, Windows.

**Sharing with the NLHE plan.** One MCCFR engine (`mccfr`, today's planned `nlhe_mccfr`) parameterized by
a `GameVariant`; one K-generic Waugh indexer (E14 / MC2); one abstraction pipeline and `gs.abs/1` file
(with variant and suit-merge mode in the header); one validation philosophy (exact HU subgames, T0-T3,
assert on exploitability, never on frequencies). PLO-specific code is limited to: the Omaha evaluator and
K-card card-removal kernels, the flush-dead suit index, PLO features, pot-limit trees, the PLO range
grammar and grouped hand views.

**Where it slots in.** Now, at almost no cost: six contract choices inside MC0, MC2/E14 and E6 (§8.1).
PLO starts after `preflop_scope.md` M0–M5 (user, 2026-12-06; §8.4, §9.1). **Effort:** about 15 agent-cycles
for the core (PLO-A to PLO-C), plus options (PLO-D about 1 on top of MC14's 2-2.5; PLO-E 0.75; GPU
kernel 0.75; PCS trainer 1.25).

**Targets** (provisional, recalibrated after the first bucket ladder; §6):

| Where | Target |
|---|---|
| Evaluator, indexer, counts | exact (0 mismatches against oracles, integer goldens) |
| Exact HU river / turn roots | ≤ 0.3% / 0.5% pot exploitability, as NLHE |
| HU PLO blueprint, full-range HU flop-root subgames (T1) | first release ≤ 10% pot (fail > 20%), stretch ≤ 5% |
| 6-max PLO | LBR and head-to-head reported, not gated (as NLHE 6-max) |

## 1. Goals, non-goals, user decisions

### 1.1 Goals

- G1. Useful PLO4 study: heads-up PLO solutions with an abstracted, played-out postflop, plus exact HU
  re-solves where they fit.
- G2. A path to 6-max PLO (multiway postflop) and PLO5/PLO6 without a second stack.
- G3. Validation from exact references upward, with acceptance criteria per stage (§6).
- G4. Share the NLHE MCCFR engine, abstraction pipeline, formats, API and GUI; NLHE numbers and goldens
  stay bit for bit unchanged.

### 1.2 Non-goals for v1

6-max PLO and PLO5/6 (later stages), hi-lo, bomb pots, double board, straddles, ICM, no-limit Omaha,
real-time agent play, safe or nested re-solving, depth-limited solving, neural value functions, a GPU
MCCFR trainer, Windows.

### 1.3 User decisions this builds on

| Decision | Consequence here |
|---|---|
| Abstraction + Monte Carlo is the primary PLO engine (2026-12-06) | Engine A = the NLHE ES-MCCFR core with a variant parameter (§4.1); card abstraction §5 |
| Exact engine is the reference (NLHE preflop plan) | Engine B generalized to K-card hands for HU subgames; T0/T1 measurement (§5.7) |
| NLHE roadmap first (S2/S3, v0.2, E14, M0-M5); PLO is scoping | No PLO code before M0; contract choices only (§8) |
| Full precision by default; 16-bit opt-in | f32 regrets + f64 averages (12 B) in A; f32 + f64 card-removal bins in B |
| GPU shards stay resident | Exact PLO GPU path only where the shard fits (§4.2.4) |
| Slint GUI (not reopened) | New components inside iSolver (§7.1) |
| PolyForm Noncommercial | No new build dependency: Omaha evaluation on OMPEval (ISC); external oracles offline only |
| Validation against known solutions first | PV ladder (§6) starts with exact counts, oracles and closed forms |
| Windows deprioritized | Unchanged |

## 2. Game scope

### 2.1 Pot-limit rules (pinned before code)

- **Maximum bet or raise.** Call, then raise by the pot after the call (starting pot + every bet on the
  table + the call). Heads-up, with street-start pot P0, opponent's street total h and own total m: pot
  after the call = P0 + m + h + (h − m) = P0 + 2h, so **raise-to max = P0 + 3h**; m drops out. N players:
  raise-to max = h + (pot including all bets) + (h − m_me). An opening bet's maximum is the pot.
- **Minimum bet and raise** as no-limit: minimum bet 1bb; a raise at least the last full increment; an
  incomplete all-in does not reopen betting to players who already acted (3+ players only).
- **All-in is legal only when stack ≤ the pot-limit maximum.** "Max" means min(pot-limit max, stack).
- **Preflop:** blinds count as bets (a straddle is a live blind bet, so it counts as a bet too;
  straddles are out of v1), antes count as pot. Open-pot = 3.5bb (6-max, no ante); SB
  raise-first-in at most 3bb; pot 3-bet over a 3.5bb open = 11bb from the BB, 12bb in position; pot
  4-bet ≈ 33.5-37.5bb; a pot 5-bet is all-in at 100bb. Worked: BB 3-bets to 11 against BTN 3.5 → pot
  15; BTN calls 7.5 → 22.5; raise to 11 + 22.5 = 33.5. BB 5-bets: pot 45, call 22.5 → 67.5, raise to
  101 > 100 → all-in.
- **Stack geometry.** Each called pot bet triples the pot: committed per player after k called pot bets
  = (3^k − 1)/2 × P, so 1 / 2 / 3 pot bets get in SPR 1 / 4 / 13. A 100bb SRP (SPR 11.4-12.9) gets in
  with three pot bets; a 3-bet pot (SPR 3.5-4) with bet + pot raise; a 4-bet pot (SPR about 1) with one
  pot bet. Three-street geometric sizing at SPR 12.9: ((1 + 2 × 12.9)^(1/3) − 1)/2 = (2.993 − 1)/2 =
  0.996, effectively pot-pot-pot; at 200bb (SPR 26.2): (53.4^(1/3) − 1)/2 = (3.77 − 1)/2 = 1.38 > 1,
  illegal, so the stacks cannot go in over three streets without a raise.
- **Raise caps:** real pot-limit games generally have none (some live rooms cap multiway raises; house
  rules not checked). For the abstraction, a cap of 2-3 raises per street changes 3-way trees by under
  5%, because pot raises reach all-in within 2-4 raises at 100bb.

### 2.2 Variants and v1 scope

| Item | v1 | Later | Out |
|---|---|---|---|
| Variant | PLO4 | PLO5, PLO6 (PLO-E) | PLO8 / Big O (needs a low evaluator and split pots), Courchevel, double board |
| Betting | pot-limit | | no-limit Omaha, fixed-limit (schema leaves room) |
| Seats | 2 (HU game and HU subgames) | 6-max with ≤ 3 players postflop (PLO-D) | > 6 |
| Stacks | equal, 100bb default, 50-200bb legal | unequal | |
| Blinds / antes | 0.5/1, no ante | antes | straddles, bomb pots |
| Rake | pct + cap, no flop no drop (§2.8) | site presets | |

Seat limits from the deck (4n + 5 ≤ 52 for PLO4): PLO4 ≤ 11, PLO5 ≤ 9 (5 × 9 + 5 = 50), PLO6 ≤ 7
(6 × 7 + 5 = 47).

### 2.3 Tree builder changes (src/core/tree_config.cpp, action_tree.cpp)

gpusolver's `N%` sizes are already measured on the pot after the bettor calls (`pot_after_call =
pot_start + 2 × prev` in `bet_amounts`), which is the pot-limit definition, so `100%` is a legal pot bet
or pot raise today. Pot-limit needs one clamp plus pot-limit meanings for the all-in rules. A scratch
patch of the real builder (`game-def/src/action_tree.cpp`) produced the counts of §2.5.

- **`TreeConfig`:** `enum class BetLimit { kNoLimit, kPotLimit }`, default no-limit (every NLHE tree stays
  byte-identical); part of the tree fingerprint (gsol_format) and of the normalized spot.
- **`bet_amounts`:** clamp every computed size (`N%`, `Nx`, `Nc`, `e`, `a`) to
  `cap_to = min(stack, prev + pot_after_call) = min(stack, pot_start + 3 × prev)`. Under pot-limit `a`
  means max. The `A` label stays reserved for amount == stack; a non-all-in max shows as `B`/`R`. C4
  path tokens are unchanged.
- **Today's builder produces illegal pot-limit trees.** The engines scout's dump shows `B56 R243 → A965`:
  `force_allin_spr` (SPR 161 / 1683 = 0.096 < 0.15) turns the pot raise into a jam, but the pot-limit
  maximum there is 243 + (75 + 243 + 243) = 804.
- **All-in rules under pot-limit. Resolved: "conservative".** The game-definition scout measured two
  meanings: "max" (the rules push to the pot-limit maximum) and "conservative" (a rule fires only when
  the all-in is legal); they differ by 0-10% in node count on the PLO menus (`count2.out`; PLO-B on the
  BTN vs CO 3BP is the 9-10% case) and by up to 34% on menus with 3x raises above the pot (the S3-like
  menu on a 3BP: 269 vs 201 nodes). The validation scout proposed "add or force
  the maximum legal bet", which is "max". Adopted: conservative, because it never invents a size the user
  did not list. `add_allin_spr` and Pio `add_allin` add the all-in only when stack ≤ cap_to;
  `force_allin_spr` and `allin_threshold_pct_stack` convert a size only when the all-in is legal;
  `cap_mode: nl` ("the last allowed raise is all-in") gets a pot-limit spelling `cap_mode: "max"`, and
  `"nl"` is rejected for pot-limit games.
- **`validate()`:** diagnostics for `N%` > 100 and `e` beyond pot (clamped). `min_bet` should default to
  1bb for real-rules pot-limit games (today it is off, the pfs convention); keep the default, expose it.
- **Unchanged:** chance and runouts, terminals, rake formula, merging, donk sizes,
  `one_size_after_raise`, `dont_3bet`, `force_flop`. Amounts stay integer chips (the pot-limit maximum of
  integer bets is an integer).
- **Rule compiler (MC3):** pot-limit-aware from day one (`max = hi + pot + call`, a `limit` field), and
  its cap rule must not hard-code all-in (§2.6).
- **Tests:** a property test (every edge ≤ pot_start + 3 × prev; all-in present only if stack ≤ that);
  hand-computed goldens for the 3.5 / 11 / 33.5 / all-in ladder and SPR 1 / 4 / 13; the pot-limit
  hold'em cross-check (§6, PV1). There is no external pot-limit tree reference: pfs is NLHE-only and, as
  far as known, PioSOLVER has no Omaha.

### 2.4 gs.spot/1 changes (additive)

(Written against gs.spot/1. MC0b replaced it with gs.spot/2, which already has seat lists and the variant
field; read the items below as additions to gs.spot/2. Noted by UA1, 2026-12-09.)

- `game.variant`: `["nlhe"]` → `["nlhe", "plo4", "plo5", "plo6"]`. Old readers rejecting PLO spots is
  correct. The check in spot.cpp ("the HU engine supports \"nlhe\" only", at `/game/variant`) moves to the
  engine's `check_spot`.
- `game.limit: "nl" | "pl"`, defaulted by variant (nlhe → nl, plo* → pl) and written out by
  normalization so it enters the spot key. **Resolved:** the game-definition scout named it `limit`, the
  validation scout `betting`; adopted `limit` (the poker term: no-limit, pot-limit, fixed-limit). A
  separate field keeps room for pot-limit hold'em (used in PV1) and no-limit Omaha.
- Size grammar: `pot` / `max` aliases (`pot` = `100%`); pot-limit diagnostics at JSON pointers.
- Ranges: §3.5 and §7.2. Reserved for later: `game.split: "hilo8"`, bomb pots.
- `tree.kind: "rules"` (D26, preflop_scope §7.3): pot-limit cap semantics and `max_postflop_players`
  up to 3 (§2.6). `players.maxItems` 9 → 10 is already planned.

### 2.5 Tree sizes, pot-limit vs no-limit (measured)

Chips at 10 per bb, builder defaults of the S3 golden (add all-in 1.5, force 0.15, merging 0.1). Typical
100bb spots: SRP BTN vs BB pot 7.5bb, 96.5bb behind, SPR 12.9; SRP CO vs BTN SPR 11.4; 3BP BB vs BTN
22.5bb / 89bb, SPR 3.96; 3BP BTN vs CO SPR 3.45; 4BP 67.5bb / 66.5bb, SPR 0.99; SRP 200bb SPR 26.2; NLHE
SRP 2.5x for comparison SPR 17.7. Menus: PLO-A bet {33%, pot}, raise pot; PLO-B bet {33, 75, pot}, raise
pot; PLO-C bet {33, 75, pot}, raise {50%, pot}; cfgB = preflop_scope config B.

| Spot | Menu | NL decision nodes | PL decision nodes | NL nodes | PL nodes |
|---|---|---:|---:|---:|---:|
| SRP 12.9 | pot only | 100 | 100 | 257 | 257 |
| SRP 12.9 | PLO-A | 624 | 720 | 1,701 | 1,965 |
| SRP 12.9 | PLO-B | 1,314 | 1,596 | 3,645 | 4,417 |
| SRP 12.9 | PLO-C | 3,824 | 4,296 | 10,689 | 11,973 |
| SRP 12.9 | cfgB (`a` → pot under PL) | 1,068 | 1,918 | 3,033 | 5,239 |
| 3BP 3.96 | PLO-A / PLO-B | 232 / 388 | 268 / 498 | 629 / 1,065 | 725 / 1,357 |
| 4BP 0.99 | any | identical | | 133 | 133 |
| SRP 200bb | PLO-A / PLO-C | 918 / 9,802 | 1,168 / 11,070 | 2,513 / 27,609 | 3,189 / 31,085 |
| NLHE SRP 17.7 | S3-like (33/75, 3x) | 180 | | 471 | |

Same menu: PL/NL = 1.0-1.3× (the all-in shortcut disappears). Menus with `a`: up to 1.8× (cfgB 1,918 /
1,068), because `a` becomes a pot bet that does not end the betting. PLO's lower SPRs offset part of it.
Per-hand storage dominates: 211,876 / 1,176 = 180× per node on the flop, 178,365 / 1,081 = 165× on the
river.

Engine-scout menus used in §4 (pot-limit, built with `bench/tree_info`): **PL1** bet 75%, raise pot,
every street; **PL2** flop {33%, pot}, turn and river {50%, pot}, raise pot; **PL1fr** PL1 with raises on
the flop only. Decision nodes / actions per root: SRP PL1 164 / 384 (flop root), turn root 108 actions,
river root 20; SRP PL2 624 / 1,580 (turn 336, river 44); 3BP PL1 70 / 158; 3BP PL2 216 / 516; 4BP PL1 12 /
24.

**Multiway postflop trees** (pot-limit, decision nodes over 3 streets, `mw_post.py`; HU pot-only 8 / 28 /
64 matches the C++ builder; `mw_post.py` has no add-all-in or merging rules, so its HU counts for
richer menus differ from the builder's, e.g. 33 / 75 / pot 1,820 here vs PLO-B 1,596 above):

| Menu | HU | 3-way | 4-way |
|---|---:|---:|---:|
| pot only | 100 | 1,263 (12.6×) | 10,868 (109×) |
| 50% / pot, raise pot | 624 | 8,064 (12.9×) | 42,868 (69×) |
| 33 / 75 / pot, raise pot | 1,820 | 24,336 (13.4×) | 143,332 (79×) |

A raise cap of 2 changes these by 0-1%. Every multiway node carries one range per player.

**Default menus. Resolved:** the scouts used PLO-A (33/pot) and PL1/PL2 for sizing; both are kept as
named profiles. HU blueprint postflop: PLO-A (bet {33%, pot}, raise pot; 720 decision nodes for a 100bb
SRP, 268 for a 3BP). 3-way pots: pot only, or {50%, pot} with raise pot. Exact re-solves: PL1 by default,
PL2 on request. PLO-B / PLO-C are the ablation points.

### 2.6 Preflop under pot-limit, and why PLO cannot keep postflop heads-up

preflop_scope §2.1 keeps every postflop pot heads-up with a cap: once a third player would enter, the
actor may only fold or go all-in. **Under pot-limit at 100bb an all-in is not legal until about the
5-bet.** After a CO open of 3.5 and a BTN call, the SB can raise to at most 15bb and the BB to 14.5bb.
The only legal heads-up cap is "third entrant may only fold", which deletes every cold call, BB overcall
and squeeze-call: the core of PLO. All three scouts who looked at it reached the same conclusion.

6-max, 100bb, pot raises only, SB may complete (`preflop_pl.py`, which reproduces the HU pot ladder 3 / 9
/ 27 / 81 / all-in):

| Cap on players postflop | Decision nodes | Actions | Flop roots (2 / 3 / 4+ players) | Preflop all-in terminals |
|---|---:|---:|---|---:|
| none | 26,396 | 56,979 | 4,187 (1,630 / 1,580 / 977) | 22,201 |
| 3 | 1,400 | 3,305 | 568 (390 / 178 / 0) | 761 |
| 2 ("third entrant folds") | 126 | 265 | 58 (58 / 0 / 0) | 17 |
| HU PLO (2-handed game) | 12 | | 9 | |

For comparison, no-limit 6-max with {3x, a} and no cap has 255,334 decision nodes and 35,165 roots.

**Resolved:** the validation scout offered three options for 6-max PLO: (a) 3-way postflop (MC14) as a
prerequisite, (b) a limited postflop tree for 3+ players, (c) a PLO-only "no cold calls" cap. Adopted:
**(a) with `max_postflop_players = 3`** as the product; (c) (= cap 2) is kept as a cheap bring-up and
ablation profile (58 roots, §5.4), never as the default, because its preflop strategies would differ from
commercial charts for structural reasons. (b) is (a) with a smaller 3-way menu, which is the default
anyway (pot only). HU PLO needs no cap at all, which is why PLO-C comes before PLO-D.

### 2.7 Multiway prevalence

**No reliable published share of 3+-way PLO flops was found.** A toy model with assumed open, flat,
3-bet and defend frequencies (`mw_model.py`; assumptions, not data) gives 11% (solver-like) to 25%
(loose pool) of raised-pot flops 3+-way, against 10-12% for NLHE under similar assumptions; live games
with limping and bomb pots are much higher. Structural facts are firmer: 61% of the uncapped preflop
tree's flop roots are 3+-way, and at cap 3 the 3-way pots are 85% of the postflop tree (§5.4).
Consequence: a HU-only PLO product is useful for heads-up spots (BTN vs BB SRPs, 3-bet and 4-bet pots,
which are nearly always heads-up) and as the exact reference, but it covers a smaller share of real play
than in NLHE. **Measure the real rate from hand histories (option PL15, §8) before committing to PLO-D.**

### 2.8 Rake

No model change: gs.spot `game.rake {pct, cap}`, no flop no drop, and rake.md's HU terminal formula apply
to PLO; multiway terminals follow preflop_scope §2.2 (cap tiers by players dealt in are user input).
PLO hits the cap more often (more flops seen, bigger pots). Whether sites set PLO-specific caps is not
known reliably: site schedules are user input.

## 3. Hands: indexing, evaluation, card removal, isomorphism, ranges

### 3.1 Counts and indexing

| | NLHE | PLO4 | PLO5 | PLO6 |
|---|---:|---:|---:|---:|
| Hands from 52 cards, C(52,K) | 1,326 | 270,725 | 2,598,960 | 20,358,520 |
| Live after a flop, C(49,K) | 1,176 | 211,876 | 1,906,884 | 13,983,816 |
| Live on a turn, C(48,K) | 1,128 | 194,580 | 1,712,304 | 12,271,512 |
| Live on a river, C(47,K) | 1,081 | 178,365 | 1,533,939 | 10,737,573 |
| Preflop suit classes (Burnside over S4) | 169 | 16,432 | 134,459 | 962,988 |
| Hole pairs per hand C(K,2) / 5-card hands at the river | 1 / 21 (7-card) | 6 / 60 | 10 / 100 | 15 / 150 |

- **Index: colex rank** of the sorted cards c1 < … < cK, index = Σ_i C(c_i, i) (Knuth 2011, TAOCP Vol.
  4A §7.2.1.3). Fits u32 for every K. **Resolved:** the validation scout proposed lexicographic order
  (so K = 2 reproduces combos.hpp's 1326 order); the hands scout colex (which enables the nested-order
  evaluation speedup of §3.2). Adopted: colex for the internal `HandSpace` ids and hot loops, plus a
  stored `order` field in `hand_space` (§7.2) so files and the API say which order they use; the K = 2
  regression gate (§6 PV1) uses the existing combo order through a permutation.
- **Hand type:** sorted `u8[6]` + `CardMask`; `cards.hpp` (Card, CardMask, parse, `permute_suit`) works
  for any K. Per-spot hand lists are u32 lists, as `PrivateHands` is today with u16.
- **Dense f32 range:** PLO4 270,725 × 4 B = 1.08 MB; PLO5 10.4 MB; PLO6 81 MB, so PLO6 uses sparse
  lists.

### 3.2 Evaluation: exactly 2 hole cards + 3 board cards (measured)

**Pair table per river board:** for each of the C(47,2) = 1,081 live hole pairs, rank = max over the 10
board triples of OMPEval's 5-card evaluate: 10,810 evaluations, 5.1-5.4 µs per board (about 0.5 ns per
evaluation); all 2,598,960 boards in 15.6 s. A K-card hand's rank is the max of its C(K,2) table
entries, indexed by the existing `combo_index`. Checked against the naive method on 4,459,200 PLO4 hands
(200 boards), 403,680 PLO5 and 60,099 PLO6 hands.

ns per hand per river board:

| Method | PLO4 | PLO5 | PLO6 |
|---|---:|---:|---:|
| A. Naive OMPEval (60 / 100 / 150 five-card evaluations) | 30.2 | 62.7 | 185 |
| B. Pair table, hand list in any order (6 / 10 / 15 lookups) | 2.55 (+0.03 table build) | 4.58 | 7.19 |
| C. Pair table in nested colex order (reuses partial maxima) | 0.78 | 1.11 | 1.40 |
| NLHE 7-card OMPEval, for comparison | 0.92-0.95 | | |

Ranking all PLO4 hands on one board: 178,365 × 2.55 ns = 0.45 ms (B) or 0.14 ms (C). (The other scouts'
kernels measured 0.2-0.9 ms per board for the same job under different load: same order.)

- **Which method where:** whole-range work (exact engine, features) uses the pair table. ES-MCCFR samples
  one board and 2-6 hands per traversal; the table pays off only above 5.1 µs / (30.2 − 2.55) ns ≈ 184
  hands per board, so ES uses the naive path (30 / 63 / 185 ns per hand for PLO4 / 5 / 6, so 60-180 ns
  per HU PLO4 deal, small against a µs-scale traversal).
- **Ranks fit one byte per hand per board.** Across all 2,598,960 river boards the pair table has 106.7
  distinct values on average and **at most 136**, checked exhaustively. 136 is a structural bound, not one
  worst board: 91 hole rank pairs (78 unpaired + 13 pocket pairs) give at most 91 non-flush values, and on a
  three-flush board the C(10, 2) = 45 suited hole pairs of the flush suit add at most 45 more. PL1 found it
  reached on **715,128 rivers (27.5%)**, e.g. 2c2d3c3d4c and 6s5s5c2s2c (pl1.md §4.2), so per-board tables
  are sized for 136 always, not for an average. A u8 group id plus a 136-entry value table replaces u16
  ranks, and sorting by strength is an O(n) counting sort. **Resolved:** the engines scout's GPU design assumed up to 2,000 distinct ranks; the exhaustive
  count bounds it at 136.
- **No new dependency.** OMPEval is already a dependency (fetched at configure time, README).
  **Resolved:** the validation scout raised vendoring HenryRLee's PokerHandEvaluator (Apache-2.0, has
  PLO4/5/6); not needed for speed, so it is at most an offline test oracle (§6 PV0), after its licence is
  checked.

### 3.3 Card removal for vector-form showdown and fold (derived, checked against brute force)

**Formula.** Let W(S) be opponent reach summed over opponent hands containing card set S, W(∅) = total.
For a traverser hand H with |H| = K, compatible opponent reach = Σ_{S⊆H} (−1)^|S| W(S): for PLO4,
total − Σ_{|S|=1} + Σ_{|S|=2} − Σ_{|S|=3} + W(H). That is 2^K − 2 bin terms (14 / 30 / 62 for PLO4/5/6)
plus W(H), the identical opponent hand. For a **showdown** the identical hand always ties, so W(H) drops
out of the strict win and lose sums; a **fold** needs W(H) with sign (−1)^K. NLHE is the K = 2 case
(today's `fold_bins_f64`: two card bins plus the identical hand).

**Algorithm, O(n) after the counting sort.** Showdown: one ascending pass that queries "rank < r" before
adding a rank group and "rank ≤ r" after it (value = lt + le − all), or two passes (ascending and
descending). Each added opponent hand does 2^K − 2 scattered adds; each query 2^K − 2 gathers. Fold: one
accumulate pass plus queries.

**Memory:** bins Σ_{s=1}^{K−1} C(52,s): PLO4 52 + 1,326 + 22,100 = 23,478 (183 KB f64); PLO5 294,203
(2.3 MB); PLO6 2,893,163 (23.1 MB). Restricted to the 47 live cards: 17,343 / 195,708 / 1,729,647.
Per-hand subset ids are fixed per solve: PLO4 14 u16 = 28 B per hand, 5.9 MB for 211,876 hands
(PLO5/6 bin counts exceed 65,535 even when restricted to live cards, so they need u32 ids: 120 / 248 B
per hand).

**Checked** against O(n²) brute force in f64 (PLO4 n = 3k and 20k, PLO5 about 16.6k, PLO6 about 150k):
showdown and fold agree to output rounding with f64 bins (largest error 1.2e-4 at |value| ≈ 1,300).
With f32 bins the relative error grows with n: 1.6e-6 at 3k, 2.6e-6 at 20k, 1.5e-5 on a full 178k range.
**f64 bins on the CPU cost nothing extra** and match the full-precision default.

**Timings, ns per (hand, terminal), one thread.** Two scouts measured two kernel styles:

| Case | One terminal per pass (hands scout) | 8-16 terminals per pass (engines scout) |
|---|---|---|
| PLO4 showdown, full river (178,365) | 20.8 (3.72 ms), f64 | 7.2-14.5 (16 lanes 11.7; 1 lane 44) |
| PLO4 fold, full river | 8.4 (1.49 ms) | 3.0-7.3 (16 lanes 5.6; 1 lane 22) |
| PLO4, 20k-40k hands | showdown 19.5, fold 8.5 | showdown 13.3, fold 7.3 |
| PLO5 showdown | 58 (full river 89.6 ms) | 56.5 (200k sample) |
| PLO6 showdown | 376 at 40k (23.1 MB bins) | 116 (200k sample) |
| NLHE kernels (kernels.md §3.4, 1 thread, 16 lanes) | 6.2 (K = 2, same code) | showdown 0.56, fold 0.32 (240 / 138 ns per terminal ÷ 427.5, the mean of 372 and 483 hands) |

**Resolved:** the hands scout saw no gain from batching terminals in SIMD lanes; the engines scout saw
4× from 1 to 16 lanes, but its 1-lane kernel was 2× slower than the hands scout's. The best measured
figures (showdown about 10 ns, fold about 5 ns) are the planning values; the target after optimization is
**fold 2 ns, showdown 5 ns** (*estimate*). Per hand, PLO4 terminals cost about 16-18× the optimized
NLHE kernels at the planning values (10 / 0.56, 5 / 0.32), 6-9× at the target and up to 26-37× at the
slowest measured values (one terminal per pass); against the same generic code at K = 2 the factor is
3.4× (20.8 / 6.2). A full PLO4 river showdown (165× more hands) therefore costs about 1,500-3,000× an
optimized NLHE one. (The NLHE figures are per hand with traverser and opponent lists of the mean size,
the PLO figures per hand with equal lists, so the two are comparable.) Not yet built: renumbering only
the subsets that occur in the opponent list (fixes PLO6's 23.1 MB bins on narrowed ranges).

### 3.4 Suit isomorphism

Burnside over S4 (`burnside.py`, `burn.py`; both reproduce every NLHE count in preflop_scope §5.1; PLO4
16,432 and PLO5 134,459 also confirmed by direct canonicalization in 38 ms and 372 ms):

| Rounds | PLO4 | PLO5 | PLO6 |
|---|---:|---:|---:|
| Preflop [K] | 16,432 | 134,459 | 962,988 |
| [K,3] flop | 204,461,673 | 1,800,975,787 | 13,059,899,710 |
| [K,4] turn, board as a set | 2,249,017,186 | 19,569,128,722 | 139,432,865,000 |
| [K,5] river, board as a set | 19,569,128,722 | 167,273,925,676 | 1,167,281,576,890 |
| [K,3,1] perfect recall | 8,964,883,057 | 78,124,329,712 | 557,105,676,270 |
| [K,3,1,1] perfect recall | 389,802,959,832 | 3,337,988,096,872 | 23,315,726,533,528 |

All fit u64. Waugh's algorithm (Waugh 2013) handles any number of cards per round, so **the E14 / MC2
indexer must take cards-per-round as a parameter from day one**; these counts become unit-test constants.
u16 tables over the lossless index: [4,3] 409 MB (fine), [4,4] 4.5 GB (borderline), [4,5] 39 GB (does
not fit). §5.1 resolves this with a suit merge.

**Hand symmetry on a fixed flop** (`flopsym.py`, 211,876 hands): AsKh7d 1.00×; AsAh7d 1.86×; AsKs7h and
Ts9s8h 1.89×; AsKs7s 5.10×; AsAhAd 4.84×; average 204,461,673 / 1,755 = 116.5k canonical hands per
canonical flop, 1.82×. The exact engine's chance isomorphism (`interchangeable_suits`,
`HandPermutations`) carries over in logic. Collapsing symmetric hands at the root would be new and gains
only 1-5× memory: optional.

**Sampling hands from weighted ranges (MCCFR):** alias tables with rejection on card overlap. Acceptance
for uniform HU ranges on a flop = C(45,4)/C(49,4) = 0.703 (PLO4), 0.570 (PLO5), 0.436 (PLO6); PLO4 3-way
0.703 × 101,270/211,876 = 0.336. Lower for concentrated ranges (ace-heavy); measure on real ranges.

### 3.5 Range syntax

The Pio / postflop-solver range text cannot express Omaha ranges, and an explicit PLO4 range is up to
270,725 weighted hands (about 12 chars each ≈ 3.2 MB of text), too big for the spot JSON and its key.

- **Grammar:** a subset of the ProPokerTools (PPT) / Odds Oracle generic syntax: specific cards
  (`AsKsQhJh`), rank patterns with wildcards (`AA**` = at least two aces), suit variables (`AxKxQyJy`),
  rank sets and ranges (`[A-T]`), `,` union, `:` intersection, `!` exclusion, `:w` weights, macros for
  suit structure (`$ds`, `$ss`), pairing and rundowns, and top-%. The macro names are from memory and
  **must be checked against PPT's syntax page** before implementation. MonkerSolver's range format was not
  checked.
- **Top-%** needs a named, pinned, versioned ranking of the 16,432 classes (equity vs random by Monte
  Carlo, or blueprint EV); both labelled.
- **Weights:** preflop ranges are suit-symmetric, so per-class weights (16,432 × 4 B = 64 KB) expand to
  a per-hand f32 array for solving. Postflop ranges below a node are not symmetric: per-hand blobs (§7.2).
- **Diagnostics:** a 2-card token such as "AKs" in an Omaha range gets "did you mean AK**?".
- **Golden counts** (arithmetic): `AA**` = 6·C(48,2) + 4·48 + 1 = 6,768 + 192 + 1 = 6,961; exactly two
  aces 6,768; AA double-suited with exactly two aces = 6 suit pairs × 12 × 12 = 864.

### 3.6 Reuse from src/core

- **As is:** `cards.hpp`, `combo_index` / `kComboMasks` (the pair-table index), OMPEval 5-card
  evaluation, `simd.hpp`, `thread_pool`, `arena`, the chance-isomorphism logic, `HandPermutations` /
  `add_permuted` as a pattern.
- **Already runtime-parametric in hand count:** `ActionTree`, `TreeConfig`, `TreeLayout`,
  `estimate_memory` (`tree_info --hands 194580` works), `Arena`, DCFR node operations and regret
  matching, `ChanceProvider` and board isomorphism, the thread pool, JobCore, hybrid orchestration.
- **NLHE-bound, needs K-generic new code (not edits to NLHE hot paths):** `kNumCombos = 1326` and
  `std::array<…, 1326>` in `Range`, `HandIndexMap`, `kComboHoles`, the stack array `denom[kNumCombos]` in
  `normalize_rows` (solver_common.hpp:55), `hand_classes`; `Hole`; `TravLookup` (16 B, u16 positions,
  c1/c2) and `concat_order` (u16), `same_hand` (int16), `kMaxConcat = 3 × 1326`, `kSegCount = 54`;
  `terminal_eval` (throws above 1,326 hands); u16 permutations in `isomorphism`; the CUDA/Metal river
  kernels; range parsing; the gs.sol `hands` section; the GUI's 13×13 grid. **Every u16 hand index becomes
  u32** (178,365 and 211,876 exceed 65,535).

## 4. Engines

### 4.1 Engine A: abstracted ES-MCCFR (primary)

#### 4.1.1 Variant

- **External sampling (ES)** (Lanctot, Waugh, Zinkevich & Bowling 2009). One deal per traversal, exact
  card removal for any number of seats, trivial terminals (compare Omaha ranks computed per deal; 30 / 63
  / 185 ns per hand for PLO4 / 5 / 6 by the naive path, §3.2). **v1 engine: the `nlhe_mccfr` core of
  preflop_scope §3, renamed `mccfr` and parameterized by a `GameVariant`:**

  ```
  GameVariant { hole_cards 2|4|5|6; exactly_two bool; limit NL|PL; split none (hilo8 later);
                preflop_classes 169|16,432|134,459|buckets; evaluator; indexer + suit_merge mode }
  ```

  Touch points: the deal (K cards per seat; seat cap from the deck), the evaluator (Omaha rank), the
  indexer (§5.1), the rule compiler (pot-limit maximum, cap vocabulary), the store (preflop offset =
  base[node] + class × k with u32 class ids), `gs.abs/1` header (variant, merge mode, in the
  fingerprint). **Unchanged:** traversal, 12 B per infoset-action (f32 regret + f64 average), linear
  epoch discounting, the pruning rule, SWA postflop + the preflop average pass, Philox, Hogwild and the
  deterministic mode, JobCore, gs.sol/2. Side pots are unchanged (ranks in, payoffs out).
- **Outcome sampling:** rejected (higher variance; useful online only; Lanctot 2009).
- **Public chance sampling (PCS) with bucket-tied vector updates** (Johanson, Bard, Lanctot, Gibson &
  Bowling 2012): sample only the board and enumerate both players' hands as vectors; gather σ(bucket(h)),
  scatter-add regrets into buckets. It keeps exact card removal at terminals and reuses Engine B's node
  operations and terminal kernels. With 2e5 private hands per board (against 1e3 in NLHE) its relative
  advantage should be larger than in hold'em. Cost per sampled board on SRP PL1 (*estimate*): node
  operations 384 actions × 211,876 hands = 81M elements ≈ 10 ms; terminals 110 folds + 111 showdowns × 2
  traversals × 178k hands × (2-5 ns fold, 5-15 ns showdown) / 7.5 effective cores = 37-105 ms; total
  50-115 ms per sample, i.e. 2 × 211,876 regret-updating (hand, board) pairs per 50-115 ms = 3.7-8.5M per
  second, against ES's 2 per iteration × 9.5 / 6.8 µs ≈ 2.8M per second at the line model's cost (§4.1.3):
  1.3-3× more, and more against slower ES costs, but correlated within one board. HU only; it is the only
  GPU-shaped MCCFR. **Option PL14** (with preflop_scope's MC15), A/B against ES on exact turn-root T1.
- VR-MCCFR (Schmid et al. 2019) deferred as in preflop_scope. Imperfect-recall abstractions carry no
  general regret guarantee (Lanctot, Gibson, Burch, Zinkevich & Bowling 2012).

#### 4.1.2 Memory

Imperfect recall, B buckets per postflop street: infoset-actions = actions × B, 12 B each.

| One HU postflop line, all flops | B = 1k | B = 5k | B = 20k | B = 100k |
|---|---:|---:|---:|---:|
| SRP PL1 (164 nodes, 384 actions) | 4.6 MB | 23 MB | 92 MB | 461 MB |
| SRP PL2 (624 / 1,580) | 19 MB | 95 MB | 379 MB | 1.9 GB |
| 3BP PL1 (70 / 158) | 1.9 MB | 9.5 MB | 38 MB | 190 MB |
| 3BP PL2 (216 / 516) | 6.2 MB | 31 MB | 124 MB | 619 MB |

Worked: SRP PL2 at B = 5k = 1,580 × 5,000 × 12 B = 94.8 MB. **In HU PLO4, regrets cost MB to a few GB;
the bucket tables (2.64 GB, §5.1) dominate; sampling time is the limit.** Without buckets, lossless ES on
SRP PL1 would need (actions per street × lossless canonical (hand, board) classes per street)
20 × 2.04e8 + 88 × 2.25e9 + 276 × 1.96e10 = 4.1e9 + 1.98e11 + 5.41e12 ≈ 5.6e12 infoset-actions × 12 B ≈
6.7e13 B = **67 TB** (the engines scout wrote 67 PB; the arithmetic gives TB). The user's premise holds:
sampling alone does not cut memory. HU and 6-max blueprint totals are in §5.4.

#### 4.1.3 Iterations and wall time (estimates)

Model (engines scout, `es_time.py`): ES visits per iteration (two traversals) SRP PL1 76, PL2 133, 3BP
PL1 50; 50 ns per visit plus 1.5 µs per traversal for the deal, two Omaha evaluations and six bucket
computations → 6.8 / 9.7 / 5.5 µs per iteration per thread; Hogwild 9.5× on 12 threads (preflop_scope
measured 6× on a worst-contention game, so this may be optimistic); target V = 1e4 visits per infoset;
per-iteration updates of (node, bucket) ≈ opponent reach / B.

| Spot | B | Iterations (median / p10 node) | M4 Pro wall time |
|---|---:|---|---|
| SRP PL1 | 1k | 1.8e8 / 7.2e8 | 2 / 9 min |
| SRP PL1 | 5k | 9e8 / 3.6e9 | 11 / 43 min |
| SRP PL1 | 20k | 3.6e9 / 1.4e10 | 43 min / 2.9 h |
| SRP PL2 | 5k | 1.4e9 / 1.2e10 | 23 min / 3.4 h |
| SRP PL2 | 20k | 5.4e9 / 4.9e10 | 1.5 / 14 h |

Worked: SRP PL1, B = 5k, median reach 0.0556 → 1e4 × 5,000 / 0.0556 = 9e8 iterations × 6.8 µs / 9.5 = 644
s. Uniform reach and equal-mass buckets are optimistic: **apply ×3-10**. The abstraction scout's
independent estimate for the whole HU PLO4 game at the §5.4 settings is 1-3e9 iterations, **2-8 h on the
Mac**; 6-max with 3-way postflop 5e9-2e10 iterations, **1-4 days**. The two models differ about 10× in
cost per iteration: the line model's 6.8 µs per thread-iteration (50 ns per visit, cache-friendly) would
run 1-3e9 iterations in 1e9 × 6.8 µs / 9.5 = 12 min to 36 min, while 2-8 h is 7.2-9.6 µs of wall time per
iteration (about 70-90 µs per thread), the slow side that preflop_scope §3.8 uses for its HU blueprint
(3e8-1e9 iterations in 15 min - 2 h, 3-7 µs wall per iteration; GB-table visits measured at 138-217 ns
dependent). The whole-game figure also implies only 1e3-3e3 visits per main-line flop and river infoset
(§5.4), not the 1e4 of the table above. Same order as the reported MonkerSolver PLO preflop runs of 12-48
h (§5.9; settings unknown, not used as evidence). **Resolved:** adopted as the planning range: HU PLO
blueprint a few hours to about a day, 6-max PLO days. PLO needs about 2-5× NLHE's iterations at comparable
per-infoset accuracy because board-local flop buckets and 16,432 preflop classes spread the visits (§5.4,
§5.5). The NLHE M0 ES microbenchmark plus a PLO deal-and-bucket microbenchmark (PL8) replace these
numbers.

#### 4.1.4 GPU

ES traversal: **no** (branchy, single-sample, trivial terminals). The GPU helps Engine A only through PCS
over hands (option PL14, HU only) and offline: clustering at k ≥ 10k and PLO5 features (MC9g).

**Update (user, 2026-12-09): full width over buckets is the planned GPU path for abstracted PLO.** Since this
section was written, NLHE measured and built the pieces: MC15a/b measured full width on the GPU at about
**4.6×** the CPU on exact HU NLHE (this supersedes the "about 1.5× analysed for NLHE" of §4.2.5);
MC11b built the bucket-tied T0 mode on CPU and CUDA; MC11c (preflop_scope.md §8) trains the whole NLHE
blueprint full width on the GPU. PLO is a better fit than NLHE for the same design: about 150× more hands
per board keep the GPU busy, terminals are 82-96% of the time, and the tied strategies (MBs to a few GB,
§4.1.2) plus the 2.64 GB tables fit the RTX 5070's 12 GB; one sampled board's working set (about 2e5 hands
× the tree) is the tight part, so coarse trees run full width and rich ones sample flops (MC11b's option).
Full width still evaluates the real hands on each board, so it needs the same Omaha terminal kernel as
exact PLO (PL4g): one CUDA kernel serves both. Metal cannot hold that kernel's subset table (§4.2.5), so the
path is CUDA first. The cheaper variant, bucket-vs-bucket showdowns from precomputed equity tables, is dense
matrix work but gives up card removal inside a bucket: a fallback, not the default.

**Order (user, 2026-12-09):** PL4 (Engine B, CPU) → **PL4g** (the CUDA Omaha terminal kernel, now planned
rather than optional) → **PL14** (full width over buckets for the HU PLO blueprint on that kernel, after
MC11c proves the design on NLHE) → ES over buckets stays as the fallback and the multiway engine (PLO-D).
PLO itself still starts after NLHE M5 (§8.4).

### 4.2 Engine B: exact vector-form for HU subgames (supporting)

#### 4.2.1 Layout and memory

The NLHE layout stores f32 regret + f32 cumulative strategy per (decision instance, action, hand): 8 B per
element; the CPU backend keeps river rows in per-thread workspaces, so memory ≈ 8 B × Σ (action instances
× hands). Calibration: S3 at 1,000 hands is 6.232 GiB = 836k action instances; at its real 372 / 483 hands
about 2.7 GB, matching "S3 ≈ 2.8 GB river data". Action instances = actions per street × boards (flop
root: 1 / 49 / 2,352 boards; turn root: 1 / 48). Examples:
- Turn root SRP PL1: 20 + 88 × 48 = 4,244 instances × 194,580 × 8 B = 6.6 GB.
- Flop root SRP PL1: 20 + 88 × 49 + 276 × 2,352 = 653,484 × 211,876 × 8 B = 1.11e12 B = 1.1 TB.

Other overheads: per-thread river workspace = river nodes per board × H × 4 B (turn SRP PL1 full:
95 × 194,580 × 4 B = 74 MB per thread, about 0.9 GB on 12 threads; NLHE's L2-resident workspace does not
carry over, so node operations are **tiled over hands**); per-board rank group ids 1 B per live hand per
board (flop full range: 2,352 × 178k = 0.42 GB; turn root 8.6 MB); per-hand subset ids 28 B per hand.

#### 4.2.2 Time model

Node operations 0.126 ns per element-iteration on the M4 Pro (S3: 66% × 68.5 ms / 357M elements); box CPU
0.285 ns. Terminals = 2 traversals × Σ (fold + showdown) × live hands per board / 7.5 effective cores,
with the optimized and measured kernel costs of §3.3 giving the two ends of each range. **Terminals are
82-96% of exact-PLO time**, against 34% in NLHE (m4.md §7). Iterations to 0.3% pot assumed 200 (S3 needs
170); PLO equities run closer and could need more.

#### 4.2.3 Memory and time per spot class (PLO4 unless noted; 200 iterations)

"Realistic" ranges are estimates: SRP 95-116k hands per side; 3BP 21k / 47k (average 34k); 4BP 6.4k /
10.6k (average 8.5k). Iso factors (two-tone 0.64, monotone 0.3) are estimates; 0.64 comes from S3
QsJh2h vs QsJh2d ms/it (43.5 / 68.5).

| Spot | Hands H | Memory | s/iteration | 200 iterations | Terminal share |
|---|---:|---:|---:|---:|---:|
| River SRP PL2, full | 178,365 | 0.06 GB | 0.005-0.014 | 1-3 s | 100% |
| PLO5 river PL2, full | 1,533,939 | 0.5 GB | 0.24-0.63 | 0.8-2 min | 100% |
| PLO6 river PL1, full | 10,737,573 | 1.7 GB | 2.7-5.5 | 9-18 min | 100% |
| Turn SRP PL1, full | 194,580 | 6.6 GB | 0.60-1.5 | 2-5 min | 82-93% |
| Turn SRP PL1fr, full | 194,580 | 1.9 GB | 0.16-0.41 | 0.5-1.4 min | |
| Turn SRP PL2, full / ~100k | 194,580 / 100,000 | 21.9 / 11.3 GB | 2.0-5.0 / 1.0-2.6 | 7-17 / 3.4-8.5 min | |
| Turn 3BP PL1 / PL2, full | 194,580 | 3.1 / 10.5 GB | 0.3-0.8 / 1.0-2.5 | 1-2.6 / 3-8 min | |
| Turn 4BP PL1, full | 194,580 | 0.6 GB | 0.08-0.2 | < 1 min | |
| PLO5 turn SRP PL1, full / 30% | 1.71M / 514k | 58.8 / 17.7 GB | 26-67 / 7.8-20 | 1.5-3.7 h / 26-67 min | 96-99% |
| Flop 4BP PL1 / PL2, realistic | 8,500 | 1.3 / 3.9 GB | 0.2-0.54 / 0.54-1.5 | 0.7-1.8 / 2-5 min | 90-96% |
| Flop 4BP PL1, full | 211,876 | 32.5 GB | 4.9-13.4 | 16-45 min | |
| Flop 3BP PL1, 34k: monotone / two-tone / rainbow | 34,000 | 19.8 / 42 / 66 GB | 1.8-15.7 | 6-52 min | |
| Flop 3BP PL1, 20k | 20,000 | 38.7 GB | 3.6-9.2 | 12-31 min | |
| Flop SRP PL1fr, 20k | 20,000 | 45.5 GB | 3.8-9.8 | 13-33 min | |
| Flop SRP PL1, 20k / 40k | 20k / 40k | 105 / 209 GB | 9-23 / 18-47 | – | |
| Flop SRP PL1, realistic / full | 105k / 211,876 | 549 GB / 1.1 TB | – | – | |

The box CPU is within 10-25% of the M4 Pro on these terminal-heavy spots (terminals similar per core;
node operations 2.26× slower), not measured.

**Corrections to the task's rough figures (Resolved):** turn roots at one size are 6.6 GB with pot
raises (1.9 GB with no turn or river raises), not about 5 GB; full-range SRP flop roots are 1.1 TB (482 GB
with flop-only raises), not "200+ GB"; 20-40k-hand flop ranges at SRP depth are 105-209 GB. The
"25-50 GB" figure holds only for 3-bet-pot trees with about 20k hands or fewer, or with monotone /
two-tone suit isomorphism.

#### 4.2.4 Fit by memory size

| Memory | Fits (whole river shard resident) | Borderline | Does not fit |
|---|---|---|---|
| RTX 5070, about 10.2 GiB usable | turn SRP PL1 (6.6), 3BP PL1 (3.1), 4BP, PL1fr; 4BP flops (1.3-3.9) | turn 3BP PL2 (10.5), SRP PL2 at ~100k (11.3) | larger spots: fraction-capped hybrid |
| 48 GB-class GPU (about 46 GB) | + turn SRP PL2 full (21.9), flop 4BP full (32.5), flop 3BP 20k (38.7) | flop 3BP two-tone 34k (42), SRP PL1fr 20k (45.5) | rainbow 3BP 34k (66), SRP flops |
| 48 GB Mac, CPU (about 38 GB GPU working set for Metal, PLAN §2) | turn up to SRP PL2 full (22), flop 4BP full (32.5), monotone 3BP (20), PLO5 turn at 30% (17.7) | 3BP 20k (38.7), two-tone 3BP 34k (42) | PLO5 full turn (59), SRP flops |

16-bit storage (opt-in only) halves all of these, e.g. rainbow 3BP 34k 66 → 33 GB.

#### 4.2.5 GPU for Engine B

Terminals are 82-96% of the time, so the hybrid's Amdahl ceiling is 5-25×, against about 1.5× analysed for
NLHE (m4.md §8; since measured at about 4.6× for full width on the GPU, MC15a/b, which makes a PLO GPU path
more promising, §4.1.4). But the NLHE GPU kernel does not port: its (3·n_opp + 1)-entry prefix array in shared
memory (23 KB at 483 hands with 4 f32 lanes) would be 8.6 MB at 178k hands (2.1 MB with one lane), and the
current prefix-scan layout (global list plus 52 per-card lists) would hold each opponent hand 15 times:
about 124 B per hand per board per direction, 22-23 MB per full-range board (about 800× NLHE), 2.2 GB of
index alone for a turn root.

Candidates, both unproven:
- **CUDA, subset table in shared memory:** one block per (board, terminal), live subset table 1 + 47 +
  1,081 + 16,215 = 17,344 f32 = 69 KB (under the roughly 99 KB per-block limit); fold = 15 shared atomic
  adds per opponent hand and 16 reads per traverser hand; showdown = a rank-group sweep with barriers, cost
  ∝ distinct ranks (≤ 136, §3.2). *Estimate* 10-30× the box CPU on terminals.
- **Rank-group scatter / prefix / gather:** per-board u8 group ids, scatter into [G × 23,478] per-group
  bins (about 10 MB scratch per terminal), prefix over groups, gather.

f32 atomics break bitwise thread-count determinism (m4.md §3) and lose precision at 178k hands (§3.3):
use i64 fixed-point accumulation. Metal's 32 KB threadgroup memory cannot hold the table; the fallback is
a bandwidth-bound segmented scan (*estimate* 0.5-3× the CPU). **So: CPU first; GPU exact PLO is option
PL4g, a CUDA kernel prototype on the RTX 5070 (needs the user's OK for the Linux box) before any GPU number
is promised.**

#### 4.2.6 "Solve exactly" classes

| Class | Offer | M4 Pro time (estimate) |
|---|---|---|
| PLO4 river roots, any range and menu | always | seconds |
| PLO4 turn roots, PL1, full ranges | default | 2-5 min (3BP / 4BP under 3 min) |
| PLO4 turn roots, PL2 | on 48 GB machines | 7-17 min, 11-22 GB |
| PLO4 flop 4BP, realistic ranges | offer | 1-5 min |
| PLO4 flop 3BP, ≤ about 20k hands per side or monotone / two-tone | offer with a memory check | 6-35 min |
| PLO4 SRP flops | **not offered**: offer the turn-root re-solve; depth-limited solving later (Brown, Sandholm & Amos 2018) | 105 GB-1.1 TB |
| PLO5 river roots / turn roots ≤ about 30% ranges | offer / offer, flagged slow | 1-2 min / 0.5-1 h |
| PLO6 river roots | offer, flagged slow | 9-18 min |

Exact flop-root saves default to "No rivers" (§7.2), which needs E12.

### 4.3 How both engines generalize from the NLHE code

- **`HandSpace`** (runtime): K, hand list, masks, subset ids, u32 indices, order. Hot kernels templated on
  K ∈ {2, 4, 5, 6} for unrolled subset loops. New files: `terminal_eval_omaha`, Omaha rank tables, later
  new GPU kernels. **NLHE kernels stay byte-identical** (gate: S3 bits and ms/it unchanged, bench/solve).
- **Engine B:** a separate public engine id `hu_postflop_omaha` built from the K-templated core (§7.3);
  `check_spot` routes on `game.variant`. Shares `ActionTree` (+ pot-limit), DCFR, `ChanceProvider`, JobCore
  and the hybrid orchestration.
- **Engine A:** `GameVariant` (§4.1.1) inside the one MCCFR engine; the bucket-tied T0 mode (MC11b) and PCS
  (PL14) reuse Engine B's K-generic kernels.
- **gs_poker** (preflop_scope §7.1) gets the variant-generic hand layer: K-card hand, colex u32 ranking,
  Omaha evaluator, PLO range parser, K-generic indexer. The NLHE types (`Range`, `Hole`, `kNumCombos`) are
  not touched.

## 5. Card abstraction, preflop and multiway

### 5.1 Postflop index: lossless vs flush-dead suit merge

Lossless per-street isomorphism still leaves 204,461,673 + 2,249,017,186 + 19,569,128,722 =
22,022,607,581 PLO4 (hand, board) classes: **44.0 GB** as u16 bucket ids (river alone 39 GB). A dense
board-major colex layout without hand isomorphism is no better: 1,755 × 211,876 + 16,432 × 194,580 +
134,459 × 178,365 = 0.37e9 + 3.20e9 + 23.98e9 entries = 0.74 + 6.4 + 48 GB.

**Flush-dead suit merge** (MonkerSolver's documented concession, §5.9): a suit is live if its board count
plus cards still to come ≥ 3; in a dead suit a hand's cards keep only their rank. Flop: suits absent from
the flop are dead; turn: suits with ≤ 1 board card; river: ≤ 2. Live-suit singletons keep their suit, so
the nut-flush blocker survives. Exact enumeration (`deadsuit.cpp`, 4 threads; its lossless sums reproduce
the Burnside counts):

| PLO4 | Lossless | Merged | Ratio | Run time |
|---|---:|---:|---:|---|
| Flop | 204,461,673 | 150,111,949 | 1.36 | 8.5 s |
| Turn | 2,249,017,186 | 338,747,110 | 6.64 | 43 s |
| River | 19,569,128,722 | 831,758,499 | 23.5 | 7.4 min |
| Total (u16) | 44.0 GB | **1,320,617,558 = 2.64 GB** | 16.7 | |

On the river, 75,543 of 134,459 canonical boards have no 3-flush; there hands collapse to rank multisets.
PLO5 merged (sampled, ±10-20%): flop ≈ 1.18e9, turn ≈ 1.99e9, river ≈ 2.94e9, about 6.1e9 × 2 B ≈ 12 GB.
PLO6: not counted; the flop alone is 1.3e10 lossless, so PLO6 needs features computed at run time or
board-local schemes.

What the merge loses: card removal on the opponent's range through dead-suit cards (for example, whether
my two dead cards share a suit changes how many of the opponent's double-suited combos I block). MonkerWare
says its merged hands "influence the opponents range slightly differently". It is measured (§5.7, Q5),
not assumed.

**Resolved:** the engines scout proposed lossless u16 tables for flop (409 MB) and turn (4.5 GB) with river
buckets computed on the fly from features; the hands scout proposed per-flop river tables (1,176 runouts ×
178,365 = 2.10e8 entries = 420 MB per flop) or features. Adopted: **the flush-dead merged index is the
default for all three streets** (2.64 GB, every bucket one table lookup, which ES and the browser both
need, §7.1); the lossless index is kept for measurement on single subgames (Q5); run-time features remain
the PLO5/PLO6 path. New work this implies: a ranking function for the merged class space (a Waugh-style
indexer with the merge as a pre-canonicalization step, package PL1m); its cost per lookup is unmeasured
(risk, §9).

### 5.2 Features

NLHE features (equity histograms vs a uniform hand) are not enough for PLO: equities against a uniform
hand bunch between about 35% and 65%; a second-nut flush and the nut flush have similar uniform equity but
very different big-pot value; blockers (the ace of the flush suit) change river bluffing more than in
NLHE.

| Street | Features |
|---|---|
| River | exact equity vs a uniform hand with card removal; OCHS-8 (equity vs 8 clusters of opponent hands); nut rank (nth-nuts class, capped at 16); share of the opponent's top-1% and top-5% hands blocked |
| Turn, flop | river-equity histogram (24-48 bins, 1-D EMD, as KE-KO; Johanson, Burch, Valenzano & Bowling 2013); P(nuts at the river); P(top-3 nut class at the river); flags for blocking the nut flush draw and the nut straight draw |
| Multiway variant | equity vs two uniform hands (same sweep, *estimate* 2-3× cost); more weight on nut rank and P(nuts) |

**Clustering: hierarchical.** A discrete partition first (nut class × blocker class × draw class), then
EMD / L2 k-means inside each cell, with the bucket budget split by mass. This keeps small but sharp cells
(nut blockers) from being absorbed into large equity clusters. Potential-aware EMD (Ganzfried & Sandholm
2014) is an experiment, GPU-class at any variant.

### 5.3 Offline pipeline and cost (PLO4)

**Measured kernel** (`riverfeat.cpp`, one thread, loaded M4 Pro): for one river board, all 178,365 hands:
pair-table ranks, counting sort, and the exact equity vs a uniform opponent with own-card removal by
inclusion-exclusion over single, pair and triple counters (C(43,4) = 123,410 opponent hands). Max error
2.8e-8 against brute force. **5.6 ms per board = 31 ns per hand** (sweep 4.9 ms, sort 0.5, ranks 0.19,
pair table 0.01). OCHS-K uses the same sweep with counters per opponent cluster (*estimate* ×3-5 for
K = 8); nut rank and blocker counts come almost free.

| Step | Arithmetic | Cost |
|---|---|---|
| River features | 134,459 boards × 5.6 ms = 753 s; × about 4 for OCHS-8 + blockers | 0.8 core-h |
| Turn histograms | 16,432 canonical turn boards × 48 rivers × 5.6 ms = 4,417 s + scatter | 1.3 core-h |
| Flop histograms | per canonical flop 1,176 river boards × 5.6 ms = 6.6 s + about 2.1e8 scatters (0.4-1 s); × 1,755 flops ≈ 13,300 s | 3.7 core-h |
| Flop k-means, board-local, 64-128 per flop | 150M × 128 × 1.55 ns = 30 s per Lloyd iteration × 50 | 0.4 core-h |
| Turn k-means, k = 2,000 | full pass 339M × 2,000 × 1.55 ns = 1,051 s; fit on 20M weighted subsample (62 s × 50 = 0.9 h) + one streaming assignment (0.3 h) | 1.2 core-h |
| River k-means, k = 2,000, d ≈ 12, L2 (*estimate* 0.5 ns per pair) | 832M × 2,000 × 0.5 ns = 832 s per pass | 0.5 core-h |
| **Total** | | **8-10 core-h: 2-3 h on 4 threads, about 1 h on 12 cores** |

The 1.55 ns per (point, centre) pair is preflop_scope's measured k-means cost (d = 48, u16 L1). Memory
rule: full feature matrices are too big (flop 150M × 96 B = 14.4 GB; turn 32.5 GB), so process the flop
per board, fit turn and river on a subsample, then assign in a streaming pass recomputing features.
Deterministic as preflop_scope §5.4 (integer features and distances, seeded k-means++).

**GPU:** not needed for PLO4. PLO5 river boards hold C(47,5) = 1,533,939 hands with about 30 counters
(*estimate* 60-100 ms per board), so flop features ≈ 1,755 × 1,176 × 80 ms ≈ 46 core-h: MC9g or the
16-thread box (with the user's OK).

**Interface requirement (from the browser and the streaming BR):** bucket(hand, board) for all hands of
one board in ≤ 200 ms. With table lookups this is 178k × (rank + load), well under 200 ms if a lookup
costs under 1 µs (*estimate*); with run-time features it would not be (5.6 ms per board for river
equity alone is fine, flop and turn histograms are not).

### 5.4 Settings and blueprint memory

**v1 settings (HU PLO4). Resolved:** the abstraction scout proposed board-local flop buckets (64 per
canonical flop) and 2,000 global turn and river buckets; the engines scout a 1k / 5k / 20k / 100k ladder
starting at 5k; the game-definition scout used 1,000 for sizing. Adopted the abstraction scout's settings
as the default, because per-infoset visits, not memory, are the limit (§4.1.3) and board-local flop
buckets keep texture information that global PLO flop buckets would blur; the ladder decides:

| Item | v1 | Ladder |
|---|---|---|
| Preflop | 16,432 lossless | – |
| Flop | board-local, B_f = 64 per canonical flop (1,755 × 64 = 112,320 buckets) | 32 / 64 / 128 / 256 |
| Turn | global B_t = 2,000 | 1k-10k (20k as the engines scout's upper point) |
| River | global B_r = 2,000 | 1k-10k |
| Index | flush-dead merge (2.64 GB tables) | lossless on single subgames (Q5) |
| Postflop tree | PLO-A (§2.5) | PLO-B / PLO-C |

**HU memory.** SRP root, PLO-A, decision nodes flop / turn / river = 16 / 120 / 584, about 2.6 actions per
node: flop 16 × 2.6 × 112,320 = 4.7M; turn 120 × 2.6 × 2,000 = 0.62M; river 584 × 2.6 × 2,000 = 3.0M;
total ≈ 8.3M infoset-actions × 12 B ≈ **100 MB per SRP root**. The 2-handed game has 9 roots (3BP and 4BP
trees are much smaller): **under 0.9 GB + 2.64 GB tables + 6.5 MB preflop (12 decision nodes, 33
actions × 16,432 classes × 12 B)**.

Visits at 1e9 iterations, main line with root reach about 0.3: flop infoset 0.3 × 1e9 / 112,320 ≈ 2.7e3
(NLHE at B = 1,000: 3e5, 112× more); river about 1.25e3. In NLHE the binding infosets are the rivers
(about 2.5e3-6e3 at 1e9, preflop_scope §3.8 and §5.2); in PLO the flop joins the river as binding, at
about 1.25e3-2.7e3. Hence 2-5× NLHE's iterations for the same binding visit count (§4.1.3); the flop
ladder (B_f 32-256) moves this directly.

**6-max memory (PLO-D). Resolved:** the abstraction scout assumed 20-40 coarse 3-way roots (from the NLHE
3-way option); the pot-limit preflop tree with cap 3 has 568 roots (390 HU + 178 3-way, §2.6). Recomputed
here from the game-definition scout's counters (per-street decision nodes summed over the roots, 2.5
actions per node, 12 B → 30 B per node per bucket). Board-local flop buckets at 112,320 cost 3,224 HU flop
nodes × 112,320 × 30 B = 10.9 GB in 6-max, so 6-max uses **texture-merged board-local flop buckets**
(T = 300 texture classes × 64 = 19,200):

| 6-max, cap 3 | Flop / turn / river decision nodes | Postflop at B_f = 19,200, B_t = B_r = 2,000 | + preflop + tables |
|---|---|---:|---:|
| HU pots {50%, pot}, 3-way pot only | 8,060 / 25,663 / 61,598 | 4.64 + 1.54 + 3.70 = 9.9 GB | **13.2 GB** |
| HU and 3-way {50%, pot} | 12,923 / 67,522 / 234,854 | 7.44 + 4.05 + 14.09 = 25.6 GB | 28.9 GB |
| Bring-up: cap 2, {50%, pot} (58 HU roots) | 694 / 3,674 / 13,918 | 0.40 + 1.06 = 1.5 GB | 4.2 GB |

Worked, first row: flop 8,060 × 19,200 × 30 B = 4.64 GB; turn 25,663 × 2,000 × 30 B = 1.54 GB; river
61,598 × 2,000 × 30 B = 3.70 GB; preflop 3,305 actions × 16,432 × 12 B = 0.65 GB; tables 2.64 GB. The
first row fits the 48 GB Mac with room; iterations, not memory, are the limit (1-4 days, §4.1.3). The
bucket tables are per player (own hand + board), so they are identical for 2-way and 3-way pots and any
seat count.

### 5.5 Preflop

- **Lossless for PLO4 and PLO5**, as MonkerSolver reportedly does (§5.9). Infoset-actions = preflop
  actions × classes × 12 B (game-definition scout's pot-limit trees; **Resolved:** the abstraction scout
  used the NLHE 6-max profile, 1,125 actions → 222 MB; the pot-limit tree is the right one):

  | Case | Arithmetic | Size |
  |---|---|---:|
  | PLO4 HU | 12 decision nodes, 33 actions (counted, `run_pf.py`) × 16,432 = 0.54M | 6.5 MB |
  | PLO4 6-max, cap 2 | 265 × 16,432 = 4.35M | 52 MB |
  | PLO4 6-max, cap 3 | 3,305 × 16,432 = 54.3M | 0.65 GB |
  | PLO4 6-max, no cap | 56,979 × 16,432 = 936M | 11.2 GB |
  | PLO5 6-max, cap 3 | 3,305 × 134,459 = 444M | 5.3 GB |
  | PLO6 6-max, cap 3 | 3,305 × 962,988 = 3.18e9 | 38 GB |

- **Convergence is the real cost.** Mean class probability per seat 1/16,432 = 6.1e-5 for PLO4 against
  1/169 = 5.9e-3 for NLHE: **97× fewer visits per preflop infoset**. Hot NLHE infosets get 0.02-0.05 visits
  per iteration; PLO4 about 2-5e-4, so 2-5e5 visits at 1e9 iterations; 3-bet and 4-bet lines at 1-5%
  reach get 2e3-2.5e4: adequate. PLO5 is another 8.2× worse (2.4e2-3e3 on deep lines): marginal.
- **PLO6: preflop buckets** (k-means on all-in equity vs 3-4 reference ranges, suit structure,
  connectivity, nut-flush potential, flop-bucket EV profile; k = 20k-50k), or lossless with a much longer
  run.
- **No cheap exact PLO preflop reference.** Pot-limit forbids preflop jams except at very short stacks (an
  SB pot raise is to 3bb, so only HU stacks ≤ 3bb give "PLO push/fold"). An exact class-level table needs
  16,432² class pairs (1.35e8 unordered) × about 1.09e6 boards each: infeasible without a board-major
  generator whose per-class counters would be 16,432 × 23,478 ≈ 3.9e8 per board. **Equity-realization
  leaves (NLHE M2) are skipped for PLO**: class-pair equity tables are infeasible, so PLO goes straight to an
  abstracted postflop (or sampled equities with CIs). Validation leans on exact postflop subgames (§6).

### 5.6 Multiway (PLO-D)

- PLO 6-max requires **MC14** (N-seat postflop tree builder, N-way terminals; 2-2.5 cycles in
  preflop_scope) with `max_postflop_players = 3` (§2.6). For PLO it is core to PLO-D, not an option.
- 3-way spots have no exact reference (LBR, head-to-head, small 3-player rivers with exact NashConv only)
  and no equilibrium guarantee (Abou Risk & Szafron 2010).
- In 6-max PLO each folder leaves 4 dead cards (up to 16-20 at 6 seats): removal effects larger than in
  NLHE. The true-game ES deal handles them; HU projections (T1) ignore them, so they are exact for the
  projected HU game only.
- The postflop public-tree cost is 85% 3-way at cap 3 (§2.6), so the 3-way menu stays small (pot only).

### 5.7 Measuring abstraction quality with Engine B

Rules from preflop_scope §6: assert on exploitability and EV, never on frequencies; ladders are measured,
not assumed monotone (Waugh, Schnizlein, Bowling & Szafron 2009); projections are exact for the projected
HU game only; precondition: the bucket map is suit-isomorphism invariant (or isomorphism is off).

**Streaming exact best response (new tool, PL10).** A BR against a fixed strategy needs no per-node
storage: a depth-first pass keeps reach and value vectors per depth (Johanson, Waugh, Bowling & Zinkevich
2011), with the blueprint's strategy expanded per (hand, board) through bucket lookups. Memory: 211,876
hands × 4 B × about 6 vectors × about 12 depths ≈ 61 MB per thread. Time for a full-range PLO4 flop root,
PL1 tree (111 showdown + 110 fold templates; *estimate* ±3×): per best-responding player 2,352 runouts ×
(111 × 3.7-10 ms per showdown sweep + 110 × 1.5-3 ms per fold pass, §3.3) ≈ 1,350-3,400 s; two players
≈ 2,700-6,800 s single-threaded, **about 10-30 min on 4 threads**, plus about 4.2e8 river bucket lookups
(which must be well under 1 µs each). The blueprint's PLO-A tree has about 4.3× as many terminals (957 vs
221 in the engines scout's parser), so **about 45 min - 2 h per PLO-A flop root on 4 threads** (15-40 min
on 12 cores). Turn roots are 49× cheaper (15-60 s for PL1, a few minutes for PLO-A).

**Resolved:** the engines scout moved preflop_scope's flop-root panel to turn roots plus 4BP and narrow
3BP flops (the only exact PLO subgames that fit); the validation scout's streaming BR makes T1 affordable
on **full-range** flop roots. Adopted both, by test:

| Test | PLO form | Where it runs | Cost (estimate) |
|---|---|---|---|
| T0 bucket-tied exact CFR (MC11b), abstract-equilibrium reference | per (template node, bucket) regrets, one BR-pass cost per iteration | river and turn roots, full range | river about 50 ms/it; turn 0.6-2.4 s/it, minutes per spot |
| T1 blueprint exploitability | streaming BR of the lifted blueprint | full-range HU flop roots (SRP / 3BP × textures) and turn roots | 45 min - 2 h per PLO-A flop root on 4 threads; minutes per turn root |
| T2 action abstraction | richer menu for the best responder | turn roots | as T1 |
| T3 effect on preflop | per-class flop-root EV bias | 4BP and narrow 3BP flops (exact solves), else turn roots | panel of exact solves |
| Q1 river ladder | T0r / T1r over B_r ∈ {500, 1k, 2k, 5k, 10k} × feature set (equity only / + OCHS / + nut rank / + blockers) × merge on/off | projected river nodes, 178,365 hands | about 20 terminals × 1,000 iterations × 5 ms ≈ 100 s per spot |
| Q2 turn ladder | the same on turn roots | full ranges | minutes per spot |
| Q4 blocker diagnostic | river bluff frequency of nut-flush-blocker hands on 3-flush boards, exact vs blueprint | free from Q1 | – |
| Q5 merge loss | Q1/Q2 with the merged index vs the lossless index on the same subgame | lossless fits on one subgame | free |

T0 on flop roots is not affordable (one BR pass per iteration). A panel of tens of flop roots for T1
takes about a day on the Mac (20 roots × 15-40 min on 12 cores = 5-13 h), so the nightly runs a rotating
subset and the full panel is weekly (PV7).

### 5.8 Relation to preflop_scope.md

| Item | NLHE plan | PLO |
|---|---|---|
| Engine | ES-MCCFR `nlhe_mccfr` | same engine, renamed `mccfr`, `GameVariant` |
| Preflop | 169 lossless; EQR leaves in M2 | 16,432 lossless (PLO5 134,459; PLO6 buckets); no EQR stage |
| Rule cap | 3+ voluntary → fold or all-in | illegal under pot-limit; HU game needs none; 6-max uses `max_postflop_players = 3` |
| Indexer | Waugh [2,3] / [2,4] / [2,5] | same code, K-generic, + flush-dead merge |
| Bucket tables | 277 MB | 2.64 GB (merged) |
| Postflop buckets | 1,000 global per street | flop 64 board-local; turn / river 2,000 global |
| Features | KE-KO histograms, OCHS-8 | + nut rank, P(nuts), blockers; hierarchical clustering |
| Pipeline | under 1 h on the Mac | 8-10 core-h (2-3 h on 4 threads) |
| Quality panel | T0-T3 on flop roots (exact solves) | T0 on river/turn; T1 by streaming BR on full-range flops |
| Blueprint target | ≤ 5% pot | ≤ 10% pot first release |
| Multiway | option MC14 | prerequisite of PLO-D |
| PCS GPU trainer | option MC15 | option PL14 (larger expected gain) |

### 5.9 Commercial landscape (what is known, what is not)

Sources are vendor pages, reviews and press; secondhand items are marked. Nothing here is used as a
number in this design.

| Product | What sources say | Not known / not confirmed |
|---|---|---|
| MonkerSolver (MonkerWare) | Vendor compare page: merges "strategically similar hands into buckets, which must then be played with the same action frequencies"; for Omaha, before the river only suits that can still make flushes are considered, on the river only suits with 3+ board cards; merged hands "influence the opponents range slightly differently". Reviews: per-street bucket settings (strength count + texture detail), any number of players, RAM estimate before solving, "large preflop trees require tens or hundreds of gigabytes". Developer quote (secondhand, forum not opened): no bucketing on the preflop street. PlodAlong guide: a "200 PLO" preflop sim (stacks 200 at blinds 1/2, i.e. 100bb) takes about 12-24 h on a fast machine, 24-36 h on an average one, 48 h+ on a slow one; its RAM estimate is "sometimes quite inaccurate" | The algorithm (MCCFR is widely assumed, **not confirmed**); Omaha default bucket counts; PLO5/PLO6 support; Omaha RAM figures |
| GTO Wizard PLO | PLO4 cash and MTT, preflop to river, all 1,755 flops, custom sizings and ranges, "calculations take just seconds" (PokerListings); July 2026 update (PokerNews): river spots about twice as fast "to the same 0.1% pot exploitability", frequency (node) locking, 5-card PLO "in development" with no date; the article does not describe the method. The GTO Wizard Benchmark paper (Provost, Ilenic, Solinas & Beardsell 2026) is a public HUNL benchmark against GTO Wizard's AI and says nothing about PLO | Architecture for PLO (inference only: depth-limited solving with neural values, DeepStack / ReBeL family; 0.1% pot suggests unabstracted rivers) |
| PLO Mastermind | Help centre: current Omaha solvers use abstractions that group similar hands; outputs are approximations; rare nodes less accurate | Which solver and settings |
| Vision (Run It Once, 2020) | PLO GTO trainer, HU and 6-max, "more than 300 preset boards and over 6,000 solver simulations" | Solver and abstraction |
| PLO Genius (Deepsolver sp. z o.o.) | Cloud-only; precomputed flop library, on-demand turn and river (affiliate review, weak). Deepsolver's own product is NLHE ("CFR-NN hybrid") | PLO abstraction and accuracy |
| Open source / academic | PokerRL-Omaha (Deep CFR / SD-CFR on PLO, neural); postflop-solver issue #23: PLO "technically possible" but too large without abstraction; poker-ai.org: Omaha [4,5] = 19,569,128,722 (matches our Burnside count), HS2 tables about 80 GB f32 | **No peer-reviewed PLO-specific abstraction paper found** |

PioSOLVER is NLHE-only as far as known. Implications: the abstraction + sampling route matches what the
best-documented PLO solver (Monker) does; the commercial products that look fastest (GTO Wizard) appear to
use neural depth-limited methods that are outside this plan (Brown, Bakhtin, Lerer & Gong 2020;
Moravčík et al. 2017); comparisons stay report-only (PV8). Do not state in user-facing docs that Monker
uses MCCFR or describe GTO Wizard PLO's architecture.

## 6. Validation ladder

Named PV to sit beside preflop_scope's V0-V9; its rules apply (assert on exploitability, NashConv, gains
and EVs; every fixture names its unit; thresholds seed-calibrated over 20 seeds).

| Stage | Content | Acceptance | Where |
|---|---|---|---|
| **PV0** rules core | hand counts and Burnside / canonicalization counts (§3.1, §3.4: 16,432 / 204,461,673 / 2,249,017,186 / 19,569,128,722; PLO5 134,459; K72r live classes 16,429); merged index counts (150,111,949 / 338,747,110 / 831,758,499) plus merged-ranker properties (rank/unrank round trip on every class; every lossless class maps to exactly one merged class; the map is constant on suit-isomorphic inputs); taxonomy (1,820 rank multisets; single-suited 158,184, 3-suited 44,616, double-suited 36,504, rainbow 28,561, monotone 2,860; no pair 183,040, one pair 82,368, two pair 2,808, trips 2,496, quads 13); range goldens (6,961 / 6,768 / 864); evaluator vs a naive must-use-2 oracle with an independent 5-card evaluator, exhaustive over all 178,365 hands on ≥ 1,000 random river boards (1.8e8) + 1e8 random pairs; rule traps (4-flush board with one suited hole card is no flush; 5 straight cards on board do not play; wheel; board trips with a pocket pair; board quads); hand-vs-hand exact equity over C(44,5) = 1,086,008 boards vs an external oracle (PPT / Odds Oracle by hand, PokerStove or PHEvaluator offline, licences checked); eq(a vs b) + eq(b vs a) = 1; suit-permutation invariance; colex bijection | integers equal; 0 evaluator mismatches; equities equal as exact fractions | CI |
| **PV1** pot-limit betting | property test + goldens (§2.3); independent tree counter (`pl_tree.py` style); **pot-limit hold'em (PLHE) ≡ NL with the same explicit ≤ pot sizes and the all-in rules off** (under "conservative" the all-in rules can differ legitimately); the K-generic engine at K = 2 with the hold'em evaluator (`exactly_two = false`) against `hu_postflop` on S1-S4 | node counts and paths equal; PLHE vs NL solution bits equal on a river and a turn (same engine, same tree); K = 2 vs `hu_postflop`: exploitability and per-hand EV within f32 tolerance (bits not required: different summation order); `hu_postflop`'s own S1-S4 bits and ms/it unchanged | CI |
| **PV2** toy rivers | clairvoyance game (Chen & Ankenman 2006) with bettor and caller hands from disjoint card sets, pot-sized bet s = 1: bluffs s/(1+2s) = 1/3 of the betting range, call 1/(1+s) = 1/2; sequence-form LP rivers ≤ 50 hands per player (Koller, Megiddo & von Stengel 1996) via an offline Python tool in `tools/` (scipy / HiGHS, not a build dependency) | values within 1e-6 pot of closed form / LP; f64 reference exploitability ≤ 1e-6 pot | CI |
| **PV3** full-range exact river | 178,365 hands, 2 sizes | ≤ 0.3% pot; f32 cpu vs f64 reference within PLAN §5 criteria; suit-permutation test (on exploitability and per-hand EV, not bits); zero-sum; nuts never fold | CI (small) / nightly |
| **PV4** exact turn roots | PL1, full range | ≤ 0.5% pot; memory within ±10% of `estimate()`; thread-count bitwise determinism | nightly |
| **PV5** lossless MCCFR vs exact | ES (and PCS) on PLO rivers with narrowed ranges (about 2,000 hands; full range would need 1e9+ iterations) | MCCFR's own BR = exact `exploitability()` within 1e-6 relative on the same profile; ≤ 0.8% pot at the calibrated iteration count | nightly |
| **PV6** bucket curves | streaming BR (PL10) cross-check first: on a turn root and a 4BP flop, the streaming BR of a lifted strategy equals Engine B's `exploitability()` of the same expanded strategy; then Q1, Q2, Q4, Q5 of §5.7; T0 vs B | BR cross-check within 1e-6 relative; exact exploitability vs B reported; regression guard ≤ 10% worse than the last point | nightly |
| **PV7** HU PLO blueprint | T1 by streaming BR on full-range flop roots (SRP / 3BP × textures) and turn roots; T3; LBR (MC12a) | provisional: first release ≤ 10% pot (fail > 20%), stretch ≤ 5%; ratio to T0 on river / turn roots and T3 EV bias reported (NLHE gates them at ≤ 1.5× and ≤ 1% pot; adopt once the first PV6 curve exists); recalibrate after the first PV6 curve | weekly (rotating subset nightly) |
| **PV8** commercial comparison | MonkerSolver / GTO Wizard PLO / Vision outputs, aggregated by hand class | report only (non-unique equilibria, different abstractions, unknown settings) | manual |

**Not valid as a cross-check:** reducing PLO to a 2-card game (must-use-2 and 4-card blockers change the
game), or running the Omaha evaluator with 2 hole cards (that forces both to play: not hold'em). **Valid:**
the K = 2 regression, PLHE ≡ NL for the betting layer, and Kuhn / Leduc / push-fold unit games validating
the shared MCCFR core once for all variants. Invariants: zero-sum (EV0 + EV1 = pot minus expected rake,
gsol_format §4.5), exploitability → 0 for Engine B, deterministic-mode hashes for Engine A.

## 7. Product

### 7.1 GUI (iSolver)

**Carries over unchanged** (hand-agnostic): AppModel, Workspace, documents, settings, menus, JobModel
(metrics, Sparkline), LineView and NodeHeader (paths in chips), ActionSummary chips (range-level
`action_freq` / `action_combos` / `action_ev_avg`), CardPicker, BoardSlots, runout strip, palette and
number formats, library and recent files, the tree tab's size editor (plus a pot-limit mode).

**1326-bound, to generalize or fork:** hand_math.cpp (27 occurrences), pk_range (22), cards (14),
grid_model (5), pk_grid (6), pk_samples (5), pk_combo (1), component adapters and the gallery.

The 13×13 grid does not carry over: a "top two ranks" grid has 91 occupied cells with 1 (2222) to 16,208
(AK: 4 × (C(48,3) − C(44,3)) = 4 × 4,052) hands per cell; the AA cell holds 6,961. PLO study tools show
strategies **aggregated by hand class** with sortable, filterable lists (from memory: the published PLO
range syntax; PLO tools group by pairs, suitedness, rundowns, made hands and draws; commercial tools' exact
layouts not verified). New components (the design that refines them is docs/design/plo_ui.md):

1. **HandClassTable:** virtualized tree table; rows from a user-chosen group-by chain (preflop: pair
   structure → high card → suit pattern → iso class, 16,432 leaves; postflop: made category → draw
   category → iso class → hand). Per row: action-mix band (StrategyGrid's band code), % of range, combos,
   frequency and EV per action, equity; sort on any column.
2. **CategoryGrid:** StrategyGrid generalized from 169 fixed cells to R×C engine-labelled cells (e.g.
   made × draw category), reusing bands, weight fill, hatching and heat modes.
3. **HandDetail:** rows of 4-6 cards, strategy bar, per-action EV, equity, and bucket id with the
   "≈ abstracted" badge for blueprints.
4. **Filters:** a PLO-syntax text box with a live count ("AA**:$ds → 864 hands") and chips (AAxx, KKxx,
   ds, ss, rundowns, broadways, wraps, nut flush draw, sets, top two pair); both feed `FilterSet` through
   a new `hand_expr` field plus engine-defined feature flags.
5. **Range editor:** expressions with weights, a class tree with weight sliders, named top-X% rankings,
   blueprint-derived ranges as per-class weights; four-colour deck by default for PLO.
6. **Variant selector** in spot setup; pot-limit size diagnostics.

**Performance (measured, one thread, loaded; PLO4 after K72 rainbow, 211,876 hands, 4 actions):**
per-board feature bits 2.4 ms; one filter pass 0.054 ms; aggregate into 16,429 iso groups 0.24 ms; full
sort by EV 11.2 ms; top-200 partial sort 0.12 ms; made-hand category for all hands with a naive allocating
evaluator 141 ms. **Aggregation, filtering and sorting fit a 16 ms frame**; hand classification is cached
per board on the query thread (60 combinations per hand on the river vs 6 on the flop); draw features are
combinatorial on rank sets, not enumerated over next cards (45 unseen turn cards × 24 = 1,080 evaluations
per hand, about 2.3e8 per board).

**Payloads.** A dense per-hand NodeView is, for PLO4 at 270,725 slots, 4 actions, 2 seats: present
0.54 MB + reach 2.17 MB + strategy 4.33 MB + ev / equity / eqr 6.50 MB + action_ev 4.33 MB = **17.9 MB**;
PLO5 172 MB; PLO6 20.4M × 66 B ≈ 1.34 GB. Hence **engine-side grouped and paged queries** (`query_hands`,
§7.3); hover reads cached group rows. **Slint gate** (like S0): a `slint::Model` with 211,876 rows in a
StandardTableView / ListView scrolled at 60 fps with lazy `row_data` (believed lazy, unverified at this
size); the design does not depend on it (grouped rows ≤ 16k by default, hands paged on drill-down).

### 7.2 Formats

**gs.spot/2** (gs.spot/1 when this was written; MC0b made gs.spot/2): §2.4, plus ranges as strings parsed by a variant-selected parser (PLO grammar or Pio), and
optional per-seat `range_weights`:

| Encoding | Use | PLO4 | PLO5 |
|---|---|---|---|
| `iso_f32_b64` | preflop-derived ranges (suit-symmetric) | 16,432 × 4 B = 65,728 B (87,640 base64 chars) | 134,459 × 4 B = 538 KB |
| `hands_u16_zstd_b64` | ranges below a postflop node | full f32 would be 270,725 × 4 B = 1.08 MB; u16 + zstd smaller (ratio unmeasured) | full f32 10.4 MB |

**gs.sol:** two changes, both folded into preflop_scope's gs.sol/2 (no third format); NLHE HU keeps writing
v1 byte for byte.
- The `hands` section stores u16 combo indices (gsol.cpp:142, `put_le<uint16_t>(… combo_index(x))`), so it
  cannot hold 270,725 hands: gs.sol/2 gets `layout.hand_space = {"variant": "plo4", "cards": 4, "order":
  "colex"}` and u32 hand indices.
- "Chunks hold whole records, ≤ 1 MiB raw" breaks: a PLO4 flop record with 4 actions is 3 × 2 B × 211,876
  = 1,271,256 B > 1,048,576 B; PLO5 with 3 actions 2 × 2 B × 1,906,884 = 7.6 MB. Rule: an oversize record
  forms its own chunk, capped at 64 MiB.

Exact strategy sizes, u16, (k − 1) values per present hand per decision instance, raw (zstd unmeasured;
validation scout's pot-limit counter, SRP 100bb, pot raises):

| Root | Tree | Raw strategy bytes |
|---|---|---:|
| River, 178,365 hands | bet 50/100, raise pot | 16 × 178,365 × 2 = 5.7 MB |
| Turn | 1 size, cap 1 | 8 × 194,580 × 2 + 32 × 48 × 178,365 × 2 = 3.1 MB + 548 MB = 0.55 GB |
| Turn | 2 sizes, cap 1 / cap 2 | 1.65 / 1.79 GB |
| Flop, 20k hands per player | 1 size | 0.32 MB + 78 MB (turn) + 136 × 2,352 × 40,000 = 12.8 GB → 12.9 GB |
| Flop, full range | 1 size | 136 GB |

So **exact flop-root PLO saves default to "No rivers"** (78.7 MB in the 20k case, river re-solve on
demand), which makes E12 a prerequisite for flop-root "Solve exactly". River roots are trivial; turn roots
need the Standard save (0.5-1.8 GB raw). Blueprints: f32 per (node, bucket) as in gs.sol/2; PLO4 preflop
33 actions × 16,432 classes × 4 B ≈ 2.2 MB (HU).

**gs.abs/1:** header gains `variant` and `suit_merge` (both in the fingerprint); tables are the merged
index (2.64 GB raw for PLO4, zstd-chunked).

### 7.3 API (C1, all additive) and engines

- `Capabilities.variants` (list of strings); the GUI filters engines by the spot's variant and still
  enables features by capability, never by engine id.
- `HandSpace { variant, cards, count, order }` on Solution and NodeView; `kNumCombos` stays NLHE's.
- `query_hands(HandTableQuery { path, seat, group_by[], filter_expr, sort_key, offset, limit, fields })`
  → group rows (key, label, combos, reach, per-action frequency and EV, equity, bucket for blueprints);
  per-board feature and category caches live on the worker.
- NodeView for PLO: range-level fields; per-hand arrays only on explicit request (PLO4), never for PLO5/6.
- `poker.hpp`: `parse_range(variant, text)`, `count_hands(variant, expr)`.
- **E6 hand categories engine-defined** (a `CategoryDef` list: ids, names, groups), so the NLHE Range
  Explorer (v0.2) and PLO share one component. Decide in E6.
- **Engine ids. Decided, not done:** (UA1, 2026-12-09: the code still registers `nlhe_mccfr`; when to rename
  stays open as §9.1 #6) rename `nlhe_mccfr` → `mccfr` before MC0 freezes (`variants: [nlhe]`, growing
  to `[nlhe, plo4, plo5, plo6]`), following "one engine, one pipeline"; Engine B is a separate id
  `hu_postflop_omaha` from the K-templated core, because its capabilities and estimates differ (no GPU
  hybrid at first) and the NLHE `hu_postflop` goldens, `engines.json` and bench gates stay untouched.
  Update the tests asserting `engines().size()`.

### 7.4 CLI

- `isolver equity --variant plo4 AsAhKsKh 9c8d7c6d [--board …]` and `isolver range count --variant plo4
  "AA**:$ds"`: PV0's tools and the first user-visible PLO output.
- `isolver hands out.isol --path P --group-by pair,suits --filter EXPR --csv` (PLO counterpart of the
  planned `isolver chart`).
- `isolver eval --hu-subgames N --br stream` (T1).
- `isolver check/solve --engine`; `isolver pio import/export` returns `kUnsupported` for PLO.

## 8. Work packages, milestones, roadmap slot

### 8.1 Contract choices now (inside NLHE packages; about 0.25-0.5 cycles in total)

These cost almost nothing while the NLHE contracts are written, and a format version or id scheme later:

1. MC0: engine id `mccfr` + `Capabilities.variants`; gs.sol/2 `layout.hand_space`, u32 `hands`, oversize
   chunks; `game.variant` / `game.limit` reserved in the schema.
2. MC0 / MC3: the rules-tree cap vocabulary does not hard-code `allin` (illegal in pot-limit); the rule
   compiler's raise maximum is a function of `limit`.
3. MC2 / E14: the Waugh indexer takes cards-per-round as a parameter; PLO Burnside counts as extra tests.
4. MC1 / gs_poker: new interfaces are K-agnostic (`HandSpace`, an evaluator interface that admits the
   Omaha rule, u32 hand ids in new code).
5. E6: categories engine-defined (`CategoryDef`).
6. S2 (U4b) and later views: no new 1326 assumptions in new code.

### 8.2 Packages

Sizes in agent-cycles (one worktree, one contract, one adversarial review). **Resolved:** the scouts used
PL0-PL13 (validation), P0-P7 (abstraction; collides with PLAN's P1-P4 platform ids) and PL0/PL1 (game
definition); merged here under the PL prefix, with engine-internal sizes taken from the engines and
abstraction scouts.

| ID | Content | Size | Depends | Parallel |
|---|---|---:|---|---|
| PL0 | Contracts `docs/design/plo.md`: variant, limit, range grammar and encodings, pot-limit diagnostics, `hand_space`, `query_hands`, fixtures **Code done 2026-12-09** (docs/design/plo.md; branch `wf/pl01`, with PL1; its §8 lists five contract choices for the user) | 0.5 | MC0 | with PL1 |
| PL1 | Omaha core in gs_poker: `HandSpace`, colex u32, pair-table evaluator, naive + independent oracles, rule traps, K-generic Burnside / indexer counts, PV0 counts **Code done 2026-12-09** (docs/design/pl1.md; branch `wf/pl01`): PV0's count, evaluator and rule-trap parts. **Deferred** (pl1.md §10): PV0's exact hand-vs-hand equity against an external oracle and eq(a vs b) + eq(b vs a) = 1, and the range parser (goldens checked only as predicates), to PL2; `HandSpace` hand lists, masks and subset ids to PL4; the quiet-box throughput rerun, before PL4k's gate | 1.0 | MC1, MC2 | lane |
| PL1m | Flush-dead merged indexer: ranking function for the merged class space (Waugh-style, merge as pre-canonicalization), lookup microbenchmark (the §9.2 risk), merged-count goldens and round-trip tests **Done 2026-12-10, merged** (docs/design/pl1m.md, 2026-12-10): `MergedIndexer` / `MergedBoard` in gs_poker; PLO4 150,111,949 / 338,747,110 / 831,758,499 equal by ranker, Burnside and exhaustive brute force with every id round-tripped; PLO4 lookup 40-43 ns per hand, 4-6 ms per board on a loaded box (§9.2's browser side retired); one HU ES traversal's six lookups with cold boards 0.95 µs on the loaded box (gate 0.75 µs, fails there; 0.46 µs on the Mac), so the ES side is quantified, not retired (quiet-box rerun open); exact PLO5 river 3.75e9 (plan ≈ 2.94e9) | 0.75 | PL1 | alongside PLO-B |
| PL2 | PLO range grammar (after checking PPT), taxonomy, per-board feature bits and categories, exact hand-vs-hand equity, MC equity, CLI `equity` / `range count`. Takes over from PL1 (pl1.md §10): the parser must reproduce plo.md §4.2's goldens (PL1 checked them as predicates), and PV0's hand-vs-hand equity against an external oracle with eq(a vs b) + eq(b vs a) = 1 **Code done 2026-12-09** (docs/design/pl2.md; branch `wf/pl2`): syntax checked against a published page of the family (weights as percentages, top-% as `15%plo4_eq_v1`; plo.md §4 updated), goldens and macro counts through the parser, `plo4_eq_v1` ranking, taxonomy and `plo/1` categories, exact and Monte Carlo equity, API and CLI; PV0 equity equal to the independent oracle in CI and to PHEvaluator in a one-off run (pl2.md §5.3). **Deferred** (pl2.md §10): the long PV0 sweeps and a quiet-box throughput run; PLO5 / PLO6 rankings to PL13 | 1.0 | PL1 | |
| PL3 | Pot-limit in `TreeConfig` / `ActionTree` (§2.3), property test, goldens, PLHE ≡ NL (PV1), bench gate **Code done 2026-12-09** (docs/design/pl3.md; branch `wf/pl3`): also the spot layer (`game.limit`, `cap_mode: "max"`, `pot` / `max`, the §5.3 diagnostics) and the three-seat builder; preflop rules trees refuse `pl` until PL3r. **Deferred** (pl3.md §6, §7): the independent tree counter, PV1's K = 2 engine comparison (PL4) and the bench gate's timing (no quiet box with the measure lock; pl3.md §9 has the commands) | 0.5 | E4b; after E8 | lane |
| PL3r | Pot-limit rule compiler (MC3 extension): raise maximum, cap vocabulary, `max_postflop_players`, PLO preflop goldens (§2.6) **Done 2026-12-10, merged** (docs/design/pl3r.md): the rule layer compiles pot-limit and Omaha trees (`allow` `"max"`, the cap offers the maximum, sizes above it clamp with a warning), 9 pot-limit goldens incl. the hand-counted HU pot tree (12 / 33 / 9) and the 35 / 110 / 120 / 335 / all-in ladder, compiler = interpreter and no-limit output byte-identical; the preflop engines refuse pot-limit until PL8; review fixes (pl3r.md §9.6: a test use-after-free found under ASan, the sanitizer fast subset, interpreter variant checks, the GUI's `max` label) | 0.5 | MC3, PL3 | |
| PL4 | Engine B K-generic: `HandSpace` in the solver (with the hand lists, masks and subset ids PL1 deferred, pl1.md §10), Omaha showdown / fold kernels (f64 bins, u8 rank groups, counting sort), hand-tiled river workspace, u32 indices, `hu_postflop_omaha`; NLHE bit-identical **First slice done 2026-12-10, merged** (2026-12-10, docs/design/pl4.md): `HandSet` / `SubsetIndex` / u8 rank groups, K = 2..6 fold and showdown kernels (f64 bins, counting sort) equal to an O(n²) brute force, `OmahaSolver` (river / turn / flop roots, raked or not, thread-count deterministic) equal to an independent brute-force best response (river, turn and flop roots) and to RefSolver at K = 2 (PV1: river, turn and flop, raked and unraked); review fixes in pl4.md §7.4; full PLO4 river 0.03% pot in 200 iterations; hold'em objects byte-identical, S3 bits equal. **Remainder** (pl4.md §9): the `hu_postflop_omaha` API engine, the hand-tiled river workspace, isomorphism, locking / PCS. **Second slice (PL4b) done, merged 2026-12-11** (6c1bd9cb) (pl4.md §11): `hu_postflop_omaha` through the API and `isolver solve --no-save` with a memory check before building, river roots parallel bitwise the one-thread walk (full PLO4 river 5.9× at 16 threads); review fixes done (pl4.md §11.11: hold'em-only entry points refuse PLO, `isolver check` fails on a dead PLO range, thread raises keep to the memory check); remaining: suit isomorphism, locking / PCS (pl4.md §11.9), the quiet-box S3 timing rerun before merge | 2.0 | PL1, PL3, MC6 | |
| PL4v | PV2-PV4: clairvoyance fixtures, LP tool, full-range river, turn roots, suit symmetry **Done, merged 2026-12-11** (7853eb31) (2026-12-11, docs/design/pl4v.md): closed-form clairvoyance (PLO4 / PLO5) to 1e-7 pot, a dense sequence-form LP (≤ 50 hands, no new dependency) equal to the closed form and inside DCFR's bracket, f64 reference within 2.4e-7 pot per hand at full range; full PLO4 river ≤ 0.3% pot by 75 iterations (0.014% at 300), PL1 turn root 0.18% at 100 with estimate = build and 16 / 7-thread bits equal; suit symmetry bitwise; no engine bug; review fixes (pl4v.md §7.5: LP spots with hands held by both players, Linux peak-RSS unit, `--self-sym` board check) | 0.75 | PL4 | with PL5 |
| PL4k | CPU terminal-kernel optimization toward fold 2 ns / showdown 5 ns (multi-terminal lanes, tiling, u8 rank groups), bench gate on full-range river and turn roots **Done, merged 2026-12-11** (6ba0c181) (2026-12-11, docs/design/pl4k.md): exact (bitwise) batched kernel `k_terminals` with 1-4 f64 lanes, cached per-board showdown order, u16 ids, tree-wide lanes in the river pass and per-river-subtree passes for turn / flop roots; loaded box: full PLO4 river 1 thread 160.5 → 70.8-110.8 ms/it, 4-lane fold 3.2-4.7 / showdown 7.1-14.3 ns (2 / 5 ns needs inexact arithmetic), 50k turn 1 thread 1.85×; review fixes done (all-in runouts batched, plan tables linear and counted, lanes per thread count: full river 16 threads 275 MB vs main 253; pl4k.md §7.4); quiet-box gate rerun and the PL4g merge resolution (pl4k.md §2.6) pending | 0.5 | PL4 | with PL4v |
| PL5 | gs.sol/2 PLO exact save/open (river and turn roots need only E7a), No-rivers default for flop roots **Done, merged 2026-12-11** (e0843840) (2026-12-11, docs/design/pl5.md): `hu_postflop_omaha` files (`layout.hand_space`, u32 hands, oversize chunks) saved Standard or No rivers and opened browse-only, No rivers rivers re-solved on demand (bitwise a direct subgame solve, thread-count independent), CLI default No rivers for flop roots, no Full saves; full PLO4 river 3.0 MiB, full PLO4 turn (pot bets, 10 its) 17.5 MiB Standard / 3.1 MiB No rivers, opens in 0.08 / 0.6 s, first river re-solve ≈ 1.1 s (0.7 s at 16 threads after the review fix pass: re-solves outside the cache lock, ≈ 8 MB per cached full-range subgame, PLO line_freq) | 0.75 | PL4, E7a; E12 (after E7b) for flop-root saves only | |
| PL6 | `query_hands` aggregation, per-board caches, app-core HandTableModel, FilterSet `hand_expr` **Done, merged 2026-12-11** (91fc017a) (2026-12-11, docs/design/pl6.md): `query_hands` over a narrow per-node view (nine group keys, `within` chains, the PLO filter grammar, sort / paging) equal to a brute force and to the range-level fields of an `OmahaSolver` river root; byte-bounded per-board caches; toolkit-free HandTableModel; FilterSet `hand_expr`; PLO4 flop node, 211,876 hands: every warm query <= 5.4 ms (gate 16 ms; one run at load 4; 12.8 ms at load 8); review fixes done (model refresh / expand-all, value filters, deep links). **Remainder** (pl6.md §9): `Solution::query_hands` wiring after PL4b merges, node values below the root. **Wiring slice (PL6w) done, merged 2026-12-11** (81ba1e72) (2026-12-11, pl6.md §10): `Solution::query_hands` through `OmahaBackend` (live jobs, opened Standard / No rivers files) with EV and action EV at every node of a live solve (`OmahaSolver::node_values`, equal to a brute force within 3.3e-7 pot) and equity at river / turn nodes, river-node values on opened files, C7 fixtures `query_hands_plo4_*`; full-range PLO4 river: warm queries <= 3.6 ms at load 2-5 (gate 16 ms warm; up to 21 ms on opened files in one run at load 11-12), a node's first query 146 ms; review fixes done (opened-file values at all-in river showdowns, equity without the transient solver, `values_iteration` >= 1 with EVs). Left: PLO preflop rows, flop equity, opened-file turn / flop values (pl6.md §10.9) | 1.0 | PL0, PL2 | lane |
| PL7 | GUI: HandClassTable, CategoryGrid, HandDetail, range editor, pot-limit tree tab, variant selector, 211,876-row Slint gate. **Designed 2026-12-09, design accepted and implementation deferred by the user the same day** (docs/design/plo_ui.md): split into PL7a entry and setup 0.35, PL7b hand views 0.65, PL7c filters / explorer / graph 0.35, PL7d range editor 0.35 (1.7 in total), plus 0.35 of API additions in PL6 ("PL6x") and a later PL7e (Key cards, Runouts group focus, Compare Nodes) | 1.5 | PL6, S2 (MC7 for seat lists) | |
| PL8 | MCCFR variant plumbing: K-card deals, Omaha showdown, 16,432-class preflop, PLO deal-and-bucket microbenchmark **Core slice done and merged to main** (2026-12-11, docs/design/pl8.md): `VariantGame` (PLO4/5/6 deals, Omaha showdown with side pots and rake, 16,432 / 134,459 / 962,988 classes brute-force verified, pot-limit trees and blueprints with a merged-index placeholder behind a `CardBucketing` seam for PL9), K = 2 equal to the NLHE game bit for bit, HU PLO4 deal + 2 ranks + 6 buckets 967 ns (plan 1.5 µs, provisional); the API still refuses Omaha / pot-limit preflop until the backend port (pl8.md §9.5); review fixes (pl8.md §9.6: the spot layer refuses the Omaha ranges the game refuses, pinned PLO goldens, `check_preflop` pinned to main). **Second slice (PL8b) done, merged 2026-12-11** (10652932) (2026-12-11, pl8.md §10): PL9 tables behind `CardBucketing` (dense ids, 0 mismatches, reduced-table blueprint smoke) and the backend port: `nlhe_mccfr` solves Omaha (PLO4 and PLO5 in the suite; PLO6 untested) and pot-limit preflop spots through the API (Omaha on a new variant backend with range-level class views, root EVs and gs.sol/2 `plo4_preflop` rows with `layout.classes` 16,432; pot-limit hold'em on the hold'em backend with every feature), `check_preflop` lifted after the all-in audit; hold'em unchanged; review fixes (pl8.md §10.10: the estimate and memory count a gs.abs/1 Omaha table, the hold'em game refuses Omaha trees, PLO5 / weighted-range / pot-limit pushfold tests, in-place reach walks) | 1.0 | MC4, MC6, MC10, PL1, PL3r | |
| PL9 | PLO features, hierarchical clustering, merged-index tables in `gs.abs/1` (MC9 extension); ≤ 200 ms per board for all-hand bucket lookup **Done and merged to main** (2026-12-11, docs/design/pl9.md): `OmahaAbstraction` (merged id space, numbering version 1) with exact-integer features checked against brute force, per-cell k-means, all-hand lookup 2.4-4.0 ms per board on a full-size PLO4 table, hold'em goldens unchanged; review fixes (table-vs-features check in builds, tests and `plo-verify`; PLO5 refused without reduced coverage; dense bucket ids for PL8; header-only `plo-info`; pl9.md §8.5) also on the branch; the full-size PLO4 build (over 30 min on the shared box) is a documented follow-up | 1.5 | MC9, PL1m | with PL8 |
| PL10 | Streaming exact BR (cross-checked against Engine B, PV6); T0 on river / turn roots (with MC11b); PV5-PV7 harness on MC11's projection and T1 harness; Q1-Q5 | 1.25 | PL4, PL8, PL9, MC11, MC11b | |
| PL11 | HU PLO blueprint run and report (ladders, T1 panel) | 0.5 | PL10 | |
| *PL12* | *Option, PLO-D: 6-max PLO with 3-way postflop (texture-merged flop buckets, 3-way menus, V8-style report)* | *1.0* | *MC14, PL11, M4* | |
| *PL13* | *Option, PLO-E: PLO5 / PLO6 (evaluators, sizes, paged views; PLO5 features on MC9g; PLO6 preflop buckets)* | *0.75+* | *PL11, MC9g* | |
| PL4g | CUDA Omaha terminal kernel (fixed-point; subset table in shared memory, §4.2.5), prototype then hybrid integration; serves both exact PLO (Engine B) and full-width abstracted PLO (PL14). Planned (user, 2026-12-09), no longer an option **Done, merged 2026-12-11** (56565347) (2026-12-11, docs/design/pl4g.md): i64 fixed-point CUDA kernel (small subsets in shared memory, 3-card bins per block in global memory) bitwise equal to its host model and 99.99-100% bitwise to the CPU kernels on full-range PLO4 river / turn solves (all within the bound), exploitability equal; CUDA hybrid for river and turn roots 3.5× (river) / 4.1× (turn) at full range vs 16 CPU threads on a loaded box (2.2× / 3.2× at load 4-6 after the review fixes), loses below a few thousand hands per side; review fixes: exact host-memory estimate with a backend, E3 at 16 threads, -0.0 quantization; remaining: flop roots, API option, copy overlap, batched turn-street folds, quiet-box rerun of the merged tree (pl4g.md §6.4; PL4k merged with it) | 0.75 | PL4 | right after PL4 |
| PL14 | Full width over buckets for the HU PLO blueprint on the GPU (MC11b/MC11c's design: one sampled board at a time, all hands, strategies tied by bucket; flop sampling when memory forces it), on PL4g's kernel; A/B vs ES on turn-root T1. Planned (user, 2026-12-09), no longer an option; ES over buckets stays the fallback | 1.25 | PL4g, PL10, MC11c | after MC11c |
| *PL15* | *Option: hand-history parser in `tools/` measuring the multiway flop rate and size menus (input to the PLO-D decision)* | *0.25* | *– (needs user's HH exports)* | *any time* |

Core total: PL0 0.5 + PL1 1.0 + PL1m 0.75 + PL2 1.0 + PL3 0.5 + PL3r 0.5 + PL4 2.0 + PL4v 0.75 + PL4k
0.5 + PL5 0.75 + PL6 1.0 + PL7 1.5 + PL8 1.0 + PL9 1.5 + PL10 1.25 + PL11 0.5 = **15.0 cycles**
(review: the merged ranker is new algorithmic work and moved out of PL1 into PL1m, 0.75; CPU kernel
optimization moved out of PL4 into PL4k, 0.5, because Engine B's times rest on it). PLO-D also needs
MC14 (2-2.5, shared with NLHE's option).

### 8.3 Milestones

| Milestone | Packages | Gate | User sees | Cycles |
|---|---|---|---|---|
| PLO-A rules and tools | PL0, PL1, PL2, PL3 | PV0, PV1 | CLI equity, range counting | ≈ 2.0 critical path (PL1 → PL2; PL0 and PL3 alongside) |
| PLO-B exact HU subgames, browsable | PL4, PL4v, PL4k, PL5, PL6, PL7 (PL1m alongside, for PLO-C) | PV2-PV4 | "Solve exactly" for PLO4 rivers, turns, 4BP / narrow 3BP flops; PLO views | +≈ 2.75 (PL4 → PL4v ∥ PL4k ∥ PL5; PL6 → PL7 alongside) |
| PLO-C HU PLO blueprint | PL3r, PL8, PL9, PL10, PL11 | PV5-PV7 | HU PLO preflop charts + abstracted postflop with ≈ badge | +≈ 3.25 critical path (PL9 → PL10 → PL11; PL8, PL3r alongside; PL1m done during PLO-B, else +0.75) |
| PLO-D 6-max PLO | PL12 (+ MC14) | V8-style report, LBR | 6-max PLO blueprint | after M4, MC14 and the PL15 evidence |
| PLO-E PLO5 / PLO6 | PL13 | PV0-PV7 repeated | PLO5 | after PLO-C |

### 8.4 Where it slots in

The NLHE roadmap stays first: S2/S3 GUI waves, v0.2 Pio parity, E14, NLHE preflop MCCFR M0-M5.

1. **Now:** the §8.1 contract choices, inside the packages that write those contracts anyway.
2. **PLO-A:** earliest after M0 merges (it needs gs_poker), as a low-priority lane only when a lane would
   otherwise be idle; PL3 after v0.2's E8 (tree-builder conflicts).
3. **PLO-B and PLO-C:** earliest after M3 (HU NLHE blueprint validated), because they reuse MC6 (registry,
   gs.sol/2), MC9-MC11 and the validated T0/T1 machinery; PL5 also needs E12 (v0.3). **Resolved:** the
   validation scout put PLO-B after M1 and E12; the engines, abstraction and game-definition scouts all put
   PLO engine work after M3. Adopted M3, so no PLO lane competes with NLHE engine work before the HU
   blueprint is validated.
4. **PLO-D:** after M4 and the MC14 decision, with PL15's hand-history evidence.
5. **Default** if lanes are not idle: start after M5.

**Decided (user, 2026-12-06):** PLO starts after the NLHE preflop work (M0-M5); items 2-3 above no longer
apply (§9.1).

## 9. Risks and decisions for the user

### 9.1 Decisions needed

**Decided (user, 2026-12-06):**

- **Item 1:** heads-up postflop PLO comes before 6-max PLO (PLO-A → PLO-B → PLO-C before PLO-D).
- **SRP flops must be solvable, at least with abstraction.** Exact full-range SRP flop roots stay out of
  reach (105 GB at 20k hands per side, 1.1 TB full; §4.2), so a user-facing single-spot SRP flop solve
  runs on engine A: ES-MCCFR over card buckets for that one flop line (§4.1.2-4.1.3: tens of MB of
  regrets; about 10-45 min at B = 5k before the ×3-10 caution, 1-3 h at 20k). Board-local buckets for
  the given flop can be finer than the blueprint's 64 per flop, because only one flop is solved. This
  is a deliverable of PLO-C (or earlier, if the plan allows), scoped in the full plan: bucket counts
  per street, time-to-quality on the Mac, and the T1 streaming best response as its quality measure.
- **PCS vs ES:** A/B tested (option PL14 with preflop_scope's MC15) on HU postflop spots with exact
  references, before choosing the HU postflop trainer.
- **PLO comes after the NLHE preflop work (item 13; user, 2026-12-06).** PLO-A, PLO-B and PLO-C start
  after the NLHE preflop plan (preflop_scope.md M0-M5), not as idle lanes after M0 or M3 (§8.4 items 2-3
  are superseded). Reason: PLO's engine A is the preflop plan's MCCFR core with a `GameVariant`, and
  PLO-C's abstraction and validation extend MC9-MC11, so PLO builds on a finished, validated base. The
  §8.1 contract choices still apply now, inside the NLHE packages that write those contracts (E6
  engine-defined categories, E14's indexer with cards per round as a parameter, K-agnostic interfaces,
  no new 1,326 assumptions).
- **Everything else in this list is deferred.** It is reconsidered with the full plan in mind.

1. **Stage order and v1 content:** PLO-A → PLO-B → PLO-C (HU PLO) first, 6-max PLO (PLO-D) later? Or is
   6-max PLO the first goal?
2. **3-way postflop as core for 6-max PLO** (MC14 becomes a prerequisite for PLO-D, not an option), given
   that pot-limit turns the NLHE fold-or-jam cap into "third entrant may only fold"?
3. **Format priorities:** online 6-max 100bb, 200bb deep, HU PLO, or live (limps, bomb pots)? Is PLO5 near
   term? Hi-lo out?
4. **Flush-dead suit merge** as the default PLO index (2.64 GB vs 44 GB, near-lossless, measured by Q5),
   lossless for measurement only?
5. **Pot-limit all-in rule meaning:** conservative (recommended; never adds sizes) or max?
6. **Schema:** `plo4/5/6` variants + separate `game.limit`; rename `nlhe_mccfr` → `mccfr`; gs.sol/2
   `hand_space` + u32 hands + oversize chunks, all decided in MC0?
7. **Range language:** a PPT / Odds Oracle-compatible subset as the canonical PLO grammar? Import of
   MonkerSolver range files (sample files needed)? Which top-% ranking(s)?
8. **Exact re-solve limits in the GUI:** multi-minute turn re-solves (2-17 min) and 6-35 min 3BP flop
   re-solves acceptable, or stop at turn roots? Suggest opt-in 16-bit storage when a flop spot does not
   fit?
9. **Blueprint target:** ≤ 10% pot (stretch 5%) on full-range flop roots for the first HU PLO release?
10. **Compute and hardware:** multi-day 6-max PLO runs on the Mac acceptable? May PLO5 features, long runs
    and the CUDA kernel prototype (PL4g) use the Linux box (RTX 5070, 16 threads)? How much RAM does the
    box have (CPU exact 3BP flops need 40-65 GB)?
11. **External data:** PLO hand histories (PT4 / HM exports) for the multiway rate (PL15)? Access to
    MonkerSolver, GTO Wizard PLO, PLO Mastermind or PLO Genius outputs for PV8?
12. **Rake presets:** which sites / stakes, and any PLO-specific caps?
13. **Slot:** contract choices now; PLO-A after M0 only on idle lanes; PLO-B/C after M3; default after
    M5?

### 9.2 Risks

- **Evaluator correctness** under must-use-exactly-2 is the likeliest silent bug: exhaustive-per-board
  oracle and rule traps before any solver number (PV0).
- **Abstraction quality:** about 180× more hands per node than NLHE; uniform-equity features separate PLO
  hands poorly; ladders may be non-monotone (pathologies) and may show little gain if nut / blocker
  features are too coarse. Targets are provisional.
- **Merge loss and the merged ranker:** card removal through dead-suit cards is lost (to be measured); the
  merged class ranker is new and its per-lookup cost is unmeasured. If it is slow, ES traversals and
  the ≤ 200 ms per-board browser requirement suffer.
- **Sampling time:** 97× fewer visits per preflop infoset, board-local flop buckets spread flop visits;
  HU estimates (hours to a day) and 6-max (1-4 days) are ±3× and may be at the upper end; Hogwild may scale
  6× not 9.5×.
- **Terminal kernels dominate Engine B** (82-96% of time); if the 2 / 5 ns target is missed, every exact
  time is 2-3× worse. GPU gain unproven, doubtful on Metal; f32 atomics break determinism.
- **Multiway:** PLO-D depends on MC14; 3-way spots have no exact reference and no equilibrium guarantee;
  6-max folders remove 16-20 dead cards, so HU projections drift further than in NLHE. Usefulness of a
  HU-only product is lower than in NLHE (multiway rate unmeasured).
- **Pot-limit option semantics** (add / force all-in, cap mode) are our own definitions with no external
  tree reference; correctness rests on property tests, goldens and PLHE ≡ NL.
- **Contract drift:** if MC0 freezes gs.sol/2, the rules vocabulary and engine ids as NLHE-only, PLO later
  needs gs.sol/3 or a new id scheme.
- **Scale of per-hand data:** NodeView 17.9 MB (PLO4) / 172 MB (PLO5); exact turn saves 0.5-1.8 GB; every
  per-hand path must be paged or aggregated from day one, or PLO5 forces a rewrite. Slint behaviour with
  200k-row models is unverified.
- **Estimates and evidence:** tree counts move with menus and stack depth (PLO-C at 200bb is 11,070
  decision nodes vs 720 for PLO-A at 100bb); iterations to 0.3% pot for exact PLO are assumed (200);
  benchmarks ran on a loaded Mac (up to 2× variance); commercial facts come from marketing pages, reviews
  and secondhand quotes; PPT macro names are from memory.

## Appendix A. References

- Abou Risk, N. & Szafron, D. 2010. Using Counterfactual Regret Minimization to Create Competitive
  Multiplayer Poker Agents. AAMAS.
- Brown, N., Bakhtin, A., Lerer, A. & Gong, Q. 2020. Combining Deep Reinforcement Learning and Search for
  Imperfect-Information Games (ReBeL). NeurIPS.
- Brown, N., Lerer, A., Gross, S. & Sandholm, T. 2019. Deep Counterfactual Regret Minimization. ICML.
- Brown, N. & Sandholm, T. 2017. Safe and Nested Subgame Solving for Imperfect-Information Games. NIPS.
- Brown, N. & Sandholm, T. 2019. Superhuman AI for multiplayer poker. Science.
- Brown, N., Sandholm, T. & Amos, B. 2018. Depth-Limited Solving for Imperfect-Information Games. NeurIPS.
- Chen, B. & Ankenman, J. 2006. The Mathematics of Poker. ConJelCo.
- Ganzfried, S. & Sandholm, T. 2014. Potential-Aware Imperfect-Recall Abstraction with Earth Mover's
  Distance in Imperfect-Information Games. AAAI.
- Gilpin, A. & Sandholm, T. 2007. Lossless Abstraction of Imperfect Information Games. Journal of the ACM
  54(5).
- Johanson, M., Bard, N., Burch, N. & Bowling, M. 2012. Finding Optimal Abstract Strategies in
  Extensive-Form Games. AAAI.
- Johanson, M., Bard, N., Lanctot, M., Gibson, R. & Bowling, M. 2012. Efficient Nash Equilibrium
  Approximation through Monte Carlo Counterfactual Regret Minimization. AAMAS.
- Johanson, M., Burch, N., Valenzano, R. & Bowling, M. 2013. Evaluating State-Space Abstractions in
  Extensive-Form Games. AAMAS.
- Johanson, M., Waugh, K., Bowling, M. & Zinkevich, M. 2011. Accelerating Best Response Calculation in
  Large Extensive Games. IJCAI. (With Johanson et al. 2012, the source of the O(n) sorted-sweep terminal
  evaluation with card removal; which paper introduced it was not rechecked.)
- Knuth, D. E. 2011. The Art of Computer Programming, Vol. 4A: Combinatorial Algorithms, Part 1, §7.2.1.3.
  Addison-Wesley.
- Koller, D., Megiddo, N. & von Stengel, B. 1996. Efficient Computation of Equilibria for Extensive
  Two-Person Games. Games and Economic Behavior 14(2).
- Lanctot, M., Gibson, R., Burch, N., Zinkevich, M. & Bowling, M. 2012. No-Regret Learning in
  Extensive-Form Games with Imperfect Recall. ICML.
- Lanctot, M., Waugh, K., Zinkevich, M. & Bowling, M. 2009. Monte Carlo Sampling for Regret Minimization
  in Extensive Games. NIPS.
- Lisý, V. & Bowling, M. 2017. Equilibrium Approximation Quality of Current No-Limit Poker Bots. AAAI-17
  Workshop on Computer Poker and Imperfect Information Games.
- Moravčík, M., Schmid, M., Burch, N., Lisý, V., Morrill, D., Bard, N., Davis, T., Waugh, K., Johanson, M.
  & Bowling, M. 2017. DeepStack: Expert-Level Artificial Intelligence in Heads-Up No-Limit Poker. Science.
- Provost, M.-A., Ilenic, N., Solinas, C. & Beardsell, P. 2026. GTO Wizard Benchmark. arXiv:2603.23660
  (title, authors and date checked on arXiv in review; a public HUNL agent benchmark, nothing on PLO).
- Schmid, M., Burch, N., Lanctot, M., Moravčík, M., Kadlec, R. & Bowling, M. 2019. Variance Reduction in
  Monte Carlo Counterfactual Regret Minimization (VR-MCCFR) for Extensive Form Games using Baselines.
  AAAI.
- Steinberger, E. 2019. Single Deep Counterfactual Regret Minimization. arXiv:1901.07621.
- Waugh, K. 2013. A Fast and Optimal Hand Isomorphism Algorithm. AAAI-13 Workshop on Computer Poker and
  Imperfect Information.
- Waugh, K., Schnizlein, D., Bowling, M. & Szafron, D. 2009. Abstraction Pathologies in Extensive Games.
  AAMAS.
- Waugh, K., Zinkevich, M., Johanson, M., Kan, M., Schnizlein, D. & Bowling, M. 2009. A Practical Use of
  Imperfect Recall. SARA.

Web sources (commercial landscape, §5.9; low evidential weight):
- MonkerWare compare page: https://monkerware.com/compare.html
- MonkerSolver review: https://pokersoftware.guide/monker-solver-review-equilibrium-solutions-for-multi-way-pots-and-omaha/
- PlodAlong MonkerSolver guide: https://plodalong.com/articles/getting-started-monkersolver.html
- poker-ai.org, Omaha HS2 and bucketing: https://poker-ai.org/phpbb/viewtopica2e2.html
- PLO Mastermind, the challenges of solving PLO: https://intercom.help/plo-mastermind/en/articles/9895110-the-challenges-of-solving-plo
- GTO Wizard PLO launch: https://www.pokerlistings.com/news/gto-wizard-launches-plo-solver
- GTO Wizard PLO update, July 2026: https://www.pokernews.com/news/2026/07/gto-wizard-launches-major-updates-to-its-plo-solver-52006.htm
- Vision launch, 2020: https://www.pokernews.com/news/2020/02/run-it-once-launches-vision-pot-limit-omaha-gto-trainer-36649.htm
- PLO Genius review: https://www.vip-grinders.com/?p=145633
- Deepsolver on Scaleway: https://www.scaleway.com/en/customer-testimonials/deepsolver/
- PokerRL-Omaha: https://github.com/diditforlulz273/PokerRL-Omaha
- b-inary postflop-solver issue #23: https://github.com/b-inary/postflop-solver/issues/23
