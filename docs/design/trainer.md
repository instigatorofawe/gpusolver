# TR: a trainer (play against the solver's strategies)

Status: scope, 2026-12-12; nothing built. Asked for by the user on 2026-12-12. The user accepted every §11
recommendation on 2026-12-12 and asked to keep this as a plan only: **not scheduled**, other work comes first. When
it is scheduled it replaces gui.md §1.3's "the trainer and hand-history analysis (study app territory)" non-goal.

## 1. What the user asked for

- **Postflop drill:** one postflop spot (for example BTN vs BB single-raised pot, 100bb), dealt on every flop that
  has a solution, with the hero in one seat and the solver playing the other.
- **Preflop drill:** one seat, or rotating seats, at a 6-max (or other) table; the solver plays the other seats.
- **End to end:** whole hands, preflop through river, when there is a preflop solution and postflop solutions for
  the postflop spots it reaches.
- **Multiway:** three-way postflop pots as well as heads-up.
- The bots play the solver's strategy at every spot. Each hand is logged. The trainer reports **actual results**
  and **luck-adjusted results**.

## 2. One model for the three modes

Every mode deals a hand at a **start node** of a solution and plays forward:

| Mode | Start node | Cards dealt | Continues into |
| --- | --- | --- | --- |
| Postflop drill | the flop root of a spot (one of its solved flops) | hero and bots from their ranges at that root, with card removal | nothing: the hand ends on the river or earlier |
| Preflop drill | the preflop root, or any preflop node picked as the drill (for example "BB facing BTN open") | everyone from the reach at that node (the full deck at the root) | the hand ends when it reaches a flop root (§5.2) |
| End to end | the preflop root | everyone from the full deck | the postflop source of each flop root it reaches (§4) |

A **source** answers, for a node and a seat's hand: the probability of each child action, and (for scoring) the
node's value. The table walks the solution's own tree: the legal actions are that node's children. The hero picks
one of them (§11 decision 1); a bot samples one from its row.

## 3. What exists (from the 2026-12-12 survey)

The engines already have most of what a trainer reads; the app has nothing for it.

- **Strategies.**
  - `Solution::node` gives a `NodeView` with the whole range: actions × 1,326 (types.hpp:248). A root query takes
    about 0.1 ms on a loaded file (gsol_format.md §7). There is no per-hand query for hold'em (`query_hands` is PLO
    only).
  - Inside the MCCFR engine: `play::policy_row(game, policy, node, class_or_bucket)` and the bucket of a combo,
    `cardabs::Abstraction::bucket(hole, board)` at ~40 ns (play_common.hpp, abstraction.hpp).
- **Values.**
  - Exact heads-up: per-combo `ev` and `action_ev` at every node (nodeview.md §5; exact).
  - `nlhe_mccfr` (preflop, blueprint, 3-way): sampled values with standard errors. MC19 aims for 0.05 bb, with a
    cap of 0.75 s per query.
  - MC12b's AIVAT: `nlhe::head_to_head` plays whole hands and reports plain and luck-corrected values; all-in
    luck is removed exactly with `play::Completions::value` (src/mccfr_engine/aivat.cpp, mc12b.md).
  - Equity: `gs::api::equity` (exact, 2-10 hands) and `equity_mc` (ranges, multiway).
- **Dealing and pots.** `PreflopGame::deal` / `deal_fixed` (weighted ranges, card removal). `settle_pots` handles
  side pots, odd chips and rake. Philox is the RNG.
- **Trees.** Heads-up: `ActionTree`. N-seat preflop: `rules::PreflopTree`. N-seat postflop: `spot::MultiwayTree`.
  There is no free-form betting state machine. Off-tree bets can be mapped with the pseudo-harmonic map
  (src/spot/rich_tree.hpp), which the facade does not expose.
