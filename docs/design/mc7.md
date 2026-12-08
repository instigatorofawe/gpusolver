# MC7: the GUI preflop browser (results, 2026-12-07)

Package MC7 of docs/design/preflop_scope.md §8 (row MC7; §7.6; gui.md §2.11, gui_contracts.md §4.14,
ux_tokens.md). Branch `mc/mc7-preflop-browser`, from main `2ea4e24`. Built against the synthetic N-seat engine
`nlhe_mccfr_stub` while MC6 builds the real backend (`nlhe_mccfr`) in parallel. This package codes to the
documented contracts and does not touch MC6's files; the gaps it found are in §8.

## 1. What was done

| Scope item | Result | Files |
|---|---|---|
| **Preflop documents and engine routing** | A spot is preflop when `start.street` is preflop (gs.spot/2). Its job runs on the preflop engine: `--preflop-engine ID`, else `nlhe_mccfr` when the registry lists it, else `nlhe_mccfr_stub`. With `--engine hu_postflop_stub` (the gate, tests), the stub is always used. A window's job is recreated when the spot's shape changes the engine. Rule diagnostics come from `check_spot`, without its "needs an MCCFR engine" error, until MC6 registers the engine. | `src/app/preflop.{hpp,cpp}`, `src/app/workspace.{hpp,cpp}` |
| **Presets** | `preflop_presets()`: <br>• the user's game, 6-max 100bb rake-free (open 2.5bb, SB completes, rule 4b hybrid, heads-up cap); it compiles to exactly `schemas/examples/v2/6max_100bb.ispot`, and a test checks this <br>• heads-up and 3-handed 100bb <br>• equal-stack push / fold at 10 / 15 / 20bb heads-up, 10 / 15bb 3-handed and 10 / 15bb 6-max <br>Presets appear in the centre column of the setup tab and in File ▸ New from Template ▸ "Preflop: …". `PreflopSetup` ⇄ gs.spot/2 round-trips: a rule list that matches no profile is kept as *custom*, and so are its rake, unequal stacks and antes. | `src/app/preflop.cpp`, `apps/isolver/app.cpp` |
| **Setup tab ("Preflop Setup and Calculations")** | It replaces the HU tree tab in a preflop document and keeps the same three columns. <br>**Left:** seats (2–10), stack, betting profile (standard / push-fold / custom), the six raise sizes, rake (none, 5% cap 4bb for 50NL, 5% cap 0.6bb for 500NL), open limps, the heads-up cap, then the rules tree in words and the diagnostics. <br>**Bottom of the left column:** Build / Go / Stop, the job state strip, and the primary metric in its unit. <br>**Centre:** presets. <br>**Right:** the calculation column (below). Every edit is one undo step. An invalid size stays as a draft with its message and blocks Build. | `src/app/preflop_tab_model.{hpp,cpp}`, `apps/isolver/preflop_tab.{hpp,cpp}`, `apps/isolver/ui/preflop_tab.slint`, `apps/isolver/ui/preflop/preflop_state.slint` |
| **Capability column** | Stop conditions are in the engine's primary metric and unit: average positive regret in mbb/hand for MCCFR, or % pot exploitability for the HU engine (`primary_metric_display`, from `engines()` metrics when listed). The column also has: engine mode (engine default / Hogwild / deterministic), threads, profile, tree size and memory, traversals, and notes from `Capabilities` (sampled, no exact exploitability, abstraction, no locking, no runouts, cannot save). It ends with the trace (labelled in the metric) and the log. | same |
| **SpotSelector (Browser)** | A strip above the Browser's top row for a preflop solution. It has one chip per seat in preflop action order (UTG … BTN, SB, BB; heads-up SB, BB), each showing position, chips behind and last action, with to-act / folded / all-in states. The pot, the node state and a capability badge ("≈ estimates (sampled)", "≈ abstracted") follow the chips. **Spots ▾** opens the solution's common decisions, grouped as: Unopened ("UTG first in"), Facing a limp, Facing an open ("BTN vs CO open"), Facing a 3-bet, a 4-bet, and a 5-bet or more. The list is walked once per solution on a helper thread with `Solution::line`; lines with cold calls are not listed. | `src/app/spot_selector.{hpp,cpp}`, `apps/isolver/ui/preflop/spot_selector.slint`, `apps/isolver/ui/browser_tab.slint` |
| **Seat selector** | A click on a chip shows that seat in the grid: the actor's strategy (`view.data:strategy`), or another seat's range at the node (`view.data:range:<seat>`). The marked chip follows the grid's seat. The VIEW column lists every seat for N > 2, and the grid-player cycle walks all N seats. | `spot_selector.cpp`, `src/app/views.cpp`, `src/app/browser_model.cpp` |
| **App-core N-seat fixes** | No legacy-format node ids (the `r:0:c:b18` form, `NodeIdForm::kPio`) in preflop or multiway trees: `has_pio_ids` (2 seats, not preflop) is used in the line, the node field and the node panel, and `pio_node_id` refuses 3-card deals. The readout, stats rows and status line use the primary metric, not "% pot". Targets: an absent `target_metric` is 0 for preflop spots, and an exploitability target is not applied to them. Matchup weights use the engine's matchup rows at any seat count. The workspace exposes `preflop()`, `seat_count()`, `engine_id()`, `capabilities()`. | `src/app/{node_path,line_view,browser_model,views,job_model,spot_document,hand_math,workspace}.cpp` |
| Tests | `test_app_preflop.cpp` has 9 cases: <br>• positions <br>• the default preset = the example file <br>• setup round trip and custom rules <br>• engines and metrics <br>• routing and browsing over the stub <br>• the job following the spot's shape <br>• the seat strip <br>• the spot list (6-max, push / fold) <br>• the setup tab model with undo <br>Gate steps `mc7-*` (§5). | `tests/app/test_app_preflop.cpp`, `apps/isolver/gate_mc7.cpp` |

