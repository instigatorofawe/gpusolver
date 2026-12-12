# MC7: the GUI preflop browser (results, 2026-12-07)

Package MC7 of docs/design/preflop_scope.md §8 (row MC7; §7.6; gui.md §2.11, gui_contracts.md §4.14,
ux_tokens.md). Branch `mc/mc7-preflop-browser`, from main `2ea4e24`. Built against the synthetic N-seat engine
`nlhe_mccfr_stub` while MC6 builds the real backend (`nlhe_mccfr`) in parallel. This package codes to the
documented contracts and does not touch MC6's files; the gaps it found are in §8.

## 1. What was done

| Scope item | Result | Files |
|---|---|---|
| **Preflop documents and engine routing** | A spot is preflop when `start.street` is preflop (gs.spot/2). Its job runs on the preflop engine: `--preflop-engine ID`, else the document's engine when the registry lists it as a preflop engine for the spot's seat count (fix round), else `nlhe_mccfr` when the registry lists it, else `nlhe_mccfr_stub`. New push / fold documents of at most three seats name `pushfold_exact` once it is listed. With `--engine hu_postflop_stub` (the gate, tests), the stub is always used. A window's job is recreated when the spot's shape changes the engine. Rule diagnostics come from `check_spot`, without its "needs an MCCFR engine" error, until MC6 registers the engine. | `src/app/preflop.{hpp,cpp}`, `src/app/workspace.{hpp,cpp}` |
| **Presets** | `preflop_presets()`: <br>• the user's game, 6-max 100bb rake-free (open 2.5bb, SB completes, rule 4b hybrid, heads-up cap); it compiled to exactly `schemas/examples/v2/6max_100bb.ispot` (since MC20b the preset has more size rules and `capped_raises: "rules"`; the example still reads back as the standard profile; mc20b.md) <br>• heads-up 100bb (the button opens 2.5bb, user decision 2026-12-08) and 3-handed 100bb <br>• equal-stack push / fold at 10 / 15 / 20bb heads-up, 10 / 15bb 3-handed and 10 / 15bb 6-max <br>Presets appear in the centre column of the setup tab and in File ▸ New from Template ▸ "Preflop: …". `PreflopSetup` ⇄ gs.spot/2 round-trips: a rule list that matches no profile is kept as *custom*, and so are its rake, unequal stacks and antes. | `src/app/preflop.cpp`, `apps/isolver/app.cpp` |
| **Setup tab ("Preflop Setup and Calculations")** | It replaces the HU tree tab in a preflop document and keeps the same three columns. <br>**Left:** seats (2–10), stack, betting profile (standard / push-fold / custom), the raise sizes (MC20b: Opens, 3-bets, 4-bets groups, mc20b.md §1), rake (none, 5% cap 4bb for 50NL, 5% cap 0.6bb for 500NL), open limps, the heads-up cap, then the rules tree in words and the diagnostics. <br>**Bottom of the left column:** Build / Go / Stop, the job state strip, and the primary metric in its unit. <br>**Centre:** presets. <br>**Right:** the calculation column (below). Every edit is one undo step. An invalid size stays as a draft with its message and blocks Build. | `src/app/preflop_tab_model.{hpp,cpp}`, `apps/isolver/preflop_tab.{hpp,cpp}`, `apps/isolver/ui/preflop_tab.slint`, `apps/isolver/ui/preflop/preflop_state.slint` |
| **Capability column** | Stop conditions are in the engine's primary metric and unit: average positive regret in mbb/hand for MCCFR, or % pot exploitability for the HU engine (`primary_metric_display`, from `engines()` metrics when listed). The column also has: engine mode (engine default / Hogwild / deterministic), threads, profile, tree size and memory, traversals, and notes from `Capabilities` (sampled, no exact exploitability, abstraction, no locking, no runouts, cannot save). It ends with the trace (labelled in the metric) and the log. | same |
| **SpotSelector (Browser)** | A strip above the Browser's top row for a preflop solution. It has one chip per seat in preflop action order (UTG … BTN, SB, BB; heads-up SB, BB), each showing position, chips behind and last action, with to-act / folded / all-in states. The pot, the node state and a capability badge ("≈ estimates (sampled)", "≈ abstracted") follow the chips. **Spots ▾** opens the solution's common decisions, grouped as: Unopened ("UTG first in"), Facing a limp, Facing an open ("BTN vs CO open"), Facing a 3-bet, a 4-bet, and a 5-bet or more. The list is walked once per solution on a helper thread with `Solution::line`; lines with cold calls are not listed. | `src/app/spot_selector.{hpp,cpp}`, `apps/isolver/ui/preflop/spot_selector.slint`, `apps/isolver/ui/browser_tab.slint` |
| **Seat selector** | A click on a chip shows that seat in the grid: the actor's strategy (`view.data:strategy`), or another seat's range at the node (`view.data:range:<seat>`). The marked chip follows the grid's seat. The VIEW column lists every seat for N > 2, and the grid-player cycle walks all N seats. | `spot_selector.cpp`, `src/app/views.cpp`, `src/app/browser_model.cpp` |
| **App-core N-seat fixes** | No legacy-format node ids (the `r:0:c:b18` form, `NodeIdForm::kPio`) in preflop or multiway trees: `has_pio_ids` (2 seats, not preflop) is used in the line, the node field and the node panel, and `pio_node_id` refuses 3-card deals. The readout, stats rows and status line use the primary metric, not "% pot". Targets: an absent `target_metric` is 0 for preflop spots, and an exploitability target is not applied to them. Matchup weights use the engine's matchup rows at any seat count. The workspace exposes `preflop()`, `seat_count()`, `engine_id()`, `capabilities()`. | `src/app/{node_path,line_view,browser_model,views,job_model,spot_document,hand_math,workspace}.cpp` |
| Tests | `test_app_preflop.cpp` has 9 cases (12 after the fix round, §10): <br>• positions <br>• the default preset = the example file <br>• setup round trip and custom rules <br>• engines and metrics <br>• routing and browsing over the stub <br>• the job following the spot's shape <br>• the seat strip <br>• the spot list (6-max, push / fold) <br>• the setup tab model with undo <br>Gate steps `mc7-*` (§5). | `tests/app/test_app_preflop.cpp`, `apps/isolver/gate_mc7.cpp` |

