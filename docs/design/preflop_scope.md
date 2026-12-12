# Preflop and full-game MCCFR: scope and design (2 → 6 → 9-10 players)

Status: **scoping document, 2026-12-06; MC0 contracts written 2026-12-07** (docs/design/mccfr.md,
docs/design/spot_v2.md, the addenda listed in docs/design/mc0.md; the user's decisions of 2026-12-07 are in
§9.1, and §5.3, §7.3, §7.4 and §8 were updated for them; MC1, the core split, is done: mc1.md; MC2, the poker
core, MC3, the rule compiler, and MC4, the MCCFR core and the ES microbenchmark, are done: mc2.md, mc3.md,
mc4.md, and §3.8 holds MC4's measurements; notes for MC6 from their merge are collected in §8; MC2t, the
exact equity tables, is done: mc2t.md; MC5, the exact push/fold references, and with it M1a, is done:
mc5.md; MC15a, the PCS vs ES A/B of §9.1 item 13, is done: mc15a.md; MC15b, PCS on the GPU, the GPU A/B and
the many-flop sweep, is done: mc15b.md; MC6, the MCCFR preflop backend, is done: mc6.md, with M1's validation
in mc6.md §5). It merges
five scout reports (algorithm, game definition and terminal values, postflop abstraction, validation,
architecture), then one adversarial review (arithmetic redone, citations and codebase references checked, work packages re-sized). Where the
scouts disagreed, the choice and the reason are stated in place, marked **Resolved:**. Every size in it
depends on the bet menus of §2.2 and §5.3; change a menu and the numbers move.

Builds on PLAN.md §10 (suite, ES-MCCFR choice, preflop rule layer, database), gui.md §5 (suite
readiness, D26 reserved `rules` tree kind), gsol_format.md (C9), node_paths.md (C4), rake.md (E15),
jobcore.md (C8), m4.md §3 (bitwise thread-count independence).

Scratch experiments the numbers come from (not in the repo):
`/private/tmp/claude-501/s/590796259784/scratchpad/preflop/{algorithm,game-def,postflop-abstraction,validation,architecture}/`.
Measured numbers were taken on the M4 Pro with a loaded machine (load average 3-9); wall times are
indicative. Numbers marked *estimate* are first-principles and good to about ±3×.

## 0. Summary and recommendation

**Goal (user, 2026-12-06).** The engine must produce reasonably good 6-max solutions with abstracted
postflop, validated against known heads-up solutions first, with a design that scales to 6-max and full
ring (9-10 players).

**The path.**
1. **Exact references first (HU, 3-handed).** A full-width vector-form CFR over the 169 classes solves HU
   push/fold exactly (NashConv 3e-9 bb/deal in about 2 s) and 3-handed push/fold exactly in the
   portfolio's model. It is cross-checked against the user's portfolio solvers and becomes a permanent
   reference engine (`pushfold_exact`).
2. **One ES-MCCFR engine for 2 to 10 seats** (`nlhe_mccfr`): preflop exact over 169 classes under a rule
   layer (3+ voluntary players → only fold or all-in), a fresh full deal per traversal (exact card
   removal, dealt-board all-in terminals with side pots), linear weighting by epoch discounting,
   negative-regret pruning postflop, an average strategy on all streets (Pluribus-style average pass
   preflop, stochastically weighted averaging postflop), f32 regrets
   + f64 averages, Hogwild threads with a counter-based RNG plus a bitwise deterministic mode.
3. **Heads-up pots that reach the flop are played out in an abstracted postflop game inside the same
   solve**: lossless indexer (Waugh 2013), imperfect-recall buckets per street (default 1,000 per street,
   chosen by a measured ladder), and a postflop bet abstraction written in the HU engine's own `sizes`
   grammar and built by its own `ActionTree`.
4. **Every blueprint flop pot is a valid HU spot**, so the exact HU engine measures the blueprint's
   postflop exactly (`Solver::set_average_strategy` + `exploitability()`, which already exist). This holds
   unchanged at 6-max and full ring, because the rule layer keeps all postflop pots heads-up.
5. **Grow the player count** HU → 3 → 6 → 9/10 with the same metrics at every step.

**Why it scales.** Under the rule layer the preflop tree roughly doubles per seat but stays tiny
(10-max: 9,966 decision nodes, 1.68M infosets, 41 MB). The postflop is always heads-up: the number of
flop roots grows (7 / 49 / 112 / 139 for HU / 6 / 9 / 10 seats), the bucket tables do not (277 MB for all
player counts). A 6-max blueprint at 1,000 buckets per street is about 1.0 GB, 10-max about 2.8 GB
(§2.4). The constraints are sampling time, abstraction quality and multiplayer convergence, not memory.
What does not scale: exact preflop best responses stop at 3-way all-ins (no 169^k tables for k ≥ 4) and
folded players' card removal cannot be tabulated, so 6-max and full ring are measured by exact HU
subgames, sampled best responses, LBR and head-to-head play.

**v1 is:** NLHE cash, 2-10 seats, equal stacks (100bb default; unequal stacks legal), blinds + antes +
rake (no-flop-no-drop), preflop under the strict HU-postflop cap, abstracted HU postflop, ES-MCCFR on
the CPU, gs.sol/2 blueprint files, a preflop chart browser, and the exact-engine bridge ("Solve this
spot…").
**v1 is not:** multiway (3-way) postflop, straddles, ICM, depth-limited or safe re-solving, a GPU MCCFR
trainer, VR-MCCFR/ESCHER, 16-bit storage by default, Windows.

**Milestones** (§8): M0 contracts + core split + ES microbenchmark → M1a exact push/fold HU/3-way charts
→ M1 MCCFR push/fold 2-10 seats → M2 100bb preflop with equity-realization leaves (and the cheap 2-vs-3
cap ablation) → M3 HU blueprint with abstracted postflop, validated by the exact engine → M4 6-max
blueprint → M5 9/10-max.

**"Reasonably good", measurable** (provisional; recalibrate after the first bucket ladder; §6 has the
full list). Units: *gain_s* = seat s's best-response gain in mbb/hand; NashConv = Σ_s gain_s;
gpusolver's HU `exploitability()` = NashConv/2, shown in % of the starting pot.

| Where | Target |
|---|---|
| HU and 3-handed push/fold | full-width reference NashConv ≤ 1e-7 bb/deal; ES-MCCFR NashConv ≤ 0.1 mbb/deal (1e-4 bb) at about 1e8 iterations (CI gate V2: ≤ 0.5 mbb at 1e7) |
| 6/9/10-max push/fold | sampled gain_s ≤ 1 mbb/hand per seat (95% CI); chipEV chart ranges within ±1 pp per decision when conventions match |
| 6-max 100bb preflop (EQR leaves) | sampled gain_s ≤ 5 mbb/hand per seat under the leaf model |
| Blueprint HU postflop, flop-root subgames on frequent roots | first release ≤ 5% pot exact exploitability (fail > 10%), stretch ≤ 3%; and ≤ 1.5× the abstract-equilibrium reference T0 (§5.6) |
| Blueprint postflop → preflop effect (T3) | per-class flop-root EV bias ≤ 1% pot; ≥ 90% of preflop class decisions move ≤ 5 pp when exact values replace blueprint values |
| Full game | LBR and AIVAT head-to-head reported, not gated (no Nash guarantee for 3+ players) |

For scale: the exact engine reaches 0.3% pot on S3 in 7-12 s (PLAN §0, Mac, cpu and hybrid); the
blueprint targets are an order of magnitude looser because of card abstraction.

## 1. Goals, non-goals, user decisions

### 1.1 Goals

- G1. Reasonably good 6-max NLHE cash solutions (§0 targets) with an abstracted, played-out postflop.
- G2. A design that scales to 9-10 players without new machinery: sizes, memory and time given for HU,
  6-max and full ring everywhere.
- G3. Validation from exact heads-up answers upward, with acceptance criteria per stage (§6).
- G4. Fit into gpusolver as a second engine behind gs::api: same JobCore, file container, node paths,
  CLI and GUI, without disturbing the HU engine's code or numbers.

### 1.2 Non-goals for v1

Multiway postflop (an option, §2.5), ICM and straddles (interfaces kept ready), real-time agent play,
safe/nested re-solving, a GPU MCCFR trainer, Windows.

### 1.3 User decisions this builds on (2026-12-05/06)

| Decision | Consequence here |
|---|---|
| Preflop/MCCFR is the next engine after the GUI waves; this is scoping | No code; one design doc |
| ES-MCCFR is the baseline; Pluribus-style linear/discounted weighting and negative-regret pruning; PCS where it fits the GPU; VR-MCCFR/ESCHER later | §3; PCS is deferred to an option (§3.9, MC15): it fits only the HU postflop on the GPU, and v1 trains on the CPU. **Deviation to confirm** (§9.1 item 13). A/B measured in MC15a (mc15a.md): on exact HU postflop the vector engine (full width, then PCS) beats ES by two to three orders of magnitude (S2: 300× / 1,200× to 0.5% / 0.1% pot); ES stays for preflop and multiway |
| Preflop cap: once 3+ players are in the pot preflop, only all-in or fold | §2.1 pins the semantics; only HU pots go postflop |
| Lossless suit isomorphism first (Waugh indexer); 169 classes preflop; postflop via EQR, then bucketed blueprint, then depth-limited | §4.3, §5 |
| Exact HU engine is the reference; portfolio push/fold and lookups; HRC/ICMIZER cross-checks | §6 |
| Full precision by default | f32 regrets + f64 averages; f32 stored strategies (§3.6) |
| Windows deprioritized; PolyForm Noncommercial | No new dependency; portfolio code is MIT (compatible, keep the notice) |
| 2026-12-07: §9.1 items 2, 3, 5, 7, 8, 10 (in part) and 12 decided | True card removal; first 6-max game 100bb 0.5/1, no ante, open 2.5bb, SB limps, rake-free; long runs on the Linux box; Hogwild + deterministic mode; **gs.spot/2, gs.spot/1 deleted** (MC0b); M1a first |

## 2. Game scope

### 2.1 Rule layer semantics (pinned before any code)

"Players in the pot" is ambiguous as the reserved schema writes it (`players_in_pot_gte`): if posted
blinds counted, every open would make a 3-way pot and the cap would turn the game into push/fold. Both
the game-definition and architecture scouts propose the same definition; adopted:

- **in_pot** = seats that have not folded and have entered **voluntarily** (limp, call, raise, or the BB
  checking its option). Posted blinds and antes alone do not count, except that a seat all-in from posting
  them counts (it is live to the showdown; MC0 review).
- **in_pot_after** = in_pot + 1 if the actor is not yet in. **Cap rule**, built in and evaluated first: if
  in_pot_after > `max_postflop_players` (default 2), the actor may only fold or go all-in. This is
  stricter than a literal "once 3+ are in" reading (which would let a third player call and reach a
  3-way flop) and is the reading that matches the user's "only HU pots go postflop". Since MC20a the
  setting `tree.capped_raises: "rules"` also gives a capped actor its matching rule's raise sizes (cold
  4-bets, squeezes); calls stay capped (spot_v2.md §5.3 rule 1, docs/design/mc20a.md). Absent = `"allin"`,
  the rule as written here.
- **Effective all-in** = min(own stack, largest stack among other live players). If it is no more than the
  amount to call, the all-in *is* the call (one action).
