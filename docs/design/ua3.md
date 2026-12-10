# UA3: one way to start any solve

Package UA3 of the unified app (unified_app.md §3.6 and §4's UA3 row; built 2026-12-09 on MC7b). Three parts:
File ▸ New by game, the launch window on the game chooser, and the preflop setup tab's Postflop section with the
abstraction's build state.

## 1. What was built

### 1.1 File ▸ New lists the game first

* **The catalogue** (`src/app/game_chooser.hpp`). `game_catalog()` lists the games in File ▸ New's order:
  * **NLHE preflop / blueprint**: "Seats, stacks, rake; postflop on or off". It opens the first preflop preset
    (6-max 100bb).
  * **NLHE heads-up postflop**: "Board, ranges, tree". It opens the first template, as File ▸ New Spot did.
  * **NLHE 3-way postflop**: the extension point for UA4 (after MC14). It sits behind the new feature switch
    `Feature::kThreeWayPostflop` (owner "UA4", off), so it is not shown. `new_game_document()` has no document
    for it yet. UA4 adds that document and turns the switch on; nothing else needs to change.
* `available_games()` is the offered list. `find_game()` takes a key (`preflop`, `hu_postflop`; aliases `hu`,
  `postflop`, `blueprint`). `game_kind_of_spot()` sorts any spot: preflop-rooted, else 3 seats is 3-way, else
  heads-up. `GameChooser` is the chooser's state: the rows, the selection (arrows clamp), and a preselected kind
  that falls back to heads-up postflop when it is not offered.
* **The menu.** File ▸ New Spot became **File ▸ New...** (⌘N, same command id `file.new`). It shows the chooser.
  File ▸ New from Template ▸ is unchanged: its templates and preflop presets still open directly.
* **The sheet** (`apps/isolver/ui/files/game_chooser.slint`) sits over the document window, like the Save
  Solution sheet. Each row shows the game, what its setup holds, and what the new window starts with.
  * Keys: ↑ / ↓ select, Return opens, Escape closes. A click selects; a double click opens.
  * Rows and buttons report their window rectangles, so the gate can click them.
  * From a normal window, the choice opens a new window.
  * From a launch window (§1.2) that is still pristine (untitled, unedited, nothing built), the same game keeps
    that window. Another game replaces it at the same frame: the new window opens first, then the launch window
    closes without a question.
  * With no window open (File ▸ New from an app window's menu), a launch-style window opens with the chooser.

### 1.2 The launch window

* `gs::app::plan_launch()` decides; `App::launch(LaunchRequest)` carries it out. `App::start` runs it once; the
  gate runs it again to check each case.
  * **Files or links from the command line, or a double-click:** they open, and nothing else does (unchanged).
  * **A session to restore:** it reopens, and nothing else does (unchanged). Documents brought back by the
    crash-recovery offer count as restored too.
  * **Nothing to reopen:** an untitled window of the kind used last opens, with the chooser over it and that kind
    selected, so Return goes straight to it.
  * **`--no-restore`:** an untitled heads-up postflop window, without the chooser, whatever was used last. smoke,
    e2e and perf launch this way.
  * **`--new-game preflop|hu_postflop`:** that game's window, without the chooser.
  * **A file asked for that failed to open:** the heads-up default window with the error on its status line, no
    chooser (as before).
  * On macOS the untitled window still waits for files that Finder hands over at launch (`defer_untitled`).
* **The kind used last** is stored with the window state: `state.json` → `"files": {"last_new_game": "preflop"}`
  (`UiStateStore::last_new_game`, `gs::app::last_game` / `set_last_game`). It is recorded, and state.json is
  saved at once, when:
  * a game is accepted in the chooser;
  * New from Template or a preflop preset opens a window;
  * the user opens a file.

  It is not recorded for windows a restored session reopens, or when the app runs with `--no-restore`. An unknown
  key, or a game that is not offered, means no preselection: heads-up postflop is selected.
* **The gate** passes a file on its command line, so its launch shows no chooser. It stays deterministic.

### 1.3 The preflop setup tab's Postflop section

MC7b's checkbox became a section under the game settings (`PreflopTabModel`, `preflop_tab.slint`):

* **Play postflop (card buckets)**: on or off, as in MC7b.
* **Bet sizes**: Flop bets, Flop raises, Turn bets, Turn raises, River bets, River raises (fields 11..16).
  * They use the heads-up tree tab's `sizes` grammar ("33,75", "3x", "50,100,a"), checked with
    `gs::api::parse_sizes`.
  * They are **editable**, not read-only. An edit writes that street's `bet` or `raise` to every entry of every
    `tree.postflop` rule: both roles, every pot type. Streets that were not edited keep their text; nothing else
    in the spot changes. Each edit is one undo step ("Edit Postflop Flop bets").
  * The fields are editable only when the menu is one the section can write back. That means every rule is a
    `sizes` tree, its entries have only `role` / `bet` / `raise`, both roles agree, and all rules share one menu.
    Otherwise the fields show the first rule's menu, disabled, with a note that says why ("Sizes differ by role:
    the first role's shown, all kept").
  * An invalid size stays a red draft with its message and blocks Build.
* **Raise cap** (field 17): one count for all streets ("2"), one per street ("1 / 2 / 3", "-" for none), or empty
  for no cap. It is written as `raise_cap` [flop, turn, river], with null for "-"; empty removes the key.
* **Abstraction**: the MC9 presets, in the order bring-up (200 buckets a street), default (1,000), then the
  ladder rungs b500, b2000, b5000, b10000 and b20000.
  * A choice writes the fingerprint, the `file_hint` and the bucket counts into the engine options, as one undo
    step ("Change Card Abstraction"). The spot is not touched.
  * Options that name another fingerprint get one extra item: "Synthetic (testing): 8 buckets a street", or
    "From the document: …".
  * The control is disabled for push / fold.
* **Build state**, beside the choice:
  * **Cached** with the file's path;
  * **Missing** with the command that builds it ("Run gsabs build --preset b2000");
  * **Building** while `gsabs build --preset …` runs into the cache;
  * **Synthetic** for test abstractions.

  It comes from the new API call `gs::api::abstraction_cache_entry()` (gui_contracts.md §4.18). `gsabs build`
  now leaves a marker file next to its output while it runs. The tab reads the state when the document changes
  and, while the setup tab is shown, every 3 s, so a build in a terminal shows up without a click.
* The notes are short: this column's captions show one line (they do not wrap; a `visible-width` binding on its
  scroll view did not change that, so it was left as it was).
* The preset names follow the setup: with a custom menu, no preset is selected, as with any other custom edit.

## 2. Files

| File | What |
|---|---|
| `src/app/game_chooser.{hpp,cpp}` | catalogue, chooser state, each game's document, launch plan, kind used last |
| `src/app/ui_state.{hpp,cpp}` | `files.last_new_game` |
| `src/app/features.hpp` | `Feature::kThreeWayPostflop` (UA4, hidden) |
| `src/app/commands.cpp` | `file.new` → "New..." |
| `src/app/preflop.{hpp,cpp}` | `PostflopMenu`, `postflop_menu`, `patch_postflop_menu`, raise-cap text, abstraction presets in the options |
| `src/app/preflop_tab_model.{hpp,cpp}` | the Postflop section's fields 11..17, the `pf.abstraction` choice, `abstraction_state()` |
| `include/gpusolver/api/engine.hpp`, `src/api/abstraction_cache.cpp` | `abstraction_presets()`, `abstraction_cache_entry()` |
| `include/gpusolver/abs/abstraction.hpp`, `src/abs/abstraction.cpp`, `tools/gsabs/main.cpp` | the build marker |
| `apps/isolver/ui/files/game_chooser.slint`, `document_window.slint`, `app.slint` | the chooser sheet |
| `apps/isolver/document.{hpp,cpp}` | the sheet's controller, `pristine()`, `game_kind()` |
| `apps/isolver/app.{hpp,cpp}`, `main.cpp` | `launch()`, `new_game()`, `choose_new_game()`, `game_chosen()`, `--new-game` |
| `apps/isolver/ui/preflop_tab.slint`, `preflop/preflop_state.slint`, `preflop_tab.{hpp,cpp}` | the Postflop section (probe slot 397) |
| `apps/isolver/gate_ua3.cpp`, `gate_mc7.hpp`, `gate.cpp` | the gate steps |
| `tests/app/test_app_ua3.cpp`, `tests/app/test_app_commands.cpp` | the tests |

## 3. Tests

`build/gpusolver_app_tests app_ua3` (tests/app/test_app_ua3.cpp):

| Test | Checks |
|---|---|
| `app_ua3_game_catalog_and_chooser` | the order, 3-way hidden (and shown under its switch, with no document yet), keys and aliases, the selection and its clamping, a hidden preselection falling back |
| `app_ua3_new_game_documents` | each offered game's document is a valid spot of its kind (`check_spot`; preflop: no error diagnostics, 6 seats); the HU one is File ▸ New Spot's; spot kinds, also inside a gs.spotdoc/2 |
| `app_ua3_last_game_persistence` | stored under `files` beside the window frames, read back by the next store; an unknown key, or the hidden 3-way key, gives no preselection; empty is not written |
| `app_ua3_plan_launch` | files, links and restore open no untitled window; nothing to reopen gives the chooser with the last kind (or the default); `--no-restore`; `--new-game`; a kind not offered |
| `app_ua3_postflop_menu_helpers` | raise-cap text and parsing; reading the menu (also in a gs.spotdoc/2); patching sizes and cap (the exact JSON expected); menus shown only (by role, two pot types with different menus); the same menu in two pot types patched in both; the preset table and the options |
| `app_ua3_postflop_section` | through `PreflopTabModel` on a Workspace: off, then on with the default menu; a flop-bet edit changes both roles' JSON and nothing else, with its undo title; raise cap per street, then none; a raise size; an invalid size blocks Build; postflop off drops the draft; undo back to the preset; the abstraction choice in the options; the cache state with `GPUSOLVER_ABS_DIR` (missing, building, a stale marker, cached); a synthetic abstraction; a menu shown only; push / fold |

`app_features_switch` (test_app_commands.cpp) also treats the owner "UA4" as hidden.

GUI gate (`add_ua3_steps`, apps/isolver/gate_ua3.cpp), after UA2's steps:

| Step | Checks |
|---|---|
| `ua3-file-menu` | File ▸ New... ⌘N; New from Template still opens its template, with no chooser |
| `ua3-chooser` | ⌘N on the frontmost window: the sheet with two rows (no 3-way), the kind used last selected (screenshot `ua3_chooser.png`) |
| `ua3-new-hu` | a pointer click selects heads-up postflop, Return opens a new heads-up window; valid spot; kind used last |
| `ua3-new-preflop` | ⌘N there (heads-up preselected), ↑ and Return: a preflop window, valid spot; state.json says preflop (screenshot) |
| `ua3-escape` | Escape closes the chooser; nothing opens |
| `ua3-relaunch` | the next launch (`App::launch`, nothing to reopen) reads preflop and opens a preflop window on the chooser, preflop selected (screenshot `ua3_launch_chooser.png`) |
| `ua3-relaunch-return` | Return keeps that window |
| `ua3-relaunch-replace` | launched again: ↓ and Return replace the launch window with a heads-up one |
| `ua3-launch-skips` | the gate's own launch (a file), a file, a restored session (the kind used last unchanged), `--no-restore` and `--new-game preflop` open no chooser |
| `ua3-postflop-open` | the HU 100bb blueprint preset in a window on the real `nlhe_mccfr` |
| `ua3-postflop-section` | the fields show the menu; 20 bb, flop 50, turn and river 75, raise cap 1 reach every rule and role; undo step; the abstraction items; Bring-up in the options; Missing |
| `ua3-abstraction-state` | a build marker shows Building on its own (screenshot `ua3_postflop_section.png`), then the file shows Cached |
| `ua3-blueprint-solve` | with synthetic 8/8/8 buckets and the test equity tables: Build and Go (2 iterations) on the real engine |
| `ua3-blueprint-flop` | Browser at C/X/DQsJh2h: a flop node with a postflop strategy (screenshot `ua3_blueprint_flop.png`) |

### 3.1 Results (the box, this branch's head)

* `build/gpusolver_app_tests app_ua3`: **6 of 6 passed**. `app_preflop` (MC7, MC7b): 13 of 13. The app-core
  tests were also run alone before the GUI work: `app_features`, `app_commands`, `app_ui_state` and `app_ua1`
  passed.
* **GUI gate:** `build-gui/isolver-gui --engine hu_postflop_stub --gate gate --report gate_final.txt`, under
  Xvfb 1600x1000, gave **0 failures**, with 280 PASS lines; all 14 `ua3-*` steps were among them.
  * The blueprint step ran two iterations of the real `nlhe_mccfr` and browsed C/X/DQsJh2h: a flop node, three
    actions.
  * Screenshots checked: `ua3_chooser.png` (the sheet over a solved heads-up window), `ua3_launch_chooser.png`
    (the launch window, preflop selected), `ua3_postflop_section.png` (the section with the edited sizes; the
    abstraction row is below the column's fold) and `ua3_blueprint_flop.png`.
* **`ctest -j4 --output-on-failure`** in `build/` (Release, CPU, CUDA off):
  * The run before the last code commit (shorter notes, a reverted layout binding): **103 of 103 passed**.
  * The final run: **102 of 103**. Inside `gpusolver_tests`, `api_e2b_job_core_fix_round_fake_clock` failed
    `q_done >= 40`: a query thread counts its queries during an 80 s fake-clock solve, so the count falls when
    the machine is busy. It failed again when run alone. The box's load average was 27–50 from other work at the
    time.
  * UA3 does not touch the job core, and nothing in `gpusolver_tests` changed between the passing run and the
    failing one: the commits in between touched only `src/app`, the GUI and docs.
  * The usual 20 tests were skipped: schema validation, the v5 ES compatibility runs, the v6 reductions, the
    full equity and abstraction builds, and others.
  * `gpusolver_app_tests` took 47 s.

## 4. Deviations and choices

* **The sizes are editable.** The task allowed read-only sizes, but writing back is simple and safe when every
  rule shares one menu. That is the case for every preset and for every spot the section writes. Other menus
  are shown read-only, with a note.
* **"A setting under Files"** is the `files` group of the window state (state.json), next to the frames. It is
  not a control in the Settings window: the choice itself sets it, which is what makes Return go straight to it.
* **The launch window is a real untitled window of the last kind** with the sheet over it, not an empty shell.
  Escape keeps it, as a launch without UA3 would have. Another game replaces it only while it is pristine; once
  it has been edited, the choice opens a new window beside it.
* **New from Template, the preflop presets and opened files** count as the kind used last. Restores do not,
  since they are not a choice.
* **No in-app abstraction build.** "Build state" shows what the cache holds and whether `gsabs build` is running
  (a marker file), with the command to run. Starting a multi-hour build from the setup tab is left out, as in
  UA1.
* **b20000's fingerprint** is taken from the box's cache (`~/gpusolver/mc9/abs`). That file's header names the
  preset "custom" (built with `--k 20000` and otherwise the ladder's settings), so a `gsabs build --preset
  b20000` would give the same fingerprint only if those settings match. See open question 2.
* **The 3-way row** is a catalogue entry behind a feature switch, not code that is commented out. The chooser,
  the stored key and `--new-game` handle it once UA4 turns the switch on and fills `new_game_document`.
* **The gate's blueprint solve** uses synthetic 8/8/8 buckets and the test equity tables, as MC7b, UA1 and UA2
  do, so no `.gsabs` file is needed. Only this window runs the real engine: the gate wraps
  `AppModel::customize_env` for one `new_preflop` call.

## 5. Open questions

1. **Should the chooser show on every launch with nothing to reopen?** That is the case now. A "Don't show
   again" option, or a Settings switch, could open the last kind directly.
2. **b20000's fingerprint.** It was copied from a file built as preset "custom" with k = 20000. It should be
   confirmed with `gsabs build --preset b20000` (long; command in §6). If the two differ, the table in
   `src/api/abstraction_cache.cpp` should take the preset build's fingerprint.
3. **Per-role or per-pot-type menus.** The section edits one shared menu. Should it grow per-role columns, or a
   pot-type selector, for spots edited by hand?
4. **The abstraction control and the spot.** The preset choice lives in the engine options, not the spot, so
   "Save Spot" keeps it but a bare gs.spot/2 export does not. Is that the intended home?
5. **A replaced launch window's frame.** The replacement takes the launch window's frame. Should it instead take
   the saved frame of its own kind (preflop windows are often larger)?

## 6. Deferred long runs (exact commands)

Nothing over ten minutes was run. To confirm b20000's fingerprint (open question 2), and to see Building →
Cached in the app with a real build (hours for the top rungs), on the box, one run, under the measure lock:

```sh
cd ~/gpusolver/wf/ua3
mkdir -p abs
# Building: while this runs, the setup tab of a blueprint window with the b20000 preset shows Building.
flock ~/gpusolver/.measure.lock build/gsabs build --preset b20000 --threads 16 --dir abs
# Its fingerprint must match the table (src/api/abstraction_cache.cpp, b20000):
build/gsabs info abs/*.gsabs | grep fingerprint
# The GUI over that cache: New... > NLHE preflop / blueprint, Play postflop, Abstraction: Ladder 20,000.
GPUSOLVER_ABS_DIR=$PWD/abs build-gui/isolver-gui --new-game preflop
```