## 2. The setup tab

`PreflopTabModel` reads the document with `preflop_setup_from_spot` and writes it with `preflop_spot_json`. It
never edits the rule JSON by hand.

- **Equal stacks.** Stack depth is a single field. When the stacks differ by seat, the field is disabled and a note says the stacks are kept.
- **Standard profile.** The six sizes map to the seven rules of the 6-max profile. A size is `Nbb` or `Nx` (x > 1), checked by `check_size` before the rule compiler sees it.
- **Push / fold.** The profile is `[{allow:[fold, allin]}]`.
- **Custom.** A rule list that the profile does not regenerate is shown line by line. The seat count is then locked, because changing it would have to rewrite rules the user wrote.
- **Restrictions are settings, not tree structure.** Open limps (`tree.open_limps`) and the heads-up cap (`tree.max_postflop_players = 2`) are settings of the spot's rules tree. The tab writes them only as such, and the cap line says so.
- **Automatic name.** A document's name follows its setup ("6-max 40bb, rake 5%, cap 4bb (50NL)") until the user renames it.

The tab's fields, choices and flags go through the window's `TreeState` global, which reuses the tree tab's
`SetupField`, `ChoiceBox` and `FlagBox` widgets. A preflop document's window has no `TreeTabController`, so
`TreeState` belongs to the preflop tab. The rest goes through a new `PreflopState` global. Probe slots
300–499 (`pf_slot`) sit beside the tree tab's slots, which are below 300.

## 3. The spot selector

`build_seat_strip(line, node, view, bb)` is pure. It reads each seat's last action from the line headers and
the stacks from the node header. `preflop_spot_list(line_of, max_raises = 4, max_nodes = 4000, cancelled)`
walks the tree breadth-first from the root. It expands folds always, raises and all-ins while fewer than
`max_raises` have happened, and a limp only as the first limp before any raise. It skips lines with cold calls.
Under the heads-up cap those calls lead only to fold-or-all-in spots, and the line view still reaches them.

Results:

- **6-max 100bb (stub tree):** 197 spots, 5 of them unopened.
- **Heads-up push / fold 10bb:** two spots, "SB first in" and "BB vs SB all-in".

The walk uses line queries only, so it is engine-neutral. While a live job runs, each query waits for a batch
boundary. The list is therefore walked once per solution (the tree's shape does not change during a solve)
and only when Spots ▾ is first opened.

## 4. Deviations

1. **The browser lives in the document window, not in a separate Study window** (gui.md §2.11 sketches a Study
   host). The SpotSelector is a strip above the Browser tab's top row. Tab 1 becomes "Preflop Setup and
   Calculations" for a preflop document. Every existing panel (grid, data buttons, line, Range Explorer) works
   unchanged. A Study window can host the same strip later.
2. **The rules editor is presets plus the standard profile's six sizes.** It is not a per-rule editor. A
   custom rule list loaded from a file is shown and kept, but cannot be edited in the tab. This follows the
   scope's "rules editor via presets".
3. **The tab is chosen when a window opens**, from the spot's shape. Pasting a preflop spot into a postflop
   window, or the reverse, keeps the window's tab. The job still routes to the right engine, because
   `Workspace` decides the engine per Build. Opening the file in a new window gives the matching tab.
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
- Multiway value weights: products over several opponents' reach with card removal. They are the engine's to
  send as `matchups` rows; the app now uses those rows at any seat count.
- A per-rule editor for custom rule lists (add / remove a rule, `when` conditions), with the rule compiler's
  diagnostics on the row.
- Unequal-stack push / fold presets and charts (the user limited this to equal stacks for now).
- Spot list names for limp-raise and cold-call lines, and a filter box when lists grow past ~100 entries
  (9–10 seats).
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

## 9. Open questions for the user

1. Is it all right that the preflop browser lives in the document window (a strip above the Browser) rather
   than a separate Study window?
2. Is the spot list's grouping right? It runs: unopened, facing a limp, open, 3-bet, 4-bet, 5-bet+, with cold
   calls left out. Should limp-raise lines be listed as well?
3. Is the default Stop after of 600 s (120 s for push / fold), with no metric target, what you want for
   preflop documents?