- A non-all-in call is legal under the cap only if no other live player with chips behind has already
  matched the bet (otherwise two deep stacks calling a short jam would reach a multiway flop through a side
  pot): the first deep stack may call, a later one may only fold or go all-in (§9.1 #15). The MC0
  review added the other passive cases (spot_v2.md §5.3 rules 4-7): with open limps (a setting, off by
  default) a limp counts the big blind, which can always check, so a second limp is not offered; a capped
  all-in call needs at most one other seat that has matched the bet with chips behind. A short big blind
  still makes the others call the full big blind.
- **No open limping (user decision 2026-12-07, §9.1 #16).** The only limp in the tree is the SB completing
  when folded to (the BB may then check or raise); non-blind seats do not open-limp and nobody over-limps.
  This is the setting `tree.open_limps: false`, the default (spot_v2.md §5.3 rule 4a), not a structural
  assumption: a short stack's all-in call is not a limp and stays available.
- Legal NL rules enforced whatever the rule list says: minimum raise = last raise increment; an
  incomplete all-in raise does not reopen betting to players who already acted; side pots; HU seat
  order (SB is the button, first preflop, last postflop).
- **level** counts raises (0 unopened, 1 open or iso-raise, 2 3-bet, …); **facing** ∈ {unopened, limp,
  raise, all-in}. Further predicates: `ip_vs_aggressor`, `seat_in`, `eff_stack_bb_lte/gte`,
  `limpers_gte`, `callers_gte`. (gs.spot/2 names them `seat`, `eff_bb_lte/gte` and adds `position`;
  spot_v2.md §5 is now the normative text, `tools/mccfr/rules_tree.py` its executable form.)

**Consequence of the strict cap (users should see this).** Facing an open plus a cold call, the blinds can
only fold or jam; BB overcalls and squeeze-calls do not exist. Every line with a cold call differs from
commercial 6-max charts for that reason alone. This is why the 2-vs-3 cap ablation (§2.5) is scheduled
early.

**Arbitrary trees are a later goal (user, 2026-12-07).** "We will want to support arbitrary trees later but
for our test cases we will keep it simple." The strict heads-up cap and the absence of open limps are both
settings of the gs.spot/2 rules tree, at their defaults in every profile and test case: `max_postflop_players`
(2; 3 is MC14's limited 3-way postflop, larger values need a multiway postflop engine) and `open_limps`
(false; true allows open limps and over-limps wherever the rules do). The general machinery (the level-0
counting of rule 4b, `limpers_gte`, per-caller iso sizes, the cap value) stays in the rule layer and in the
goldens (spot_v2.md §5.8).

### 2.2 v1 preflop profile and conventions

**Resolved:** the scouts used three slightly different reference menus (6-max: 522, 580 and 580 decision
nodes). Adopted: the game-definition scout's menu, the most complete (no open-jams at 100bb, separate
IP/OOP 3-bet sizes, effective all-in semantics). Its counts become the goldens once the rule compiler
reproduces the scratch enumerator; the architecture scout's 580/5,394/10,980 menu (all-in at every
level, 3-bet 3x everywhere) is kept as a second golden profile.

- Blinds 0.5/1, no ante, 100bb, rake off (rake is a per-spot parameter).
- Open 2.5bb (SB 3bb); SB may complete when folded to; BB checks or raises 4x over the SB's limp. **No open
  limping:** non-blind seats only fold or raise when unopened, and nobody over-limps (§9.1 #16; the
  `open_limps` setting stays off).
- 3-bet 3x in position, 4x from the blinds; 4-bet 2.2x; 5-bet = all-in; all-in allowed from the 3-bet
  level up; open-jam only when the effective stack is at or below a threshold.
- **Chip unit:** `game.bb` = 100 chips for preflop spots, so 2.2bb, 2.25bb and 0.5bb are integers.
  **Resolved:** the game-definition scout proposed 10 chips per bb; 100 is finer and costs nothing.
- **Antes** are dead money and do not count toward the street bet; per-player ante or BB ante
  (`game.ante_mode`), a short BB posts the ante first.
- **Rake:** no flop, no drop (folded preflop pots unraked); preflop all-ins see a board and are raked;
  postflop terminals rake the whole pot, which is exactly rake.md's "starting pot + 2 × matched" at the
  leaf, so HU projections stay consistent. Cap tiers by players dealt in are site-specific: user input.
- **Deferred:** straddles (blinds modelled as a list now); ICM (terminal utility becomes
  ICM(final stacks), Malmuth-Harville; Harville 1973, JASA; the raked showdown kernel's separate
  win/tie/lose payoffs already fit HU pots).

### 2.3 Preflop sizes by player count (counted by enumeration)

Infosets = decision nodes × 169. Push/fold: decision nodes = 2^N − 2, terminals = 2^N − 1.

| Game | Decision nodes | Actions | Infosets | Infoset-actions | Fold / all-in terminals | HU flop roots |
|---|---:|---:|---:|---:|---|---:|
| HU push/fold | 2 | 4 | 338 | 676 | 2 / 1 | 0 |
| 3-handed push/fold | 6 | 12 | 1,014 | 2,028 | 3 / 4 | 0 |
| 6-max push/fold | 62 | 124 | 10,478 | 20,956 | 6 / 57 | 0 |
| 9-max push/fold | 510 | 1,020 | 86,190 | 172,380 | 9 / 502 | 0 |
| 10-max push/fold | 1,022 | 2,044 | 172,718 | 345,436 | 10 / 1,013 | 0 |
| HU v1 100bb | 14 | 39 | 2,366 | 6,591 | 13 / 6 | 7 |
| **6-max v1 100bb** | **522** | **1,125** | **88,218** | **190,125** | 127 / 428 (2-way 178, 3: 147, 4: 77, 5: 23, 6: 3) | **49** |
| 9-max v1 100bb | 4,891 | 9,968 | 826,579 | 1.68M | 363 / 4,603 | 112 |
| 10-max v1 100bb | 9,966 | 20,163 | 1.68M | 3.41M | 481 / 9,578 | 139 |
| 6-max, 2 sizes per level | 1,630 | 3,683 | 275,470 | 622,427 | 549 / 1,280 | 225 |
| 10-max, 2 sizes per level | 28,402 | 58,011 | 4.80M | 9.80M | 1,937 / 27,028 | 645 |

- Preflop table memory at 12 B per infoset-action (§3.6): 6-max 190,125 × 12 = 2.3 MB; 10-max
  3.41M × 12 = 41 MB.
- In 10-max, 94% of the terminals are multiway fold/jam all-ins: cheap in memory, rarely sampled, and the
  reason 4+-way all-ins must be valued by dealt boards (§4.1).
- 6-max flop roots: 1 limped, 16 single-raised, 16 three-bet, 16 four-bet, SPR 1.3 to 49.5. With one size
  per level, roots = 3 × (C(N,2) + 1) + 1: C(N,2) opener/caller seat pairs plus the SB-limp/BB-raise pair,
  each in an SRP, 3BP and 4BP version, plus the limped BvB pot (HU 7, 6-max 49, 9-max 112, 10-max 139):
  quadratic in N, not exponential. Roots grow about linearly with the number of preflop size variants
  (2 sizes per level: 49 → 225).
- Building the tree costs nothing: MC3's rule compiler (mc3.md §5) expands the largest row, 10-max with 2
  sizes per level (58,012 nodes), in 6.8 ms and 6-max v1 in 0.04 ms (Linux box, one core), and reproduces
  every count above (`tests/fixtures/mccfr/tree_counts.json`).

### 2.4 Blueprint sizes: preflop + abstracted HU postflop

Postflop bet tree = config B of §5.3. Per-root sequences (decision nodes) flop / turn / river: SRP
28 / 236 / 1,124; 3BP 20 / 88 / 232; 4BP 16 / 44 / 76 (reference pots 5.5 / 20.5 / 47 bb). Summed over
the roots, each with its own pot and stack (recomputed by this review with the postflop scout's counter;
the roots come from the second golden profile of §2.2, which has the same 7 / 49 / 112 / 139 roots as
the adopted profile but a 2.3x instead of 2.2x 4-bet and HU SB opens of 3bb, so the sums are good to a
few percent for the adopted profile):

| Seats | Roots | Postflop decision nodes | Postflop actions |
|---|---:|---:|---:|
| HU | 7 | 6,220 | 16,560 |
| 6-max | 49 | 31,892 | 83,040 |
| 9-max | 112 | 70,760 | 183,552 |
| 10-max | 139 | 87,452 | 226,704 |

Imperfect recall, B buckets on each postflop street: infosets = preflop infosets + postflop nodes × B;
infoset-actions = preflop + postflop actions × B; memory at 12 B per infoset-action.

| Seats | B = 200 | **B = 1,000 (v1 default)** | B = 2,000 | B = 5,000 |
|---|---|---|---|---|
| HU | 1.2M inf / 0.04 GB | 6.2M / **0.20 GB** | 12.4M / 0.40 GB | 31M / 1.0 GB |
| 6-max | 6.5M / 0.20 GB | 32.0M / **1.00 GB** | 63.9M / 2.0 GB | 160M / 5.0 GB |
| 9-max | 15.0M / 0.46 GB | 71.6M / **2.22 GB** | 142M / 4.4 GB | 355M / 11.0 GB |
| 10-max | 19.2M / 0.59 GB | 89.1M / **2.76 GB** | 177M / 5.5 GB | 439M / 13.6 GB |

Worked example, 6-max at B = 1,000: infosets 88,218 + 31,892 × 1,000 = 31.98M; infoset-actions
190,125 + 83,040 × 1,000 = 83.23M; × 12 B = 1.00 GB. Add the shared bucket tables,
(1,286,792 + 13,960,050 + 123,156,254) × 2 B = 277 MB, for every player count.

Sensitivity to the postflop tree (same counter, summed over the roots, B = 1,000, 12 B): config A (one
size, 50%, cap 2) 6-max 23,120 actions → 0.28 GB, 10-max 0.83 GB; config C (25/50/100%, one 3x raise,
cap 3) 6-max 298,740 actions → 3.6 GB, 10-max 9.8 GB, i.e. 3.6× config B. (The algorithm scout's "mid"
tree, 25/50/100% with a pot raise and 2 raises, was reported as 1.9 GiB; its byte count per entry was
not recorded, so treat that figure as superseded by config C.) A rich tree (4 bet sizes, 2 raise sizes,
3 raises) plus 2 preflop sizes per level is 13 GiB at B = 1,000 and 66 GiB at B = 5,000, past the 48 GB
Mac. A lossless flop (1,286,792 canonical (flop, hand) pairs per flop node) costs 14-43 GB for 6-max;
not v1.

### 2.5 Option: limited 3-way postflop (user decision)

`max_postflop_players = 3` (for example: 3-way flops only in limped and single-raised pots). Its cost
depends almost entirely on the 3-way bet tree; the scouts' different multipliers are all correct for
their trees. **Resolved** into one table:

| 3-way tree | Extra roots 6 / 9 / 10-max | Extra memory, 6-max, B = 1,000 | Compute |
|---|---|---|---|
| Coarse: SRP only, 1 bet size (50%), raises all-in only (1,266 nodes, 2,976 actions per root) | 20 / 84 / 120 | 20 × 2,976 × 1,000 × 12 B = 0.71 GB (+71%); 9-max 3.0 GB, 10-max 4.3 GB | estimate 2-5× |
| Same tree as HU pots (1 raise size, cap 2-3) | 20 + more preflop lines (6-max preflop 522 → 1,034 nodes) | 10-18× the HU-only postflop of the same tree: with config B (1.0 GB) about 10-18 GB; the scouts' "13-34 GB" mixed bases (1.28 GB with tables, 1.9 GiB for the "mid" tree) | estimate 20-50× (days) |
| 2 bet sizes, 1 raise, cap 3 (147× an HU line) | | about 30 GB at B = 200 | impractical |

Beyond cost: no exact reference for 3-way spots (only LBR, head-to-head, small 3-player rivers with exact
NashConv), no equilibrium guarantee, an N-seat postflop tree builder and N-way postflop terminals are new
code (WP MC14, 2-2.5 cycles). **Recommendation:** keep the strict cap for v1, keep the cap a rule
parameter, and measure the distortion cheaply in M2 by solving the relaxed preflop with EQR leaf values
for 3-way flop leaves (no postflop machinery needed). Decide MC14 on that evidence.

### 2.6 Chance and sampling sizes

Ordered hole-card deals: HU 1.62e6, 6-max 1.54e18, 10-max 2.99e29; boards after a 6-max deal
C(40,5) = 658,008. Full-width over joint class tuples: HU 169² = 28,561, 3-way 4.83e6, 6-max 2.3e13
(infeasible). That is the line between the two solver paths of §3.

## 3. Algorithm spec for v1

### 3.1 Two solver paths

| Path | Games | Why |
|---|---|---|
| Full-width vector-form CFR over 169 classes (DCFR(1.5,0,2) as the HU engine; CFR+ also fine) | HU push/fold, 3-way push/fold (169³ tensor), HU preflop with leaf values | Exact references; 100-1,000× faster than sampling where it fits. Measured: HU push/fold 10bb, 64 iterations (2 ms) → 0.02 mbb exploitability (= NashConv/2) |
| ES-MCCFR | 4+ seats preflop, every blueprint with played-out postflop | Joint hand distribution 169^k; sampling is the only option |

ES-MCCFR runs on the small games too, as an implementation check against the exact path.

### 3.2 ES-MCCFR traversal

Lanctot, Waugh, Zinkevich & Bowling 2009, "Monte Carlo Sampling for Regret Minimization in Extensive
Games" (NIPS).

- One iteration = one traversal per seat in fixed seat order (2 / 6 / 9 / 10 traversals).
- Each traversal draws a **fresh full deal**: all n hole-card pairs and 5 board cards from one deck. Card
  removal between all players, folders included, is exact. Per deal: n 7-card ranks (OMPEval through
  `gs::BoardEval`, measured about 2 ns each) and up to 3n hand indices for the bucket lookups (Waugh, 38-45 ns
  each), computed once; a whole 6-max deal with all 18 indices costs 0.72-0.78 µs on one core (mc2.md §5.2).
- Traverser nodes: every unpruned action. Other seats: one action sampled from the current strategy.
  Chance: sampled (the deal). Early exit when the traverser folds (utility −commit).
- Terminals: fold = chip delta; showdown = dealt-board result with general k-way side pots and rake (§4).
- Regret update R(I,a) += v(a) − Σ_b σ(b) v(b), regret matching for σ.

### 3.3 Weighting: linear, by eager epoch discounting

Every E iterations, sweep all tables and multiply R and S by k/(k+1) (k = epoch index). This is the
Pluribus mechanism (Brown & Sandholm 2019, "Superhuman AI for multiplayer poker", Science) counted in
**iterations, not wall-clock minutes**, for reproducibility. Choose E for 100-1,000 epochs per run; a
sweep reads and writes the tables, so 2 GB is about 4 GB of traffic, about 20 ms at 200 GB/s with all
cores (2-20 s over a whole run).

Measured on HU push/fold 10bb, 6.7e7 ES iterations, average-strategy exploitability (= NashConv/2, so
the NashConv targets of §0 and §6 are twice these numbers):

| Variant | mbb/deal |
|---|---|
| Vanilla ES | 0.044 |
| **Linear (weights t), 3 seeds** | **0.0047 / 0.011 / 0.011** |
| Linear in epochs of 28,561 iterations | 0.011 (granularity does not matter) |
| Pluribus-style, linear for the first 40 epochs only | 0.015-0.018 |
| DCFR(1.5,0,2) per epoch | 0.045-0.24 |
| CFR+ regret floor + linear average | 2.59 |

The validation scout found the same on 3-way push/fold (linear 2-3× better than vanilla; RM+ floor about
100× worse). **Default: discount for the whole run**; early-only is an option. Never floor regrets at zero
under sampling. Discounting also slows the growth of regret magnitudes (to about half the undiscounted
sum), which helps f32 regrets a little; it does not bound them.

### 3.4 Negative-regret pruning

Pluribus; background Brown & Sandholm 2015, "Regret-Based Pruning in Extensive-Form Games" (NIPS);
Brown & Sandholm 2017, "Reduced Space and Faster Convergence in Imperfect-Information Games via Pruning"
(ICML). Pluribus' constants (from memory: after 200 minutes, 95% of iterations skip actions below
−3e8, no pruning on the river or of actions into terminals) are **unverified**; v1 uses its own rule.

Skip action a at infoset I only if all hold: t > 5% of the planned iterations; this traversal is a pruned
one (probability 0.95); I is postflop and not on the river; a does not lead directly to a terminal;
R(I,a) < C_I = −c·Δ_I with Δ_I = pot + effective stack (the largest payoff swing) and c ≈ 10³; and some
action at I has positive regret. The last condition makes a pruned action one that regret matching
plays with probability 0, so the node value Σ_b σ(b)v(b) is unchanged and only the pruned actions'
regrets miss updates (if every regret is ≤ 0, regret matching plays uniformly and nothing may be
pruned). Floor R ≥ 1.05·C_I, which bounds recovery time. Preflop is never pruned (the other seats keep
shifting there). It is a biased heuristic: ship it behind an A/B test on exact HU subgame exploitability
(§6, V7). Implemented with the postflop (MC10), not in the core package.

### 3.5 Average strategy

**Stochastically weighted averaging at non-traverser nodes on all streets** (Lanctot 2009). Unbiased for
2 players; with n players a non-traverser j's node is visited with probability that also includes the
other non-traversers' reach, which changes across iterations, so the average is biased toward
iterations in which they played into j's node more often. In the strict-cap game the only such players
postflop are the folders, so the bias is small; preflop it is not obviously small. Never the "full"
update at the traverser's own nodes (biased under ES: visit probability includes opponent reach).

**Correction to the scouts:** Pluribus did *not* use this update. Its supplementary pseudo-code (from
memory; verify before quoting) has a separate `UPDATE-STRATEGY` pass every 10,000 iterations, on the
first betting round only, that samples the updating player's own action and enumerates every other
player's actions, so an infoset is visited with probability equal to its own reach times chance: unbiased
for any n. v1 therefore uses that pass **preflop** (cheap: the preflop tree is small) and SWA postflop,
where enumerating the opponent's postflop actions would cost a large share of a traversal; an A/B of
SWA against the pass on HU subgames (T1) belongs to V7. (MC4: the pass runs inside the iterations, every P = 16
iterations by default rather than every round; mc4.md §4.) **Resolved:** Pluribus kept an average only
preflop; here the postflop strategy is the product (browser, exact evaluation), so all three scouts
agree on a true postflop average. The current (last-iterate) strategy is not reliable under sampling:
on HU push/fold at 6.7e7 iterations it was better than the average on two seeds (0.0052 / 0.0066 vs
0.011 / 0.0047 mbb) and 17× worse on the third (0.18 vs 0.011), so ship the average, whose error is
steady across seeds.

### 3.6 Storage and precision

- Dense tables, no hashing: infoset-action offset = `base[node] + class·k` preflop,
  `base[root][node] + bucket·k` postflop, u64 offsets, in an `Arena`. `estimate()` reports exact bytes
  before Build (D34). Each infoset's regrets and averages interleaved so one visit touches one or two
  cache lines. Tree metadata < 30 MB.
- **Resolved: f32 regrets + f64 averages = 12 B per infoset-action** (two scouts counted 8 B with f32
  averages). Reason: at a sum S, f32 drops increments below S·2^-24; adding 1 stops working at
  2^24 ≈ 1.7e7. Hot preflop infosets get about 0.02-0.05 non-traverser visits per iteration
  (5 traversals × class probability 6/1326 to 12/1326), i.e. 2-5e7 visits at 1e9 iterations, past the
  limit; main-line postflop infosets at about 1e5 visits already lose σ < 0.004. f32 would bias small
  frequencies to zero, which is not "full precision". f32 averages (8 B, −1/3 memory) and 16-bit storage
  are opt-in. Int32 fixed-point regrets: deferred.
- Stored strategies in solution files: f32 by default (§7.4); u16 opt-in.

### 3.7 Threading, RNG, determinism