- **Preflop to postflop.**
  - `Solution::project(path)` turns a blueprint's heads-up flop root into an exact heads-up spot: its pot, stacks,
    ranges and the root's postflop sizes. "Solve This Flop Exactly" (UA2) finds an existing solve in the library
    by spot key, or solves one.
  - Multiway roots are refused there. A 3-way flop root can be played by the blueprint itself (bucketed,
    `max_postflop_players` 3), or by a standalone `nlhe_postflop3` solve with the ranges copied by hand.
  - With open limps off, the cap rule (spot_v2.md §5, rule 1) keeps every flop root at most
    `max_postflop_players` way, so a 3-way blueprint never reaches a 4-way flop. Limped pots past the cap end at
    equity.
- **Solutions.**
  - gs.sol/2 files and a SQLite library index (`gs::api::Store`), keyed by spot key.
  - There is no grouping of "one spot over many flops", no batch solving (the Job Queue is hidden behind
    `Feature::kJobQueue`) and no aggregate report.
  - Exact files are big and slow to open: S3 112-184 MB and 0.76 s; S4 ~840 MB, 5 s and a 12.6 GB arena. Opening
    one builds the solver's whole arena; a strategy-only reader is planned (E12), not built.
- **On disk now.** 6-max 100bb blueprints with heads-up bucketed postflop (`~/gpusolver_solutions/bp6_*.isol`,
  51-131 MB Standard, 5% rake cap 4bb on the 50nl ones). No 3-way blueprint has been trained (MC17 waits). No
  exact flop solves are saved.
- **Hand histories.** None: no format, no parser, no export.
- **App.** No table, play or replay views. There are reusable components: cards (`CardPicker`, `BoardSlots`),
  range and strategy grids, combo detail, line view, sparkline.

## 4. Strategy sources

| Source | Plays | Hands | Quality | Cost per decision |
| --- | --- | --- | --- | --- |
| Preflop (`nlhe_preflop`, `pushfold_exact`) | preflop | per class (169) | the solve's average positive regret / exact for push/fold | µs (rows read once per node) |
| Blueprint postflop (`nlhe_blueprint`) | flop, turn, river; HU, or 3-way when trained with `max_postflop_players` 3 | per bucket (needs the gs.abs file) | abstracted; HU measured by T1-T3 / LBR, 3-way unmeasured | µs (`policy_row` + bucket) |
| Exact HU postflop (`hu_postflop`) | flop, turn, river of one flop | per combo | exact to the solve's exploitability | 0.1 ms node query; file open 0.8-5 s |
| 3-way postflop (`nlhe_postflop3`) | flop, turn, river of one flop, 3 seats | per bucket | abstracted, no equilibrium guarantee, quality mostly unmeasured (mc14.md §6) | µs |

- **End to end** picks the postflop source per flop root, in order:
  1. an exact (or 3-way) solve of that root on that flop, found in the library by spot key (`project` gives the
     key);
  2. otherwise the blueprint's own postflop, labelled "blueprint";
  3. otherwise the decision 2 fallback.
- **The table shows the source** of every decision ("exact", "blueprint", "3-way, abstracted"), so a result is
  never read as better than its strategies.
- **Consistency.** The blueprint's flop-root ranges are what `project` hands the exact solve, so an exact postflop
  matches the preflop strategy that reached it. It does not match the blueprint's own postflop play, which is
  what the preflop was trained against; the hero's results under exact postflop measure play against a slightly
  different opponent. That difference is the same one UA2's "Compare with Blueprint" shows.

## 5. Dealing, flops and endings

### 5.1 Postflop drill: which flops

- A **flop set** is the solutions of one spot on many flops: the same spot key except the board (§7.2).
- A hand draws a flop from the set with its natural frequency (`gs::api::flop_weights`, isomorphic weights)
  renormalised over the flops present (decision 6). It then deals the hero and the bot from their reach at that
  flop root (combo weights times card removal).
- A **preset subset** (for example 25, 49, 95 or 184 representative flops) is how a set gets solved (TR4). The
  drill does not need the full 1,755 flops.

### 5.2 Preflop drill: where a hand ends