## 2. The setup tab

`PreflopTabModel` reads the document with `preflop_setup_from_spot`. An edit goes through `patch_preflop_spot`,
which rewrites only the keys the change touches, in the spot's own chip scale (fix round, §10): `game.rake` for
the rake, `tree.preflop` and `tree.open_limps` for the profile, sizes and open limps, every seat's stack for the
stack depth, and the seats array for the seat count. Everything else in the file is kept, including the key
order. New spots (presets, new documents) come from `preflop_spot_json`.

- **Equal stacks.** Stack depth is a single field. When the stacks differ by seat, the field and the seat count are disabled and a note says the stacks are kept. Seats with their own ids or ranges keep them; only the seat count is then disabled.
- **Standard profile.** The six sizes map to the seven rules of the 6-max profile. A size is `Nbb` or `Nx` (x > 1), checked by `check_size` before the rule compiler sees it. **MC20b** (mc20b.md): the fields are Open, an open per non-blind position, SB open, BB vs SB limp, 3-bets in position / SB / BB, squeeze, 4-bets in / out of position and cold, each a list of up to 8 sizes (`4x, 5.5x`; `+Mbb/caller` allowed), one rule each in a fixed order; the seven-rule list still reads back as this profile. The "Third player" choice sets `tree.capped_raises`.
- **Push / fold.** The profile is `[{allow:[fold, allin]}]`.
- **Custom.** A rule list that the profile does not regenerate is shown line by line. The seat count is then locked, because changing it would have to rewrite rules the user wrote.
- **Restrictions are settings, not tree structure.** Open limps (`tree.open_limps`) and the heads-up cap (`tree.max_postflop_players = 2`) are settings of the spot's rules tree. The tab writes them only as such, and the cap line says so. With open limps on, the standard profile adds one rule after the big blind's: a seat facing a limp may fold, over-limp (where rule 4b allows it), iso-raise to `3x+1bb/caller` or go all-in (spot_v2.md §5.4).
- **A spot the tab cannot read** (a heads-up postflop spot pasted into a preflop window, deviation 3): the game's controls are disabled and a note says why. Only a preset replaces it (one undo step).
- **Automatic name.** A document's name follows its setup ("6-max 40bb, rake 5%, cap 4bb (50NL)") until the user renames it.

The tab's fields, choices and flags go through the window's `TreeState` global, which reuses the tree tab's
`SetupField`, `ChoiceBox` and `FlagBox` widgets. A preflop document's window has no `TreeTabController`, so
`TreeState` belongs to the preflop tab. The rest goes through a new `PreflopState` global. Probe slots
300–499 (`pf_slot`) sit beside the tree tab's slots, which are below 300.

## 3. The spot selector

