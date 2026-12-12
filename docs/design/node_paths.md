# Node paths, Pio ids, runout templates, links and ViewState (contract C4)

Status: **frozen in W0** (gui.md §6.1 C4). Changes go first as a small PR to this file and to the
vectors, then dependants (E3, E11, SuiteCore `NodePath`, Library) rebase.

A **node path** is the only node identity in saved state: `.ispot` `ui.last_path`, favorites, deep links,
node locks, history, the CLI. Pio node ids are a display and paste format converted at the edges (the node
field, paste, UPI, export). Arrays of seats are used everywhere; HU postflop has seats 0 (OOP) and 1 (IP),
but no path or link ever says "OOP" or "IP".

## 1. Canonical grammar

```
path  := "-" | step ("/" step)*
step  := [seat ":"] act | "D" card+
act   := "F" | "X" | "C" | ("B" | "R" | "A") chips
chips := "0" | [1-9][0-9]{0,14}          ; integer chip units, no sign, no leading zeros
seat  := [A-Za-z][A-Za-z0-9_+]*           ; seat id from the SpotSpec players (e.g. BTN)
card  := rank suit                       ; rank "23456789TJQKA", suit "cdhs" (lower case), e.g. 8d
```

- `-` is the spot root. There is no trailing `/`, no empty step, no whitespace.
- `F` fold, `X` check, `C` call. `B`, `R`, `A` carry the **street bet-to** amount of the actor after the
  action (the engine's token amount: `TreeNode` street commitment), not the increment and not the
  cumulative amount: `X/B18/R54` = check, bet 18, raise to 54 on the same street.
  **Units.** Postflop amounts are the engine's: chips / `game.chip_unit` (spot_adapter.md). `Action::street_to`,
  `total_commit` and the node headers report chips (the engine amount x chip_unit), so with chip unit 10 the
  step `B5` is a bet to 50 chips. With the default chip unit 1 the two are the same. Preflop steps (§8) are in
  chips.
  `A` is a bet or raise that puts the actor all-in; it is written `A` even when the all-in is a bet.
- `D` deals cards at a chance node, in deal order: `D8d` (turn), `D3c` (river). One step per chance node;
  a multi-card deal (`DQsJh2h`, a flop inside a preflop-rooted path) is one step.
- `seat:` is optional when the actor is implied by the tree (always, for HU postflop). Writers in v0.1
  never emit it; readers accept it and check it against the actor (`kInvalidArgument` on a mismatch).
- Paths are compared as strings. `NodePath(steps:)` printing is the normal form; parsing then printing a
  valid path returns it unchanged (Swift `NodePathTests.grammar`).

Examples (S3 QsJh2h, pot 55, stacks 975: 33% flop bet, 75% turn/river bet, 3x raise):

| Path | Node |
|---|---|
| `-` | root, OOP to act |
| `X` | OOP checked, IP to act |
| `X/B18` | IP bet 18, OOP to act (fold / call) |
| `X/B18/C` | turn chance node |
| `X/B18/C/D8d` | first turn decision after the 8d |
| `X/X/D8d/X/B41/R123/C` | turn: check, bet 41, raise to 123, call; river chance node |

## 2. Display suits and resolution

Paths always use the **displayed** suits, the cards the user picked. The engine solves one representative
per class of strategically identical cards (suit isomorphism, `isomorphism.hpp`), so a source **resolves**
a path before reading data:

1. Start with the identity suit permutation `perm` (display suit → solved suit) and the solved board =
   the spot board (the **root board**: 3 cards for a flop spot, 4 for a turn spot, 5 for a river spot).
2. For each `D` step, map the dealt card through `perm`. At this chance node (solved board so far), a suit
   transposition `(a b)` is a **symmetry** only if all three hold (the engine's rule, `isomorphism.hpp`):
   - it maps the **root board** to itself as a set (suits `a` and `b` hold the same ranks on the root
     board),
   - it **fixes every card dealt after the root** (no turn / earlier dealt card has suit `a` or `b`), and
   - the ranges are suit-symmetric under it (`weights[p][i] == weights[p][σ(i)]`; true for range-text
     ranges without suit-specific weights).

   Symmetries generate classes of interchangeable suits. The **representative** of the dealt card is the
   card of the same rank with the **smallest suit in its class**. If it differs from the card, swap the two
   suits in `perm` (composition). Append the representative to the solved board.
3. Action steps are unchanged (amounts do not depend on suits).

Equal rank sets on the board **so far** are not enough: on the rainbow flop QsJh2d with turn 2c, clubs and
diamonds both hold {2}, but `(c d)` does not map the flop to itself, so the engine instantiates both 3c and
3d on the river and neither resolves through the other. A flop with no symmetry (any rainbow flop) never
has one later in the tree.

The engine is the reference: `api_path_vectors_engine_resolution` (tests/api/test_paths.cpp) recomputes
every vector's `resolved` and `perm` with `next_card_outcomes` on the spot's ranges, and the stub
(`StubGame::representative`) implements the same rule.

`NodeView.resolved_path` is the solved instance; `NodeHeader.path` and `board` stay in display suits.
Per-hand data is returned in **display** suits (the source applies the inverse permutation to the 1326
arrays), so the grid never sees a permuted hand. Example on QsJh2h (clubs and diamonds interchangeable):

| Display | Resolved | perm (c d h s →) |
|---|---|---|
| `X/X/D8d` | `X/X/D8c` | `d c h s` |
| `X/X/D8d/X/X/D3d` | `X/X/D8c/X/X/D3c` | `d c h s` |
| `X/X/D8d/X/X/D8c` | `X/X/D8c/X/X/D8d` | `d c h s` (8c displayed → 8d solved; d no longer interchangeable) |
| `X/X/DAh` | `X/X/DAh` | identity (hearts are not interchangeable) |

On the rainbow QsJh2d nothing resolves: `X/X/D2c/X/X/D3d` → `X/X/D2c/X/X/D3d`, identity.

The ChanceView lists all 52 cards in card-index order with `dealt` / `isomorphic` (with its representative)
/ `dead` (on the board or earlier on the path). The database (v0.4+) resolves through the canonical-board
permutation instead; paths do not change.

## 3. Pio form (node ids)

PioSOLVER names nodes `r:0:` + one token per step, separated by `:` (UPI documentation, "add_line" and node
ids [Pio S5]):

| Canonical | Pio | Rule |
|---|---|---|
| `-` | `r:0` | root |
| `X` | `c` | check and call are both `c` |
| `C` | `c` | |
| `F` | `f` | |
| `B18`, `R54`, `A975` | `b<total>` | **cumulative chips the actor has put in since the spot root** (all streets), not the street amount |
| `D8d` | `8d` | the card, display suits |

The cumulative amount is `TreeNode::commit` of the actor after the action, the same quantity as
`Action.total_commit` in C1 (UPI: "0 30 30 30 90" is check, bet 30, call, check, bet 60 with 90 in
total). Example: `X/B18/C/D8d/X/X/D3d/X/B68` ↔ `r:0:c:b18:c:8d:c:c:3d:c:b86` (18 on the flop + 68
on the river).

- **Pio → canonical** needs the tree (to tell a check from a call, and to turn cumulative amounts back into
  street amounts and pick `B`/`R`/`A`): `Solution::canonical_path` / `gs::api::convert_path` (E3).
- An `r:0` prefix is optional on input; `isolver://open?...&path=` links are accepted by `canonical_path`
  too (the `path` parameter is taken).
- Unknown token → `kNotFound` with `Status.location` = the token.
- Parsing (E3, `src/nav/navigator.cpp`): `c` is the node's check or call, `f` its fold, `b<N>` the bet / raise /
  all-in after which the actor has `N` chips in since the root; at a chance node a token is a card (`8d`). Input
  starting with `r:` is a Pio id; otherwise the canonical grammar is tried first and, for a single-segment input
  without `/` that fails it, the Pio form (`c:b18`). Links (`isolver://…`) are percent-decoded (`%2F`); `+` stays
  literal (seat ids such as `UTG+1`).

**Implementation notes (E3).** `nav::Navigator` resolves with the solve's own chance outcomes
(`TreeLayout::outcomes` for a built solver, memoized `next_card_outcomes` for the tree-only navigator used by
`convert_path`), so it cannot disagree with the engine. Error codes and locations: `kInvalidArgument` for a
malformed step (empty step: the byte offset; bad chips, lower-case rank / upper-case suit, malformed or wrong
seat prefix: the token), `kNotFound` for a well-formed step that does not exist here (unknown size, dead card,
an action at a chance node, a step past a terminal, several cards in one `D` step; the token). An all-in call
before the river leads to a **runout chance node** (the engine tree deals the remaining cards before the river
showdown): its header kind is `chance` and `D` steps below it are valid. The vectors (generated from
`tree_info --dump`, which prints a runout as a terminal, as postflop-solver keeps it) label such nodes `T`;
`api_nav_path_vectors_engine` accepts a runout chance node for `T`.

## 4. Runout templates (v0.2, E9)

A template replaces a `D` step by `D*`: `X/B18/C/D*/X` is "the node after OOP checks on every turn card".
`Solution::runouts(template, fields)` returns one row per card in card-index order (unavailable cards
flagged), plus a combo-weighted average row. At most one `D*` per template in v0.2.

**Template paths** (W1): a path in which **every** chance step is `D*` names a node of the template tree
(one node for all cards; amounts do not depend on cards). The tree outline (`Solution::outline`,
`spot_outline`) and the tree edits of gs.spot/2 (`tree.edits[].at`) use them; a concrete path maps to its
template by replacing each `D<cards>` step with `D*`. Semantics of runout reports, line frequency and outlines:
docs/design/gui_contracts.md §4.3–§4.4.

## 5. Deep links (v0.2, E11 / U5)

```
isolver://open?sol=<solution_id>&file=<hint>&path=<canonical>&v=<ViewState>
isolver://solve?spec=<base64url of gs.spot/2 canonical JSON>
```

- `sol` is the UUIDv7 `solution_id` (gs.sol/1 header); `file` an optional percent-encoded path hint; `path`
  a canonical path, percent-encoded (`/` may stay literal); `v` a ViewState string (§6). A link never
  carries a `SpotKey` (D36: spot keys are an index column that may change version).
- Unknown query parameters are ignored; a missing `path` means the root.

## 6. ViewState string (v0.2 codec; grammar frozen now)

A compact, order-independent `key=value` list joined by `;` (so it fits in one query parameter):

```
viewstate := pair (";" pair)*
pair      := "t=" ("tree" | "browser")
           | "m=" ("strategy" | "strategy_ev" | "ev" | "equity" | "eqr" | "range" | "compare_ev")
           | "g=" ("actor" | "all" | seat-index)            ; never "oop"/"ip"
           | "u=" ("chips" | "pot" | "bb")
           | "d=" dock-tab-id
           | "f=" filterset                                  ; FilterSet codec (U7), base64url JSON in v0.2
```

Defaults when absent: `t=browser;m=strategy;g=actor;u=chips`, no filters, no dock tab. Unknown keys are
ignored (forward compatibility).

## 7. Vectors (tests/fixtures/path)

`tests/fixtures/path/<spot>.json` (`gs.pathvectors/1`) are generated from the **engine's** `ActionTree`
(`tools/path_vectors/make_path_vectors.py`, `bench/tree_info --dump`) for the goldens S3 QsJh2h (two-tone
flop) and S3 QsJh2d (rainbow). One-deal paths use every turn card of the generator's list (8d, Ah, 2c, Qd,
8c, Ks); two-deal paths rotate through all turn × river pairs (rivers 3d, 8c, Kh, 2d, Qc), so every turn
appears with rivers. `resolved` / `perm` are checked against the engine (§2). Each vector: `kind`
(N decision, T terminal, D chance), `display`, `pio`, `resolved`, `perm` (display suit → solved suit over
`cdhs`).

- C++ `tests/api/test_nav.cpp` (E3, `api_nav_path_vectors_engine`): **every** vector on the engine's own S3
  trees (tree-only navigator, no arena): display path, Pio id, resolved path, `perm`, node kind, and
  `canonical_path(pio)` == display.
- C++ `tests/api/test_paths.cpp`: navigate each display path; `header.pio_id` == `pio`, `resolved_path` ==
  `resolved`, `canonical_path(pio)` == `display`. On the W0 stub only paths inside its smaller tree are
  checked (about 57%); E3 requires every vector on the real engine.
- Swift `NodePathTests.vectors`: every display and resolved path parses and prints back unchanged; resolved
  paths differ from display paths only in the suits of dealt cards.

Regenerate after a tree-semantics change (and review the diff):
`python3 tools/path_vectors/make_path_vectors.py build/bench/tree_info tests/fixtures/path`.

## 8. Preflop-rooted paths (MC0 addendum, gs.spot/2)

Status: **contract, MC0 (2026-12-07)**; additive, the grammar of §1 is unchanged. Engines: `nlhe_mccfr`,
`pushfold_exact`, `nlhe_mccfr_stub` (docs/design/mccfr.md), spots: preflop-rooted gs.spot/2
(docs/design/spot_v2.md).

- Seats are gs.spot/2's (postflop action order, the button last); the actor of each step follows from the
  tree, so writers never emit `seat:`. Seat ids such as `UTG+1` already fit §1's `seat` production.
- Steps: `F`, `X` (the BB's option), `C` (a limp, the SB completing, a call, an all-in call for less),
  `R<to>`, `A<to>`. Never `B` preflop: the blinds are a bet. Amounts are **street bet-to in chip units with
  the blinds counted and the antes not**; preflop profiles use bb = 100 chips, so `R250` is a raise to
  2.5 bb and `A10000` an all-in for 100 bb. Below a blueprint's flop root the steps use the postflop
  template's engine units (§1 units: chips / `game.chip_unit`), like a heads-up postflop spot of the same chip
  unit, while the headers, `street_to`, `total_commit` and the gs.sol/2 tree/v2 records are in chips.
- A flop root is a chance node whose step deals the three flop cards in one `D` step (`DQsJh2h`, §1). Board
  cards in preflop-rooted trees are never isomorphic-resolved at the flop: all 52 cards are `dealt` in
  ChanceView (no hole cards are public). **Normal form of the 3-card step:** the cards in descending card
  order (rank, then suit s > h > d > c), the order spot normalization gives `start.board` (`DQsJh2h`, never
  `D2hJhQs`). Readers accept the three cards in any order; `canonical_path`, `resolved_path` and every writer
  (favourites, links, fixtures) emit the sorted form, so paths compare as strings. Turn and river follow as single-card `D` steps (blueprints, MC10).
- In a solution without postflop, navigating past a flop root answers `kNotFound`, `location` = the `D`
  step, message "postflop is not part of this solution" (fixture
  `tests/fixtures/mccfr/api/nav_error_postflop.json`).
- Pio form: none. `header.pio_id` is empty and `canonical_path` / `convert_path` of an `r:0:…` id answer
  `kUnsupported` for preflop-rooted trees.
- Examples (6-max 100bb, seats SB, BB, UTG, HJ, CO, BTN; the first actor is UTG): `F/F/F/R250` = UTG, HJ, CO
  fold, BTN opens to 2.5 bb; `F/F/F/R250/F/R1000/C` = SB folds, BB 3-bets to 10 bb, BTN calls (a flop root,
  pot type `3bp`); `F/F/F/F/C` = folded to the SB, which completes (limps).

**Vectors (`tests/fixtures/path/preflop/<name>.json`, `gs.pathvectors/2`).** Written by
`tools/mccfr/rules_tree.py --case-paths` from the golden cases of `tests/fixtures/mccfr/tree_counts.json`:
`pushfold_2_10bb`, `pushfold_3_10bb`, `pushfold_6_10bb`, `v1_2_100bb`, `v1_3_short_bb`, since the MC0
review `v1_3_bb_short` (a big blind all-in for less) and `limps_3_covering_jam` (limps, a covering all-in),
since MC3 `pushfold_3_short_sb_btn` (two all-in calls for less than the big blind, spot_v2.md §5.3 rule 4b), and
since MC21a `v1_3_100bb_edits` (a spot with `tree.edits`: every node also carries its `selector`, §9).
Top level: `schema`,
`name`, `spot` (the gs.spot/2 spot), `seats`, `positions`, `nodes`. One entry per node in depth-first order
with children in action order: `path`, `kind` (`N` decision, `F` fold terminal, `S` all-in showdown, `D` flop
root), `pot` (antes included), `committed` (per seat since the hand began, antes included), `stacks` (behind),
`live` (0/1 per seat); decisions add `actor` and `actions` (tokens in order); flop roots add `pot_type`
(`limped`, `srp`, `3bp`, `4bp`, `5bp+`). Checked by the CTest `gpusolver_mccfr_path_vectors` (the interpreter
regenerates and compares), C++ `mccfr_rules_path_vectors` (MC3's rule compiler reproduces every node, field
for field) and `api_mccfr_stub_path_vectors` (the stub, whose tree is the compiler's). Regenerate after a semantics change (and review the diff):
`python3 tools/mccfr/rules_tree.py --case-paths tests/fixtures/mccfr/tree_counts.json <case> > tests/fixtures/path/preflop/<case>.json`.
These files live in their own directory so the HU tests that glob `tests/fixtures/path/*.json` never see them.

## 9. Edit selectors (MC21a, docs/design/mc21.md §4; preflop tree edits only)

Preflop tree edits (spot_v2.md §5.9) name their node with a **selector**, a chip-free form of the preflop path, so an
edit follows its node when a size value, the stacks or the antes change, and goes **stale** (an error that names
the step) when the line's structure changes. Selectors are an edit-only form: every other node path (saved state,
links, locks, the browser) stays the C4 path of §8.

```
selector := "-" | sstep ("/" sstep)*
sstep    := [seat ":"] sact                 ; normal form: the seat id always written
sact     := "F" | "X" | "C" | "A" | "R" | "R" k "of" n    ; k = 1..n, n = 2..9, one digit each
```

- `-` is the first decision. `F`, `X`, `C`, `A` name the node's fold, check, call (a call for less included) and
  all-in (under pot-limit the maximum is a sized raise unless it is the all-in). `R` is the node's only sized raise;
  `R<k>of<n>` the k-th smallest of its n sized raises (n is at most 9: 8 sizes plus the pot-limit maximum). A step
  counts the node's **final** actions (after its raise removes: the tree the user sees). `R` at a node with two
  sized raises, `R2of3` at a node with two, a kind the node lacks, a seat that is not the actor, a step past a
  terminal or flop root, are stale.
- **Input forms.** Readers also accept C4 steps (`R250`, `A10000`, as the browser copies a path) and steps
  without seats; normalization resolves them in the edited tree and writes the selector with every seat.
- `PreflopTree::selector(id)`, `walk_selector`, `selector_of_path`; `rules_tree.py` (`parse_selector`,
  `edge_steps`). Example (6-max 100bb, v1, a 2bb BTN open added): C4 `F/F/F/R250/F` is
  `UTG:F/HJ:F/CO:F/BTN:R2of2/SB:F`; without the added size it is `UTG:F/HJ:F/CO:F/BTN:R/SB:F`.
- `describe_tree` / `spot_outline` of a preflop-rooted spot give each node its `selector` and accept one as
  `from_path`.
