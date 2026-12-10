# UA5: custom rake structures in the app

Package UA5 of the unified app (unified_app.md §3.8 and §4's UA5 row; preflop_scope.md's UA5 row; built
2026-12-09 on UA3 and MC14). Three parts: `game.rake.cap_tiers` un-reserved in gs.spot/2 and the engines, named
rake structures in a library in the app, and the editor sheet with the two places that use it (the preflop tab's
Rake choice and the heads-up tree tab's "from structure" row). The contract is gui_contracts.md §4.22.

## 1. What was built

### 1.1 `cap_tiers` in the spot layer and the engines

* **The check** (src/spot/spot.cpp, `read_cap_tiers`). `game.rake.cap_tiers {by, tiers: [{players_gte, cap}]}` is
  read in all three kinds of spot (heads-up, 3-way, preflop-rooted), with an error at the member that is wrong:
  not an object or an unknown key (`/game/rake/cap_tiers`); `by` missing or not `dealt` / `saw_flop` (`.../by`);
  `tiers` missing, not an array, empty or longer than 10 (`.../tiers`); a tier not an object, an unknown key,
  `players_gte` not a whole number 2..10 or not above the tier before, `cap` missing or < 0
  (`.../tiers/<i>/...`). A tier above the spot's seat count is a warning ("never applies"). The normalized spot
  keeps `cap_tiers` as given (only when present, so the normalized form of every earlier spot is unchanged).
* **Tier selection** is the core's (`RakeRule::cap_for`, src/core/showdown.cpp, which `nlhe_mccfr` already used):
  the last tier whose `players_gte` is at most the count replaces `cap`; with none, `cap` applies (null: none).
* **Preflop-rooted spots** (`nlhe_mccfr`): `PreflopBackend::load_spot` builds the game's `RakeRule` with the new
  `spot::rake_rule(rake_json)` (pct, cap, no flop no drop and the tiers, validated) in place of the refusal. The
  game counts the seats for `dealt` and the players who saw this hand's flop for `saw_flop`. A pot that ends
  before the flop is not raked with no flop no drop; with it off, nobody saw its flop, so by `saw_flop` it counts 0
  (no tier applies, `cap` does; none: uncapped, which the check warns about at `/game/rake/cap`) and by `dealt` it
  counts the seats (§7). Its heads-up postflop subtrees (MC10) take `cap_for(seats, 2)` and
  its 3-way flop parts (MC14) `cap_for(seats, 3)`, as before. `pushfold_exact` still refuses any rake.
* **Postflop-rooted spots** (`hu_postflop`, the MC14 3-way game): the number of players who saw the flop is the
  spot's seat count, so tiers by `saw_flop` are one constant cap, written into `TreeConfig::rake_cap` /
  `MultiwaySpot::rake_cap`; a tier cap of 0 with a rake warns at the tier, as a plain cap of 0 does. Tiers by
  `dealt` are refused at `/game/rake/cap_tiers/by` ("a postflop spot does not record how many players were dealt
  in: use tiers by "saw_flop", or set the cap of the table size (the tree tab's From structure picker)"): see §4.
* **Projections** (`postflop_root_spot`, the HU and 3-way pots of a preflop solution): a projected pot gets a flat
  rake whose cap is the one the tiers give that pot (dealt: the source's seats; saw_flop: the pot's live seats),
  without `cap_tiers`, and `provenance.derived_from.rake` keeps the source's `game.rake` when it had tiers.
* **The solver-configuration text export** (`export_pio_config`) writes the cap the tiers give (a note at `/game/rake/cap_tiers`).

### 1.2 Rake structures and the library (app core)

* `RakeStructure` (src/app/rake_library.hpp): name, percent, cap in big blinds (none allowed), no flop no drop,
  what the tiers count, and up to 10 tiers `{players_gte, cap_bb}`. Big blinds, so a structure fits any stake;
  `rake_json(s, bb)` writes `game.rake` in the spot's chips (rounded to 1e-6), `rake_from_json` reads one back.
  `validate_rake` follows the spot check. `rake_summary` says it in words: "4%, cap 1 bb heads-up, 2 bb for 3-4
  players, 3 bb for 5+ (players dealt in), no flop no drop" (tiers by players who saw the flop with preflop pots
  raked end "preflop pots raked too (cap 1 bb)", the cap those pots get).
* **Built-ins**: "None (rake-free)", "5%, cap 4bb (50NL)" and "5%, cap 0.6bb (500NL)" (the three presets the
  preflop tab had), and two examples of tiers, "Example: cap by players dealt in" and "Example: cap by players
  who saw the flop". Their numbers are illustrative, not any site's (§5).
* `RakeLibrary`: the built-ins followed by the user's structures, saved to `rake_structures.json` in the app's
  configuration folder (`AppPaths::rake_file`, schema `isolver.rake/1`, atomic write). Names are unique ignoring
  case and may not be a built-in's. Entries that do not read (or repeat a name, or take a built-in's) are not
  listed but kept and written back by every save; a file that does not read is refused with a reason (shown with
  the app's other load errors), kept as it is, and moved aside to `rake_structures.unreadable.json` by the next
  save (§7). `AppModel::rake_library()` is shared by every
  window.
* `RakeEditorModel` (src/app/rake_editor.hpp): the sheet's state. The library list (selecting loads an entry),
  the name, percent and cap as typed (a trailing `%` or `bb` accepted), no flop no drop, what tiers count, the
  tier rows as typed with a message per row, the line in words (or the first problem), Save (adds, or replaces
  the user's structure of that name; refused for a built-in's name), Delete (the user's only), Use (only when
  opened for a preflop document). The selection follows the draft: an edit that matches no entry selects none.

### 1.3 The app

* **The rake editor sheet** (apps/isolver/ui/files/rake_editor.slint, `RakeEditorController`): over the document
  window, as the game chooser. Left the library (built-ins in italics) and Delete; right Name, Rake %, Cap (bb),
  No flop no drop, "Count: players dealt in / players who saw the flop", the tier rows ("From [3] players: cap
  [2] bb", Remove) and Add tier, the line in words, and a note on what Save does. Close, Save and Use (preflop
  only). Escape closes. Saving writes the file; the other windows' lists follow at their next poll.
* **The preflop tab's Rake choice** lists None, 5% cap 4bb (50NL), 5% cap 0.6bb (500NL) (items 0..2 as before),
  the library's other structures, "As in the spot file: <the rake in words>" when the document's rake is none of
  them, and "Custom...". A structure writes its `game.rake` (one undo step "Change Rake"); Custom... opens the
  sheet on the document's rake, and Use writes the draft the same way. The document keeps the rake, not the
  name: the choice shows whichever structure has the same rake.
* **The heads-up tree tab** (More (iSolver)): under Rake % and Rake cap, "From structure [Choose a structure...]
  dealt in [6]" and "Edit structures…". A structure and the number of players dealt in fill both fields with the
  cap that pot gets (tiers by players who saw the flop count the two in the pot), one undo step "Rake From
  Structure", and a line saying what was filled ("4%, cap 3 bb with 6 players dealt in"). A hand edit of either
  field shows "Choose a structure..." again. The link opens the sheet on the library (no Use).

## 2. Files

| File | What |
|---|---|
| `src/spot/spot.{hpp,cpp}` | `read_cap_tiers`, the postflop tier cap, normalization, projections, `rake_rule` |
| `src/spot/pio_config.cpp` | the export's cap |
| `src/mccfr_engine/preflop_backend.cpp` | tiers into the game's `RakeRule`; `derived_from.rake` |
| `include/gpusolver/showdown.hpp` | comment only |
| `schemas/gs.spot.v2.json`, `schemas/diagnostics.md`, `schemas/README.md`, `docs/design/spot_v2.md` | the format |
| `src/app/rake_library.{hpp,cpp}`, `src/app/rake_editor.{hpp,cpp}` | structures, library, editor model |
| `src/app/app_model.{hpp,cpp}` | `AppPaths::rake_file`, `rake_library()` |
| `src/app/preflop.cpp`, `src/app/preflop_tab_model.{hpp,cpp}` | the Rake choice's items, `apply_rake`, the title of a custom rake |
| `src/app/tree_tab_model.{hpp,cpp}` | the "from structure" row |
| `apps/isolver/ui/files/rake_editor.slint`, `app.slint`, `document_window.slint`, `tree_tab.slint` | the sheet and the row |
| `apps/isolver/rake_editor_controller.{hpp,cpp}`, `document.{hpp,cpp}`, `preflop_tab.{hpp,cpp}`, `tree_tab.cpp` | wiring |
| `apps/isolver/gate_ua5.cpp`, `gate_mc7.hpp`, `gate.cpp`, `cmake/GpusolverGui.cmake` | the gate steps |
| `docs/design/gui_contracts.md` §4.22 | the contract |

## 3. Tests

Spot layer, `build/tests/gpusolver_tests spot_` (tests/api/test_spot.cpp): the old "cap_tiers reserved" case is
replaced by 13 diagnostic cases (each pointer and message above, the warning, `dealt` refused for heads-up and
3-way), and
* `spot_ua5_cap_tiers_heads_up_round_trip`: tiers by saw_flop in a heads-up spot: the constant cap in the
  compiled tree, the normalized spot keeps `cap_tiers` and checks again to the same text;
* `spot_ua5_cap_tiers_preflop_and_rule`: a 6-max spot with tiers: normalized round trip, `rake_rule` tier
  selection (dealt and saw_flop counts, below the first tier, none with no cap), invalid rules refused.

Engines, `build/tests/mccfr_engine/gpusolver_mccfr_tests`:
* `nlhe_game_ua5_rake_cap_tiers_settle`: a 6-seat preflop game with three tiers (from 2, 3 and 5 players) parsed
  by `spot::rake_rule`, once by dealt and once by saw_flop: every terminal that sees a flop settles with the tier
  for 6 dealt in, or for its own live players (heads-up and multiway pots both seen); none is raked without a
  flop; over 48 deals each terminal's utilities equal `settle_pots`' net and the seats pay exactly the capped rake;
* `mc14_ua5_rake_cap_tiers_three_way`: a standalone 3-way spot with saw_flop tiers: normalized with the tiers
  kept, compiled and settled (`FlopGame`) with the 3-player cap; `dealt` refused at `/game/rake/cap_tiers/by`;
* `ua5_nlhe_mccfr_rake_cap_tiers_job`: a 6-max job with tiers builds and runs one iteration; `pushfold_exact`
  fails with "no rake";
* `ua5_project_rake_cap_tiers`: the projected HU pot's flat cap (dealt: 6-seat tier; saw_flop: 2-seat tier) and
  `derived_from.rake` only with tiers.

App core, `build/gpusolver_app_tests app_ua5` (tests/app/test_app_ua5.cpp):

| Test | Checks |
|---|---|
| `app_ua5_structures` | validation, the line in words (tiers, one tier, no cap, no rake, raked preflop), tier caps, `rake_json` / `rake_from_json` in chips, every built-in accepted by `check_spot`, the heads-up fill, `with_flat_rake` |
| `app_ua5_library` | built-ins, add, refusals (no name, a built-in's name, an invalid rake, renaming onto another), replace by name, `match`, save and load, delete, skipped entries counted, a broken file refused |
| `app_ua5_editor_model` | opened on a built-in, field messages, tier rows (added, ordered, bounds), the line, Save / replace / Delete through the file, selection, at most ten tiers, the library purpose |
| `app_ua5_preflop_rake_choice` | the items, a structure written (undo title, `check_spot`), Use of an unlisted rake (the file's item), presets back, undo, an invalid structure refused, another chip scale |
| `app_ua5_tree_tab_rake_picker` | the fill for 6, 2 and 3 dealt in, saw_flop tiers, the undo title, a hand edit resets, None |
| `app_ua5_app_model_library_file` | the file under the config folder, read back by the next AppModel |

GUI gate (`add_ua5_steps`, apps/isolver/gate_ua5.cpp), after UA3's steps:

| Step | Checks |
|---|---|
| `ua5-rake-choice` | a new preflop window: the Rake choice's items; Custom... opens the sheet on None, Use offered |
| `ua5-editor-tiers` | name, 4%, cap 1; two Add tier clicks; a row out of order shows its message and blocks Save and Use; the line in words (screenshot `ua5_rake_editor.png`) |
| `ua5-editor-save` | Save clicked: in the library, in `rake_structures.json`, listed and selected; the Rake choice lists it |
| `ua5-editor-use` | Use clicked: `game.rake` with `cap_tiers` in chips, `check_spot` accepts it, "Undo Change Rake", the choice shows the structure (screenshot `ua5_preflop_rake.png`) |
| `ua5-tree-structure` | a heads-up window, More (iSolver) open: the row lists the structure; 6 dealt in: Rake % 4, Rake cap 3 bb in chips, no tiers in the spot, "Undo Rake From Structure"; 3 dealt in: 2 bb (screenshot `ua5_tree_rake.png`) |
| `ua5-tree-library` | Edit structures… clicked: the library, no Use, on the chosen structure (screenshot `ua5_rake_library.png`) |
| `ua5-tree-delete` | Delete clicked: gone from the library and the file; the sheet's and the row's lists follow; the document's rake kept |
| `ua5-escape` | Escape closes the sheet |

### 3.1 Results (the box)

* `build/gpusolver_app_tests`: **293 of 293** (`app_ua5` 6 of 6, `app_preflop` 13 of 13, `app_tree` 46 of 46,
  `app_model` 5 of 5, `app_ua3` 7 of 7). `build/tests/gpusolver_tests`: 468 of 468 (`spot_` 30 of 30).
  `build/tests/mccfr_engine/gpusolver_mccfr_tests`: 94 of 94, with the four `ua5` tests.
* **`ctest -j4 --output-on-failure`** in `build/` (Release, clang, CUDA off): **106 of 106 passed** (20 skipped as
  usual: the long, CUDA-only and table-dependent ones), 5 min.
* **GUI gate:** `xvfb-run -a -s "-screen 0 1600x1000x24" ./build-gui/isolver-gui --engine hu_postflop_stub --gate
  gate --report gate.txt` (Linux, Xvfb 1600x1000): **0 failures**, 301 PASS lines, all 8 `ua5-*` steps with their
  pointer clicks landing (no callback fallbacks) and Escape reaching the sheet. A first run had two failures in the
  new steps themselves (a check for "Adds" where the note says "adds"; More (iSolver) lies below the scrolled
  parameters column, so the step now scrolls to it before clicking).
* macOS was neither built nor run (the box only).

## 4. Deviations and choices

* **Tiers by players dealt in are refused for postflop-rooted spots.** A heads-up or 3-way spot does not say how
  many were dealt in, and inventing a count (a new spot member) would change the format beyond un-reserving.
  The tree tab's row answers the user's case instead: the structure and the players dealt in give a flat cap.
* **Projections write a flat cap**, so a projected heads-up spot opens in every engine; the tiers stay under
  `derived_from.rake` for the record.
* **The library is its own file** (`rake_structures.json` in the configuration folder), not a member of
  settings.json: the settings file is rewritten as a whole on every change, and the library has its own load
  errors. It is still "in the app's settings" in the sense of the configuration folder.
* **A document keeps the rake, not the structure's name.** Renaming or deleting a structure never changes a
  document; the choice matches by rake.
* **Save is add-or-replace by name.** Renaming is Save under the new name, then Delete of the old one.
* **Items 0..2 of the Rake choice stay the presets** (None, 50NL, 500NL), so the earlier preset files and
  `PreflopSetup::rake` keep their meaning.

## 5. Decisions (2026-12-10, after review; not reopened)

1. **`by: dealt` stays refused for postflop-rooted spots.** gs.spot/2 gets no "players dealt in" member; the
   heads-up tree tab's From structure row (a structure plus the players dealt in give a flat cap) is the way.
2. **The library stays a separate `rake_structures.json`** in the configuration folder, not a member of
   settings.json.
3. **No dedicated rename.** Renaming is Save under the new name, then Delete of the old one.
4. **The two built-in tier structures are examples** ("Example: cap by players dealt in", "Example: cap by players
   who saw the flop"), with illustrative numbers, not any site's. The app ships no named site structures.
5. **Documents store only `game.rake`**; the preflop tab's Rake choice re-matches a structure by value.
6. **A pot that ends before the flop** (raked only with no flop no drop off) is seen by no one: tiers by
   `saw_flop` count 0, so no tier applies and `cap` does; tiers by `dealt` count the seats as for any pot. Stated
   once in spot_v2.md §4 and gui_contracts.md §4.22; every engine settles it so (§7).

Still not built: sharing one structure between machines (export / import).

## 6. Deferred long runs (exact commands)

None needed: every test and the gate run in minutes. A longer check of tiers on a real 6-max solve, if wanted
(about 30 minutes on the box, under the measure lock):

```sh
cd ~/gpusolver/wf/ua5
# A 6-max spot with tiers by players who saw the flop (4%, cap 1 bb, 2 bb from 3, 3 bb from 5):
python3 - <<'EOF'
import json
d = json.load(open('src/schemas/examples/v2/6max_100bb.ispot'))
s = d.get('spot', d)
bb = s['game']['bb']
s['game']['rake'] = {'pct': 4, 'cap': bb, 'cap_tiers': {'by': 'saw_flop', 'tiers': [
    {'players_gte': 3, 'cap': 2 * bb}, {'players_gte': 5, 'cap': 3 * bb}]}}
json.dump(d, open('6max_tiers.ispot', 'w'))
EOF
flock ~/gpusolver/.measure.lock build/isolver solve 6max_tiers.ispot --engine nlhe_mccfr --max-seconds 1800 -o 6max_tiers.isol
```

## 7. Review fixes (2026-12-10)

The independent review (1 major, 2 minor, 2 nits) and its scope gap, after merging main (PL2, PL3, MC11c step 1):

* **Pots that end before the flop, tiers by `saw_flop` (major).** The docs said such a pot counts the players dealt
  in; the engine gave it the base `cap`. The rule is now the engine's, stated once (spot_v2.md §4, gui_contracts.md
  §4.22, the schema's description): with no flop no drop the pot is not raked at all; with it off, nobody saw the
  flop, so by `saw_flop` the count is 0, no tier applies and `cap` does (none: uncapped), and by `dealt` the count
  is the seats as for any pot. `settle_pots` now reads `players_saw_flop` only when `saw_flop` (0 otherwise, so no
  caller can get a tier for a flop nobody saw); `nlhe_mccfr`'s game already counted 0. The other engines that settle
  rake (`hu_postflop`, the 3-way flop game, MC10's heads-up subtrees, LBR) only settle pots that saw a flop;
  `pushfold_exact` refuses rake. A preflop-rooted spot with tiers by `saw_flop`, no flop no drop off and no `cap`
  warns at `/game/rake/cap` (those pots are raked uncapped). `rake_summary` says what such pots get ("preflop pots
  raked too (cap 1 bb)"). Tests: `poker_showdown_hand_picked` (the core: no drop, base cap, uncapped, by dealt, whatever
  `players_saw_flop` holds), `nlhe_game_ua5_rake_cap_tiers_settle` (five cases: by dealt / saw_flop, no flop no drop
  on / off, with and without a base cap; every terminal's cap and utilities against `settle_pots`),
  `spot_ua5_cap_tiers_warnings`, `app_ua5_structures`.
* **The heads-up tree tab's Rake cap (minor).** The field shows the cap the solve uses: for a spot with `cap_tiers`
  by `saw_flop`, the tier for two players (`SpotSetup::value("rake.cap")`); typing a cap writes `cap` and removes
  `cap_tiers`, so the field and the compiled tree always agree; the From structure row's note says the tiers give
  the cap; diagnostics under `/game/rake/cap_tiers` show at the field. Test: `app_ua5_tree_tab_rake_cap_follows_tiers`
  (shown 15 of base 30, the export's cap 15; typed 20: cap 20, no tiers, export 20; undo; Rake % keeps the tiers; a
  tier only above two shows the base cap).
* **The library never loses structures (minor).** A `rake_structures.json` that cannot be read or is not a library
  is kept as it is: the load message says so and names the backup, the editor's save note says it too, and the
  next Save or Delete first renames it to `rake_structures.unreadable.json` (the first free of `.unreadable-2.json`,
  ...), then writes; when the rename fails nothing is written. Entries the load cannot list (unreadable, invalid, a
  repeated name, a built-in's name) are kept and written back by every save, as they were. Test:
  `app_ua5_library_keeps_user_structures` (a trailing comma: refused, unchanged; Save through the editor: backup
  byte-identical, the new file, the note; a second broken file: `-2`; three unlisted entries survive a save).
* **Nits.** schemas/diagnostics.md quotes the real `by: dealt` message (tested verbatim). A postflop-rooted spot
  whose tiers give it a cap of 0 with a rake warns at `/game/rake/cap_tiers/tiers/<i>/cap`; a base cap of 0 that a
  tier replaces no longer warns (tests: `spot_ua5_cap_tiers_warnings`, `mc14_ua5_rake_cap_tiers_three_way`).
* **Scope gap.** tools/mccfr/mc10_blueprint.cpp and mc12a_lbr.cpp build their `RakeRule` with `spot::rake_rule`, so
  they settle tiers too.

Results on the box (Release, clang, CUDA off, -j6 builds): `gpusolver_tests spot_` 43 of 43 (`spot_ua5` 3 of 3),
`rake` 11 of 11, `poker_` 11 of 11; `gpusolver_mccfr_tests ua5` 4 of 4, `nlhe_game` 5 of 5, `rake` 5 of 5;
`gpusolver_app_tests` 295 of 295 (`app_ua5` 8 of 8); `ctest -j4 --output-on-failure` 115 of 115 passed (20 skipped
as usual); the GUI gate (Xvfb 1600x1000, `hu_postflop_stub`): 0 failures, 301 PASS lines, all `ua5-*` steps.