- A hand that reaches a flop root ends there. It is **settled the way the preflop solution was solved**:
  - preflop-only solves pay a flop pot by equity (the setup tab's "a pot that reaches the flop is paid at its
    equity"), computed exactly for the actual hands with `equity`;
  - a blueprint's flop root is scored by the blueprint's value for the hands there (sampled, with its standard
    error).
- The hero's score in the preflop drill is therefore EV-based by construction. There is no postflop luck to
  remove.
- **Rotating seat:** the hero moves one seat each hand, like the button moving. **Fixed seat:** the hero stays.
  **Spot drill:** the hand starts at a chosen preflop node, with every seat dealt from its reach there.

### 5.3 End to end: rotating, 6-max

The hero rotates through the seats, and the bots play every other seat from the preflop source. At a flop root the
table switches to that root's postflop source (§4). All-in before the river runs the board out.

### 5.4 Loading

- Exact files cost 0.8-5 s and 1.7-12.6 GB each to open today, so a postflop drill keeps **one or two flops
  loaded**. The next hand's flop is drawn in advance and loaded in the background while the current hand plays.
- End to end does the same for exact solves, but it only knows the flop when the hand gets there. It waits, with a
  "Loading flop…" state, or falls back to the blueprint (decision 2).
- A **strategy-only reader** (TR2) makes this cheap: strategy sections only, no solver arena. That is E12's plan,
  with the trainer's needs added.

## 6. Results and luck adjustment

The table knows every seat's cards after the hand, so all three measures below are computed on every hand, after
the hand (off the UI thread):

1. **Actual:** chips won, in bb and bb/100.
2. **All-in adjusted:** a hand that is all-in before the river is paid its expected share over the remaining
   board cards (`play::Completions::value`; exact, side pots included), not the runout.
3. **Luck-adjusted (AIVAT):** the actual result plus correction terms (Burch et al. 2018; MC12b) that have mean
   zero:
   - at every chance node (hole cards, flop, turn, river), the value after the card minus the expected value
     over the cards that could have come;
   - at every **bot** decision, the value of the action taken minus the expected value over the bot's strategy.
     The bots' strategies are known exactly.
   - The hero's own decisions get no correction: their EV loss stays in the result.
   - Values come from the sources:
     - exact heads-up solves: per combo, exact;
     - blueprint and 3-way: sampled, so the correction is unbiased only up to the sampling error, and the report
       says so.
   - The estimate is unbiased when every value function is used consistently (the expectation at a chance node
     uses the same function as its children). §7.3 tests that by simulation.
4. **EV loss per decision** (in addition to what was asked): `ev(strategy) − action_ev(chosen)` for the hero's
   hand. It is exact for exact sources and sampled elsewhere. It is the per-decision mark the review list shows.

- **Session totals:** bb/100 for each of 1-3 with a 95% interval; hands; EV loss per 100 hands.
- **Breakdowns:** by seat, by pot type (single-raised, 3-bet, 4-bet, multiway), by street and by source.
- **Graph:** the three cumulative lines (actual, all-in adjusted, luck-adjusted), the shape tracking software
  uses.

## 7. Engine side

### 7.1 `gs::practice` (TR1)

- **Table state** over a solution's tree:
  - seats, stacks, pot, board, node path (node_paths.md grammar);
  - `legal()` returns the node's children;
  - `act(child)`.
- **Sources** behind one interface: `row(node, seat, hand) -> probabilities`, `value(node, hands) -> per seat`,
  `label`. There are five: preflop, blueprint postflop, exact HU, 3-way, push/fold.
- **Dealer:** from reach at the start node, with card removal; seeded Philox, so a session replays exactly from
  its seed.
- **Hand record** (decision 5): the start node, the seed, every seat's cards, the actions with node paths, the
  source of each decision, the board and the settlement. It is enough to recompute any measure later.
- **Facade:** `gs::api::PracticeTable` (open from solutions; `deal`, `legal`, `act`, `bot_step`, `record`). It
  adds one per-hand row query, `Solution::hand_row(path, combo)`, so the app never pulls 1,326-wide views for one
  hand.
- **CLI:** `isolver practice --solution F [--postflop DIR] --hands N --hero solver|random|fold` plays hands
  headless.
  - Hero = solver is the **validation**: the measured result should match the solution's value. AIVAT's mean
    should equal the actual mean, with a smaller variance (§7.3).

### 7.2 Flop sets and the lean reader (TR2)

- **Library:**
  - a `family_key` column: the spot key computed with the board removed (spot_v2 key v3, board field blank);
  - a query "solutions of this family", with coverage per flop;
  - a family name shown in the app ("BTN vs BB SRP 100bb, 95 of 1,755 flops").
- **Lean read** of `hu_postflop` and `nlhe_postflop3` files:
  - strategy and `values/*` sections only, no arena;
  - river values computed per hand pair from the strategies when AIVAT needs them (a walk of the river subtree for
    two known hands).
- **Prefetch:** one background loader with a small cache, measured on S3 and S4.

### 7.3 Scoring and its tests (TR3)

- **All-in adjustment:** exact, unit-tested against `equity`.
- **AIVAT:** for each source kind, simulate 10⁵-10⁶ hands with hero = solver. The mean correction should be 0
  within its interval, and the variance should drop. Run it per source; the MC12b tests are the model.
- **EV loss:** checked against `action_ev` on exact fixtures.

### 7.4 Flop-set solving (TR4)

- **Solve one spot over a preset flop subset**, from a spot or from a blueprint root (through `project`):
  - with a stop target (exploitability % pot);
  - saving lean files into the library family;
  - resuming after a stop.
- **Shared plumbing:** it overlaps the hidden Job Queue (boards × templates) and the planned aggregate reports;
  it should be the first slice of that work.
- **Costs** (S3-class trees, CUDA hybrid ~6 s to 0.3% pot; Mac Metal slower):
  - 95 flops: roughly 10-30 min of solving and 10-15 GB of Standard files;
  - all 1,755 flops: hours and ~250 GB. Lean saves (strategy only, maybe 8-bit strategies; PLO already has
    `no_rivers`) are why subsets come first.
- **Measuring** waits for the box (off limits now).

## 8. App side (TR5)

- **Trainer window** (a new document kind; Trainer menu, no Ctrl+T, which is New Tab on macOS; gui.md §2.14):
  - **Table:** seats around an oval with stacks, bets, the button and the bots' cards hidden until showdown; the
    board; the pot. Built from existing card components and design tokens (light and dark).
  - **Action bar:** the node's actions with their sizes ("Raise 7.5bb · 3x"), keys 1-9, F, C, K.
  - **Modes:**
    - **Practice:** after each hero decision, the solver's row for the hero's hand, the EV loss, and "Show
      range".
    - **Play:** no feedback until the hand or session ends.
  - **Session panel:** the three-line graph, totals with intervals, breakdowns, and the hand list (newest first,
    EV loss marks).
  - **Hand replayer:** steps through a recorded hand. At any decision it shows the hero's row and the range grid;
    "Open in Browser" opens the solution at that node.
- **New Session dialog:**
  - mode, preflop solution, postflop source (a flop set, the blueprint, "exact when available");
  - seat (fixed, rotating, or a preflop spot), number of hands, bot speed, practice or play, seed.
- **Storage** (decision 9): sessions and hands in a `trainer.sqlite` next to the library. Export as JSON lines
  (the hand record) and as text hand histories in the common online-poker format, for tracking software.
- Reports, logs and exports use no third-party product names (standing rule).

## 9. Multiway

- **Three-way pots are supported** wherever a source plays them:
  - a 3-way blueprint (`max_postflop_players` 3; MC17's training run, which waits for the user's OK and the box);
  - standalone `nlhe_postflop3` solves found in the library by spot key. Making those from a blueprint root is
    the proposed "3-way flop game from a blueprint" (mc14.md §7), which TR4 would batch like the HU sets.
- **Both are abstracted and largely unmeasured.** The table labels their decisions, and the per-source breakdown
  keeps multiway results apart.
- **AIVAT values in 3-way pots** are sampled, so they correct less and with a stated error.
- **Four-way and larger flops** cannot occur in a 3-way tree with open limps off (the cap rule). Limped pots past
  the cap end at equity, as in the blueprint, and the table says "settled at equity".
- **Making multiway drills good** is separate work, already on the roadmap:
  - MC17's run;
  - finer 3-way trees (the default is one 50% bet per street, raises all-in only);
  - a quality measure for blueprint 3-way pots;
  - the 3-way flop game from a blueprint.
  The trainer does not wait for it.

## 10. Packages and sizes

| Package | Scope | Size (cycles) | Needs |
| --- | --- | ---: | --- |
| TR1 | `gs::practice`: table state, five sources, dealer, hand record, `PracticeTable` facade + `hand_row`, `isolver practice`, hero = solver validation | 1.5 | — |
| TR2 | Flop-set families in the library (`family_key`, coverage), lean strategy-only reader for HU and 3-way files, prefetching loader | 1.0 | TR1 |
| TR3 | Scoring: all-in adjustment, AIVAT for every source, EV loss, session aggregates with intervals, unbiasedness and variance tests | 1.0 | TR1 |
| TR4 | Flop-set solving: one spot or blueprint root over preset flop subsets, lean saves, resume; first slice of the Job Queue | 1.25 | TR2; box for measuring |
| TR5 | App: trainer window (table, actions, practice / play), New Session, session panel and graph, hand list, replayer with Open in Browser, trainer.sqlite, JSON and text HH export, gate steps | 2.0 | TR1, TR3 (TR2 for postflop drills) |

- **Order:** TR1 → TR3 → TR5 with the preflop drill and end to end on the blueprint (both work on the files on
  disk now) → TR2 → TR4 (postflop drill over flop sets, exact postflop in end to end) → the multiway roadmap
  items.
- **First usable cut:** TR1 + TR3 + the TR5 table, about 4 cycles. It gives the preflop drill and 6-max end to
  end against `bp6_50nl_final.isol`.

## 11. Decisions for the user

All ten accepted as recommended by the user on 2026-12-12.

1. **Hero's bet sizes:** the tree's sizes only (buttons), or free sizes mapped onto the tree?
   *Recommendation:* tree sizes only. Every decision then has an exact solver answer; free sizes need action
   translation, which changes the bots' responses and blurs the scoring.
2. **End to end, a flop root with no solve on that flop:**
   - play the blueprint's postflop, labelled (*recommendation*);
   - end the hand there, settled by value;
   - redeal (biases which hands get played).
3. **Feedback:** offer both practice (after each decision) and play (after the hand) modes. *Recommendation:*
   both; default practice for drills, play for end to end.
4. **Results shown:** *Recommendation:* actual, all-in adjusted and AIVAT luck-adjusted, plus EV loss per
   decision.
5. **Hand record format:** *Recommendation:* our own JSON record (complete, replayable from its seed) as the
   source of truth, plus a text export in the common online-poker hand-history format. Importing real hand
   histories stays out of scope.
6. **Postflop drill flop draws:** natural frequency renormalised over the solved flops, or uniform over them?
   *Recommendation:* natural frequency, with a "uniform" option for drilling rare textures.
7. **Bots:** sample from the mixed strategy every time, or play the most frequent action? *Recommendation:*
   sample. That is the strategy the results are measured against.
8. **Multiway in v1:** *Recommendation:* play 3-way pots wherever a source exists, labelled abstracted, with no
   exact 3-way engine. Training the 3-way blueprint (MC17) stays a separate go-ahead, since it needs the box.
9. **Storage:** *Recommendation:* `trainer.sqlite` next to the library, so sessions survive app updates and can
   be exported.
10. **Flop sets:** *Recommendation:* preset subsets (25 / 49 / 95 / 184 flops) with lean saves first; all 1,755
    later, if at all.
