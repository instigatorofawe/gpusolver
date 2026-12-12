# gs.spot/2: the spot format for 2 to 10 seats (contract C2, version 2)

Status: **contract, MC0 (2026-12-07); the only spot format since MC0b (docs/design/mc0b.md).** The schema is
`schemas/gs.spot.v2.json` (and `gs.spotdoc.v2.json` for `.ispot` documents); the rule semantics of §5 are
normative and have an executable form, `tools/mccfr/rules_tree.py`; the C++ rule compiler (MC3,
`include/gpusolver/mccfr/preflop_tree.hpp`) reproduces it node for node. User decision 2026-12-07
(preflop_scope.md §9.1 #8): a **new** format, a clean redesign; **gs.spot/1 is deleted outright** (no
converter, no back-compat; nothing depends on v1 files). Package MC0b (preflop_scope.md §8) migrated every
reader and writer (engine, CLI, GUI, Store, Pio importer, tests) and deleted gs.spot/1; a gs.spot/1 or
gs.spotdoc/1 now fails `check_spot` at `/schema` with `kFormat` and a message saying it was made by an older
version of iSolver.

Builds on gs.spot/1 (schemas/README.md), preflop_scope.md §2.1-2.2 and §7.3, node_paths.md (C4).

## 1. What changed from gs.spot/1

| gs.spot/1 | gs.spot/2 | Why |
|---|---|---|
| `players[]` (2-9) with `role` OOP/IP | `seats[]` (2-10) in postflop action order, the button last; no roles | One ordering rule for HU postflop, preflop and full ring; roles and positions are derived (§3) |
| `ranges` map by seat id | `seats[].range` | Ranges per seat; absent = every hand (preflop-rooted spots) |
| `start.to_act`, `start.in_hand`, `start.committed` | derived from the seat order; `seats[].committed` (postflop-rooted only) | No redundant fields that can disagree |
| `game.ante` number | `game.ante {mode: none / each / bb, amount}`, `game.sb` | Per-player and BB antes; the SB is explicit |
| `game.rake {pct, cap}` | adds `no_flop_no_drop` (default true) and `cap_tiers` (UA5) | Preflop-rooted pots; site structures are user input |
| reserved `rules` kind (`players_in_pot_gte`, …) | the rule layer of §5 (`max_postflop_players`, `preflop`, `postflop`, `leaf_model`) | Pinned semantics (preflop_scope.md §2.1) |
| `sizes` tree, seat entries by id | unchanged, plus entries by `role` | rules.postflop trees serve many seat pairs |
| spot keys `1:` (normalized) and `2:` (canonical board, E14) | `3:<hex>` | §7 |

A postflop-rooted HU spot is a gs.spot/1 spot rewritten field by field (§6); its sizes tree, edits and every
engine number stay the same.

## 2. Document

```json
{
  "schema": "gs.spot/2",
  "game":  { "variant": "nlhe", "chip_unit": 1, "bb": 100, "sb": 50, "ante": {"mode": "none"}, "rake": {"pct": 0} },
  "seats": [ {"id": "SB", "stack": 10000}, {"id": "BB", "stack": 10000}, {"id": "UTG", "stack": 10000},
             {"id": "HJ", "stack": 10000}, {"id": "CO", "stack": 10000}, {"id": "BTN", "stack": 10000} ],
  "start": { "street": "preflop" },
  "tree":  { "kind": "rules", "max_postflop_players": 2, "preflop": [ ... ], "postflop": [ ... ] }
}
```