- **Default: Hogwild** (Niu, Recht, Ré & Wright 2011, "Hogwild!: A Lock-Free Approach to Parallelizing
  Stochastic Gradient Descent", NIPS): workers run whole traversals over shared tables with relaxed
  atomic loads/stores, no locks, lost updates tolerated. Measured on HU push/fold (338 infosets, worst
  contention): 1 / 4 / 12 threads → 17 / 58 / 101 M deals/s, exploitability 0.035 / 0.025 / 0.031 mbb.
- **RNG:** counter-based Philox (Salmon, Moraes, Dror & Shaw 2011, "Parallel Random Numbers: As Easy as
  1, 2, 3", SC'11), keyed by (seed, iteration, seat). Samples are independent of thread count; only the
  update interleaving differs. Written in-repo, no dependency.
- **Deterministic mode:** batch-synchronous. Within a batch of b iterations (b, not B, which is the
  bucket count), workers read tables as of the batch start and write per-iteration delta logs, merged in
  iteration order. Bitwise identical at any thread count (MCCFR with staleness b; not bitwise equal to the
  Hogwild run). Logs about 4 KB per iteration, 40 MB at b = 1e4; cost estimate 10-30% (the 4-thread test
  lost nothing). On a 338-infoset game a batch of 1e4 iterations is heavy staleness; size b per game.
- **Resolved:** the architecture scout proposed "deterministic only at 1 thread"; the algorithm and
  validation scouts proposed the batch-synchronous mode. Adopted: both. Hogwild is the default for
  blueprints (statistically reproducible, bitwise at 1 thread); deterministic mode is the default for
  push/fold, tests and fixtures. Provenance records mode, seed, threads. JobCore's C8 promise that
  `iterate()` is deterministic holds in deterministic mode only (C8 addendum, §7.2).
- Epoch discounting and checkpoints run at batch barriers. Threads come from `gs::ThreadPool::parallel_for`
  with per-worker scratch.

### 3.8 Throughput, iterations, wall time (throughput measured by MC4; iteration counts still estimates)

**Measured (MC4, mc4.md §3; replaces this section's first estimates).** ES-MCCFR on the real public preflop
trees with true card removal, OMPEval showdowns, and for blueprints a config-B HU postflop per flop root with
B buckets (synthetic bucket loads from tables of the real size; the Waugh indexer's own cost is not
included). One run per configuration; short runs from zero tables (early-run visit counts).

| Game | Tables | Visits per iteration | M4 Pro, 12 threads (iterations/s) | Ryzen 9700X, 16 threads (iterations/s) |
|---|---:|---:|---:|---:|
| HU push/fold 10bb (pass every iteration) | 338 infosets | 7.2 | 2.2e7 | 3.0e7 |
| 6-max push/fold 10bb (pass every iteration) | 0.2 MB | 48 | 2.5e6 | 3.0e6 |
| 6-max v1 100bb preflop-only (flop roots as leaves) | 2.3 MB | 66-70 | 4.7e6 | 5.6e6 |
| 9-max v1 100bb preflop-only | 20 MB | 134-147 | 1.1e6 | 1.4e6 |
| HU blueprint, B = 1,000 | 0.19 GB | 157-176 | 2.0e6 | 2.2e6 |
| 6-max blueprint, B = 200 | 0.21 GB | 167-220 | 1.9e6 | 2.4e6 |
| **6-max blueprint, B = 1,000** | **1.04 GB** | **193-252** | **1.3e6** | **1.6e6** |

Per visit and thread: 9-16 ns on cache-resident preflop tables, 27-38 ns on 0.2-1 GB tables (one thread).
A visit is any node a traversal enters; the average pass every 16 iterations lowers iterations/s by about 21%
preflop-only and 8% on the blueprint (§3.5, mc4.md §4). Deterministic mode costs 10-40% on 1 GB tables and about nothing on small ones.
Steady state (box, 6-max B = 1,000, 16 threads, after 300 s: 6.6e8 iterations): **2.14e6 iterations/s,
159 visits per iteration** (the short runs above are early-run numbers, with more branches still alive).

Wall time at those rates (iteration counts are the earlier estimates; add the indexer and real-leaf costs,
perhaps 20-50%, and the drift of visits per iteration):

| Game | Iterations | Wall time, Mac (12 threads) / box (16 threads) | Memory |
|---|---|---|---|
| HU push/fold | full width 64-256; ES 4e6-6.7e7 | 2-8 ms; ES 0.2-3 s / 0.1-2 s | KB |
| 6-max preflop-only (leaf values) | ES 1e8-1e9 | 21 s - 3.5 min / 18 s - 3 min | 2.3 MB |
| 9-max preflop-only | ES 1e9-3e9 | 15-45 min / 12-36 min | 20 MB |
| HU blueprint, B = 1,000 | 3e8-1e9 | 2.5-8.5 min / 2.3-7.6 min | 0.2 GB |
| **6-max blueprint, B = 1,000** | about 1e9 | **13 min / 8 min** (box: steady-state rate) | 1.0 GB |
| 9/10-max blueprint, B = 1,000 | about 2e9 | about 1 h (extrapolated: 2-3× the 6-max cost per iteration) | 2.2-2.8 GB |
| 6-max, B = 5,000 or rich trees | 2-5e9 | about 0.5-2 h (extrapolated; larger tables cost more per visit) | 5-13 GB |
| 6-max with coarse 3-way option | 2-5e9 | 2-5× the HU-only run | 1.7 GB |

So the first estimates (1.5-5 h for a 6-max blueprint) were 7-35× too slow: throughput will not limit v1.
What limits it is the number of iterations each target needs (unmeasured until MC6/MC10 runs exist) and
sampling of rare roots. Measured by MC2 (mc2.md §5.2), not in the rates above: 6 deals with every rank and
all 18 hand indices take about 4.5 µs per iteration on one core, about 1.25 core-hours for 1e9 iterations
(about 5-6 minutes on 12-16 threads); a traversal indexes only the seats and streets it reaches, so less in
practice. Pluribus' blueprint took 8 days on 64 cores, about 12,400 core-hours (from memory, to verify).

### 3.9 Deferred

*MC15a (2026-12-07, mc15a.md) built PCS on the CPU in the exact engine and measured it against ES and full width: PCS
reaches 0.5% / 0.1% pot 300× / 1,200× sooner than ES on a turn spot and ES does not reach 0.5% on a flop spot
within 15 minutes; full width beats PCS on every single-flop spot (1.3-5×; the best PCS samples only the top
chance level). MC15b (2026-12-08, mc15b.md) put PCS on the GPU hybrid (CUDA, Metal) and measured it and a
many-flop game: the GPU speeds every vector method up alike (S3: full width 4.6×, PCS 3.2-4.5×), GPU full width
stays ahead of GPU PCS, and over K = 1-64 independent flops every vector method's time grows linearly in K
with the same ranking (no crossover in compute, which in a game with nothing decided above the flops holds by
construction; "flops sampled, full width below" is each flop's full-width solve in another order). Paging one
flop at a time per draw costs 6.5× (CPU) to 13× (GPU) the resident runs (mc15b.md §4.3). Whether to sample the flops
in the coupled blueprint is a hypothesis for MC11b to measure, as is the bucketed gather/scatter on the device
(proposed to move into MC11b, mc15b.md §6).*

Public chance sampling HU trainer on the GPU (Johanson, Bard, Lanctot, Gibson & Bowling 2012, "Efficient
Nash Equilibrium Approximation through Monte Carlo Counterfactual Regret Minimization", AAMAS): sample a
batch of boards (e.g. 8×8×8), reuse gpusolver's [template node][board][hand] layout, fold/showdown scans
and exact HU card removal; new bucketed gather/scatter node ops (float atomics or partial sums). Estimate
1.5e10 hand-ops per iteration for HU lean/mid, 15-150 ms on the GPU; value unproven. Does not extend to
N > 2 (joint hands). Also deferred: multiway OPCS-style own-hand vectorization; VR-MCCFR (Schmid, Burch,
Lanctot, Moravčík, Kadlec & Bowling 2019, "Variance Reduction in Monte Carlo Counterfactual Regret
Minimization (VR-MCCFR) for Extensive Form Games using Baselines", AAAI); ESCHER (McAleer, Farina,
Lanctot & Sandholm 2023, "ESCHER: Eschewing Importance Sampling in Games by Computing a History Value
Function to Estimate Regret", ICLR); DCFR/CFR+ under sampling (measured worse); outcome sampling;
int32/16-bit storage; depth-limited solving.

## 4. Terminal values

### 4.1 Folds and all-ins

- **Folds:** exact chip deltas; no rake preflop.
- **All-ins, default "true game":** the deal is already sampled (§3.2), so an all-in terminal evaluates K
  7-card ranks and resolves main and side pots exactly, with folders' cards dead and unequal stacks.
  Unbiased for the real game and generic in K. **Resolved:** all scouts agree on this default.
- **`terminal_model = independent_classes` (validation only):** class equity tables, folded players' cards
  ignored, the portfolio's side-pot convention. It reproduces the portfolio solvers exactly and is the
  mode in which we cross-check them. Combo-level HU table (812,175 disjoint pairs, 3.2 MB f32) as optional
  variance reduction is deferred: it ignores folders' cards and so changes the game.

**Why the switch matters (measured).** Folded players' card removal changes all-in equities:

| Setting | Largest measured change |
|---|---|
| HU all-in after 3 folders (top 15/19/26% continuing), 20M samples | 22 vs AKo −1.9 pp; AKo vs QQ +1.6 pp; AA vs KK −0.3 pp |
| 3-handed, third class dead | A5o vs KQo with K7o dead +3.66 pp; 22 vs AKo with A9o dead +3.54 pp |

A real-card engine converges to a different (the true) game than the portfolio's, and HU projections of
6-max flop pots (§5.6) ignore up to 8 dead hands at full ring.

### 4.2 Equity tables: plan

Portfolio `lookups/` (C++23 over an OMPEval fork, MIT, HEAD e5e558b): 169×169 equity as 14,196 u16, deal
counts 14,365 u8 (sum 1,624,350), 3-way pot shares and counts over C(171,3) = 818,805 multisets (counts
sum 1,832,266,800), about 40 min to generate; side pots and 2-player showdowns ignore the third hand. Its
169-class grid is identical to gpusolver's `hand_class_of`; card indices differ (only class-level data
crosses).

| Table | Entries | Use | Plan |
|---|---|---|---|
| HU class equity + deal counts | C(170,2) = 14,365 | exact HU references, BR | Exact enumeration in f64 (our OMPEval); cross-check vs portfolio u16 within 7.7e-6 |
| HU combo equity | 812,175 pairs | combo-level checks (class value = combo value) | Board-major pairwise sweep, about 1.5e12 ops: minutes on CPU |
| 3-way class shares + counts | 818,805 × 3 | 3-handed push/fold, 3-way BR terminals | **New generator** (below), f64; ported ColexIndex addressing |
| HU with third class dead, E2[i,j\|k] | 14,196 × 169 = 2.40M (19 MB f64) | exact 3-handed (folder's cards) | Same pass; self-check Σ_k W3·E2[i,j\|k] / Σ_k W3 = E2[i,j] to 1e-12 |
| 4-way class shares | C(172,4) = 3.52e7 (≈ 0.56-0.85 GB) | validation only | Not planned (≈ 1e15 evaluations by enumeration) |
| 5+-way | C(173,5) = 1.22e9 | – | Infeasible; sampled only |

**Generator (to prototype, not yet measured):** enumerate the 134,459 canonical 5-card boards with orbit
weights; per board sort the 1,081 live combos by rank and sweep, keeping per-class counts N_b and
per-(class, card) counts N_{b,x} below; the strict-winner count for combo i against classes (b, c) is
N_b·N_c − Σ_x N_{b,x}·N_{c,x} + [b = c]·N_b, the same inclusion-exclusion as gpusolver's fold scan, plus
tie terms. About 1e8 ops per board × 134,459 ≈ 1.3e13 ops: seconds on a GPU, tens of seconds on 12 cores
(estimate), about 100× faster than today. Integer or f64 accumulation (per-board counts ≤ 1,728). Check
against OMPEval brute force on a sample of triples before trusting it. Port, do not link: portfolio is
C++23 and Rust; the Rust push/fold solvers run only as external references from a pinned clean clone,
like `tools/pfs_baseline`.

**Measured (MC2t, done; mc2t.md):** the generator works as sketched, with tie-aware
weights (12 x share = 3 g'(beta) g'(gamma) + e(beta) e(gamma), g' = 2 below + 1 tied, e = tied), the
shared-card correction per card and exact integer sums (f32 working sums between flushes, f64 totals). It
equals OMPEval's integer win/tie counts on 20,000 sampled triples and 2,000 E2 entries, and the portfolio
within §6 V0's tolerances on every entry. Time: 183 s on the box (16 threads; an upper bound, mc2t.md §7), not tens of seconds: per board
the dense class outer products (about 1,081 x 169^2 / 2) dominate. The heads-up sweep (class and combo
tables) takes 6-8 s. The tables are exact and bit-identical across machines; the large ones live in a
per-user cache (mc2t.md §5) rather than in `bench/data`, with their sha256 in the library and a committed
1,000-entry golden subset each.

### 4.3 HU pots that reach the flop

In order of use:

1. **Fixed leaf values / equity realization (EQR), M2.** u(leaf, i, j) = pot × equity × realization
   factor by position and SPR (normalized so values sum to the pot). Well-defined game, so MCCFR
   converges, but biased. Range-dependent EQR is a fixed-point heuristic without guarantees. Tiny game
   (6-max 522 preflop nodes); brings up the rule layer, terminals and browser, and runs the 2-vs-3 cap
   ablation.
2. **Abstracted HU postflop inside the blueprint, M3/M4 (the working interpretation).** The only
   terminals are folds and river/all-in showdowns, valued exactly on the dealt cards.
3. **Depth-limited multi-valued leaves** (Brown, Sandholm & Amos 2018, "Depth-Limited Solving for
   Imperfect-Information Games", NeurIPS), later; needs a blueprint first.

The exact HU engine is **not** a leaf valuator: leaf values depend on the ranges reaching the leaf, and
one pass over 49 roots × 1,755 flops = 86k flop solves at 5-20 s each is 4.3e5-1.7e6 s, about 5-20
Mac-days, and it would have to be repeated as the preflop ranges move. It is the
**measurement** (§5.6, §6).

## 5. Postflop abstraction for the blueprint

### 5.1 Lossless indexer

Own implementation of Waugh's per-round indexer (K. Waugh 2013, "A Fast and Optimal Hand Isomorphism
Algorithm", AAAI-13 Workshop on Computer Poker and Imperfect Information) in the shared poker core
(absorbs gui.md E14; PLAN §10's planned canonicalizer). Reimplemented rather than copied (license of the
public C code not checked). Counts verified by Burnside's lemma over S4:

| Rounds | Canonical | Raw |
|---|---:|---:|
| [2] preflop | 169 | 1,326 |
| [2,3] flop | 1,286,792 | 25,989,600 |
| [2,4] turn, board as a set | 13,960,050 | 305,377,800 |
| [2,5] river, board as a set | 123,156,254 | 2,809,475,760 |
| [2,3,1] turn, perfect recall | 55,190,538 | – |
| [2,3,1,1] river, perfect recall | 2,428,287,420 | – |
| boards [3] / [5] | 1,755 / 134,459 | 22,100 / 2,598,960 |

Imperfect recall needs only [2,4] and [2,5] (4× and 20× smaller than perfect recall; the perfect-recall
counts are the "55M turn / 2.4B river" often quoted for Libratus). Each player is indexed on own hand +
board, so the indexer and every table are **the same for 2, 6 and 10 players**, and for 3-way pots.

### 5.2 Card buckets (imperfect recall)

Literature: Waugh, Zinkevich, Johanson, Kan, Schnizlein & Bowling 2009, "A Practical Use of Imperfect
Recall" (SARA); Johanson, Burch, Valenzano & Bowling 2013, "Evaluating State-Space Abstractions in
Extensive-Form Games" (AAMAS), whose IR KE-KO (EMD k-means on final-equity histograms flop/turn, OCHS on
the river) was among the strongest in limit hold'em; Gilpin, Sandholm & Sørensen 2007 (AAAI) and
Ganzfried & Sandholm 2014, "Potential-Aware Imperfect-Recall Abstraction with Earth Mover's Distance in
Imperfect-Information Games" (AAAI) for potential-aware features. The user's "potential-aware" wording:
v1's features are distribution-aware (potential captured through the final-equity distribution);
potential-aware EMD is experiment (a).

| Street | Index | Feature | Clustering |
|---|---|---|---|
| Preflop | 169 | lossless | – |
| Flop | [2,3] | 48-bin histogram of river equity vs a uniform random hand over all 1,081 runouts | k-means, exact 1D EMD (L1 between CDFs), points weighted by orbit size |
| Turn | [2,4] | same histogram over the 46 rivers | same |
| River | [2,5] | OCHS-8: equity vs 8 clusters of the 169 classes | k-means, L2 |

**Resolved: v1 default B = 1,000 per street, with the T0 ladder 200 / 500 / 1k / 2k / 5k / 10k / 20k deciding.**
The postflop scout proposed 2,000 (clustering is cheap, memory affordable); the algorithm scout 1,000
(per-infoset visits scale 1/B, and main-line river infosets get only about 2.5e3 visits at 1e9
iterations with B = 1,000); the game-definition scout 200 first. 200 (Pluribus' blueprint figure, from
memory) is the bring-up setting; 1,000 is the default; 2,000 if the ladder shows a gain worth 2× the
iterations.

*Ladder extended (user, 2026-12-08)* to 10,000 and 20,000 per street after the course reference solve
(a commercial preflop solver, about 64 GB of RAM by the user's recollection; its postflop tree has 71,241
decision nodes, about 7x ours, so the rest of its memory suggests roughly 10^4 buckets per street). Our tables
grow linearly in B: on the 6-max blueprint tree about 0.58 GB at 1k, 6 GB at 10k, 12 GB at 20k (the box has
about 23 GB free; the GPU has 12 GB, so 20k full width may need flop sampling or paging). Per-entry visits fall
as 1/B, so the large rungs are judged under full width (MC11b), not ES alone. MC11b adds the presets b10000 /
b20000 to `gsabs` (src/abs/build.cpp) with the same 8,192 Lloyd points per bucket.

Experiments in the same harness: (a) Ganzfried-Sandholm potential-aware EMD; (b) board-aware flop
buckets (64 local buckets per canonical flop = 112,320 flop buckets); (c) range-aware features per pot
class (equity vs a reference SRP / 3BP / 4BP range: uniform-random equity separates hands poorly in
3BP/4BP pots where both ranges are strong).

### 5.3 Postflop bet abstraction (config B) and action translation

- Flop bets {33%, 75%}; turn and river {50%, 100%}; one raise size (3x); cap 3 bets/raises per street
  (then all-in only); all-in always available; bets ≥ 67% of the stack merge into all-in; donk bets use
  the same sizes.
- **Written in the `sizes` grammar (gs.spot/2 `rules.postflop` trees, seat entries by role; spot_v2.md
  §5.6) per pot class and built by the HU engine's `TreeConfig` /
  `ActionTree`** (same bet-to amounts, integer chip rounding, all-in thresholds). **Resolved:** the
  scouts' menus differed (25/50/100 vs 33/75 vs config B); config B was sized in most detail and is
  street-specific; a 1-size tree (config A, SRP 308 sequences) and a 3-size tree (config C, 4,800) are
  the ablation points. Lines sharing a (pot, stack) share one `ActionTree` template (6-max: 13
  distinct pots); regrets stay per line.
- **Action translation:** randomized pseudo-harmonic mapping (Ganzfried & Sandholm 2013, "Action
  Translation in Extensive-Form Games with Large Action Spaces: Axioms, Paradoxes, and the
  Pseudo-Harmonic Mapping", IJCAI): a bet x between abstract sizes A < x < B (pot fractions) maps to A
  with probability (B − x)(1 + A) / ((B − A)(1 + x)). Above the largest size, translate between it and
  all-in. Keep a 25-33% size to limit min-bet exploitation. Used for T2 and comparisons with external
  charts; in the browser an exact re-solve is the better answer for off-tree sizes.

### 5.4 Offline pipeline

- Features: river 134,459 boards × 1,081 combos = 145M evaluations (seconds; also expressible as one
  gpusolver showdown scan per board with all-ones opponent reach); turn 13.96M × 46 = 642M lookups
  (about a minute on one core); flop 1.29M × 1,081 = 1.39G lookups (1-2 min on 12 cores).
- Clustering, measured (`km.cpp`, d = 48, k = 2,000): u16 fixed-point CDFs with integer L1, **1.55 ns per
  (point, centre) pair per core** (f32 L1 does not vectorize: 10.4 ns). Turn: 13.96M × 2,000 × 1.55 ns
  = 43 s per Lloyd iteration on one core, about 4 s on 12. 50-100 iterations per street: **under one hour
  for the whole pipeline on the Mac CPU** (estimate from the measurement); k = 10,000 about 5×.
- **Deterministic:** integer features and distances, integer centre sums, ties to the lowest centre id,
  seeded k-means++. Bit-identical across thread counts, CPU and GPU (Metal has no f64).
- GPU only for k ≥ 10,000 or potential-aware EMD (general ground distance; roughly 1e12-1e13 ops per
  flop iteration, unmeasured).
- **Storage: `gs.abs/1`**, the gs.sol/1 framing (magic, canonical JSON header, 64-byte sections): indexer
  version, feature definitions, k, metric, seed, iterations, inertia, git hash, per-table content hashes;
  u16 bucket tables per street (277 MB raw, zstd-chunked; u16 bucket *ids* are not quantization),
  centroids, per-bucket stats (mass, mean equity) for display. Blueprints reference an abstraction by
  content hash; a changed abstraction invalidates every blueprint trained on it. Library location
  `Library/abstractions/<fingerprint>.gsabs`. Preflop stays browsable without it.

### 5.5 Settings for v1

| Item | v1 |
|---|---|
| Preflop | 169 lossless, rule-layer profile of §2.2 |
| Postflop buckets | IR KE-KO features, B = 1,000 per street (200 for bring-up) |
| Postflop bet tree | config B, per pot class, `sizes` grammar |
| Regret / average | f32 / f64; average pass preflop, SWA postflop (§3.5) |
| 6-max memory | 1.0 GB + 0.28 GB tables; 10-max 2.8 GB + 0.28 GB |

### 5.6 Measuring quality with the exact HU engine

Every blueprint flop root is an HU spot. **Projection:** ranges = the blueprint's reach at the root
(169 → 1326 combos), pot and stacks from the line, bet tree = the root's `sizes` tree. Precondition: the
projected tree has the same node count and paths as the blueprint's postflop (tested, as PLAN.md's M2
tested ActionTree against postflop-solver), and the bucket map is suit-isomorphism invariant (or
isomorphism is off for the measurement).
Exported spots ignore folded players' card removal (§4.1): the measurement is exact for the projected
HU game, not for 6-max.

| Test | What | Engine work | Cost |
|---|---|---|---|
| **T0** abstract-equilibrium reference | exact-engine solve with regrets tied per (template node, bucket, action) for **both** players, scatter-added from per-hand values over all boards; then exact BR in the real game. This is what the blueprint converges to on that root with unlimited samples (given the root ranges), so T1/T0 isolates sampling and multiway effects. It is **not** a lower bound: the least exploitable abstract strategy is CFR-BR's target (Johanson, Bard, Burch & Bowling 2012, "Finding Optimal Abstract Strategies in Extensive-Form Games", AAAI); a one-sided variant (tie one player, leave the opponent unabstracted; in a 2-player zero-sum game its equilibrium is that player's maximin abstract strategy) approximates it, without guarantees under imperfect recall. Ladder over B and variants | **new** bucket-tied vector mode (prototype of the later PCS kernel) | one solve per spot, 10-100 s |
| **T1** blueprint | lift σ(line, bucket(combo, board)) to combos at every node instance (all turn and river cards), `set_average_strategy` for both players, `exploitability()`, per-player gains, root EV per class vs the exact solution, reach-weighted L1 frequency distance | harness only (API exists: `exploitability()` solver.hpp:84, `set_average_strategy` solver.hpp:111) | one BR, about 43 ms on S3 size + arena build |
| **T2** action abstraction | richer tree for the best responder (25/50/100/150%), blueprint translated by pseudo-harmonic mapping | harness | as T1 |
| **T3** effect on preflop | per-class bias of blueprint vs exact flop-root EVs; preflop strategy shift when exact values replace blueprint values | harness | panel of exact solves |

**Panel:** pot class SRP / 3BP / 4BP × 2-3 position pairs × 25-50 flops stratified by texture and weighted
by frequency (3 × 2-3 × 25-50 = 150-450 spots, about 270 typical; T0 over 5 configs = 1,350 solves at
10-100 s = 4-38 h on the Mac, about 11 h at 30 s; T1 minutes). Report per root:
external sampling under-samples rare roots (e.g. UTG vs SB 4-bet pots), so frequency-weighted means hide
them. Abstraction pathologies (Waugh, Schnizlein, Bowling & Szafron 2009, "Abstraction Pathologies in
Extensive Games", AAMAS) mean the ladder must be measured, not assumed monotone.

### 5.7 Re-solving and the browser

A 6-max solution is shown in three parts: (a) preflop from the blueprint; (b) postflop from the
blueprint, instant, with an "≈ abstracted" badge and the bucket id in ComboDetail (combos in a bucket
share a strategy); (c) **"Solve exactly"**: the exact HU engine from the flop root with the blueprint's
ranges, pot and stacks (gui.md §5.3 "Solve this spot…", result cached with
`provenance.derived_from`). Re-solve from the flop root, not deep nodes (S3 to 0.3% pot in 7-12 s),
which sidesteps nested re-solving. This is **unsafe** re-solving in Brown & Sandholm's taxonomy ("Safe
and Nested Subgame Solving for Imperfect-Information Games", NeurIPS 2017), the right semantics for study
("equilibrium of this spot given the blueprint's ranges"); label it and show blueprint and exact root
values side by side. Safe (Reach-maxmargin) re-solving matters only when re-solves feed back into
preflop or an agent: later. Precomputing everything is 49 × 1,755 = 86k solves for 6-max (about 20
Mac-days at 20 s), 244k for 10-max: precompute common roots over a flop subset, solve the rest on demand.

## 6. Validation ladder

Rules for every stage (from pfs_ref and the scouts' experiments): equilibria are non-unique and many
classes are near-indifferent (ES at NashConv 1e-4 differed from the CFR+ reference by up to 0.97 max
absolute frequency), so **assert on NashConv, gains and EVs, never on max strategy differences**; compare
frequencies only where the action-value gap exceeds a tolerance. Every fixture names its unit (NashConv
vs (BR0+BR1)/2; bb vs mbb; per deal; % pot; combos out of 1326, not classes). Statistical thresholds are
calibrated once over 20 seeds: threshold = max(1.5 × worst, mean + 5σ), recorded in a design note.

| Stage | Content | Acceptance | Where |
|---|---|---|---|
| **V0** tables, indexer, trees | 1326 → 169 mapping; deal counts; HU equity; 3-way shares; E2\|k; Waugh counts; rule trees; N-seat showdown (side pots, ties, odd chips, rake, no-flop-no-drop) against a brute-force reference on random deals and stacks for 2-10 seats | counts equal portfolio integers (1,624,350; 1,832,266,800); HU f64 equity within 7.7e-6 of portfolio u16 on all 14,196; 3-way stored shares within 7.7e-6, remainder 1.6e-5; E2\|k law of total expectation to 1e-12; indexer 169 / 1,286,792 / 13,960,050 / 123,156,254 and a bijection on preflop and flop; push/fold trees 2^N−2 / 2^N−1 for N = 2..10; golden counts of §2.3 | CI |
| **V1** exact HU push/fold | full-width f64 class solver | 1e4 iterations → NashConv ≤ 1e-7 bb/deal; values within 1e-6 bb of the table below (portfolio tables) / 1e-5 (own tables); range % within 0.05 pp; zero-sum, AA pure, Sklansky-Chubukov bound, monotone in S, class = combo value; portfolio f32 profile loaded → its NashConv within 1e-3 relative (factor 2 explicit) | CI |
| **V2** ES on HU push/fold | ES-MCCFR, linear | 1e7 iterations (about 1 s): NashConv ≤ 5e-4 bb/deal (measured 1.0-2.1e-4); \|value − v*\| ≤ NashConv; deterministic mode: identical hashes for 1/4/12 threads, and N + checkpoint + N = 2N | CI |
| **V3** S1 / R1 river, lossless ES vs exact engine | ES on the real S1 tree mapped into the engine | rule-layer postflop tree has ActionTree's node count and paths; ES's own BR = exact `exploitability()` within 1e-6 relative on the same profile; 1e7 iterations ≤ 0.8% pot (measured 0.38-0.41% on an S1-like river); nightly 1e9 ≤ 0.05% (projected); R1 uses rake.md's raked exploitability | CI / nightly |
| **V4** S2 / S3 / S4 | S2 lossless ES; S3/S4 lossless ES is infeasible (≈ 1e8 infosets, ≈ 2e11 samples) | S2 1e9 iterations ≤ 0.5% pot (projected); S3/S4: bucketed-MCCFR abstraction curve (exact exploitability vs B) as a regression guard (≤ 10% worse than the last point); T0 runs here | nightly |
| **V5** 3-handed push/fold | compat mode, then exact mode | compat: reference NashConv ≤ 1e-5 bb/deal, range % within 0.05 pp of portfolio (already reproduced independently at 5/5/5, ante 0.125), ES at 1e7 ≤ 4e-4; stacks 5/5/5, 10/10/10 + ante, 8/5/3, 3/5/8; exact mode asserted against our own exact reference, difference to portfolio reported | CI |
| **V6** N-player push/fold | 6/9/10 seats | **reduction tests**: seats forced to fold reproduce HU and 3-way within 1e-4 bb, ranges within 0.1 pp, at any N ≤ 10; seat-permutation and zero-sum invariants; BR exact for 2/3-way terminals, Monte Carlo with CI for 4+-way and folded-card removal: gain_s ≤ 1 mbb per seat; HRC/ICMIZER chipEV exports within ±1 pp per decision, EV within 0.01 bb, with matched conventions | CI / nightly |
| **V7** HU blueprint (100bb, abstracted postflop) | the first full-game blueprint | preflop: HU preflop with leaf values within 0.5 mbb of full width; postflop: T0-T3 on the HU panel against §0 targets; LBR (Lisý & Bowling 2017, "Equilibrium Approximation Quality of Current No-Limit Poker Bots", AAAI-17 Workshop on Computer Poker and Imperfect Information Games; MC12a); pruning A/B; average-strategy A/B (SWA vs the Pluribus-style pass, §3.5) | nightly / weekly |
| **V8** 6-max blueprint | strict cap | **seat-reduction test**: 6-max with the first k seats forced to fold reproduces the (6−k)-seat blueprint for k = 1..3, with no antes and rake off (folders' antes and seat-count rake tiers would change the game) (preflop frequencies, root reach and T1 within the seed-calibrated tolerance). Exact in distribution: the forced folders' hands are uniformly random dead cards, so the live hands and board have the same joint law. It stops at 3 seats, because BvB is not the HU game (SB is out of position postflop); every HU flop root type scored by T1 over sampled flops (§0 targets; per root); T3; preflop chart comparison with a chosen 6-max source (report, with the cap ablation to separate rule effects); AIVAT head-to-head (Burch, Schmid, Moravčík, Morrill & Bowling 2018, "AIVAT: A New Variance Reduction Technique for Agent Evaluation in Imperfect Information Games", AAAI) vs earlier blueprints; NashConv proxies reported | nightly |
| **V9** 9/10-max | same as V8 | same metrics, seat-reduction 10 → 9 → 6; new risk is only more roots and more dead cards | weekly |

Unit games for the MCCFR core: 2-player Kuhn (value −1/18; Kuhn 1950), 3-player Kuhn (parameterized
equilibrium family: Szafron, Gibson & Sturtevant 2013, AAMAS), Leduc (Southey et al. 2005, UAI). With
3+ players CFR has no Nash guarantee (Abou Risk & Szafron 2010, "Using Counterfactual Regret Minimization
to Create Competitive Multiplayer Poker Agents", AAMAS; 3-player jam/fold: Ganzfried & Sandholm 2008,
AAMAS), and with imperfect recall the usual regret bounds hold only for restricted classes of games
(well-formed and skew well-formed games; Lanctot, Gibson, Burch, Zinkevich & Bowling 2012, "No-Regret
Learning in Extensive-Form Games with Imperfect Recall", ICML), which card-bucket abstractions in general
are not: multiway NashConv is **reported, not gated**.

Exact HU push/fold references (computed, f64, portfolio tables, stacks exclude the ante, SB value in bb
per hand, range % of 1,326 combos; NashConv ≤ 2.4e-8):

| S (bb) | Ante | SB value | Push % | Call % |
|---:|---:|---:|---:|---:|
| 5 | 0 | +0.056201 | 71.48 | 62.07 |
| 10 | 0 | −0.045371 | 58.28 | 37.38 |
| 15 | 0 | −0.127227 | 45.65 | 28.55 |
| 20 | 0 | −0.183190 | 40.24 | 21.73 |
| 10 | 0.125 | −0.052571 | 61.61 | 41.92 |

**Commercial references pitfalls:** HRC/ICMIZER stacks are chips before posting (portfolio (S, a) = HRC
S + a); per-player ante vs BB ante; chipEV mode only; "push up to X bb" charts hide mixing; whether they
apply folded-card removal is unknown (verify when exporting); seat order BU, SB, BB.

**Fixtures** (repo style): `tests/data/pushfold_ref/*.pfref` text (header: game, stacks, ante mode,
terminal model, table sha256, iterations, unit; body: NashConv, gains, values, 169 floats per decision;
under 200 KB for about 20 configs) generated by `tools/pushfold_ref/make_refs.sh` from our exact solver
and portfolio pinned at e5e558b in a clean clone, checked by `check_pfref.py`. HU tables committed
(about 140 KB); 3-way tables and E2|k in gitignored `bench/data` with committed sha256 and a CI check of a
random 1,000-entry subset (MC2t: the per-user cache of mc2t.md §5 instead of `bench/data`; the golden
subsets are committed). Deterministic-mode hashes for Kuhn/Leduc in `tests/fixtures/mccfr/`. An
`mccfr_fixtures` engine id keeps `dump_fixtures` byte-reproducible.

## 7. Architecture and integration

### 7.1 Shared poker core extraction

**MC1** (docs/design/mc1.md; done 2026-12-07): headers stay where they are
(no include changes, hot loops untouched; identical object code). Header and source ownership is listed
once in `CMakeLists.txt` (`GS_PLATFORM_HEADERS`, `GS_POKER_HEADERS`, `GS_*_SOURCES*`).

- `gs_platform` (static): platform, `thread_pool`, `arena`, `build_info`; carries the
  `GPUSOLVER_HAS_*` build definitions (`arena.hpp` needs `GPUSOLVER_HAS_METAL`).
- `gs_poker` (static, links `gs_platform` PUBLIC: platform below poker, never the reverse): `cards`,
  `combos`, `hand_classes`, `range`; added by MC2 (done; mc2.md):
  `hand_eval` (7-card rank over OMPEval, shared with GUI E6; OMPEval PRIVATE, in the .cpp only),
  `hand_indexer` (E14's Waugh `RoundIndexer`, moved from `src/canon`), `showdown` (`build_pots` /
  `settle_pots`: N-seat payoffs with side pots and rake). The equity tables (§4.2) are a library of their
  own on top, `gs_equity` (MC2t, done; mc2t.md): colex addressing, deal counts, the four
  tables, their generators and the on-demand cache.
  `hand_categories` stays in `gpusolver_core` (it includes OMPEval and the `gs::api` category enum; mc1.md
  open question 2, still open).
- `gpusolver_core` links both PUBLIC, so every consumer compiles unchanged.
- **Stays HU:** `isomorphism`/`chance` (M1's chance isomorphism, 2 hand lists), `action_tree`,
  `tree_config`, `tree_layout`, `terminal_eval`, solvers, `node_values`, `pfs_ref`. `ActionTree` /
  `TreeConfig` being HU-only is right for the blueprint's postflop: **reuse, do not fork**.
- Guard (MC1): `gs_core_header_check_*` (`cmake/core_header_check.cmake`) compiles each gs_platform /
  gs_poker header alone and each library source, and fails if an include closure reaches an HU header, a
  header of a higher layer, any other repository file outside `include/` (e.g. `src/core/*.hpp`), or a
  third-party / GPU header (PLAN §10: nothing in the core assumes two players); source `#include` lines
  are also checked as text against an allowlist (the other OS's platform file is only scanned); negative
  fixtures in `tests/core_header_check/`. `gs_core_link_check` links gs_poker alone,
  so a shared-core source calling into the HU engine fails to link. Gate: `bench/solve` S1-S3
  before/after: identical bits, ms/iteration within noise, identical object code (mc1.md §4.1).
- New: `gpusolver_mccfr` (`src/mccfr/`: rule compiler, game, store, traverser, terminals, evaluators),
  `gpusolver_abstraction` (`src/abstraction/`, `tools/abstraction/`), `src/session/mccfr_backend.*`,
  `src/gsol/bp_*.cpp`. MC3 made the rule compiler its own library, `gs_mccfr_rules` (namespace
  `gs::mccfr::rules`, headers `include/gpusolver/mccfr/{rules,preflop_tree}.hpp`): standard library only in
  its headers, no link dependency, its own header guard (mc3.md §2); the engine links it.

### 7.2 gs::api registration and JobCore

- **Registry:** replace the `backend_factory` if-chain by an `EngineEntry` table (`id`, `info()`,
  `estimate()`, `check()`, `make()`, `open(header)`); `engines()` iterates it, `estimate()` dispatches on
  `EngineOptions.engine_id`, `solution_open`/`probe_solution` on the header's engine/version, `check_spot`
  routes on `tree.kind` (`rules` → MCCFR), new additive `check_spot_for(engine_id, spot)`. Pio-form
  `convert_path` returns `kUnsupported` for preflop-rooted spots. Update the two tests asserting
  `engines().size() == 1` and the `engines.json` fixture.
- **Engine ids:** `nlhe_mccfr`; `pushfold_exact` (full-width class CFR for 2-3 seats, a permanent Compare
  oracle); `nlhe_mccfr_stub` (synthetic, W0 stub pattern).
- **Capabilities** (`nlhe_mccfr`): `multiway`, `preflop`, `max_seats = 10`, `isomorphism` (preflop classes
  lossless), `resumable`; `exact_values = false`, `exploitability = false` (true for `pushfold_exact`);
  additive fields `card_abstraction` (the ≈ badge) and `sampled`.
- **Metrics:** cheap `samples`, `avg_pos_regret_mbb` (primary), `pruned_pct`, `ev_seat<s>` (estimates);
  `nashconv_mbb` exact for push/fold N ≤ 3; expensive `hu_subgame_expl_pct` from an eval tool or within
  JobCore's 10% measure budget. Stopping by time or iterations.
- **JobCore (C8) addenda:** one `iterate()` = a round of T traversals per seat (e.g. 2^14), so batch sizing
  works; `iterate()` deterministic in deterministic mode (§3.7); **autosave/checkpoint while Running** at
  batch boundaries for multi-hour runs (today saves are allowed only when Stopped/Finished);
  `value_pass()` = refresh EV estimates or no-op.

### 7.3 Spot schema (C2) and the rule layer

**Changed by the user's decision of 2026-12-07 (§9.1 #8): a new format, gs.spot/2, and gs.spot/1 is
deleted outright** (no converter, no back-compat). The contract is docs/design/spot_v2.md with
`schemas/gs.spot.v2.json`; the semantics of §2.1 are normative there (§5) and executable in
`tools/mccfr/rules_tree.py`. In short:

- `seats[]` (2-10) in postflop action order, the button last (HU: `[BB, SB]`), with `stack`, optional
  `range` and (postflop-rooted) `committed`; canonical position names are derived (spot_v2.md §3).
- `game`: `bb`, `sb`, `chip_unit`, `ante {mode: none / each / bb, amount}`, `rake {pct, cap,
  no_flop_no_drop, cap_tiers}` (cap tiers reserved until the user supplies site structures, §9.1 #3).
- `start.street` `preflop` (everything derived) or a postflop street with board and pot (the HU engine's
  spots, sizes tree unchanged).
- `tree.kind` `rules`: `max_postflop_players`, `preflop` rules (`when` predicates `level`, `level_gte/lte`,
  `facing`, `position`, `seat`, `ip_vs_aggressor`, `in_pot_after_gte/lte`, `limpers_gte`, `callers_gte`,
  `eff_bb_lte/gte`; sizes `Nbb`, `Nx`, `Nc`, `+Mbb/caller`), `open_limps`, `postflop` trees per pot type,
  `leaf_model` (reserved for MC8). Names changed from §2.1: `seat_in` → `seat`, `eff_stack_bb_*` → `eff_bb_*`; added
  `position`, `level_lte`, `in_pot_after_lte`. The capped non-all-in call rule of §2.1 is spot_v2.md §5.3
  rule 5 (golden `v1_3_short_bb` exercises it); rules 4, 6 and 7 cover limps and all-in calls; the tree
  setting `open_limps` (default false: only the SB completes when folded to) is rule 4a.
- The bet abstraction is part of the spot (and its key, version 3); the card abstraction and solver
  parameters go in `engine_json` (mccfr.md §6) and provenance.
- UI presets (open size per seat, 3-bet IP/OOP, 4-bet, limp permission) compile to the normalized rule
  list, which feeds the spot key.
- Until MC0b both versions exist: the code reads v1; v2 is read only by `nlhe_mccfr_stub`, MC3's rule
  compiler (`gs::mccfr::rules::parse_rules_spot`, which the stub now uses too) and the tools.

### 7.4 Solution format (C9) and node paths (C4)

- **gs.sol/2 for blueprints**, same container (contract: gsol_format.md §8). gs.spot/1's deletion means
  gs.sol/1 headers (which embed a v1 spot) cannot stay as they are: **decided (user, 2026-12-07;
  gsol_format.md §8.6 option B):** one gs.sol/2 for every engine, HU included, done with MC0b; gs.sol/1
  reading is deleted with gs.spot/1. Header adds
  `game: "nlhe_preflop"` / `"nlhe_blueprint"`, `seats`, `abstraction {id, fingerprint, file_hint}`,
  `rules_fingerprint`, `seed`, sampling mode. Sections: `tree/v2` (N × i32 commits per node; node kinds
  k-way all-in showdown and flop-root leaf), `strategy/preflop` (169 × (k−1) **f32** per node; `quant`
  gains `f32`), `strategy/<street>/buckets` (per root, node, bucket; chunked), `summary/preflop` (whole
  chart, 6-max (1,125 − 522) × 169 × 4 B = 0.41 MB, always present so the library never opens postflop
  payloads), `state/*` in Full mode (regrets, averages, RNG counters) for resume, optional `ev/preflop`.
  New `SaveMode::kPreflopOnly`. File sizes (average strategy only, f32, k − 1 values per infoset): 6-max
  B = 1,000 is (83,040 − 31,892) × 1,000 × 4 B ≈ 0.20 GB postflop (preflop 0.41 MB); Full adds f32 regrets and
  f64 averages for every infoset-action, 83.2M × 12 B ≈ 1.0 GB, so about 1.2 GB in all (before zstd).
- **Node paths:** the grammar already covers preflop; normal form without `seat:` prefixes (actor implied
  by the tree). Example (bb = 100 chips): `F/F/F/R250/F/C/DQsJh2h/X/B110`. Blinds count as bets: the first
  voluntary raise is `R`, a limp `C`, BB's option `X`, a call of an all-in `C`. For abstracted engines
  `resolved_path` = display path. `ChanceView` gains `cards_per_deal` (done in MC0). Path vectors
  `tests/fixtures/path/preflop/*.json` (`gs.pathvectors/2`, node_paths.md §8).
- Provenance: seed, sampler, deterministic flag, abstraction and table hashes, metrics in explicit units
  (HU `exploitability_pct` is undefined for multiway).

### 7.5 CLI

`isolver`: generic `--engine` and `--engine-json`; `isolver chart <file|live> --path P [--seat S]
[--csv|--json]` (13×13 action frequencies, the cheapest user-visible output); `isolver eval
--hu-subgames N` (T1 panel); `isolver info` prints engine-defined metrics.

### 7.6 GUI

Carries over: StrategyGrid, ActionSummary, ComboDetail, HeatLegend, Sparkline, LineView, the
`values_estimated` badge path; a preflop NodeView is the 169 strategy expanded to 1326 with `present`
masks (the grid model is seat-count-agnostic). NodeView payload at 10 seats stays small (present 13 KB,
reach/ev 53 KB each). New: SpotSelector (`UTG[F] HJ[F] CO[F] BTN[R2.5>] …`, gui.md §2.11), seat-list
grid selector replacing `view.grid.oop/ip`, capability-gated calculation column (metrics from
MetricDef), rules editor via presets, flop picker at the flop root, "≈ abstracted" badge, "Solve
exactly". App-core generalizations: N-seat `Betting` in `node_path.cpp` (or actors/amounts from
`line()`), multiway opponent reach in `hand_math.cpp`, Capabilities read in `job_model`/`workspace`
(no app code reads them today). These files overlap the S2 wave: start after S2 merges.

### 7.7 Database seam

Option MC13 (not needed for the 6-max goal; it builds on the GUI's E7b store, which is done). A blueprint is one solution with many charts: index `summary/preflop` nodes in C11's `nodes` table plus
`engine`, `seats`, `stack_bb`, `rules_fingerprint`; derived exact HU spots link by `derived_from`;
abstractions are content-addressed `gs.abs/1` files; flop canonicalization (1,755) uses the same indexer.

### 7.8 GPU use

| Use | Verdict |
|---|---|
| ES-MCCFR traversal | **No.** Scalar, branchy, random access, tiny per-node work (Pluribus was CPU-only) |
| Exact HU subgame evaluation (T0-T3, "Solve exactly") | Yes, on the existing `hybrid` Metal/CUDA backends |
| Equity tables (3-way tensor generator, combo HU table) | Yes, GEMM-friendly (§4.2) |
| Abstraction k-means | Optional (k ≥ 10,000 or potential-aware EMD); CPU first |
| HU public-chance-sampling trainer | Measured on the CPU (MC15a) and on the GPU hybrid (MC15b, mc15b.md: a GPU PCS step 3.2-4.5× the CPU's on S3, no change of ranking; over up to 64 independent flops no crossover in compute, by construction); for the bucketed blueprint, flops sampled with full width below is a hypothesis for MC11b to measure |

## 8. Work packages, milestones, first workflow

Sizes in agent-cycles (one worktree, one contract, one adversarial review, as gui.md §4).

| ID | Content | Size | Depends | Parallel |
|---|---|---:|---|---|
| MC0 | Contracts: `docs/design/mccfr.md`; gs.spot/2 (§7.3, spot_v2.md); C4, C1, C8, C9 addenda; gs.sol/2 sections; `nlhe_mccfr_stub` + C7 fixtures; tree-count goldens. Written and reviewed 2026-12-07 (docs/design/mc0.md); done when merged | 0.75 | – | with MC1 |
| MC0b | Migrate everything to gs.spot/2 and delete gs.spot/1 (list below); HU solutions move to gs.sol/2 and gs.sol/1 reading is deleted with gs.spot/1 (gsol_format.md §8.6 option B, decided by the user 2026-12-07) | 1.0 (+0.25 gs.sol) | MC0, MC1; after U7 merges | with MC2, MC3, MC4; before MC6, MC7 |
| MC1 | Core split `gs_platform`/`gs_poker`, header guard, bench gate (done 2026-12-07; mc1.md) | 0.5 | – | with MC0 |
| MC2 | Poker core: hand_eval, N-seat showdown (side pots, rake), Waugh indexer (Burnside counts as tests) (done; mc2.md) | 1.0 | MC1 | lane |
| MC2t | Equity tables: f64 HU class + deal counts, combo HU, 3-way tensor + E2\|k via the board-major generator, ColexIndex port, portfolio cross-check (V0) (done; mc2t.md: library `gs_equity`, every V0 table check passed (in CI: the golden subset, the kernel and the heads-up tables; opt-in CTest: the full tables and the portfolio tolerances), generator equal to OMPEval on 20,000 sampled triples) | 0.75 | MC2 | lane |
| MC3 | Rule compiler → N-seat preflop public tree (ids, actors, commits, C4 tokens, terminal kinds, diagnostics, goldens) (done; mc3.md: library `gs_mccfr_rules`, rule 4b limited to limps and checks with open limps off (user decision 2026-12-07: the hybrid), push/fold goldens for 2-10 seats, the stub's tree from the compiler) | 1.0 | MC0, MC1 | lane |
| MC4 | MCCFR core: ES over a `Game` interface, dense Arena store, epoch discounting, SWA + the preflop average pass (§3.5), Philox, Hogwild + deterministic mode, checkpoint state; Kuhn/Leduc; **ES visits/s microbenchmark** (pruning moved to MC10: it is postflop-only and gated by V7). Done (mc4.md): library `gs_mccfr`, measured rates in §3.8 | 1.25 | MC1 | lane |
| MC5 | Exact references: `pushfold_exact` (2-3 seats, compat + exact), N-seat NashConv evaluator (exact 2/3-way, MC 4+), `tools/pushfold_ref` + `.pfref` fixtures | 0.75 | MC2t, MC3 | done (mc5.md) |
| MC6 | Backend, registry table, gs.sol/2, autosave/resume, CLI (`--engine-json`, `chart`) (done; mc6.md: library `gpusolver_mccfr`, engines `nlhe_mccfr` and `pushfold_exact` behind gs::api, gs.sol/2 `nlhe_preflop`, `check_spot` keys preflop spots, `isolver solve` / `chart`, exact heads-up showdowns in expectation, V2 in CTest; review fix round mc6.md §10: V5 ES and V6 reduction / invariant gates in CTest) | 1.25 | MC0, MC0b, MC3, MC4 | done; **V6 at 9-10 seats pending** (the per-seat 1 mbb certification runs on the Linux box when it is idle, user decision 2026-12-08, mc6.md §5.3, §8) |
| MC7 | GUI preflop browser (SpotSelector, seat selector, capability column, presets, app-core N-seat fixes), on the stub first (done: mc7.md) | 1.25 | MC0, MC0b; after S2 | lane |
| MC7b | Saved preflop and blueprint solutions in the GUI (scheduled by the user 2026-12-08, after their review of the merged work; **done 2026-12-09**, mc7b.md). (1) **Bug:** File ▸ Open of a preflop `.isol` shows no solution. `AppModel::open` (src/app/app_model.cpp) creates the window with an empty spot and probes the header on a helper thread, and the Document decides preflop vs heads-up tabs (`ws.preflop()`, apps/isolver/document.cpp) before the probe ends, so the window opens as a heads-up one. Fix: read the header before the window is created (header only). (2) Gate steps that reopen a saved preflop solution and an MC10 blueprint (preflop grid, Spots ▾, a postflop node) from disk; MC7 only browsed solutions solved in the same window (mc7.md §4 item 5). (3) The setup tab's presets have no postflop (they compile to `6max_100bb.ispot`, flops paid at equity); add a "with postflop" option (blueprint presets with `tree.postflop` and the default abstraction) | 0.5 | MC7, MC10 | |
| UA1 | Unified browser, preflop to river in one window (docs/design/unified_app.md §3.1-§3.4; scoped 2026-12-08, §8 recommendations accepted by the user the same day): document kind vs node street, node flags and the live-seat adapter, flop picker, blueprint postflop in the grid, missing-abstraction state **Done 2026-12-09** (ua1.md; merged with MC18, MC8, MC11b). | 2.0-2.5 | MC7b | |
| UA2 | Solve the flop exactly in the GUI (unified_app.md §3.5; takes over MC11's "Solve this spot…"): linked heads-up window, `derived_from`, path translation, Compare across the two solutions, cache by `spot_key` **Done 2026-12-09** (ua2.md; merged with MC11) | 1.0-1.25 | UA1, MC11 | |
| UA3 | One way to start any solve **Done 2026-12-09** (merged; ua3.md, gui_contracts §4.20; GUI gate passes on Linux and macOS) (unified_app.md §3.6): File ▸ New by game, the setup tab's Postflop section, the launch window opening on the game chooser (last kind preselected) | 0.6 | MC7b | |
| MC8 | EQR leaf model; relaxed-cap (3-way) preflop ablation with EQR leaves (scheduled by the user 2026-12-08: after MC7b, UA1, MC18 and MC11b; its result decides MC14) **Done 2026-12-09** (mc8.md §10): the HU gate passes (NashConv 0.35 mbb at 2e9); the cap ablation leaves opens and blind defence within 1-4 % and halves cold-calling flats, the 6-max gain_s gate stays unmeasurable. | 0.75 | MC6 | |
| MC9 | Abstraction pipeline + `gs.abs/1` **Done 2026-12-08** (merged as 7d8d915; branch `mc/mc9-abstraction`; mc9.md: library `gs_abs` with the lookup API for MC10, tool `gsabs`, format gsabs_format.md; exact integer features (river OCHS-8, turn / flop hand-strength histograms), deterministic k-means bitwise identical across thread counts, sampled Lloyd for turn and river; bring-up preset generated on the Mac in 88 s (3 threads; 3.5 min under heavy load) and 3.3 GB; review fix round done (mc9.md §11); the default preset (B = 1,000) is pending on the box. User decisions 2026-12-08 (mc9.md §8): 100 Lloyd updates and blocked-cluster value 0.5 kept for now; the whole ladder (b500 / default / b2000 / b5000) is built on the box; `default.golden` is committed once the default's settings are final) | 1.5 | MC2 | after MC2 |
| MC10 | Postflop in the blueprint: per-root HU subtrees via `TreeConfig`/`ActionTree`, node × bucket index, turn/river dealing and bucket lookups in the traversal, negative-regret pruning (§3.4), bucket sections, NodeView expansion, tree-parity tests (V3 precondition). Done (merged as 2d57952 from branch `mc/mc10-postflop`) (mc10.md): projection `spot::postflop_root_spot` + `spot::compile` per (entry, pot, stack), 6-max config B 49 roots / 16 templates / 25,372 postflop decisions / 66.2M infoset-actions / 0.82 GB at B = 1,000; 380-850k MCCFR iterations/s on the box (16 threads), regret proxies falling 12× in 49M iterations; pruning implemented, default off (c = 10³ prunes nothing that early; V7 decides); gs.sol/2 `nlhe_blueprint`; API / CLI browse postflop nodes with per-combo buckets | 1.5 | MC6, MC9 | |
| MC11 | HU bridge: projection (and `Solution::project` in the API, unified_app.md §3.5), T1/T2/T3 harness, `isolver eval`; the GUI's "Solve this spot…" moves to UA2 **Done 2026-12-09** (merged with UA2; mc11.md: `Solution::project`, `provenance.derived_from`, path translation, `Solution::evaluate_flop`, `isolver eval`); the panel runs are pending. | 1.0 | MC10 | |
| MC11b | T0 bucket-tied vector-CFR mode in the exact engine. User leaning (2026-12-08, §9.1 #13): the blueprint's heads-up postflop is trained this way, full width over MC9's buckets, with flop sampling only if memory forces it; MC11b measures both before the choice is final, and its bucket-ladder comparison (200 to 20k per street, §5.2; 10k and 20k added by the user 2026-12-08, with new presets b10000 / b20000) also measures MC9's 100 Lloyd updates and blocked-cluster value 0.5 (mc9.md §8) **Code done 2026-12-09** (mc11b.md); the bucket-ladder measurement is pending. | 1.25 | MC9 | with MC10 |
| MC11c | **Full-width blueprint trainer** (**step 1 code done 2026-12-09**, review fixes mc11c.md §9; mc11c.md: the measures and the harness, `mc11c_converge`; exact abstract-game bounds on a reduced K-flop HU blueprint by the flop-set evaluator, strategy / EV distances and seed spread, ES curves on push/fold, HU preflop with EQR leaves and the reduced blueprint; long reference runs deferred, mc11c.md §6; the full-width trainer itself is the next step; **step 2 done and merged 2026-12-10** (`mc/mc11c-fw`): `mc11c_converge --trainer fw`, preflop class CFR coupled at every heads-up flop root to MC11b's T0 full width, CPU and CUDA hybrid engines, mc11c.md §10; measured (§10.9.5): on the class games (a), (b) two to three orders of magnitude faster than ES to the exact references' tolerance; on the reduced blueprint (c) K = 1 at 1,000 buckets not faster: ES leads on the abstract IR bound at every budget to 30 min, fw matches ES's distance to the reference after about 30 min on the CPU, deterministically; (d) needs flop sampling and is rebuild-bound; the CUDA curve (1.6x the iterations) reaches the same IR plateau, 104 - 111 mbb against ES's 90 - 95) (added by the user 2026-12-09; purpose restated by the user the same day: **speed up preflop convergence compared with ES-MCCFR**, at the same abstraction; it does not reduce abstraction loss, which MC11b's ladder measured at 7-14 % pot on S3 for 20k-500 buckets and which both trainers share). Decisive measurement: ES vs full width on one HU blueprint and abstraction, against wall time, by exploitability in the abstract game (exact best response over buckets) and preflop strategy / EV distance to a long reference run; the real-game exploitability is floored by the abstraction and cannot rank the two. train the whole blueprint full width instead of ES sampling, so near-indifferent edge hands stop depending on which deals were sampled. Preflop as vector-form CFR over the 169 hand classes per seat (card removal between players as in mccfr.md §2.3; folded hands dead), coupled at every heads-up flop root to MC11b's T0 full-width postflop over shared buckets (strategy and regret per node x bucket, shared across boards), on the GPU (CUDA; Metal later), with flop sampling below the preflop only if memory forces it (MC11b's measurement decides). Multiway flop leaves stay at equity, or EQR with MC8. Gates: matches ES blueprints within their noise on the 6-max 100bb tree; per-hand stability across runs (the edge hands ES leaves noisy); MC11's per-root exact checks; HU push/fold and HU preflop-with-leaves exact references unchanged | 1.5-2.0 | MC11b (and its measurements), MC10, MC11 for the root checks | after MC11 / UA2 |
| MC19 | **Trustworthy preflop EVs** (added by the user 2026-12-09, after the browser's action EVs contradicted the strategies). Measured on a 2-minute 6-max solve, BB vs a BTN open: at the default 65,536 value deals AA's 3-bet read +0.5bb (+9.7 at 2M deals), JJ's -0.9 (+2.2), KK's 3-bet below its call; at 2M deals the values order and agree with the strategy, but a root query takes 14 s. Causes (nlhe_engine.cpp node_values): uniform deals weighted by the others' reach (few useful samples per class at deep nodes) and one sampled line below the node (often a 100bb all-in). Fix: (1) expectation over the policy below the node (the preflop subtree enumerated, equity leaves exact; blueprints still sample the postflop); (2) per actor class, the other seats dealt in proportion to their reach to the node (importance sampling, card removal kept); (3) adaptive deals to a per-class standard-error target under a time cap, SEs served with the values and shown in the app (EVs above the threshold greyed); (4) values served for opened files whenever the policy is usable (today a blueprint without its cached abstraction serves none). Gates: exact class EVs of HU push/fold (pushfold_exact) and of a small exact HU preflop game with equity leaves; on 6-max, played actions' EVs within their SE of the best action; root and deep-node query times. **Built 2026-12-09 (mc19.md; review fixes §6: the heads-up combo shortcut only in two-seat games, no error from a few samples, a 3-way exactness test, a deterministic gate)** **Done 2026-12-09** (mc19.md). | 0.5 | MC6, MC10 | with MC11 / UA2 |
| UA4 | **3-way postflop in the app** (with MC14) **Done 2026-12-10** (merged as 823eeb0; ua4.md, gui_contracts §4.21; GUI gate passes on Linux and macOS): the browser at 3-way postflop nodes (three seat panels and ranges, 3-way equity and EV per seat, the "≈ abstracted" badge; the live-seat adapter of UA1 generalized from 2 to 3 seats where heads-up-only views fall back or say why: Compare Nodes works seat by seat; Runouts, the runout strip, node locking and exact flop solves stay off in 3-way pots with the reason, runouts per seat pair not built); File ▸ New gains "NLHE 3-way postflop" (board, three ranges, stacks, bet menu) with UA3's game chooser; gate steps browsing a 3-way blueprint pot and a standalone 3-way solve | 1.0 | MC14, UA1, UA3 | after MC14 |
| UA5 | **Custom rake structures in the app** (added by the user 2026-12-09; unified_app.md §3.8): un-reserve `game.rake.cap_tiers` (core and `nlhe_mccfr` settlement already support tiers), a rake editor with tiers by players dealt or who saw the flop, named structures, the heads-up tab's "from structure" picker **Done 2026-12-10** (merged as 4d918fb; ua5.md, gui_contracts §4.22; GUI gate passes on Linux and macOS) | 0.75 | UA3, MC14 | after UA3 |
| UA6 | **Stable layout while solving** (added by the user 2026-12-09; unified_app.md §3.9): live numbers never move or resize the layout (reserved widths, tabular digits, fixed decimals), with a geometry gate **Done 2026-12-10** (merged as 4d918fb; ua6.md, gui_contracts §4.23; GUI gate passes on Linux and macOS with the gate fix on `fix/ua6-macos-gate`) | 0.5 | UA3, MC18 GUI | after UA3 |
| UA7 | **Configure and build postflop abstractions in the app** (added by the user 2026-12-09; unified_app.md §3.10): an abstraction library, custom buckets per street with estimates, and in-app background builds **Done, merged 2026-12-11** (ddef5b48) (2026-12-10; ua7.md, gui_contracts §4.24): library sheet, custom builds with time / memory / file / store estimates, background builds with progress, ETA, cancel and notification, Build / Find / Cancel in the Postflop section; bring-up still bit-for-bit, GUI gate 0 failures on Linux and macOS; review fixes in (closing the last window asks before cancelling a build, a later choice wins over Use when built, no second build of a preset gsabs is building; ua7.md §8.5) | 0.75 | UA3 | after UA3 |
| MC12a | LBR for HU blueprints (V7) **Done 2026-12-09** (merged) (mc12a.md: `nlhe::local_best_response`, `Solution::lbr` with report `gs.lbr/1`, tool `mc12a_lbr`; exact against push/fold best responses and below MC11 T1 on a flop subgame; review fixes in mc12a.md §6a). V7's headline is preflop `lbr` with `calling_range` (the paper's variant is reported too). The HU 100 bb curve run is pending. | 0.5 | MC10 | with MC11 |
| MC12b | AIVAT head-to-head, multiway LBR **Done, merged 2026-12-11** (66ed2a30) (mc12b.md: `nlhe::head_to_head` / `Solution::head_to_head` with report `gs.h2h/1`, multiway `Solution::lbr`, tool `mc12a_lbr` train/h2h; AIVAT unbiased in every check, with and without rake, variance factor 4-150, 14.2 on the 6-max example; the multiway LBR's realized push/fold policy within 0.006 bb of the exact best response, heads-up and through the seat reduction; review fixes in mc12b.md §9a) | 0.5 | MC12a | |
| *MC16* | *Deferred (user, 2026-12-09): 9/10-max scale-out and profiling. Push/fold at 9-10 seats (MC5/MC6) is unaffected; this is the full-ring postflop blueprint* | 0.75 | MC10 | |
| MC17 | 6-max production run, V8 report (per-root T1, T3, seat reduction, chart comparison) | 0.5 | MC11, MC12b | |
| MC18 | **Preflop node locking** (added to the roadmap by the user 2026-12-08, for exploitative preflop: e.g. a pool that folds too little to 3-bets, so 3-bets go bigger and more linear and defence narrower). Engine: `nlhe_mccfr` accepts the E10 lock contract (`check_locks` / `apply_locks` / `clear_locks` / `get_locks`, gs.locks/1) at preflop decision nodes, per hand class (169, expanded to 1,326 with the class mask) or per combo; ES samples the locked seat's action from the lock and skips regret and average updates at locked infosets (the average there is the lock); locks are saved in the `.isol` and restored on continue; deterministic mode stays reproducible; `adjust_lock_strategy`-style frequency locks ("fold 40% to a 3-bet", distributed over classes by the current strategy's order) for pool tendencies; blueprint postflop (bucket) nodes not lockable in v1. Reports: per-seat EV of the locked solve against the unlocked one (the exploit's value). GUI: U11's locking UI on preflop nodes (seat-aware, 169-class grid), `node_locking` reported per node (unified_app.md §3.2). Validation: lock one side of HU and 3-way push/fold and check the other side's strategy and EV against an exact best response (MC5's `pushfold_exact` / NashConv evaluator); lock-then-unlock reproduces the unlocked solve's statistics **Engine part done 2026-12-09** (mc18.md). **GUI part done 2026-12-09** (mc18.md §8: seat-aware class editor, per-node gate by `flags.locks`, gains, Stop on a seat's gain, the exploit's value, locks through save and continue). | 1.0 | MC6, E10 (contract), U11 (GUI); UA1 for per-node flags | |
| *MC13* | *Option: store / database seam (builds on the GUI's E7b, done; not needed for the 6-max goal)* | 0.75 | MC6, E7b | |
| *MC9g* | *Option: GPU k-means/features* | 0.75 | MC9 | |
| MC14 | **3-way postflop, abstracted** (made a goal by the user 2026-12-09: "We want three way post flop as an end to itself though, not only for preflop"; abstracted is enough, no exact 3-way engine). The MCCFR engine plays flop, turn and river with 3 players over MC9's card buckets: an N-seat postflop tree builder (bet menus per street, raise cap, all-in rules; coarse by default: one bet size, raises all-in, as §2.5's first row), N-way showdowns with side pots and rake on the real cards (ES deals real cards; buckets only tie infosets), storage per (node, bucket) as MC10. Two uses: (a) in the blueprint, `max_postflop_players` 3 with postflop entries matching 3-way roots (today they are refused); (b) **standalone 3-way spots**: a gs.spot/2 that starts on the flop with 3 seats, their ranges, board, stacks and pot, solved by nlhe_mccfr (one flop: finer buckets or exact flop combos where memory allows). Quality without an equilibrium guarantee: each seat's best-response gain (exact on small rivers, sampled LBR-style elsewhere), stability across seeds, and the 2-player special case matching the HU blueprint. MC8's cap ablation still reports how much 3-way pots move preflop ranges, but no longer decides MC14. **Done 2026-12-09** (merged) (mc14.md): N-seat builder, three-way blueprint roots, standalone spots checked, estimated and solved by the mc14_threeway tool; after review (mc14.md §13) standalone spots also build, solve, save (`nlhe_postflop3`) and open through the API. Pending: long runs, LBR for the blueprint's three-way pots, finer per-flop buckets | 2.0-2.5 | MC10, MC9, MC8 (cap 3 rules) | with MC11c |
| MC15a | PCS vs ES A/B on exact HU postflop: PCS training mode in the CPU engine (`CpuSolverOptions::sampling`), `HuPostflopGame` (the engine's tree as an MCCFR game), `bench/pcs_es_ab`, measurements on S1-S3 (done 2026-12-07, review fixes 2026-12-08; mc15a.md: vector beats ES by 300-1,200× on S2, full width beats PCS; recommendation: vector HU postflop trainer, ES for preflop and multiway; for many-flop trees "flops sampled, full width below" is a hypothesis for MC11b / MC10 to measure) | 0.75 | MC4 | with M1a, MC0b |
| MC15b | PCS on the GPU and the GPU A/B: sampled training on the hybrid (active lists of drawn device boards on the existing CUDA / Metal river kernels, per-board catch-up factors), `pcs_es_ab` GPU methods, `bench/pcs_multiflop` (K canonical flops below a chance root), measurements on S2-S3 (box CUDA, Mac Metal) and K = 1-64, paged K = 64 (done 2026-12-08, review fixes 2026-12-08; mc15b.md: GPU moves every vector method alike, full width stays ahead; across independent flops no crossover in compute, by construction; paging a flop per draw costs more than training it; all-flop lossless state 0.63-270 TiB; recommendation: GPU full width per flop; for the blueprint a bucketed vector trainer, sampling the flops with full width below as the hypothesis for MC11b to measure) | 1.0 | MC15a | with MC6, MC7 |
| *MC15* | *Option; the lossless GPU PCS kernel is done (MC15b). Decided (user, 2026-12-08, §9.1 #13): it stays an option, folded into MC11b (the bucketed gather/scatter on the device and the flop-level draw)* | 0.5-1.0 (the remainder) | MC15b, MC11b | |
| MC20a | **Capped raises** (reported by the user 2026-12-12: in rules trees a cold 4-bet could only fold or jam, a squeeze only jam): the rules-tree setting `tree.capped_raises` (`"allin"`, the default when absent and the rule before; `"rules"`: a capped actor also raises its matching rule's sizes, calls stay capped, so no multiway flop) in the rule compiler, the reference interpreter, the schema, the fuzzes and the goldens (`*_capped_rules`); spot keys of existing spots unchanged (the member is normalized only when `"rules"`). 6-max 100bb blueprint profile: 522 → 1,596 decisions, 49 → 144 flop roots (docs/design/mc20a.md) | 0.25 | MC3 | |
| MC20b | Builder sizes in the app: SB / BB / IP 3-bets, squeeze, cold 4-bet, per-position opens, several sizes per node; presets and new documents write `capped_raises: "rules"` **Done 2026-12-12** (mc20b.md: list fields in Opens / 3-bets / 4-bets groups, defaults SB 4x / BB 5x / IP 3x, squeeze 4.5x+2.5bb/caller, 4-bets 2.2x IP / 2.5x OOP / 2.4x cold; the "Third player" choice; old seven-rule spots still the standard profile; 6-max preset 1,596 decisions, 144 flop roots, estimate 7.1 MB preflop / 1.31 GB with postflop) | 0.5 | MC20a | |
| MC21a | **Done (2026-12-12).** Per-node and pattern preflop tree edits (`tree.edits` on rules trees: `set_menu`, `add_size`, `remove_action`; `at` as an edit selector, `when` with the new predicates `aggressor_position` and `opener_position`): contract (spot_v2.md §5.9, node_paths.md §9, schema), the reference interpreter, the rule compiler (one pass, provenance, edit statuses), normalization and spot keys (no edits = the same tree and key), the goldens, compiler_diff and the property fuzz with random edits, `describe_tree` / `spot_outline` for preflop-rooted spots (docs/design/mc21.md) | 1.5 | MC20a | with MC20b |
| MC21b | **Done (2026-12-12).** Preflop Tree Editor window (model, controller, view), setup-tab row and field marks, stale prompts and re-anchoring, preset and seat-count prompts, browser "Edit this spot…", spot-list titles with sizes, the app's `pushfold_exact` routing of edited spots, gate steps (mc21.md §8, §14) | 1.25 | MC21a, MC20b | |
| *MC21c* | *Option: named edit sets, "in this line" scopes beyond one anchor, `pushfold_exact` routing by the compiled tree* | *0.5* | MC21b | |

**Milestones and their gates:**

| Milestone | Packages | Gate (stages of §6) | Cycles |
|---|---|---|---|
| M0 foundations | MC0, MC1, MC2, MC4 microbench | bench/solve unchanged; measured ES visits/s replaces §3.8 estimates | ≈ 2 critical path |
| M1a exact push/fold charts | MC2t, MC3 (push/fold), MC5; charts as text/CSV from `tools/pushfold_ref` (the `isolver chart` command and the `pushfold_exact` engine registration come with MC6) | V0, V1, V5 compat | ≈ 2.5 serial. **Status (2026-12-07): delivered on branch `mc/mc5-exact-refs`, pending the MC2t and MC5 merges.** Charts for heads-up and 3-handed (true card removal and the chart convention), 5-25 bb, no ante, are in `docs/charts/pushfold/`, with NashConv ≤ 1e-7 bb at every depth (after the MC5 fix round). V1 is reproduced exactly. V5 compat is within 0.044 pp of the portfolio. True card removal against the chart convention differs by up to 2.7 pp (mc5.md §6-7) |
| M1 MCCFR push/fold 2-10 seats | MC4, MC6 (MC7 lands when S2 has merged; it does not gate M1) | V2, V5 ES, V6 | ≈ 3.25 critical path plus any wait for U7: MC0 → MC0b (with the gs.sol fold) → MC6 is 3.25 and MC0b cannot start before U7 merges; MC0 → MC3 → MC6, MC1 → MC4 → MC6 and MC1 → MC2 → MC2t → MC5 are each 3.0. **Status (2026-12-08): delivered on branch `mc/mc6-backend` (mc6.md §5) except V6's per-seat certification at 9-10 seats, which is pending (it waits for the Linux box); V6's reduction tests, seat-permutation and zero-sum invariants are CTest gates since the review fix round (mc6.md §5.4, §10).** V2 holds (heads-up 10 bb at 1e7: NashConv 1.5e-4 bb, \|value − v*\| 6e-5; 5-20 bb and ante alike; deterministic hashes equal at 1/4/12 threads and across a checkpoint). V5 ES holds in compat mode (≤ 2.8e-4 at 1e7 on every configuration); exact mode converges more slowly (0.7-3.4e-3 at 1e7, 3.8e-4 at 1e8 on 10/10/10). V6 (10 bb, true game, sampled evaluator): met at 6-max (every seat's gain bound ≤ 0.54 mbb at 2^31 deals; NashConv about 0.3 mbb in total); at 9 and 10 seats the strategies converge (plug-in NashConv after 1e9 iterations 4.7 and 7.5 mbb) but the per-seat 1 mbb bound is not certified at 2^26 deals, and the larger evaluations (about 2^31 deals, 10-25 h each on the Mac) wait for the Linux box (mc6.md §5.3, §8 #3) |
| M2 100bb preflop, EQR leaves | MC8 (+ MC7 for browsing) | HU leaf preflop within 0.5 mbb of full width; 6-max gain_s ≤ 5 mbb; cap ablation reported → MC14 decision | +0.75 |
| **M3 HU blueprint (validated heads-up)** | MC9, MC10, MC11, MC11b, MC12a | V3, V4, V7 | +5.5 (sum) |
| M4 6-max blueprint | MC12b, MC17 | V8 | +1.0 |
| *M5 full ring (deferred by the user 2026-12-09)* | MC16 | V9 | +0.75 |

Core total ≈ 17.75 cycles excluding the options (review: MC10 1.25 → 1.5 and pruning moved into it; MC12
split into MC12a/b; MC13 made an option; MC17 added for the 6-max run and report; MC0 added MC0b, 1.25 with
the gs.sol fold). Critical path to M3: MC0 (0.75) → MC0b (1.25) → MC6 (1.25) → MC10 (1.5) → MC11 (1.0) ≈ 5.75
cycles plus any wait for U7 (MC1 (0.5) → MC4 (1.25) → MC6 is 0.25 shorter); MC1 → MC2 → MC9 (3.0) runs
alongside and is ready when MC6 is. **MC2, MC3 and MC4 need neither U7 nor MC0b:** they start as soon as MC0
(MC3) and MC1 (MC2, MC4) merge, in parallel with MC0b. MC7 depends on S2, which is outside this plan: if S2 slips, only
the browser slips.

**MC0b, the gs.spot/1 → gs.spot/2 migration (added by MC0, user decision §9.1 #8).** **Done 2026-12-07**
(branch `mc/mc0b-format-v2`, docs/design/mc0b.md: what changed, deviations from the list below, tests and the
bench comparison). Order: after the
GUI package U7 (range explorer; it edits the app core's spot handling) has merged, and after MC1 (both touch
CMake); before MC6 (the registry routes engines on gs.spot/2) and MC7 (the browser opens v2 documents).
MC2, MC3 and MC4 do not wait: MC3 compiles the `tree` object of a gs.spot/2 spot and is tested against the
goldens, MC2 and MC4 touch no spot code.
Approach: change the JSON layer only. The internal structs (`SpotSpec`, `TreeConfig`, the sizes grammar)
stay; `check_spot` parses a postflop-rooted gs.spot/2 (spot_v2.md §6 mapping) into them, refuses gs.spot/1
with `kFormat` ("gs.spot/1 is no longer supported"), and computes key version 3; preflop-rooted spots get a
diagnostics pass and are routed to the MCCFR engines (which MC6 registers). Files, about 104 outside docs (the union of
`git grep -l 'gs\.spot/1\|gs\.spotdoc/1'` and `git grep -l '"players"'`, which finds v1-shaped spots without
the schema string; re-derive both at the start of MC0b):

| Area | Files | Change |
|---|---|---|
| Spot layer | `src/spot/{spot,canonical,pio_config,engine,spot_key_v2}.{hpp,cpp}`, `src/spot/README.md`, `src/api/spot_api.cpp`, `src/canon/canon_api.cpp`, `include/gpusolver/api/{types,canon,poker}.hpp` (comments, `SpotKeyV2` → version 3), `include/gpusolver/tree_config.hpp` (comment) | parse / normalize / key the v2 spot; delete the v1 parser and keys 1 and 2 |
| Engines, files | `src/api/stub/stub_game.cpp` (+ `stub_backend`), `src/api/v02_queries.hpp`, `src/session/{hu_spot.hpp,json_lite.hpp,solve_backend.hpp,hu_backend.cpp}`, `src/gsol/{gsol,hu_spot,hu_solution}.{hpp,cpp}`, `src/store/{library,search}` | v2 input; the gs.sol header spot (gsol_format.md §8.6); index key version 3 and a rescan |
| App core and app | `src/app/{format,solution_loader,solution_sheet,spot_document,spot_setup,spot_templates,tree_tab_model,views,workspace}`, `apps/isolver/{main,gate,gate_e2e,gate_perf,gate_tree,tree_tab}.cpp`, `apps/isolver/ui/tree_tab.slint` (two tooltips) | gs.spotdoc/2 documents, the fallback spot and templates, paste / copy JSON |
| CLI, tools, bench | `tools/isolver/{main,cmd_check,cmd_info,cmd_pio,cmd_solve,engine_opts}`, `tools/schemas/{validate,canonicalize}.py` (fold `validate_v2.py` in), `tools/gsol_golden/*`, `bench/solve.cpp` | v2 spots; `pio` import writes v2 |
| Schemas, fixtures | delete `schemas/gs.spot.v1.json`, `gs.spotdoc.v1.json`; `schemas/examples/*.ispot` replaced by `examples/v2/`; `schemas/{README.md,diagnostics.md,gs.store.v1.json,gs.index.v1.sql}`; `tests/fixtures/spot/*.json`, `tests/fixtures/store/*`, `tests/fixtures/gsol/*` (regenerated) | goldens in v2 |
| Tests | about 20 in `tests/api` (inline spots, `test_paths.cpp` included: move them onto `tests/api/test_spot_util.hpp` helpers first), 8 in `tests/app`, `tests/cli/isolver_test.cmake`, `cmake/GpusolverAPI.cmake` | v2 inputs; v1 refusal tests |
| Docs | C2 references in gui.md, gui_contracts.md, spot_adapter.md, gsol_format.md, README.md | point to spot_v2.md |

Risks: the HU engine's numbers must not move (S3/S4 canonical fixtures change text, never the tree:
compare tree fingerprints and a short solve before and after); the user's existing `.ispot` and `.isol`
files stop opening (accepted with #8; the app says so in its error). Doing the gs.sol/2 HU fold in the
same package avoids a second break and the interim state in which gs.sol/1 headers hold a spot no parser
reads.

**Suggested first workflow:** MC0 ∥ MC1 (contracts and the split, no engine code), then four lanes in
separate worktrees: MC2 (+ MC2t), MC3, MC4 (with the microbenchmark as its first deliverable), and MC0b as
soon as U7 has merged (MC7 on the stub follows MC0b, and only after S2 merges; until then the fourth lane is
MC2t). The Monte Carlo lanes MC3 and MC4 (and MC2) do not wait for U7 or MC0b. Then MC5 and MC6
integrate into M1a/M1. MC9 starts when MC2 merges, so the abstraction pipeline is ready by the time M2
closes.

**MC6 merge notes (from the MC2, MC3 and MC4 merge, 2026-12-07).** Collected from mc2.md §8, mc3.md §7 and
mc4.md §7 (the details are there):

- **Tree.** Build the NLHE `Game` over MC3's `PreflopTree` directly and retire the stub's `McTree`:
  decisions → `PublicNode` with 169 classes, `exited` = the folded seats (`~live_mask`), fold and all-in
  terminals and flop roots → terminals or chance nodes, utilities from `commit()` + `dead()`. Number every
  preflop node first, then each flop root's postflop subtree, so store order equals tree/v2 order (the
  benchmark game does not). Write and check `tree/v2` with `tree_v2_bytes` / `fnv1a64`.
- **Names.** The conversion code sees `gs::mccfr::rules::NodeKind` (MC3), `gs::mccfr::NodeKind` (MC4) and,
  with postflop, `gs::NodeKind` (the HU `ActionTree`): write `rules::NodeKind` and `mccfr::NodeKind` in full.
  The first translation unit that sees both seat limits adds
  `static_assert(gs::mccfr::rules::kMaxSeats == gs::kMaxSeats)` (rules.hpp stays standard-library-only).
- **Terminals.** Route every fold and all-in terminal through `gs::settle_pots` (antes in `dead`, `saw_flop`,
  `players_saw_flop`, the traverser's `net`), one `BoardEval` per deal for every live seat; the benchmark's
  own side-pot code is not the rule (no rake, no odd chips).
- **Diagnostics.** `check_spot`'s preflop diagnostics go through `parse_rules_spot` + `compile` (never throws,
  small stack: a GUI worker may run it on rules-editor input).
- **State and options.** `TrainerState` and `Store::export_*` map to gs.sol/2's `state` header and `state/*`
  sections; `avg_pos_regret_mbb` = 1000 / bb × mean of `Trainer::avg_pos_regret()`; `samples` =
  `iteration() × num_players()`. `estimate()` reports `StoreLayout::of(tree).bytes` (the stub's 12 B per
  infoset-action fixtures regenerate). The options schema follows mc4.md open question 1 (average-pass
  interval). The weighted-range sampler (rejection, mccfr.md §2.2) belongs to the NLHE game.
- **Engine.** Keep the NLHE game in a library of its own (`gs_mccfr` turns FP contraction off in every
  target that links it); `Trainer::set_pool` changes threads between rounds; log
  `Trainer::swa_multiparty_nodes()` at build, and use the pass where an SWA node has no other player in.

## 9. Risks and open questions for the user

### 9.1 Decisions needed

1. **Strict cap or limited 3-way postflop?** Strict (v1 recommendation) forces the blinds to fold or jam
   against open + cold call. Coarse 3-way SRP option: +0.7 GB / about 2-5× compute for 6-max, no exact
   reference. Proposed: decide after the M2 ablation. **Open (after M2).**
2. **Card-removal reference for 6-max:** true game (folded hands dead; recommended default) with an
   `independent_classes` validation mode, or the portfolio/chart convention? Measured differences up to
   1.9 pp (HU after folders) and 3.7 pp (3-way).
   **Decided (user, 2026-12-07): true card removal (folded hands dead) is the reference.**
   `independent_classes` stays a validation option (mccfr.md §2.3), never part of the spot.
3. **Game defaults for the first 6-max blueprint:** stack depth, blinds, ante structure (per-player vs BB
   ante), open size (2.5 vs 2.2-2.3bb), SB limp, rake structure and cap tiers.
   **Decided (user, 2026-12-07): 100bb, blinds 0.5/1, no ante, open 2.5bb, SB limping included** (the §2.2
   profile; `schemas/examples/v2/6max_100bb.ispot`, golden `v1_6_100bb`). **Rake: the reference is
   rake-free**; low- and high-rake online structures come later, copied from reference solutions the user
   will supply (the structures are user input; gs.spot/2 reserves `rake.cap_tiers` for them).
   **Rake structures (user, 2026-12-07):** low stakes (50NL): 5 %, cap 4bb (chosen over 25NL's 5 % / 8bb);
   high stakes (500NL): 5 %, cap 0.6bb. Conventions assumed until the user says otherwise (mc2.md §7): no flop, no drop; one cap whatever
   the number of players (no tiers); rake not rounded; multiway rake spread over the pots by size. Three
   configurations for the 100bb runs: rake-free (reference), `{pct: 0.05, cap: 4}` and `{pct: 0.05, cap: 0.6}`
   (in bb).
4. **Preflop size variants** per level (flop roots, memory and time grow about linearly: 49 → 225 roots
   with 2 sizes). **Open** (the goldens pin both: `v1_6_100bb` and `v1_2sizes_6_100bb`).
5. **Compute budget and buckets:** hours (B = 1,000, 1.5-5 h estimated) or days (B = 2,000-5,000, richer
   trees)? May long runs and a 16-thread benchmark use the Linux box (needs your OK)?
   **Decided (user, 2026-12-07): runs of hours to days are fine; long runs and benchmarks use the Linux
   box.** The bucket count (B) itself is still chosen after M2 / MC9 measurements. (MC4 measured the
   throughput: about 8-13 min per 1e9 iterations of the 6-max B = 1,000 blueprint, §3.8; mc4.md open
   question 2.)
6. **"Reasonably good" targets** of §0: accept as a provisional starting point, or supply absolute numbers?
   **Open.**
7. **Determinism contract:** Hogwild (statistical, bitwise at 1 thread) for blueprints and bitwise
   batch-synchronous mode for small games and tests, with C8 amended accordingly?
   **Decided (user, 2026-12-07): yes, both modes.** Contract: mccfr.md §4 (`mode: hogwild |
   deterministic`), C8 amended in jobcore.md §9 and mccfr.md §8.
8. **Formats:** redesign the reserved `rules` kind inside gs.spot/1 and widen maxItems to 10 (additive),
   or gs.spot/2? gs.sol version 2 for blueprints (HU stays v1) with f32 strategies by default?
   **Decided (user, 2026-12-07): a new spot format gs.spot/2, a clean redesign; gs.spot/1 support is
   deleted outright (no converter, no back-compat).** Contract spot_v2.md; migration package MC0b (§8).
   gs.sol: blueprints get gs.sol/2 (gsol_format.md §8, f32 strategies by default). Whether heads-up
   postflop solutions fold into gs.sol/2 too was left open by MC0. **Decided (user, 2026-12-07):
   gsol_format.md §8.6 option B, one gs.sol/2 for every engine;** HU solutions move to gs.sol/2 in MC0b
   (+0.25 cycle, goldens regenerated) and gs.sol/1 reading is deleted with gs.spot/1 (existing `.isol`
   files stop opening, as with #8).
9. **Postflop bet abstraction restricted to the `sizes` grammar** (needed for exact measurement; rules out
   arbitrary per-node menus)? **Open** (gs.spot/2 assumes yes: `rules.postflop` holds sizes trees).
10. **External references:** do you have HRC/ICMIZER exports (3/6/9-handed chipEV, which ante structure,
    folded-card removal on or off)? Which 6-max/full-ring preflop solutions do you trust for loose
    comparison? May `tools/pushfold_ref` build portfolio at e5e558b in a scratch clone?
    **Decided in part (user, 2026-12-07): the user will find some external references (simple preflop
    solutions); none is available yet.** V5's chart comparisons wait for them. **The portfolio question is
    decided (user, 2026-12-07):** `tools/pushfold_ref` builds and runs the portfolio at e5e558b in a scratch
    clone, which is never modified (mc5.md §7, §10).
11. **Browser:** blueprint postflop by default with "≈" and "Solve exactly", or automatic exact
    re-solve? Which roots and flop subset to precompute? **Resolved 2026-12-08 (user, unified_app.md §8 #4): blueprint by default with "≈" and Solve exactly
    on demand, cached; precomputing common flops is a later option.**
12. **Schedule:** M1a (exact push/fold charts) first, as proposed? Preflop GUI after S2, in the document
    window or the Study scene (gui.md §2.11)? Nightly validation on GitHub Actions (CPU, 6 h limit) or
    the Linux box?
    **Decided (user, 2026-12-07): the order as proposed, M1a (exact push/fold charts) first.** Where
    nightly validation runs is still open. **Decided (user, 2026-12-08): the preflop browser stays in the
    document window for now** (mc7.md §9 question 1; a Study window can host its strip later).
13. **PCS on the GPU deferred:** you listed public chance sampling "where it fits the GPU path"; this
    plan trains on the CPU in v1 and keeps the HU PCS trainer as option MC15 (it does not extend to
    multiway joint hands). Accept, or pull MC15 into M3?
    **Decided (user, 2026-12-06): A/B test it.** PCS gets a measured A/B against ES on heads-up postflop
    spots that have exact references (exploitability vs compute time, measured with the exact engine),
    in NLHE (MC15) and PLO (PL14). ES stays the engine for preflop and multiway; whether the HU postflop
    trainer is PCS is decided by that result. When the A/B runs is part of the full plan.
    **Result (MC15a, 2026-12-07, mc15a.md):** criterion fixed in advance, PCS's best draw against ES's best
    configuration on S2 (turn) and S3 (flop), 16 threads on the Linux box. PCS wins: S2 0.5% / 0.1% pot in
    0.040 / 0.185 s against 12.2 / 222 s for ES (after the review's fix: PCS's river work had run in one task);
    S3 0.5% / 0.1% in 28 / 164 s (turns sampled, every river) while ES reached 2.7% pot in 15 minutes; memory
    no larger. Full width beats PCS (S3 0.1% in 128 s; S2 2.6× / 5.2×) and stays the exact solver.
    Recommendation: HU postflop trains with the vector engine (full width per subgame), ES for preflop and
    multiway; for many-flop trees with MC11b's buckets, sampling flops with full width below is a hypothesis
    to measure there (larger draws beat smaller ones on both spots), not a result; joining a vector HU postflop to the ES preflop is
    open (mc15a.md §7). MC15 is rescoped to the GPU kernel. **Open: accept the recommendation.**
    **GPU leg (MC15b, 2026-12-08, mc15b.md):** PCS on the CUDA and Metal hybrids. On S3 (RTX 5070) GPU full
    width reaches 0.5% / 0.1% pot in 3.76 / 27.9 s, the best GPU PCS in 6.8 / 32.3 s (CPU: 17 /
    128 s and 28 / 164 s): the GPU speeds both up alike and full width stays the exact solver. Many flops
    (a chance root over K canonical flops, K = 1-64, nothing decided above them): time to a target grows
    linearly in K for every vector method, same ranking; no crossover in compute, which there holds by
    construction (independent subgames). Full width's limit is memory (all K flops resident; all 1,755 flops
    lossless would be 0.63-270 TiB); paging a flop per draw instead costs 6.5× (CPU) to 13× (GPU) the resident runs.
    Recommendation: GPU full width per flop; for the blueprint's HU postflop a vector trainer over MC9's
    buckets (on the GPU, in MC11b), ES for preflop and multiway; whether it should sample the flops with full
    width below is a hypothesis for MC11b to measure on the coupled game. **Open: accept (mc15b.md §6).**
    **Decided (user, 2026-12-08), as a leaning that MC11b makes final:** the heads-up postflop is trained full
    width over MC9's buckets (MC11b's T0), with flop sampling only if memory forces it; MC11b measures both
    before the choice is final. The GPU PCS kernel (MC15) stays an option, folded into MC11b. A PLO re-run
    (PL14) and exposing PCS in the product are decided later, by measurement. Chance-sampled CFR and other
    sampler comparisons for multiway are not pursued for now: three-handed preflop stays ES with an abstracted
    postflop until the real use case can be measured (mc15a.md §7, mc15b.md §6).
14. **Database seam (MC13)** moved to the options: it depends on the GUI's E7b (done since; UA1 doc pass, 2026-12-09).
    Agree? **Open.**
15. **Who is restricted when a short all-in leaves two deep stacks** (MC0 review)? MC0 first restricted
    whoever acts *first* (a capped call that keeps chips was legal only if no other live seat could keep
    chips: in golden `v1_3_short_bb`, BTN opens, SB calls, a 3.5bb BB jams, BTN could only fold while the SB
    could call). Alternative: forbid such a call only if another live seat with chips has already matched the
    current bet. **Decided (user, 2026-12-07): the alternative, the later player is restricted.** spot_v2.md
    §5.3 rule 5, `rules_tree.py` and the stub implement it; in `v1_3_short_bb` BTN may call and the SB is
    limited to fold or all-in (here fold only: the incomplete raise does not reopen betting to it). Of the
    goldens only `v1_3_short_bb` and its path vector changed (22 decision nodes, 50 actions, 12 all-in
    terminals instead of 21, 48, 11); the 50,000-spot fuzz still finds no multiway flop.
16. **Open limping** (MC0 review: iso-raises over a limper were kept legal, and whether every later seat
    should instead be limited to fold or all-in once someone limps was asked). **Decided (user,
    2026-12-07): no open limping is modeled.** The only limp is the SB completing when folded to (kept, as
    #3 decided); the BB may check or raise after it; non-blind seats cannot open-limp and nobody
    over-limps. It is the gs.spot/2 setting `tree.open_limps: false`, the default (spot_v2.md §5.3 rule
    4a), so the iso-raise question is **moot**: the only limper is the SB and the only seat that can raise
    over it is the BB. The user added: "We will want to support arbitrary trees later but for our test
    cases we will keep it simple": `open_limps: true` keeps the general machinery (rule 4b's counting,
    iso-raises, the golden profile `limps`), and the heads-up cap stays a setting (`max_postflop_players`),
    §2.1. Goldens: `limps_3_100bb`, `limps_6_100bb` and `limps_3_covering_jam` moved behind
    `open_limps: true` (counts unchanged); `limps_off_3_100bb`, `limps_off_6_100bb` and
    `limps_off_4_short_co` added for the default; every other golden is unchanged. Rule 4b (user,
    2026-12-07, mc3.md §3 and open question 1): with `open_limps: true` every level-0 passive entry counts
    the big blind's free check (MC0's reading); with the default only limps and checks do (MC3's), so short
    stacks keep their all-in calls and the big blind is never left with only a jam behind a limp.

### 9.2 Risks

- **Multiplayer convergence:** no Nash guarantee with 3+ players; imperfect recall voids bounds; finer
  abstractions can measure worse. Mitigation: report NashConv proxies, measure ladders, gate on HU
  subgames.
- **Validation reach:** exact BRs stop at 3-way all-ins; 6-max/full-ring BRs are Monte Carlo with CIs;
  HU projections ignore up to 8 dead hands, so "exact" subgame numbers are exact for the projected game.
- **Tree identity:** if the blueprint postflop does not use `ActionTree` semantics exactly (bet-to,
  rounding, all-in thresholds) or the bucket map is not isomorphism-invariant, the main validation path
  is lost or confounded. Mitigation: node-count/path parity and BR-agreement tests first (V3).
- **Rule ambiguity** silently changes the game (blinds counted as in the pot turns 6-max into push/fold).
  Mitigation: §2.1 semantics + golden tree counts.
- **Throughput estimates ±3×** (loaded machine, extrapolated threads); rare roots under-sampled.
  Mitigation: M0 microbenchmark, per-root reports, targeted root iterations. (MC4: throughput measured, §3.8;
  the open number is now iterations per target.)
- **Variance of sampled multiway all-ins** (4+-way terminals common at full ring).
- **Pruning bias** and Hogwild races at blueprint scale are untested; A/B and statistical tests.
- **Contract churn:** additive changes to C1/C2/C4/C8/C9 and new enum values must have default paths in
  every UI switch; the engines()-size tests and engines.json fixture change.
- **Core split** could perturb inlining in hot loops: no source changes in MC1, bench gate. Retired by
  MC1 once merged: object code identical on macOS and Linux, bits identical on S1-S3 (mc1.md §4.1).
- **Conflicts with S2** in the app core; schedule MC7 after S2.
- **Unprototyped pieces:** the board-major 3-way tensor generator, the T0 bucket-tied mode (tied
  regrets under DCFR may oscillate; fallback: ES restricted to one root), the PCS GPU trainer.
- **Abstraction lifecycle:** a changed `gs.abs` invalidates blueprints; content hashes from day one.
- **Literature from memory, to verify before quoting elsewhere:** Pluribus' 200 blueprint buckets (and
  about 500 in search), pruning constants (−3e8, 95%, after 200 min), 400-minute linear phase,
  preflop-only average and its `UPDATE-STRATEGY` pass (every 10,000 iterations, own action sampled,
  others enumerated), about 14 preflop raise sizes, 12,400 core-hours / < 512 GB; Libratus' about 2.5M
  turn / 1.25M river buckets; the DCFR paper's MCCFR results; the size of commercial flop subsets
  (a few dozen to about 184).

## Appendix A. References

- Abou Risk, N. & Szafron, D. 2010. Using Counterfactual Regret Minimization to Create Competitive
  Multiplayer Poker Agents. AAMAS.
- Brown, N., Ganzfried, S. & Sandholm, T. 2015. Hierarchical Abstraction, Distributed Equilibrium
  Computation, and Post-Processing, with Application to a Champion No-Limit Texas Hold'em Agent. AAMAS.
- Brown, N. & Sandholm, T. 2015. Regret-Based Pruning in Extensive-Form Games. NIPS.
- Brown, N. & Sandholm, T. 2017. Reduced Space and Faster Convergence in Imperfect-Information Games via
  Pruning. ICML.
- Brown, N. & Sandholm, T. 2017. Safe and Nested Subgame Solving for Imperfect-Information Games. NIPS.
- Brown, N. & Sandholm, T. 2018. Superhuman AI for heads-up no-limit poker: Libratus beats top
  professionals. Science.
- Brown, N. & Sandholm, T. 2019. Solving Imperfect-Information Games via Discounted Regret Minimization.
  AAAI.
- Brown, N. & Sandholm, T. 2019. Superhuman AI for multiplayer poker. Science.
- Brown, N., Sandholm, T. & Amos, B. 2018. Depth-Limited Solving for Imperfect-Information Games. NeurIPS.
- Burch, N., Johanson, M. & Bowling, M. 2014. Solving Imperfect Information Games Using Decomposition.
  AAAI.
- Burch, N., Schmid, M., Moravčík, M., Morrill, D. & Bowling, M. 2018. AIVAT: A New Variance Reduction
  Technique for Agent Evaluation in Imperfect Information Games. AAAI.
- Chen, B. & Ankenman, J. 2006. The Mathematics of Poker. ConJelCo.
- Ganzfried, S. & Sandholm, T. 2008. Computing an Approximate Jam/Fold Equilibrium for 3-Player No-Limit
  Texas Hold'em Tournaments. AAMAS.
- Ganzfried, S. & Sandholm, T. 2013. Action Translation in Extensive-Form Games with Large Action Spaces:
  Axioms, Paradoxes, and the Pseudo-Harmonic Mapping. IJCAI.
- Ganzfried, S. & Sandholm, T. 2014. Potential-Aware Imperfect-Recall Abstraction with Earth Mover's
  Distance in Imperfect-Information Games. AAAI.
- Ganzfried, S. & Sandholm, T. 2015. Endgame Solving in Large Imperfect-Information Games. AAMAS.
- Gilpin, A., Sandholm, T. & Sørensen, T. B. 2007. Potential-Aware Automated Abstraction of Sequential
  Games, and Holistic Equilibrium Analysis of Texas Hold'em Poker. AAAI.
- Harville, D. A. 1973. Assigning Probabilities to the Outcomes of Multi-Entry Competitions. JASA.
- Johanson, M., Bard, N., Burch, N. & Bowling, M. 2012. Finding Optimal Abstract Strategies in
  Extensive-Form Games. AAAI.
- Johanson, M., Bard, N., Lanctot, M., Gibson, R. & Bowling, M. 2012. Efficient Nash Equilibrium
  Approximation through Monte Carlo Counterfactual Regret Minimization. AAMAS.
- Johanson, M., Burch, N., Valenzano, R. & Bowling, M. 2013. Evaluating State-Space Abstractions in
  Extensive-Form Games. AAMAS.
- Kuhn, H. W. 1950. A Simplified Two-Person Poker. Contributions to the Theory of Games I.
- Lanctot, M., Gibson, R., Burch, N., Zinkevich, M. & Bowling, M. 2012. No-Regret Learning in
  Extensive-Form Games with Imperfect Recall. ICML.
- Lanctot, M., Waugh, K., Zinkevich, M. & Bowling, M. 2009. Monte Carlo Sampling for Regret Minimization
  in Extensive Games. NIPS.
- Lisý, V. & Bowling, M. 2017. Equilibrium Approximation Quality of Current No-Limit Poker Bots. AAAI-17
  Workshop on Computer Poker and Imperfect Information Games.
- McAleer, S., Farina, G., Lanctot, M. & Sandholm, T. 2023. ESCHER: Eschewing Importance Sampling in Games
  by Computing a History Value Function to Estimate Regret. ICLR.
- Moravčík, M., Schmid, M., Ha, K., Hladík, M. & Gaukrodger, S. 2016. Refining Subgames in Large
  Imperfect Information Games. AAAI.
- Niu, F., Recht, B., Ré, C. & Wright, S. J. 2011. Hogwild!: A Lock-Free Approach to Parallelizing
  Stochastic Gradient Descent. NIPS.
- Salmon, J. K., Moraes, M. A., Dror, R. O. & Shaw, D. E. 2011. Parallel Random Numbers: As Easy as 1, 2,
  3. SC'11.
- Schmid, M., Burch, N., Lanctot, M., Moravčík, M., Kadlec, R. & Bowling, M. 2019. Variance Reduction in
  Monte Carlo Counterfactual Regret Minimization (VR-MCCFR) for Extensive Form Games using Baselines.
  AAAI.
- Southey, F. et al. 2005. Bayes' Bluff: Opponent Modelling in Poker. UAI.
- Szafron, D., Gibson, R. & Sturtevant, N. 2013. A Parameterized Family of Equilibrium Profiles for
  Three-Player Kuhn Poker. AAMAS.
- Waugh, K. 2013. A Fast and Optimal Hand Isomorphism Algorithm. AAAI-13 Workshop on Computer Poker and
  Imperfect Information.
- Waugh, K., Schnizlein, D., Bowling, M. & Szafron, D. 2009. Abstraction Pathologies in Extensive Games.
  AAMAS.
- Waugh, K., Zinkevich, M., Johanson, M., Kan, M., Schnizlein, D. & Bowling, M. 2009. A Practical Use of
  Imperfect Recall. SARA.
