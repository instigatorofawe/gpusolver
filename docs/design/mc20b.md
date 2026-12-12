# MC20b: builder sizes in the preflop setup tab

Package MC20b (preflop_scope.md §8). Branch `mc/mc20b-builder-sizes` from MC20a's tip `fe146316` (MC20a is not
merged yet). The app's standard preflop profile gets Simple-Preflop-like size fields: per-position opens, separate
SB / BB / in-position 3-bets, a squeeze, 4-bets in and out of position and a cold 4-bet, several sizes per field;
presets and new documents write `tree.capped_raises: "rules"` (MC20a, docs/design/mc20a.md), so squeezes and
cold 4-bets take those sizes instead of fold-or-jam. Per-node edits are MC21 (docs/design/mc21.md).

Status: **done on the branch, not merged** (2026-12-12). Design §1-§4, results §5, decisions §6, open issues §7.

## 1. The fields and their defaults

Every field is a list of sizes in the gs.spot/2 grammar (spot_v2.md §5.4: `2.5bb`, `3x`, `3x+1bb/caller`),
comma-separated, at most 8 (the rule's `raise` list; `4x, 5.5x` gives two raises). The tab shows them in three
groups. Defaults (the 6-max, heads-up and 3-handed presets and new documents; the user tunes them):

| Group | Field | Applies to | Default | Rule (`when`) |
|---|---|---|---|---|
| Opens | Open | non-blind seats, unopened | 2.5bb | `{facing: unopened}` |
| | UTG / HJ / CO / BTN open (7-10 seats: UTG+1 .. UTG+3, LJ too) | that position, unopened; empty = Open | empty | `{facing: unopened, position: [P]}` |
| | SB open | the SB when folded to (heads-up: the button) | 3bb (heads-up 2.5bb) | `{facing: unopened, position: [SB]}` |
| | BB vs SB limp | the BB over the SB's completion | 4x | `{facing: limp, position: [BB]}` |
| 3-bets | In position | a non-blind seat facing an open | 3x | `{level: 1}` |
| | SB | the SB facing an open (also over the BB's raise of its limp) | 4x | `{level: 1, position: [SB]}` |
| | BB | the BB facing an open | **5x** (bigger than the SB's: the BB's polar range vs the SB's linear one) | `{level: 1, position: [BB]}` |
| | Squeeze | any seat facing an open and one or more callers; empty = the seat's 3-bet | 4.5x+2.5bb/caller (13.75bb over a 2.5bb open and a call) | `{level: 1, callers_gte: 1}` |
| 4-bets | In position | facing a 3-bet, acting after the 3-bettor postflop | 2.2x | `{level: 2, ip_vs_aggressor: true}` |
| | Out of position | facing a 3-bet, acting before it | 2.5x | `{level: 2, ip_vs_aggressor: false}` |
| | Cold 4-bet | facing a 3-bet with a third player in (see §2.2); empty = the in / out of position 4-bets | 2.4x | `{level: 2, in_pot_after_gte: 3}` |
| | (facing a 4-bet and more) | every seat | fold, call, all-in | `{}` |

The 6-max preset keeps its open sizes (2.5bb, SB 3bb); the old single "3-bet from the blinds" (4x) became SB 4x /
BB 5x, the single 4-bet (2.2x) became 2.2x in position / 2.5x out of position / 2.4x cold. "Third player" (the
setting of §3) is "With sizes" in the presets and new documents.

## 2. The rule list

### 2.1 Order (first match wins)

`standard_rules` (src/app/preflop.cpp) writes: SB open, the per-position opens (seat order), the open, BB vs
limp, [open limps: the iso-raise rule], squeeze, SB and BB 3-bets, the in-position 3-bet, cold 4-bet, the
4-bets in / out of position, the catch-all. The narrower rules come first: a squeeze node also matches the
3-bet rules, a cold 4-bet node also matches the 4-bet rules. Equal SB and BB 3-bets are written as one rule
`{level: 1, position: [SB, BB]}`, equal 4-bets as one `{level: 2}`, and empty optional fields write no rule, so
with SB = BB, IP = OOP and no squeeze / cold / per-position sizes the list is exactly spot_v2.md §5.7's seven-rule
profile (`schemas/examples/v2/6max_100bb.ispot`, golden `v1`). Per-position opens of positions the seat count
does not have are left out (a rule naming one draws a check_spot warning).

### 2.2 The cold 4-bet predicate

`callers`, `in_pot_after` and `ip_vs_aggressor` are as in spot_v2.md §5.1-5.2 (checked in rule_compiler.cpp's
`matches`). At level 2 under the heads-up cap (`max_postflop_players` 2, no open limps), `in_pot_after >= 3` holds
exactly at:

* a seat not yet in the pot facing an open and a 3-bet (the cold 4-bet: `F/F/F/R250/R1000`, the BB);
* after a squeeze (open, call, 3-bet), every seat still to act: the opener and the caller (both in the pot, a third
  live) and any seat not yet in.

There is no predicate "the actor is not in the pot", and the second case cannot be told apart from the first with
the existing predicates (`callers` counts calls since the last raise: 0 in both). So the field is the 4-bet with a
third player in: a cold 4-bet, or a 4-bet against a squeeze. Both are bigger than a heads-up 4-bet in practice
(dead money), so one size serves; the tooltip says so. Under the heads-up cap every such seat is capped (MC20a
rule 1): with "Third player: all-in only" the field has no effect (its rule is then unused: an info diagnostic,
not shown). `{level: 2, in_pot_after_gte: 3}` is the whole predicate; it goes before the in / out of position
rules.

The squeeze is `{level: 1, callers_gte: 1}`: every seat facing an open and a caller. Under the heads-up cap a
second caller is never allowed, so `+Mbb/caller` adds M once; with open limps or a cap of 3 it counts every caller.

### 2.3 Read-back

`preflop_setup_from_spot` infers each field from the rule whose `when` it writes (`sizes_of_rules`), regenerates
the list with those sizes and compares: equal means the standard profile, else the list is custom and kept
verbatim (as before). So any list the fields write reads back (the presets round-trip spot → setup → spot byte for
byte, tested), the seven-rule list of before MC20b is still the standard profile (SB = BB = 4x, IP = OOP = 2.2x,
no squeeze / cold rule), and these stay custom: chip sizes (`250c`), a predicate the fields do not write, a rule
`note`, rules out of order (a squeeze after the 3-bets), a position the seat count does not have, more than 8
sizes. Several sizes in a field written by hand (`["2.5bb", "3bb"]`) are now the profile (before MC20b: custom).
Per-caller terms (`3x+1bb/caller`) are editable now (`check_size` accepts them).

## 3. tree.capped_raises in the app

`PreflopSetup::capped_rules` (true: `"rules"`). `preflop_spot_json` writes `capped_raises: "rules"` for the
standard and custom profiles when set; push / fold writes no member (no sized raises: both values give the same
tree; MC20a §3). `PreflopSetup{}` and the presets with sized raises set it, the push / fold presets do not.

* **Read-back:** `"rules"` → on; absent or `"allin"` → off. An old file keeps its tree until the user changes
  something: a size edit regenerates the rules but leaves the member as the file has it (an explicit `"allin"`
  too).
* **Patch:** the setting changes only `tree.capped_raises`: `"rules"` written, or the member removed (absent =
  `"allin"`, the spot key of before MC20a). Push / fold removes it; switching the profile back to standard turns it
  on (a standard profile from the choice is a new one: default sizes, sized third-player raises).
* **The tab:** "Third player: All-in only / With sizes (squeeze, cold 4-bet)" (`pf.capped_raises`, one undo step
  each way), hidden for push / fold, editable for custom lists (it is the tree's setting, not the list's). The cap
  line says which applies.

## 4. The setup tab

| Item | What | Files |
|---|---|---|
| Fields | `PreflopTabModel::FieldId`: index 5 (was "3-bet from the blinds") is the SB 3-bet, 6 (was the 4-bet) the 4-bet in position; appended after UA3's fields so no earlier index moves: `kThreebetBb` 18, `kSqueeze` 19, `kFourbetOop` 20, `kColdFourbet` 21, `kOpenAt0..7` 22-29 (slot k = the k-th non-blind position of the seat count, labelled "UTG open", ...; disabled past the seat count; a draft in a slot is dropped when the seat count changes). Lists are validated per field (`check_sizes`: each size, at most 8, no empty entry), committed in canonical form (`4x, 5.5x`), one undo step "Edit BB 3-bet", "Edit BTN open", ...; an invalid draft keeps its message and blocks Build as before. Optional fields (squeeze, cold, per-position): empty removes the rule | `src/app/preflop_tab_model.{hpp,cpp}` |
| Rules in words | the new predicates read "a caller or more", "a third player in", "in position" / "out of position", in a fixed order | same |
| View | the "Raise sizes" group became Opens (Open, the positions two to a row with the open as placeholder, SB open, BB vs SB limp), 3-bets (In position, SB, BB, Squeeze), 4-bets (In position, Out of position, Cold 4-bet, the grammar caption), then the "Third player" choice (probe slot 384); `PreflopState` gains `capped`, `capped-items`, `capped-enabled`, `open-positions`, `open-default` | `apps/isolver/ui/preflop_tab.slint`, `ui/preflop/preflop_state.slint`, `apps/isolver/preflop_tab.{hpp,cpp}` |
| Gate | `gate_mc20b.cpp` (key 2400): the preset's sizes, positions and setting on screen (screenshot `mc20b_sizes.png`), a size list, a BTN open and an invalid squeeze through the fields (`mc20b_edited.png`), each one undo step, Undo back to the preset, the third-player choice and push / fold; `mc7-setup` expects 11 rule lines | `apps/isolver/gate_mc20b.cpp`, `gate_mc7.cpp` |

## 5. Results

### 5.1 Trees (rule compiler; tests `app_mc20b_preset_lines`)

| Preset | Decisions | Flop roots (limped / srp / 3bp / 4bp) | Before MC20b ("allin", one blind 3-bet, one 4-bet) |
|---|---:|---|---:|
| 6-max 100bb | 1,596 | 144 (1 / 16 / 36 / 91) | 522 decisions, 49 flop roots |
| 6-max 100bb, third player all-in only | 522 | 49 | |
| Heads-up 100bb | 14 | 7 | 14, 7 |
| 3-handed 100bb | 57 | 17 | 37, 13 |

With one size a field the 6-max tree has the shape of MC20a's golden `v1_6_100bb_capped_rules` (1,596 / 144); the
amounts differ. No flop root of any preset is multiway. Representative lines (6-max, 100 chips a bb):

| Line | Seat | Actions |
|---|---|---|
| `F/F/F/R250` | SB vs BTN open | F, C, R1000 (SB 4x), A10000 |
| `F/F/F/R250/F` | BB vs BTN open | F, C, R1250 (BB 5x), A10000 |
| `F/F/R250` | BTN vs CO open | F, C, R750 (3x), A10000 |
| `F/F/R250/C` | SB squeeze (CO open, BTN call) | F, R1375 (4.5x + 2.5bb), A10000 |
| `F/F/F/R250/R1000` | BB cold 4-bet (BTN open, SB 3-bet) | F, R2400 (2.4x), A10000 |
| `F/F/F/R250/R1000/F` | BTN vs SB 3-bet, in position | F, C, R2200 (2.2x), A10000 |
| `F/F/R250/R750/F/F` | CO vs BTN 3-bet, out of position | F, C, R1875 (2.5x), A10000 |
| `F/F/F/R250/C/R1375` | BTN facing the BB's squeeze, SB live | F, R3300 (2.4x), A10000 |
| `F/F/F/R250/R1000/F/R2200` | SB facing a 4-bet | F, C, A10000 |

### 5.2 The setup tab's estimate (`gs::api::estimate`, `nlhe_mccfr`, the document's options; Mac M4 Pro)

| 6-max 100bb | Third player all-in only | With sizes (the preset) |
|---|---:|---:|
| Preflop only | 522 decisions, 2.3 MB | 1,596 decisions, 7.1 MB |
| With postflop (blueprint preset, default menu and abstraction) | 24,990 decisions, 1.07 GB | 34,496 decisions, 1.31 GB |

### 5.3 Spot list (Spots ▾, stub solutions)

6-max 100bb: 363 spots (197 before: the cold 4-bet lines are raises the walk expands). 10 seats 100bb (a new
document with 10 seats): 2,668 spots from 3,599 line queries, under the walk's cap of 4,000 (976 / 1,337 before).

### 5.4 Tests

| Suite | Result |
|---|---|
| `gpusolver_app_tests` (Mac M4 Pro, `macos` preset + GUI) | 337 / 337 (`mc20b` 4, `preflop` 17 with the updated pins), 51 s |
| GUI gate (`iSolver --engine hu_postflop_stub --gate DIR`, Mac) | 0 failures (333 PASS lines; `mc20b-sizes`, `mc20b-edit`, `mc20b-capped`; `mc7-setup` with 11 rule lines, `mc7-spots` 363 spots), 5 min 38 s on a shared Mac |
| `isolver_token_lint`, `gpusolver_app_include_check` | pass |

New cases (tests/app/test_app_mc20b.cpp): `app_mc20b_sizes_grammar` (per-caller terms, lists, canonical text),
`app_mc20b_preset_lines` (every preset: capped member, spot → setup → spot identity, compile without warnings,
pinned tree sizes, no multiway flop, the lines of §5.1, heads-up and 3-handed lines, several sizes and per-position
opens, the estimate with and without sized raises), `app_mc20b_read_back` (the seven-rule example, an edit of it,
explicit `"allin"`, writing and removing `"rules"`, push / fold, seven custom fallbacks kept verbatim, the seat
count dropping a position's open), `app_mc20b_tab_fields` (texts, lists, invalid drafts blocking Build, optional
fields, merged equal rules, per-position opens and the seat count, the choice with undo, push / fold, custom lists,
the rule lines). `gpusolver_app_tests` links `gs_mccfr_rules` for them (src/app itself stays on gs::api).

### 5.5 GUI gate screenshots

`mc20b_sizes.png` (the preset: Opens with UTG / HJ / CO / BTN two to a row, 3-bets, 4-bets, Third player) and
`mc20b_edited.png` (BB 3-bet `4x, 5.5x`, BTN open 2.2bb, an invalid squeeze with its message and the blocked
Build). The per-position fields show "as open (2.5bb)" when empty.

## 6. Decisions

1. **Fields are lists**, one rule per field (`raise` = the list); optional fields write no rule when empty, so the
   general rule applies and old seven-rule files stay the standard profile.
2. **Equal SB / BB 3-bets and equal 4-bets merge into one rule** (the pre-MC20b shape); read-back fills both
   fields from it.
3. **Cold 4-bet = `{level: 2, in_pot_after_gte: 3}`**, which also covers 4-bets against a squeeze (§2.2).
4. **The rule list is independent of the third-player setting**: squeeze and cold rules are written either way, so
   switching the setting keeps their sizes; with "all-in only" they are unused.
5. **`gs_mccfr_rules` in the app tests** to walk the presets' trees: the public `describe_tree` does not cover
   preflop yet (MC21a).
6. The example `schemas/examples/v2/6max_100bb.ispot` stays the seven-rule spot (golden `v1`, pinned spot keys,
   fixtures); the default preset is no longer byte-equal to it (the test checks that only the rules and the
   member differ).

## 7. Open issues

* **Defaults to tune** (user): BB 3-bet 5x vs SB 4x, squeeze 4.5x+2.5bb/caller (13.75bb over a 2.5bb open and a
  call, the same from every seat), 4-bets 2.2x IP / 2.5x OOP / 2.4x cold. A per-seat squeeze (blinds vs in
  position) would be one more field.
* **Tree and solve cost:** sized third-player raises triple the 6-max preflop tree (522 → 1,596 decisions) and
  add 23% to the blueprint's estimate (1.07 → 1.31 GB); several sizes multiply it further. MC17 should use the tree
  it measures.
* **Spot list at 10 seats** uses 3,599 of its 4,000 queries; several sizes per field at 9-10 seats will truncate
  it (the walk stops at the cap; the line view still reaches every node).
* The cap line under the open-limps box is one long caption; in the left column's scroll view a wrapped caption
  gets one line, so its tail (now the third-player sentence) is cut at 1280 px. It was as long before MC20b (its
  open-limps sentence was cut); the "Third player" choice shows the setting. A layout fix of the scroll view's
  captions is not in this package.
* `gpusolver_mccfr_tests` were not run: nothing outside src/app, apps/isolver and tests/app changed, and no mccfr
  test reads the app's presets (they use the example files, unchanged).
* The cold 4-bet field also sizes 4-bets against a squeeze (§2.2); a predicate for "the actor is not in the pot"
  would separate them (a rule-layer change).