`build_seat_strip(line, node, view, bb)` is pure. It reads each seat's last action from the line headers and
the stacks from the node header. `preflop_spot_list(line_of, max_raises = 4, max_nodes = 4000, cancelled)`
walks the tree breadth-first from the root. It expands folds always, raises and all-ins while fewer than
`max_raises` have happened, a limp only as the first limp before any raise, and the first call of an open
all-in. It skips lines with other cold calls. Under the heads-up cap those calls lead only to fold-or-all-in
spots, and the line view still reaches them. Limp-raise lines have their own group, "Raised after a limp"
("SB vs BB raise over limp", "BB vs SB re-raise after limp"), and a call of an open all-in is named in the
title ("BB vs BTN all-in, SB call").

Results:

- **6-max 100bb (stub tree):** 197 spots, 5 of them unopened.
- **Heads-up push / fold 10bb:** two spots, "SB first in" and "BB vs SB all-in".
- **3-handed push / fold 10bb:** six spots, including "BB vs BTN all-in, SB call" (`A1000/C`).
- **10 seats, 100bb:** 976 spots from 1,337 line queries (the cap is 4,000).

The walk uses line queries only, so it is engine-neutral. While a live job runs, each query waits for a batch
boundary. The list is therefore walked once per solution (the tree's shape does not change during a solve)
and only when Spots ▾ is first opened.

## 4. Deviations

1. **The browser lives in the document window, not in a separate Study window** (gui.md §2.11 sketches a Study
   host; the note under that sketch records this). The SpotSelector is a strip above the Browser tab's top row. Tab 1 becomes "Preflop Setup and
   Calculations" for a preflop document. Every existing panel (grid, data buttons, line, Range Explorer) works
   unchanged. A Study window can host the same strip later. *User decision 2026-12-08 (§9 question 1): the
   browser stays in the document window for now.*
2. **The rules editor is presets plus the standard profile's six sizes.** It is not a per-rule editor. A
   custom rule list loaded from a file is shown and kept, but cannot be edited in the tab. This follows the
   scope's "rules editor via presets".
3. **The tab is chosen when a window opens**, from the spot's shape. Pasting a preflop spot into a postflop
   window, or the reverse, keeps the window's tab. The job still routes to the right engine, because
   `Workspace` decides the engine per Build. Opening the file in a new window gives the matching tab. A preflop
   tab showing a postflop spot disables its game controls (§2) rather than show a setup the spot does not have.
4. **Tree size before Build:** `estimate()` does not handle preflop spots yet (MC6). The Tree row shows the
   engine's build log line ("6 seats: 522 decision nodes, …") after Build. The memory preflight skips
   unlisted preflop engines.
5. **No flop picker at the flop root, and no "Solve exactly".** The stub answers `kNotFound` past a flop root,
   and postflop solving from a preflop line is M2+ work. Both are in the backlog.

## 5. Tests

### macOS (arm64, build/mc7)

| Run | Result |
|---|---|
| full ctest (`-j4`) | 54 / 54 passed; `gpusolver_schema_validate` is skipped without `jsonschema` in the build's Python and passes when run with a jsonschema venv ("schema checks: ok") |
| `ctest -R "gpusolver_app\|isolver"` | 17 / 17 (token lint `--strict` OK: 53 .slint files, no new layout px) |
| `gpusolver_app_tests` | 190 / 190 (including 9 `app_preflop_*`) |
| `--smoke` on `schemas/examples/v2/6max_100bb.ispot` with `--engine hu_postflop_stub` | SMOKE PASS (the stub preflop engine, 1 grid update) |
| `--smoke` default spot (stub); 6max_100bb without `--engine` (routes to the preflop stub: `nlhe_mccfr` is not registered on this branch) | SMOKE PASS, SMOKE PASS |
| `--engine hu_postflop_stub --gate` | 0 failures, 179 PASS, including the 10 `mc7-*` steps (§5.3) |
| `--e2e` stub, `--e2e` real | 17 PASS / 0 failures each |

### Gate steps (`add_mc7_steps`, after U7)

| Step | Checks |
|---|---|
| `mc7-setup` | The preflop controller is present and there is no HU tree tab. The tab is titled "Preflop Setup and Calculations". All presets are listed, with the default selected. Stack is 100 and open is 2.5bb. There are seven rule lines. Targets are in mbb/hand. The engine is `nlhe_mccfr_stub`. |
| `mc7-preset` | A pointer click on preset row 3 loads heads-up push / fold 10bb. It is one undo step, and Undo restores 6-max. |
| `mc7-invalid-size` | Open "big" blocks Build ("Fix: Open: …"). "2.5bb" unblocks it. Max iterations is set to 300. |
| `mc7-build`, `mc7-go` | Build and Go by pointer reach Ready and then Finished on the stub. The readout, the stats and the big line show mbb/hand. |
| `mc7-selector` | Six chips: UTG first, to act and shown; BB last. No legacy-format node ids in the line or the node field. |
| `mc7-chip` | The BTN chip runs `view.data:range:5`, so the grid shows BTN's range and that chip is marked. |
| `mc7-spots`, `mc7-spot` | Spots ▾ lists "BTN vs CO open". Clicking it goes to `F/F/R250`. The chips then show UTG and HJ folded, CO "Raise 2.5", and BTN to act. |
| `mc7-close` | The window closes, discarding the solution. |

Screenshots (not committed) are in the gate directory: `mc7_setup.png`, `mc7_preset_pushfold.png`,
`mc7_invalid_size.png`, `mc7_solved_setup.png`, `mc7_browser_root.png`, `mc7_chip_btn_range.png`,
`mc7_spots.png`, `mc7_spot_btn_vs_co.png`.

### 5.3 Runs

**macOS.** The machine's load stayed between 7 and 14 during all runs, from another package's validation
process (not ours, and not touched), so it was never below 4.

The gate found three real problems, all fixed:

1. **Shared field probes.** The hidden preflop tab's `SetupField`s wrote their rectangles into
   `TreeState.field-probes` under the HU tab's indices, so the gate typed the board into the wrong place.
   This failed `u3-board-field` and the eight steps after it in two runs. Fixed with the new `SetupField`
   property `report-probe: false`, set on the preflop tab's fields.
2. **Stale probes in the gate's own steps.** Probes report only while the window renders. Under load, the
   Build click (and once the Spots row) used a rectangle from before the fixed field's message went away, so
   the click ran nothing. Fixed by rendering a snapshot before reading a probe, plus one retry of the click.
3. **Key window after closing.** After the preflop window and its discard question closed, no document window
   was key, so `app-window-menu` (Settings key, the app window's menu bar) failed. Showing the first document
   again in `mc7-close` made it pass once, but a later session reproduced the failure three times in a row
   (load 5 to 15, no other iSolver running), while the main build's gate passed in a control run right after.
   Final fix: the `mc7-*` steps run last in the gate, after every step that needs the first document's key
   window. The macOS gate then passed (load 5 to 7).

The final runs, after a resumed session (2026-12-08): full ctest 54 / 54 (schema checks pass with the
jsonschema venv), both smokes PASS and e2e stub and real 17 PASS / 0 failures each, at the commit before the
step reorder (it changes only the gate's step list); at the branch head `ctest -R "gpusolver_app|isolver"`
17 / 17, token lint `--strict` OK and the stub gate **0 failures and 179 PASS**.

**Linux arm64 (Docker `gpusolver-gui:24.04`, xvfb, clang, Release; rerun at the branch head after the step reorder):**

| Run | Result |
|---|---|
| token lint `--strict` | OK |
| `ctest -R "gpusolver_app\|isolver"` | 17 / 17 |
| full ctest | 53 / 53 passed (`gpusolver_schema_validate` skipped, no jsonschema in the image) |
| `--smoke` 6max_100bb (stub), `--smoke` default | SMOKE PASS, SMOKE PASS |
| `--engine hu_postflop_stub --gate` | 0 failures, 177 PASS, all 10 `mc7-*` steps PASS |
| `--e2e` real, `--e2e` stub | 17 PASS / 0 failures each |

## 6. Measurements

No performance measurements. The package changes no solver path, and the spot list is walked once per
solution, off the UI thread.

## 7. Backlog (tuning ideas, not done)

- Walk the spot list with one `outline()` call instead of hundreds of `line()` calls. This needs
  `compose_outline` to stop at flop chance nodes whose children are `kNotFound` (it currently errors on the stub).
- A flop picker at the flop root (3-card chance node, `ChanceView::cards_per_deal = 3`) once an engine solves
  postflop from preflop lines; then "Solve exactly" (a HU postflop job seeded from the preflop line).
- Multiway value weights: products over several opponents' reach with card removal. mccfr.md §7 has the
  engines send no `matchups` rows multiway and weight range-level aggregates by reach alone, so the app does
  the same today; it uses `matchups` rows at any seat count if a later contract adds them.
- ~~A per-rule editor for custom rule lists (add / remove a rule, `when` conditions), with the rule compiler's
  diagnostics on the row.~~ Superseded by MC21 (docs/design/mc21.md): pattern edits in `tree.edits` ("every
  similar spot") customize the rules without turning the profile into a custom rule list; MC21a shipped the
  engine side, MC21b the editor (the Preflop Tree Editor window, done 2026-12-12).
- Unequal-stack push / fold presets and charts (the user limited this to equal stacks for now).
- Spot list names for cold-call lines and for second calls of an all-in, and a filter box when lists grow past
  ~100 entries (9–10 seats).
- Seat chips: the hand's starting stack beside chips behind, and keyboard navigation (←/→ across chips).
- Keep the Spots ▾ list open across navigation, highlighting the current spot (a "pinned" mode).
- A Study window that hosts the strip together with report panels (gui.md §2.11).

## 8. Merge notes (contract gaps for MC6 and the integrator)

1. **`check_spot` / `estimate` for preflop spots.** Today `check_spot` reports an error at `/start/street`
   ("a preflop-rooted spot needs an MCCFR engine"), and `estimate` fails. MC7 filters that one error
   (`preflop_diagnostics`) and skips the preflight for unlisted engines. Once MC6 routes `check_spot` /
   `estimate` by engine, the filter becomes a no-op and the Tree row shows the estimate before Build.
2. **`compose_outline` past flop roots** (src/api/v02_queries.cpp) errors on the stub. Treat a chance node
   whose child is `kNotFound` as a leaf (see the backlog).
3. **Engine options JSON.** The tab writes `{"mode": "hogwild" | "deterministic"}` (absent = engine default)
   and `threads` in the document's engine block. MC6 should accept these keys, or say which keys it uses.
4. **`nlhe_mccfr` metrics.** When the engine is listed, `primary_metric_display` reads its `MetricDef` list.
   Without it, the fallback is `avg_pos_regret_mbb` "Average positive regret", in mbb/hand. A `pushfold_exact`
   engine is assumed to report `nashconv_mbb`; please confirm the id.
5. **Saving.** The stub reports `save_modes = 0`, so the tab says "This engine cannot save solutions". MC6's
   `SaveMode::kPreflopOnly` default paths and the gs.sol/2 browse path need a pass in the shell once they exist
   (browse mode for a preflop `.isol`: `Workspace::preflop()` already reads the loader's spot).
6. **Capabilities.** The browser decides on `caps.preflop` / `caps.multiway`, the spot's shape and the seat
   count. It never decides on the engine id, except for text and the default engine choice.

7. **Branch base.** The branch starts from main `2ea4e24`. A trial merge into main `287d23f` (MC2t, MC5, MC9,
   MC15a merged) has no conflicts. The status line of `preflop_scope.md` is left to main (other packages edit
   it); MC7 marks only its §8 row done. Main changed nothing under `src/app`, `src/api` or `apps/isolver`.
8. **The spot walk and a live engine (for MC6).** Spots ▾ walks the tree with up to ~1,300 `Solution::line`
   queries on a helper thread (976 spots at 10 seats). On a live job each query waits for a batch boundary.
   The walk polls its cancel flag between queries, but closing the window or rebuilding joins the helper on
   the UI thread (`PreflopTabController::stop_walk`), so with a real engine the UI can stall until the
   current query returns. Before MC6 lands one of: walk a solution snapshot, make `line()` cancellable, or
   hand the thread to an owner that joins it off the UI thread. On the stub a query returns at once.
   **Done (follow-up, §11):** `stop_walk` sets the cancel flag and detaches the helper, which holds the
   solution and the flag itself; nothing joins on the UI thread.
9. **Engine routing per document.** A preflop document now runs on its own engine block's engine when the
   registry lists it as a preflop engine for the spot's seat count (`engine_runs_preflop`); `--preflop-engine`
   still overrides every preflop document, and a forced HU stub keeps the preflop stub. `preflop_document`
   names `pushfold_exact` for push / fold setups of at most three seats once the registry lists it, else
   `nlhe_mccfr`. MC6: list `pushfold_exact` with `caps.preflop` and `max_seats = 3` for this to apply.
   **Done:** MC6 lists it so. The follow-up (§11) names it only for rake-free push / fold, and runs a document
   on it only while the spot is still a game it solves (`engine_runs_spot`).
10. **`Solution::capabilities()` and runouts.** `src/api/facade.cpp` sets `runouts = true` for every solution
   (E9: `runouts()` works over every backend), so a preflop solution reports runouts although mccfr.md §7
   lists `runouts()` as unsupported for the MCCFR engines and the stub's `EngineInfo` says false. The browser
   hides the runouts frame for `caps.preflop` solutions meanwhile. MC6 (which edits the facade) should keep the
   engine's value for preflop engines (`if (!c.preflop) c.runouts = true;`). **Done (follow-up, §11);** the
   browser's extra `!caps.preflop` test is dropped.

## 9. Open questions for the user

All four were answered by the user on 2026-12-08.

1. Is it all right that the preflop browser lives in the document window (a strip above the Browser) rather
   than a separate Study window?
   **Resolved (user, 2026-12-08): the browser stays in the document window for now.**
2. Is the spot list's grouping right? It runs: unopened, facing a limp, open, 3-bet, 4-bet, 5-bet+, with cold
   calls left out. Should limp-raise lines be listed as well?
   **Resolved (user, 2026-12-08): the grouping is kept** (with the fix round's "Raised after a limp" group).
3. Is the default Stop after of 600 s (120 s for push / fold), with no metric target, what you want for
   preflop documents?
   **Resolved (user, 2026-12-08): kept** (600 s, 120 s for push / fold, no metric target).
4. The heads-up 100bb preset opens the SB to 3bb, the 6-max profile's SB size. Your decision says "open
   2.5bb": should the heads-up SB (the button) open to 2.5bb instead? It is one size in the preset; files
   keep whatever they say.
   **Resolved (user, 2026-12-08): the heads-up preset opens 2.5bb;** the 6-max presets are unchanged (done
   in the follow-up, §11).

## 10. Fix round (2026-12-08)

The adversarial review of head `7959d00` found 0 blockers, 1 major, 8 minors and 7 nits. Each finding was
checked against the code first; all of them reproduced.

| # | Finding | What was done |
|---|---|---|
| 1 (major) | The setup tab rebuilt the whole spot from `PreflopSetup`: unequal stacks, seat ids, `leaf_model`, `postflop`, `chip_unit`, `sb`, `game.bb` and unknown keys were dropped, while the tab said they were kept | **Fixed.** `patch_preflop_spot` edits only the keys a change touches, in the spot's own chip scale, and keeps the key order (§2). `PreflopSetup` reads `game.bb` (rake caps and the stack check in the file's chips) and `plain_seats`. The stack field and the seat count are disabled where the edit would lose data. A standard rule list at another chip scale stays editable, and chip sizes (`500c`) make the list custom. Test `app_preflop_tab_keeps_what_the_setup_cannot_express` loads unequal stacks, a seat id, `leaf_model`, bb = 200 and sb = 80, then changes the rake, open limps, a size and the stack, and checks that the rest of the spot (and its key order) is unchanged |
| 2 | The pot breakdown subtracted the root's blinds at every preflop node | **Fixed.** `street_chips` uses no baseline on a preflop-rooted line before a deal. The root reads "Pot 150 (SB 50 · BB 100 · …)" (tested; screenshots below) |
| 3 | Limp-raise lines were listed as opens and 3-bets; calls of an all-in were missing | **Fixed.** New group "Raised after a limp" ("SB vs BB raise over limp", "BB vs SB re-raise after limp"). The first call of an open all-in is expanded and named ("BB vs BTN all-in, SB call", `A1000/C`). Later all-ins and second callers stay with the line view: expanding every call of an all-in grew the 10-seat list from 976 to 3,990 spots and hit the 4,000-query cap. The counts are now pinned: 6-max 197, 3-handed push / fold 6, 10 seats 976 spots from 1,337 queries |
| 4 | The preflop engine ignored the document's engine block | **Fixed.** The document's engine is used when the registry lists it as a preflop engine for the seat count. `preflop_document` names `pushfold_exact` for push / fold up to three seats once it is listed. Merge note 9 |
| 5 | Open limps built a tree with no iso-raises | **Fixed.** With open limps on, the standard profile adds `{"when": {"facing": "limp"}, "allow": ["fold","call","raise","allin"], "raise": ["3x+1bb/caller"]}` after the big blind's rule; the cap line says so. Test: HJ facing UTG's limp may raise on the stub |
| 6 | The seat strip assumed 100 chips per big blind | **Fixed.** It reads `game.bb` from the shown spot (`Workspace::active_spot_json`, the loader's spot in browse mode) |
| 7 | A pasted HU spot showed as a 6-max setup and the next edit overwrote it | **Fixed.** The tab model keeps `readable()`. When it is false the game's controls are disabled and a note explains why; only a preset replaces the spot (test `app_preflop_tab_unreadable_spot`) |
| 8 | The preflop browser offered the Board button, the runouts frame and the suit filter rows | **Fixed.** `ViewsBridge.postflop-controls` hides the Board button and the suit rows for a preflop spot, and `runouts-shown` hides the runouts frame. `Solution::capabilities()` reports runouts for every backend, so a preflop solution also needs `!caps.preflop`; merge note 10 asks MC6 to fix that in the facade |
| 9 | The spot walk can block the UI with a live engine | **Merge note 8** (for MC6). On the stub each query returns at once; a fix needs a snapshot or a cancellable `line()`, which belong to MC6's engine. *Fixed in the follow-up (§11): the helper is detached, not joined* |
| 10 | A user-visible string named a package | **Fixed** ("synthetic preflop engine for testing") |
| 11 | "BTN (BTN) to act" | **Fixed** in `grid_model.cpp` (tested) |
| 12 | `view.grid.seat:N` had no handlers | **Fixed.** They are window commands with `is_on` and `perform` handlers. They stay disabled, like View ▸ Grid Player since L2 (tested) |
| 13 | Gate weaknesses | **Fixed.** A step that finds the window gone records a failure. `mc7-invalid-size` checks that the field shows 2.5bb: a commit now moves the field's revision, so the view takes the committed text (the screenshot had kept "big"). The step still calls the field callbacks instead of typing, because the preflop fields report no probes (`report-probe: false`, §5.3) |
| 14 | Docs | **Fixed.** The §7 backlog now follows mccfr.md §7 (no multiway `matchups`; aggregates by reach). The in-window browser is recorded under the gui.md §2.11 Study sketch, with a pointer in §2.14. Commit `4814aca`'s subject cannot be changed without rewriting the branch's history, so it is left as it is |
| 15 | Heads-up SB open 3bb vs "open 2.5bb" | **Open question 4** (§9; resolved 2026-12-08: 2.5bb, §11) |
| 16 | Build reused the old engine's job during a save | **Fixed.** Build stops with "the solution is still being saved; Build again when the save has finished" |

### Runs at the fix-round head

**macOS (arm64, build/mc7).** The machine's load was 7.7 to 11.9 throughout, from other work on the machine.

| Run | Result |
|---|---|
| full ctest (`-j4`) | 54 / 54 passed (`gpusolver_schema_validate` skipped without jsonschema; with the venv: "schema checks: ok") |
| `ctest -R "gpusolver_app\|isolver"` | 17 / 17 |
| `gpusolver_app_tests` | 193 / 193 (12 `app_preflop_*`) |
| token lint `--strict` | OK (53 .slint files) |
| `--smoke` 6max_100bb with `--engine hu_postflop_stub`, without `--engine`, and the default spot | SMOKE PASS ×3 |
| `--engine hu_postflop_stub --gate` | 0 failures, 179 PASS, all 10 `mc7-*` steps PASS |
| `--e2e` stub, `--e2e` real | 17 PASS / 0 failures each |

**Linux arm64** (Docker `gpusolver-gui:24.04`, xvfb, clang 18, Release, at code head `938f058`):

| Run | Result |
|---|---|
| token lint `--strict` | OK |
| `ctest -R "gpusolver_app\|isolver"` | 17 / 17 |
| full ctest | 53 / 53 passed (`gpusolver_schema_validate` skipped, no jsonschema in the image) |
| `--smoke` 6max_100bb (with and without `--engine hu_postflop_stub`), `--smoke` default | SMOKE PASS ×3 |
| `--engine hu_postflop_stub --gate` | 0 failures, 177 PASS, all 10 `mc7-*` steps PASS |
| `--e2e` real, `--e2e` stub | 17 PASS / 0 failures each |

The gate's screenshots show the fixes: "Pot 150 (SB 50 · BB 100 · UTG 0 · …)" at the root and "Pot 400 (SB 50 ·
BB 100 · … CO 250 …)" at `F/F/R250`, no Board button, no runouts frame and no suit rows, and the Open field
at 2.5bb after the invalid-size step. A trial merge into main `287d23f` is still clean.

## 11. Follow-up after MC6 (2026-12-08)

The branch merged `mc/mc6-backend` (5287f3a). This round closes merge notes 8-10 against MC6 and implements
the user's decisions of 2026-12-08 (§9 here, mc6.md §8).

| Item | What was done | Commit |
|---|---|---|
| Merge note 10 | `Solution::capabilities()` sets `runouts` for heads-up postflop backends only (`if (!c.preflop) c.runouts = true;`); preflop solutions, live and loaded, report the engine's `false`. The browser's `!caps.preflop` test on the runouts frame is dropped (the capabilities say it now; before a solution the spot's shape still decides). Analysis ▸ Runouts follows the capability too, so it is off for preflop solutions | `ee53051` |
| Merge note 9 | MC6 lists `pushfold_exact` with `caps.preflop` and `max_seats = 3`, so new push / fold documents of 2-3 seats name it. Two gaps closed: `preferred_preflop_engine` names it only without rake (the engine refuses rake), and a document that names it runs on it only while the spot is still a game it solves (`engine_runs_spot`: push / fold profile, no rake, no seat ranges); a document edited into another game (standard profile, a rake) falls back to `nlhe_mccfr` instead of failing at Build. Test: `app_preflop_engines_and_metrics` (real registry) | `ee53051` |
| Merge note 8 | `PreflopTabController::stop_walk` sets the cancel flag and detaches the helper instead of joining it on the UI thread. The helper holds the solution and the flag itself and reads no controller state; its posted result is dropped when the controller is gone or detached or the walk was cancelled. A finished walk is still joined from its own posted result (the thread is returning) | `26e8d2b` |
| Autosave (mc6.md §8 #5) | `isolver solve` autosaves `nlhe_mccfr` solves to `<output>.autosave` unless the options name a `checkpoint_file`; `--no-autosave` turns it off; `pushfold_exact` and postflop solves do not autosave; help, mccfr.md §6, mc6.md §3 / §11 | `3b6367c` |
| Rounds (mc6.md §8 #2) | `pushfold_6max_10bb.ispot` asks for 610 rounds (was 10,000,000, i.e. 1.6e11 MCCFR iterations); the gs.spotdoc/2 schema says what `max_iterations` counts per engine; `isolver_preflop` pins a document's `max_iterations: 3` = 3 rounds = 12,288 MCCFR iterations at 4,096 per round. The GUI's field already said rounds | `5e67918` |
| Heads-up preset (§9 #4) | `hu_100bb` opens the button (SB) to 2.5bb; the 6-max and 3-handed presets keep SB 3bb (tested; the heads-up spot list now has "BB vs SB open" at `R250`) | `53a902e` |
| Decisions recorded | §9 here; mc6.md §8; mc9.md §8; mc15a.md §7; mc15b.md §6; preflop_scope.md §8 (MC6, MC9, MC11b, MC15 rows) and §9.1 #12, #13; mccfr.md §4, §6; gui_contracts.md (runouts) | docs commit |

Not changed: GUI jobs do not checkpoint (the decision is about `isolver solve`; the engine's own default stays
none). A 3-handed push / fold document on `pushfold_exact` needs the three-way equity tables, which the engine
never generates (mc2t.md §9): without them its Build fails with the engine's message naming
`gs_equity_tables generate`.

### Runs at the follow-up head

Code at `53a902e` (the docs commit changes no code). Logs in the session scratchpad, not committed.

**macOS** (arm64, build/mc7, GUI on, `GPUSOLVER_METAL_RUNTIME_SHADERS=ON` since `xcrun metal` finds no
toolchain on this Mac; load 1-8):

| Run | Result |
|---|---|
| full ctest (`-j4`) | 99 tests: 82 passed, 17 skipped by design (schema validation without jsonschema in CTest's Python; three-way tables; full equity and abstraction builds); `tools/schemas/validate.py` with the jsonschema venv: "schema checks: ok" |
| `gpusolver_app_tests` | 193 / 193 |
| token lint `--strict` | OK (53 .slint files) |
| `--smoke`: 6max_100bb with `--engine hu_postflop_stub` and without `--engine`, pushfold_6max_10bb without `--engine`, the default spot | SMOKE PASS ×4 |
| `--engine hu_postflop_stub --gate` | 0 failures, 179 PASS, all 10 `mc7-*` steps PASS (145 s) |
| `--e2e` real, `--e2e` stub | 17 PASS / 0 failures each |

**Linux arm64** (Docker `gpusolver-gui:24.04`, xvfb, clang, Release, GUI on):

| Run | Result |
|---|---|
| token lint `--strict` | OK |
| `ctest -R "gpusolver_app\|isolver\|mccfr_stub\|gpusolver_mccfr_tests"` | 19 / 19 |
| full ctest (`-j4`) | 93 tests: 74 passed, 18 skipped by design (as on macOS plus `gs_abs_golden_cached`, no cache in the image), 1 failed: `gpusolver_tests` (147 s). It passed alone twice in a fresh container at the same code, and a full `-j4` ctest of a GUI-off build there passed 89 / 89; the failing case was not captured (a one-off under `-j4` load, not in the files this round touches) |
| `--smoke`: 6max_100bb (stub and real), pushfold_6max_10bb (real), default | SMOKE PASS ×4 |
| `--engine hu_postflop_stub --gate` | 0 failures, 177 PASS, all 10 `mc7-*` steps PASS (137 s) |
| `--e2e` real, `--e2e` stub | 17 PASS / 0 failures each |