Two shapes, told apart by `start.street` (the schema's `if/then/else`):

| | Preflop-rooted | Postflop-rooted |
|---|---|---|
| `start` | `{street: "preflop"}`; pot and commitments derived from blinds and antes | `{street: flop / turn / river, board, pot}` |
| `seats` | 2-10, everyone dealt in | the seats in the hand (2 for the HU engine) |
| `seats[].stack` | chips at the start of the hand, **before** blinds and antes | chips behind at the start of the spot |
| `seats[].range` | optional (absent = all 1326 combos at weight 1) | required |
| `tree.kind` | `rules` (§5) | `sizes` (§6) |
| engines | `nlhe_mccfr`, `pushfold_exact`, `nlhe_mccfr_stub` | `hu_postflop` |

## 3. Seats, button, blinds and positions

- `seats` are in **postflop action order**: the first seat acts first after the flop, the **last seat is the
  button**. For N ≥ 3 that is table order starting at the small blind: SB, BB, UTG, …, BTN. Heads-up the
  button posts the small blind and acts first preflop and last postflop, so HU is `[BB, SB]`.
- Blinds (preflop-rooted): N ≥ 3: seat 0 posts `game.sb`, seat 1 posts `game.bb`; HU: seat 1 (the button)
  posts the SB, seat 0 the BB. Preflop action starts with the seat after the BB (N ≥ 3: seat 2; HU: the SB).
  A seat shorter than its blind or ante posts what it has and is all-in.
- Postflop-rooted spots: the first seat in the list acts first (HU: seat 0 = OOP, seat 1 = IP); `role` is
  derived and only used to address sizes (`role: OOP / IP`, §6).
- **Canonical position names**, which rules use (`when.position`) and the UI shows; seat ids stay free labels
  (paths, display). Non-blind seats from early to late; HU `BTN` is an alias of the SB:

| N | Seat order (postflop action order) |
|---:|---|
| 2 | BB, SB |
| 3 | SB, BB, BTN |
| 4 | SB, BB, CO, BTN |
| 5 | SB, BB, HJ, CO, BTN |
| 6 | SB, BB, UTG, HJ, CO, BTN |
| 7 | SB, BB, UTG, LJ, HJ, CO, BTN |
| 8 | SB, BB, UTG, UTG+1, LJ, HJ, CO, BTN |
| 9 | SB, BB, UTG, UTG+1, UTG+2, LJ, HJ, CO, BTN |
| 10 | SB, BB, UTG, UTG+1, UTG+2, UTG+3, LJ, HJ, CO, BTN |

A rule naming a position the seat count does not have never matches (check_spot warns, §8).

## 4. Game layer

- **Chips.** Every amount is a number in chip units, a multiple of `game.chip_unit` (default 1). Preflop-rooted
  spots use **integer chips** (`chip_unit` ≥ 1, integer `bb`, `sb`, ante and stacks; the schema enforces it),
  because node-path tokens are integers; preflop profiles use **`bb` = 100 chips** so 2.2bb, 2.25bb and 0.5bb
  are integers (preflop_scope.md §2.2). `bb` is also the display unit of postflop-rooted spots (S3: 10).
  For a postflop-rooted spot the blinds and antes are display only, so check_spot warns (not errs) when `sb`
  or `ante.amount` is off the chip unit, or when an ante mode other than `none` has no amount.
- **Blinds** `sb` (default `bb / 2` rounded down to the chip unit) and `bb`. Straddles are deferred; they will
  be an optional list after the blinds.
- **Antes** `ante {mode, amount}`: `each` = every seat posts `amount`; `bb` = the big blind posts it (a short
  BB posts the ante first). Antes are dead money: in the pot, never part of a street bet, never returned.
  Settlement (`gs::settle_pots`, mc2.md §4) puts all antes in the main pot, which every live seat may win,
  including a seat all-in for part of its own ante: right for `bb` antes; for `each` antes standard side-pot
  treatment would let that seat win only what it matched from each opponent (open, mc2.md §7 question 4).
- **Rake** `rake {pct, cap, no_flop_no_drop, cap_tiers}`. Default none: the reference game is rake-free (user
  decision 2026-12-07, §9.1 #3). `cap` null = uncapped (0 means no rake, naturally). With
  `no_flop_no_drop` (default true) a hand that ends preflop by folds is not raked; a preflop all-in that sees a
  board is raked like a showdown; postflop terminals rake the whole pot (rake.md's "starting pot + 2 ×
  matched" for HU projections). `cap_tiers {by: dealt | saw_flop, tiers: [{players_gte, cap}]}` (UA5,
  docs/design/ua5.md): a site's caps by the number of players. `by` says what is counted: the players dealt in
  (the seats of the spot) or the players who saw the flop (a hand's own count). A pot that ends before the
  flop is not raked at all with `no_flop_no_drop`; with it off, such a pot was seen by no one: by `saw_flop` it
  counts 0, so no tier applies and `cap` does (null: uncapped, which a preflop-rooted spot warns about at
  `/game/rake/cap`), and by `dealt` it counts the players dealt in like any other pot. Tiers are listed in strictly ascending `players_gte` (2..10, at most 10 tiers, `cap`
  in chips, >= 0); the last tier whose `players_gte` is at most the count replaces `cap`; with no such tier
  `cap` applies (null: uncapped). A tier above the spot's seat count is a warning (it never applies).
  Postflop-rooted spots (heads-up, 3-way) have a fixed number of players who saw the flop, so `by: saw_flop`
  is one constant cap there (the tier for the spot's seat count; a tier cap of 0 with `pct` > 0 warns, as a
  plain cap of 0 does); `by: dealt` is refused for them
  (`/game/rake/cap_tiers/by`): how many were dealt in is not part of a postflop spot, and the app's heads-up
  tree tab turns a structure plus the players dealt in into a flat cap instead. Projections of a preflop pot
  (HU, 3-way) write the flat cap of that pot and keep the source `game.rake` under `derived_from.rake`.
- **Ranges.** Range text as gs.spot/1 (range.hpp syntax, `:w` weights). Preflop infosets are always the 169
  classes; per-combo weights only change how often each combo is dealt (mccfr.md §2.2).
- **Card removal (reference).** User decision 2026-12-07 (§9.1 #2): the reference game is the **true** game:
  every seat is dealt from one deck, folded hands are dead cards. The portfolio convention (classes
  independent, folded cards ignored) is an engine option for validation only (mccfr.md §2.3), never part of
  the spot.

## 5. The rule layer (tree.kind = rules; normative)

Executable form: `tools/mccfr/rules_tree.py` (`walk`, `legal_actions`, `apply`). Where this text and the
interpreter disagree, the interpreter is right until this section is corrected; MC3's compiler and the stub
are tested against the interpreter's goldens (§10).

### 5.1 Betting state

Only one betting round is built by the rule layer: preflop. Per seat: `commit` (street commitment; the
blinds count, antes do not), `behind` (chips left), `folded`, `vol` (entered voluntarily: a limp, call, raise
or the BB checking its option; posting a blind is not), `acted` (since the last raise). Per node:

- `current_bet` = the largest commitment, and at least the big blind: a blind shorter than its amount posts
  what it has and is all-in, and the bet to call stays the full big blind (the usual cardroom rule; golden
  `v1_3_bb_short`). `to_call` = current_bet − commit[actor].
- A **call** goes to min(current_bet, the actor's effective all-in): never more than the actor has, and never
  more than another live seat can match (heads-up against a 0.6bb all-in big blind the SB calls 60 chips;
  golden `v1_2_bb_short`).
- `level` = number of actions so far that raised the current bet (all-ins and incomplete raises included):
  0 unopened or limped, 1 open or iso-raise, 2 3-bet, 3 4-bet, …
- `facing` = `allin` if the current bet was set by an all-in action (`A<to>`, the actor's effective all-in,
  also when a covering stack keeps chips behind; golden `limps_3_covering_jam`); else `raise` if level ≥ 1;
  else `limp` if some seat has called the big blind; else `unopened`.
- `in_pot` = live seats that entered voluntarily (`vol`) **or are all-in** (a seat all-in from posting its
  blind or ante never acts but is live to the showdown; goldens `v1_3_bb_1bb`, `v1_3_ante_allin`);
  `in_pot_after` = in_pot + 1 if the actor is not counted yet.
- `callers` = calls of the current bet level since the last raise (at level 0: the limpers); `limpers` = calls
  at level 0.
- `last_aggressor` = the seat that made the last raise; `min_raise_inc` = the last **full** raise increment
  (initially the big blind).
- **Effective all-in** of the actor = min(own commit + behind, largest commit + behind among the other live
  seats), as a street bet-to.
- **Reopening:** a raise whose increment is at least `min_raise_inc` is full: every other seat may raise
  again. An incomplete all-in raise makes the others respond, but a seat that had already acted since the
  last full raise may then only call or fold.

### 5.2 Predicates (`when`; all given must hold)

`level`, `level_gte`, `level_lte`; `facing` (one value or a list); `position` (canonical names, §3);
`seat` (seat ids); `ip_vs_aggressor` (the actor's seat index is greater than the last aggressor's, i.e. it
acts after it postflop; never matches at level 0); `in_pot_after_gte` / `_lte`; `limpers_gte`;
`callers_gte`; `eff_bb_lte` / `_gte` (min(own starting stack, largest starting stack among the other live
seats) / bb); `aggressor_position` (MC21a: the canonical position of `last_aggressor` is listed; never matches at
level 0); `opener_position` (MC21a: the position of the seat that made the first raise, the open or the iso-raise,
is listed; never matches at level 0). An absent `when` matches every node.

### 5.3 Rule choice and the cap

1. **Cap rule, built in, first:** if `in_pot_after > max_postflop_players` (default 2), the actor's options
   are fold (facing a bet), check (not facing one) and all-in. So once a third player would enter, only
   fold or all-in remain (preflop_scope.md §2.1; stricter than "once 3+ are in", which would let a third
   player call to a 3-way flop). Under `game.limit: "pl"` the all-in is "the maximum" (§5.4): the pot-limit
   maximum raise, an all-in only where the stack is at most it (PL3r, docs/design/pl3r.md §3.2).
   **Capped raises (`tree.capped_raises`, MC20a, docs/design/mc20a.md).** `"allin"` (the default when the
   member is absent, and the rule before MC20a): the options above and nothing else. `"rules"`: the capped
   actor also gets the **raise sizes of its matching rule** (the first rule whose `when` matches, as in rule 2)
   when that rule allows `raise`; fold, check and all-in stay offered as above, and a call never comes from
   rule 1 (rules 5-7 and the all-in that is a call apply unchanged). So a seat not yet in the pot facing an open
   and a 3-bet may cold 4-bet with its rule's size, and a seat facing an open and a caller may squeeze with
   it. A raise never closes the round, so it cannot make a multiway flop: whoever answers it with too many seats
   live is capped again. If the opener folds to a cold 4-bet the pot is heads-up again and the 3-bettor may
   call or 5-bet by its rule. Under pot-limit the sizes follow §5.4 (above the maximum they play as it).
   Example (golden `v1_6_100bb_capped_rules`, the 6-max blueprint profile): BTN opens 2.5bb, the SB 3-bets to
   10bb, the BB may fold, 4-bet to 22bb or go all-in (`F/F/F/R250/R1000`); 1,596 decisions and 144 flop roots
   against 522 and 49 with `"allin"`.
2. Otherwise the **first rule whose `when` matches** gives `allow` and `raise`.
3. No match: fold, check, call only (no raises, no all-in). Profiles end with a catch-all rule.

Rules 4-6 restrict the passive actions (call, check), capped or not as stated; together with rule 1 they
guarantee that no flop root has more than `max_postflop_players` live seats (§5.5):

4. **Limps and passive entry at level 0.**
   a. **Open limps (`tree.open_limps`, default false).** A *limp* is a call or check at level 0 by a seat
      other than the big blind after which the actor and at least one other live seat still have chips
      behind (so it could lead to a flop). Without `open_limps` the only limp offered is the **SB
      completing when folded to** (the actor is the SB and every seat other than the two blinds has folded);
      the big blind may then check or raise. No other seat open-limps and nobody over-limps, whatever the
      rules allow (user decision 2026-12-07, preflop_scope.md §9.1 #16). An all-in call for at most the big
      blind (a stack too short to raise) and a call against seats that are all in are not limps: they cannot
      lead to a flop and stay available. Example (golden `limps_off_4_short_co`): a 0.6bb CO calls all-in;
      BTN may not limp behind it and the SB may not complete (the CO is live). With `open_limps` true every
      limp the rules allow is offered, subject to 4b.
   b. **Counting at level 0:** a passive entry (a call or a check) by a seat not counted yet counts as in
      every other live seat that is not counted yet and has matched the current bet, because such a seat can
      still check: the big blind (and the SB when sb = bb). The entry is offered only if in_pot_after plus
      those seats is at most `max_postflop_players`. Example (golden `limps_3_100bb`, open limps on): after
      one limp a second limp would make a 3-way limped flop with the big blind's free check, so it is not
      offered; an iso-raise is (in_pot_after = 2; the big blind then faces a raise and the cap). Which entries
      count depends on `open_limps` (user decision 2026-12-07, mc3.md §3 and §6):
      * **Open limps off:** only limps and checks. An all-in call, or a call no other seat can follow, cannot
        open a flop itself, and every seat that could open one later is held by rule 1, rules 5-6 or this
        rule on its own check. Example (golden `pushfold_3_short_sb_btn`): a 0.9bb BTN calls all-in, then the
        0.9bb SB may call all-in too, into a 3-way all-in against the covering big blind. With open limps off
        this rule never binds (MC3's census of 20,000 random spots), since the only limp then is the SB's
        completion into a heads-up pot.
      * **Open limps on:** every passive entry, all-in calls and calls nobody can follow included. Otherwise
        a short all-in call behind a limp would leave the big blind's level-0 check to this rule and the big
        blind with only its all-in (rule 7). Example (profile `limps`; SB, BB and CO 100bb, BTN 0.5bb): the
        CO limps, and the BTN may only fold, because its all-in call with the big blind's free check would
        make three.
5. **Capped calls and checks that keep chips:** under the cap, a call or check that leaves the actor with
   chips behind is legal only if no other live seat with chips behind has already matched the current bet
   (behind > 0 and commit ≥ current_bet). Otherwise a short all-in (an incomplete raise that does not reopen
   betting) would let two deep stacks call into a multiway flop through a side pot. The first deep stack to
   act may call; a later one is restricted (user decision 2026-12-07, preflop_scope.md §9.1 #15). Example
   (golden `v1_3_short_bb`): BTN opens, SB calls, a 3.5bb BB jams; BTN may not re-raise but may call; the SB
   may then not call (BTN has matched with chips behind) and, since the incomplete raise does not reopen
   betting to it, its only action is fold (with betting reopened it would be fold or all-in).
6. **Capped all-in calls:** under the cap, an all-in call is legal only if at most one other live seat that
   has already matched the current bet keeps chips behind (two would close the betting into a multiway flop
   with a side pot; seats that still owe chips are capped themselves). Example (golden `v1_6_short_co`):
   UTG opens, HJ calls, a 2bb CO may not call all-in.
7. When rules 4-6 remove a call the actor may fold, and when they remove a check it may go all-in (under
   pot-limit: the maximum), even if its rule does not list that action (the cap's options). A decision with one legal action is still a node,
   so paths stay explicit.

### 5.4 Actions offered

From `allow`, in this order, each only where legal:

| Kind | Token (node_paths.md §8) | Legal when |
|---|---|---|
| fold | `F` | to_call > 0 |
| check | `X` | to_call = 0 (the BB's option) |
| call | `C` | to_call > 0; at level 0 the SB completing (or a limp, with `open_limps`; rule 4a). Also produced by an allowed `allin` that does not exceed the current bet, or when the actor may not raise (§5.1 reopening): the all-in *is* the call. A call for less than to_call is an all-in call. Amount: §5.1 |
| raise | `R<to>` | the actor may raise and its effective all-in exceeds the current bet; one action per size, ascending |
| allin | `A<to>` | the actor may raise and the effective all-in exceeds the current bet (it may be an incomplete raise) |
| max | `A<to>` or `R<to>` | the same action as `allin` (PL3r): the largest legal raise. Under no-limit the all-in. Under pot-limit, when the effective all-in is above the pot-limit maximum, a raise to the maximum (`R<to>`, merged with a sized raise of that amount; facing it is `raise`), else the all-in (`A<to>`) |

**Pot-limit** (`game.limit: "pl"`, the default of the `plo*` variants; plo.md §5.1, docs/design/pl3r.md): the
maximum raise-to is `current_bet + pot + (current_bet − commit[actor])`, with `pot` every commitment and the antes.

**Raise sizes** (`raise`, raise-to amounts): `Nbb` = N big blinds; `Nx` = N × current_bet; `Nc` = N chips (N > 0);
an optional `+Mbb/caller` adds M bb per caller (e.g. `3x+1bb/caller` iso-raises). Then: round to the nearest
multiple of `chip_unit` (halves up); below `current_bet + min_raise_inc` → the minimum raise; at or above the
effective all-in → dropped (the all-in, if allowed, covers it); equal amounts merge. Antes never count. Under
pot-limit, where the maximum is below the effective all-in, a size above the maximum plays as the maximum
(merged with an equal size or `max`) and is never dropped; where the all-in is legal the no-limit rule applies.

### 5.5 End of the round

- One live seat left → **fold terminal** (no rake under `no_flop_no_drop`).
- Betting closed (every live seat with chips has acted since the last raise and matched the current bet) or
  at most one live seat with chips left and it has matched: if at most one live seat has chips behind →
  **all-in terminal** with k = live seats (dealt-board showdown, side pots); else a **flop root** (k live
  seats ≤ `max_postflop_players`; rules 1 and 4-6 guarantee it, the interpreter and the stub assert it, and
  check_spot reports a violation as the `/tree` diagnostic, never as an exception).
- A flop root's **pot type** is its level: 0 `limped`, 1 `srp`, 2 `3bp`, 3 `4bp`, ≥ 4 `5bp+`.

### 5.6 Postflop and leaves

`postflop: [{when: {pot_type: [...], players: 2}, tree: <sizes tree, seat entries by role>}]`, first match per
flop root. The matched root is the HU postflop game with that tree, its pot and the stacks of the line
(projected exactly by the HU engine, preflop_scope.md §5.6). A root without a match is a **leaf**, valued by
`leaf_model`: `{kind: equity}` (the default: the pot shared by all-in equity, a showdown on a dealt board) or
`{kind: eqr, params: {heads_up: {<pot type>: [OOP, IP]}, three_way: {<pot type>: [OOP, MID, IP]}}}` (MC8,
docs/design/mc8.md: each pot split by factor × class equity, normalized; pot types `limped`, `srp`, `3bp`, `4bp`,
`5bp+`; factors in (0, 10]; omitted entries take the documented defaults and the normalized spot writes the
whole table). With `eqr`, `max_postflop_players` may be at most 3. Under every leaf model a `postflop` entry must
not match a root of three or more players (the postflop engine is heads-up: add `players: 2`; with a cap of 3 an
entry without it is refused at `/tree/postflop/<r>`). The bet abstraction (rules, sizes, leaf model) is part of the spot and its key; the card
abstraction (buckets), sampling and solver parameters are engine options (mccfr.md §6).

### 5.7 Profiles in the goldens

`tests/fixtures/mccfr/tree_counts.json` holds six profiles as rule lists: `pushfold` (one rule: fold or
all-in), `v1` (preflop_scope.md §2.2: the user's first 6-max game), `v1_2sizes`, `alt` (the second golden
profile), `limps` (a semantics profile with `open_limps: true`: limps from every position, a `facing: allin`
rule) and `limps_off` (the same rules with open limps at the default: only the SB completes). Every profile
but `limps` leaves `open_limps` and `max_postflop_players` at their defaults (no open limps, heads-up flops). The `v1` list, which also is `schemas/examples/v2/6max_100bb.ispot`:

```json
[ {"when": {"facing": "unopened", "position": ["SB"]}, "allow": ["fold","call","raise"], "raise": ["3bb"]},
  {"when": {"facing": "unopened"},                      "allow": ["fold","raise"],        "raise": ["2.5bb"]},
  {"when": {"facing": "limp", "position": ["BB"]},     "allow": ["check","raise"],       "raise": ["4x"]},
  {"when": {"level": 1, "position": ["SB","BB"]},      "allow": ["fold","call","raise","allin"], "raise": ["4x"]},
  {"when": {"level": 1},                                "allow": ["fold","call","raise","allin"], "raise": ["3x"]},
  {"when": {"level": 2},                                "allow": ["fold","call","raise","allin"], "raise": ["2.2x"]},
  {"allow": ["fold","call","allin"]} ]
```

An open-jam threshold is one more rule before the second: `{"when": {"facing": "unopened", "eff_bb_lte": 15},
"allow": ["fold","raise","allin"], "raise": ["2bb"]}`.

### 5.8 Settings and arbitrary trees (a later goal)

The profiles and test cases are kept simple (user, 2026-12-07): only heads-up pots see a flop, and nobody
limps except the SB completing when folded to. Both are **settings of the rules tree**, not structural
assumptions of the format, the interpreter or the stub:

| Setting | Default (every profile and golden case except `limps`) | Enables later |
|---|---|---|
| `max_postflop_players` | 2: the cap (rule 1) and rules 4b-6 keep every flop root heads-up | 3: 3-way postflop pots (MC14; the schema maximum today). Larger values (multiway postflop) need a higher schema maximum and a multiway postflop engine; rules 1 and 4-6 are written for any value, the fuzz checks 2 and 3 |
| `open_limps` | false: the SB completes when folded to, nobody else limps (rule 4a) | true: open limps and over-limps wherever the rules allow them, kept within the cap by rule 4b; iso-raise sizes (`+Mbb/caller`) and `limpers_gte` address them (golden profile `limps`) |
| `capped_raises` (MC20a) | `"allin"`: a capped actor (rule 1) folds, checks or goes all-in (under pot-limit: the maximum); every case before MC20a | `"rules"`: a capped actor also raises its matching rule's sizes (cold 4-bets, squeezes); calls stay capped, so flop roots stay within `max_postflop_players` (goldens `*_capped_rules`, docs/design/mc20a.md). New documents and presets write `"rules"` (MC20b) |

**Arbitrary trees** (open limps, multiway postflop pots, later also straddles) are a later goal; per-node menus
are `tree.edits` (§5.9, MC21a). The machinery they need stays in the rule layer and is tested while the default profiles do not use
it: rule 4b, `limpers_gte`, per-caller sizes and the cap value, with the `limps_*` goldens and the fuzz
(random `open_limps` and caps 2 and 3).

### 5.9 Tree edits (`tree.edits`; MC21a, docs/design/mc21.md; normative)

A rules tree may carry `edits`: at most 1,024 edits that change decisions' menus over the rules. Executable form:
`rules_tree.py` (`Edit`, `base_menu`, `apply_menu_op`, `build_actions`, `walk`); the compiler matches it node for
node (`gpusolver_mccfr_compiler_diff*`, with random edits).

**Edit.** `op` and its fields, a target, and the display-only `note` and `hint` (the C4 path of the target when the
app last applied it):

| Op | Fields | Effect on the menu `(allow, sizes)` |
|---|---|---|
| `set_menu` | `allow` and / or `raise` (one at least) | each given field replaces the menu's (`allow`: the rule tokens; `raise`: at most 8 sizes in the grammar of §5.4); a non-empty `raise` also allows `raise` |
| `add_size` | `size` | appends the size and allows `raise`; an expression the menu already lists adds nothing; a 9th size is refused (error) |
| `remove_action` | `action`: `F`, `X`, `C`, `A`, `R`, `R<k>of<n>` | `F`, `X`, `C`, `A` take the kind out of `allow` (a menu op); `R`, `R<k>of<n>` remove one raise from the built actions (step 5) |

**Target.** `at` (a selector, node_paths.md §9) only: that decision. `when` (a §5.2 predicate object) only: every
decision where it holds (a *pattern*). Both: every decision at or below `at` where `when` holds. Pattern edits
take only the kinds `F`, `X`, `C`, `A` as `action`.

**The menu pipeline at a decision** (whatever the list order):

1. the base: the cap (rule 1, with `capped_raises` as §5.8), else the first matching rule, else the default (rule 3);
2. pattern edits that hold here, in list order;
3. node edits at this decision (`at` names it, no `when`): menu ops (`set_menu`, `add_size`, kind removes) in list
   order;
4. the actions: §5.4 and rules 1, 4-7 applied to the edited menu exactly as to a rule's. So the cap holds (a capped
   seat never calls; an edit may give it raise sizes also under `capped_raises: "allin"`), a limp needs `open_limps`
   (rule 4a), betting not reopened stays closed, rule 7 restores fold or the all-in, sizes clamp to the minimum raise
   and the pot-limit maximum, merge on equal amounts and drop at the effective all-in;
5. node raise removes: `R` the node's only sized raise, `R<k>of<n>` the k-th smallest of its n, counted on the
   step-4 list.

A decision left with no action is an error at `/tree/edits/<i>` (i the last edit applied there). A selector step
names the **final** actions of its node (after step 5), so every `at` resolves top-down against the edited tree in
one pass, and node edits commute: normalization may sort them (§7).

**Status.** Every edit is `applied` (it changed at least one decision), `no_effect` (it matched, nothing changed:
info), `unmatched` (a pattern no decision matches: warning), `stale` (a selector step no action of its node
matches, a step past a terminal or flop root, a seat that is not the actor, a target that is not a decision; or a
raise remove naming no raise: error) or `error` (refused: a 9th size). The tree is built without stale and refused
edits so tools can show it, but the spot has errors (Build is blocked). An empty or absent list builds the tree of
before MC21a, bit for bit.

## 6. Postflop-rooted HU spots

The gs.spot/1 S3 spot in v2 (`schemas/examples/v2/S3_QsJh2h.ispot`):

```json
{ "schema": "gs.spot/2",
  "game": {"variant": "nlhe", "bb": 10, "chip_unit": 1, "rake": {"pct": 0}},
  "seats": [ {"id": "BB",  "stack": 975, "committed": 27.5, "range": "99-22,AJs-A2s,..."},
             {"id": "BTN", "stack": 975, "committed": 27.5, "range": "22+,A2s+,..."} ],
  "start": {"street": "flop", "board": "QsJh2h", "pot": 55},
  "tree": { "kind": "sizes", "syntax": "pio", "sizes": { "flop": [{"seat": "BB", "bet": "33"}, ...] }, ... } }
```

Mapping from gs.spot/1 (how MC0b rewrote the code, fixtures and templates; no converter is shipped): `players` → `seats` in
OOP, IP order (v1's `to_act` seat first); `ranges[id]` → `seats[i].range`; `start.committed[id]` →
`seats[i].committed`; `start.in_hand` and `role` are dropped; `game.ante` (a number, unused by the HU engine)
→ `{mode: none}` or `{mode: each, amount}`. The sizes tree is unchanged: `seat` entries keep naming seat ids
(an entry may instead name `role: OOP / IP`, which the rules.postflop trees need); `edits`, template paths,
`syntax`, every option and the normalization rules of spot_adapter.md §4 carry over.

## 7. Canonical form, normalization, spot key

- Canonical JSON exactly as schemas/README.md §3 (nulls dropped, sorted keys, shortest numbers).
- Normalization fills every default explicitly (`chip_unit`, `sb`, `ante`, `rake`, `max_postflop_players`,
  `open_limps: false`,
  `postflop: []`, `leaf_model {kind: equity}` for rules trees; the sizes defaults of spot_adapter.md §4),
  writes ranges in the engine's compact form (a full range stays absent), sorts flop cards, writes preflop
  sizes in canonical text (`2.5bb`, `3x`, `250c`, shortest numbers), writes each preflop rule's `when` in one
  form (MC6 fix round: `facing` always a list in the order unopened, limp, raise, allin; `position` in table
  order SB, BB, UTG, …, BTN and `seat` ids sorted, both without repeats; unset predicates absent) and drops
  rule `note`s (display only).
  Rule order is kept (first match wins). Normalization never changes the tree. One exception to "every
  default explicit": `tree.capped_raises` (MC20a) is written only when it is `"rules"`; absent and `"allin"`
  normalize to the same text, so every spot from before MC20a keeps its normalized form and spot key (saved
  solutions, library rows and fixtures stay valid; mc20a.md §3).
- `tree.edits` (MC21a, §5.9) is written only when non-empty (`[]` normalizes to absent: no key of a spot without
  edits changes). Each edit drops `note` and `hint`; `at` is written as the selector with every seat (C4 chip paths
  and seat-less steps resolved in the edited tree); `when` as a rule's (plus `aggressor_position` and
  `opener_position` in table order); `allow` in the order fold, check, call, raise, allin (`max` under pot-limit);
  sizes in canonical text. Order: the patterns in list order, then the node edits stable-sorted by `at` (string
  order), at each node the menu ops in list order before the raise removes, these by rank without repeats. This
  order changes no tree (§5.9), so equal edit sets share a key; normalization is idempotent.
- **Spot key version 3** (`spot_key_v` = 3 in gs.index/1): `"3:<first 32 hex digits of SHA-256>"` of the
  canonical JSON of the normalized gs.spot/2. Versions 1 (hash of the normalized gs.spot/1) and 2 (E14's
  canonical-board key) belonged to gs.spot/1 and went away with it in MC0b (src/spot/spot_key.hpp computes
  version 3; `check_spot` returns it). For a
  **postflop-rooted** spot, version 3 first applies E14's canonicalization (dead combos stripped from the
  ranges, the board canonicalized under suit permutation, ranges permuted with the stabilizer tie-break),
  so suit-isomorphic HU spots share a key as they do today; seats are already in a canonical order (§3). A
  **preflop-rooted** spot has no board: the key hashes the normalized spot as is (ranges, usually absent,
  are not suit-canonicalized; two suit-permuted copies of a non-symmetric preflop range get two keys, which
  is harmless; MC0b computed version 3 for postflop-rooted spots only; since MC6 `check_spot` routes a
  preflop-rooted spot to `spot::check_preflop`, which normalizes and keys it, mc6.md §4). Keys are an index column (D36), so the library index rebuilds once (MC0b: a `meta`
  `spot_key_v` other than 3 rebuilds it).

## 8. Diagnostics (check_spot) the schema cannot express

| Pointer | Condition |
|---|---|
| `/seats/<i>/id` | duplicate seat id, or an id outside the schema's pattern `^[A-Za-z][A-Za-z0-9_+]{0,15}$` (node paths prefix steps with `<id>:`) |
| `/seats` | seat count outside the engine's range (`hu_postflop`: exactly 2; `pushfold_exact`: 2-3; `nlhe_mccfr`: 2-10) |
| `/start/board` | board length does not match `start.street`, or duplicate cards |
| `/seats/<i>/stack` | postflop-rooted HU: unequal stacks (the HU engine's rule) |
| `/seats/<i>/range` | empty range, parse error (the token), or (postflop) every combo blocked by the board |
| `/game/sb` | sb > bb |
| `/tree/preflop/<r>/when/position` | a position the seat count does not have (warning) |
| `/tree/preflop/<r>/when` | a rule after an unconditional one (warning: unreachable) |
| `/tree/preflop/<r>/raise` | `raise` sizes without `raise` in `allow` (warning) |
| `/tree/postflop/<r>/tree/sizes/...` | a `seat` entry in a rules.postflop tree (roles only) |
| `/tree` | a multiway flop root under `max_postflop_players` (an internal error: §5.5 guarantees it cannot happen; reported as a diagnostic, never thrown) |
| `/tree/preflop` | a decision with no legal action (the matching rule offers nothing legal there, e.g. only `check` facing a bet); the message names the path |
| `/tree/preflop` | the preflop tree past the compiler's node budget (4M nodes), or a line past its depth budget (10,000 actions: a rule that re-raises by the minimum with neither fold nor call, as many actions as stack / min-raise) |
| `/tree/leaf_model` | an unknown model for the engine; `eqr` with `max_postflop_players` above 3 |
| `/tree/leaf_model/params/...` | an unknown key, a pot type outside the five, a factor list of the wrong length or a factor outside (0, 10] (MC8) |
| `/tree/postflop/<r>` | an entry that matches a flop root of three or more players (the postflop engine is heads-up; MC8) |
| `/tree/preflop/<r>` | info: no decision of this spot uses the rule (MC3's compiler; the rules editor may grey it out) |
| `/game/variant`, `/game/limit` (rules trees) | an unknown variant; `limit` other than `nl` / `pl` (`fl` reserved). The rule layer compiles every variant and both limits (PL3r); the preflop engines (`check_preflop`) refuse a variant other than `nlhe` and `pl` until PL8 |
| `/seats` (rules trees) | more seats than one deck deals for the variant (PLO5 9, PLO6 7; plo.md §2.3) |
| `/tree/preflop/<r>/raise/<j>` | warning (pot-limit): the size is above the pot-limit maximum at N decisions and plays as the maximum there (PL3r) |
| `/tree/preflop/<r>/allow/<i>` | info (pot-limit): `allin` plays as the pot-limit maximum (`max` says the same) |
| `/tree/edits/<i>/at` | error (MC21a, §5.9): a stale or malformed selector; the message names the step and what the node offers ("step 4 `BTN:R`: BTN has 2 sized raises here; the edit was written for one (F, R200, R250 at F/F/F)") |
| `/tree/edits/<i>/action` | error: a raise remove naming no raise of its node; a rank in a pattern edit; not a selector step |
| `/tree/edits/<i>` | error: no target, `set_menu` with neither field, a decision left without an action (names the path); warning: a pattern matching no decision; info: no effect |
| `/tree/edits/<i>/op`, `/size`, `/raise/<j>`, `/allow/<j>`, `/when/...` | error: unknown op or member, a bad size, a bad token, as rule predicates; `/size` also a 9th size at a node (refused) |
| `/tree/edits/<i>/allow/<j>` | warning (node edit) or info with a count (pattern): the kind is not offered (the cap, open limps off, betting not reopened, nothing to fold to) |
| `/tree/edits/<i>/raise/<j>`, `/size` | info: raised to the minimum raise, or dropped at the all-in where the menu allows it; warning: above the pot-limit maximum (plays as it), or dropped at the all-in where it is not allowed |

## 9. gs.spotdoc/2

`schemas/gs.spotdoc.v2.json`: gs.spotdoc/1 with `schema: "gs.spotdoc/2"`, `spot` a gs.spot/2 and `engine.options`
an open object, described per engine by `EngineInfo.options_schema_json` (hu_postflop: backend, isomorphism;
nlhe_mccfr: mccfr.md §6). Engine-aware defaults: an absent `engine.engine_id` is `hu_postflop` for a
postflop-rooted spot and `nlhe_mccfr` for a preflop-rooted one, and an absent `targets.target_metric` is the
engine's default for its primary metric (hu_postflop 0.3 % pot; nlhe_mccfr 0, never reached). `solutions[].mode`
adds `preflop_only` (gsol_format.md §8.4). Otherwise targets, solutions and ui are unchanged (`ui.view` is the
ViewState string of node_paths.md §6).

## 10. Files and tests

| File | Content |
|---|---|
| `schemas/gs.spot.v2.json`, `schemas/gs.spotdoc.v2.json` | the schemas |
| `schemas/examples/v2/*.ispot` | goldens: S3 QsJh2h (HU postflop), 6-max 100bb (the user's first game), push/fold 6-max 10bb with antes, HU 100bb blueprint with config-B postflop trees by role |
| `tests/fixtures/mccfr/tree_counts.json` | tree-count goldens (preflop_scope.md §2.3) as rule profiles × seat counts |
| `tests/fixtures/path/preflop/*.json` | gs.pathvectors/2: every node of 11 small trees (node_paths.md §8); a spot with `tree.edits` adds each node's selector (`v1_3_100bb_edits`, MC21a) |
| `tools/mccfr/rules_tree.py` | the reference interpreter (`--check`, `--counts`, `--paths`, `--case-paths`, `--check-paths`, `--spot`) |
| `tools/schemas/validate.py` | validates the goldens, the HU templates (`schemas/examples/*.ispot`), every golden profile and path-vector spot, rejects 50 broken variants (MC0b folded validate_v2.py into it) and 23 broken preflop edits (MC21a) |

CTests: `gpusolver_schema_validate` (skipped without `jsonschema`), `gpusolver_mccfr_tree_counts`,
`gpusolver_mccfr_path_vectors`, `gpusolver_mccfr_rules_fuzz`; MC3's rule compiler
(`include/gpusolver/mccfr/preflop_tree.hpp`, docs/design/mc3.md): C++ `mccfr_rules_*` and
`gpusolver_mccfr_rules_goldens` against the same files, `gpusolver_mccfr_compiler_diff` (node for node against
the interpreter on random spots), `gpusolver_mccfr_rules_fuzz_cpp`; the stub's tree is the compiler's
(`api_mccfr_stub_tree_counts` / `_path_vectors`).
