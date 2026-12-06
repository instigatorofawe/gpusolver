# S2 U4a: browser frame and navigation (+ E5 remainder)

Branch `s2/u4a`, from main at e8410de (S1 integrated). Scope: gui.md §2.5, §2.8, §3.6 (UX rule), §3.7–3.8 and
the U4a row of §6.2: the browser's navigation (history with snapshots, line view, node field, card picker,
vertical browsing, number / Backspace / ⌥⌘↑ keys, the progress-bar-and-dim rule), the solution files (the
Save Solution sheet, the browse-mode window of an opened `.isol`), and E5's remainder (the live engine's
navigation queries through `src/nav`). This file records what was built, how it was checked and the edits
that documents owned elsewhere still need.

## What was built

### E5 remainder: the live engine navigates through `nav::Navigator`

`src/session/hu_queries.cpp` no longer has its own resolver. `HuBackend` owns a `nav::Navigator` (E3), built
with the solver after each Build (`attach_navigator()`; two routing lines in `hu_backend.cpp`), and
`resolve`, `canonical_path`, `line`, `chance`, `node` and `navigate` delegate to it, behind the unchanged
`gs::api` facade.

* **Values stay E2's.** `nav::ValueSource` gains one virtual, `fill(at, suit_perm, query, view)`; a source
  that returns true owns every value field. `HuBackend::NavValues` implements it with the existing
  `fill_values` (stale reads, rivers on demand, the value pass when `allow_stale_values` is false, matchups)
  and adds per-hand EQR and `seat_eqr`. The navigator still fills the structural fields (header, line,
  `present`, reach, strategy, seat combos, action combos and frequencies). Loaded solutions (`gsol`) keep
  the `InstanceValues` path; its summation order is unchanged.
* **What the live engine now answers that it did not:** paths through an isomorphic card (the E1 interim
  resolver answered kNotFound for the unsolved suit of a pair; now the solved instance relabelled to the
  display suits, D7 of nodeview.md), Pio ids and `isolver://` links as node input, `action_freq_real`,
  `eqr` and `seat_eqr`. The strategy of hands with zero reach is no longer zeroed (the navigator reports the
  average strategy everywhere, as loaded solutions already did).
* **Unchanged:** the C7 fixtures (`tests/fixtures/api`) come from the stub engine, so `dump_fixtures`
  reproduces them byte for byte; every existing `api_*` test passes unmodified.
* New tests (`tests/api/test_hu_nav.cpp`): an isomorphic turn card resolves to the solved instance with
  the strategy and values relabelled exactly as `fill_values(swap)`; Pio ids, links, `canonical_path` and
  `navigate == line + node`; error locations (`B999`, `X//X`, a dead card), `chance` with dead and
  isomorphic cards, EQR filled only with equity requested.

### App core (`src/app`, toolkit-free, tested in `tests/app`)

* `card_nav.{hpp,cpp}`: pure functions over canonical paths. `card_move_for` maps `nav.rank_*`,
  `nav.suit_*`, `nav.outer_*` to a move; `vertical_path` changes the rank (⌘↑/↓) or suit (⌘→/←, order
  ♣ ♦ ♥ ♠) of the innermost dealt card, or with `outer` (⇧⌘) the one before it, wrapping and skipping dead
  cards (root board, earlier deals), keeping the line below; `deal_path` replaces (or adds) the card of a
  chance box; `choose_card_target` is ⌘K's chance node; `cut_at_token` the engine fallback. The rules work
  on the requested path, so a burst of keys moves one card per press before any answer arrives (D7).
* **"Deepest common node"** (§2.8): two cases. (1) The new card is dealt later on the line (turn 8c → 9c
  while the river is 9c): the path stops at that later chance node and the result carries a note. (2) The
  engine answers kNotFound for a later token (the action does not exist under the new card): `BrowserModel`
  cuts the path before that token, re-queries and sets `notice()`; the shell shows the note in the line view
  and the status bar.
* `BrowserModel` additions (all on the UI thread, queries on the QueryWorker):
  * **History with snapshots (D8):** each entry keeps its last answer; Back / Forward show it at once (grid
    re-derived for the current view) and re-query. Only the newest 64 entries keep a snapshot: an answer
    for an older entry reached with Back is shown but not kept, so walking a long history back and forth
    stays bounded.
  * **Card navigation:** `can_move_card` / `move_card`, `choose_card_target`, `open_chance_pick` (ChanceView
    on the query thread; title "Turn card (after X B18 C)"), `pick_card`, `deal_typed_card` (an open picker
    takes the card, else a chance node deals it), `at_chance_node`, `notice`, `root_board`.
  * **Progress-bar-and-dim rule (§3.6):** `busy(now)` → `{progress, dim, recheck_ms}`. Once the newest
    request has waited `kSlowMs` = 150 ms the bar shows; the grid is dimmed only when it still shows another
    node (never emptied). Before that, `recheck_ms` tells the shell when to ask again.
  * `set_test_hold_queries` (the gate's held engine: a query waits on the query thread until released;
    the destructor releases it; off elsewhere).
* `Workspace` (one delimited block): `can` / `perform` for the eight card commands; `can("nav.choose_card")`
  when a chance node is on the line (the shell opens the picker).
* `solution_sheet.{hpp,cpp}`: display data of the Save Solution sheet (solve, exploitability, elapsed,
  backend, folder; modes Standard / Full (v0.2, disabled) / No rivers–No turns (v0.3, disabled)) and of an
  opened `.isol` (board, pot, stacks, iterations, exploitability, backend, mode, saved; the memory line
  "Opening needs 1.73 GB (v0.1 rebuilds the solver)"; the browse banner). The header comes from a file on
  disk, so nested members of the wrong type (`provenance: null`, `metrics: "x"`) read as missing facts and
  never throw on the UI thread.

### Shell (`apps/isolver`, Slint)

* `ui/browser/nav_state.slint`: the `BrowserNav` global (one per window; exported from `app.slint`) carries
  the navigation and file-panel state, so the shared windows only gained a few delimited lines. Its `busy`
  (progress bar) and `dim` (grid dimmed) are the 150 ms rule; the browser content binds `dim`.
* `ui/browser/nav_bar.slint`: Back / Forward with "n/m", the LineView, the thin animated progress bar
  under it, the node field (Pio / canonical per Settings), Copy Node ID, the vertical-browsing hint (keys in
  the platform's spelling, the card it changes), the card navigation's note or the error.
* `ui/browser/nav_card_picker.slint`: the CardPicker popover under the clicked chance box (or ⌘K): 52 cards
  dealt / isomorphic "~" / dead / current; click or type to pick; Escape or × closes.
* `ui/files/solution_panels.slint`: the Save Solution sheet (over the window; Return saves, Escape cancels),
  the open panel (an `.isol` opening or failed: the probe's facts, the memory line, a progress bar) and the
  browse banner ("u4a_nav.isol · read-only · it 372", Edit Spot as New). The banner is always
  instantiated (zero height and hidden outside browse mode) so its button's position can be exported for
  the gate.
* `browser_tab.slint`: the top block is now `NavBar` (+ the banner in browse mode), the picker overlay, the
  open panel in place of the placeholder, typed cards in the browser's FocusScope, and a marked slot for
  U4b's view column.
* `browser_nav.{hpp,cpp}` (`NavController`): writes the global from `BrowserModel`, opens the picker for a
  chance box or ⌘K, routes typed cards (digits arrive as take-action keys while typing is active), starts a
  single-shot timer for the 150 ms re-check, mirrors the note to the status bar.
* `solution_files.{hpp,cpp}` (`SolutionFilesController`): File ▸ Save Solution… shows the sheet first;
  Save… performs `file.save_solution` (the Workspace then asks for the path as before). The close guard's
  Save… still goes straight to the file dialog. Browse mode: the open panel and banner from the loader, and
  the switch to the Browser tab once open (the Workspace switched, the window did not).
* `shell_catalog.cpp`: the U4a commands are no longer owned by a later package (enabled by `can`).
  `kOwners` is now a `constexpr std::initializer_list<Owner>`, so it still compiles once its last entry
  (U3's `file.save_range_as`) goes (a deduced `std::array kOwners = {}` does not).
* Hooks in shared files (each delimited `S2 U4a`): `document.{hpp,cpp}` (two controllers, chance click,
  take-action digit, `nav.choose_card`, `file.save_solution` → sheet, Escape closes the picker first, dim
  from the busy rule, loader change), `document_window.slint` (gate geometry, sheet overlay), `app.slint`
  (export), `gate.cpp` (the S1 save step accepts the sheet; U4a steps appended), `workspace.cpp`,
  `cmake/GpusolverGui.cmake` (source lists).

### Gate (`gate_nav.{hpp,cpp}`, appended to the S1 gate on the solved window)

All through the window's input path (key events, pointer clicks, menu shortcuts); the only scripted part
is the file dialog's answer (the S1 gate's ScriptedDialogs):

| Check | What it drives |
|---|---|
| vertical-browsing | node field `r:0:c:b18:c:8d` + Return; ⌘↑ → D9d; ⌘→ → D9h |
| vertical-burst | 4 × ⌘↓ in one tick → D5h, 4 queries, the grid shows the last |
| vertical-outer | on the river `X/X/D8d/X/X/D3c`, ⇧⌘↑ → `X/X/D9d/X/X/D3c` |
| card-picker | pointer click on the turn box → picker (52 cards, 3 dead, 12 "~", current 8♦); click K♣ → `X/B18/C/DKc` |
| typed-card | Backspace (nav.up) to the chance node; keys "7" "h" → `X/B18/C/D7h` |
| choose-card | ⌘K → picker for `X/B18/C`; Escape closes it |
| history | click Back: the entry's snapshot shown before the answer; ⌘] forward |
| busy-rule | a held engine (the query waits until the check has run, so there is no timing window): past 150 ms the bar shows, `BrowserNav.dim` is set and the model still shows the previous node with no new grid; once released and answered, neither |
| root-key | ⌥⌘↑ → root |
| save-sheet | ⌥⌘S → sheet; Escape cancels; again, click Save… → dialog → `u4a_nav.isol` |
| browse-window | File ▸ Open… (⌘O on the solved window, scripted dialog) `u4a_nav.isol`: a new browse-mode window, probe rows, memory line, banner shown; Build / Go disabled |
| browse-vertical | in that window: node field `r:0:c:b18:c:8d` + Return, then ⌘↑ |
| edit-spot-as-new | a pointer click on the banner's Edit Spot as New (`BrowserNav.edit-as-new` → `file.edit_as_new`) → an editable untitled spot window |

Screenshots (macOS and Linux Xvfb): `u4a_vertical_browsing.png`, `u4a_card_picker.png`, `u4a_busy_dim.png`,
`u4a_save_sheet.png`, `u4a_browse_window.png`.

## Verification

* **macOS arm64, default preset** (`cmake --preset macos -G Ninja`, build, `ctest --preset macos`): 22/22
  pass and one test is skipped (`gpusolver_schema_validate`, no python jsonschema). `gpusolver_tests` 241/241.
* **macOS arm64, `build/gui`** (GUI on): no new warnings (the linker's "ignoring duplicate libraries" is
  pre-existing). ctest 25/25 pass and one test is skipped; `gpusolver_app_tests` 94/94 (9 new),
  `isolver_shell_tests` 7/7.
* **macOS gate** (`iSolver --engine hu_postflop_stub --gate DIR --auto-quit 45`): 63 PASS, 0 failures, exit
  0, three runs in a row (13 new checks). `--smoke`: SMOKE PASS; `--gallery --auto-quit 2`: exit 0. No
  iSolver process left after any run.
* **Linux arm64** (Docker `gpusolver-gui:24.04`, clang 18, worktree mounted read-only, build in the
  container): build without new warnings; ctest 25/25 pass; under `xvfb-run` SMOKE PASS, the
  gallery exits 0 and the gate has 61 PASS, 0 failures, exit 0 (the 13 U4a checks included; two S1 checks
  are macOS-only). Run on the tree before the last commit, whose only change is the history column's width
  and its "n/m" text (re-checked by the macOS gate).
* **After the review fixes** (same tree as the final commit): macOS default preset ctest 22/22 (one
  skipped); `build/gui` ctest 25/25 (one skipped), `gpusolver_app_tests` 95/95 (`app_solution_sheet_odd_header`
  new; the history test extended); macOS gate 63 PASS, 0 failures, exit 0, three runs in a row; SMOKE PASS;
  gallery exit 0; no iSolver process left, no `~/Documents/iSolver`. Linux arm64 (Docker, Xvfb): build
  without new warnings, ctest 25/25, SMOKE PASS, gallery 0, gate 61 PASS, 0 failures, exit 0 (busy-rule,
  browse-window, browse-vertical and edit-spot-as-new through the new input paths). Screenshots refreshed.
* `api_gqos_harness_smoke` (macOS only, a timing test) failed intermittently during this work while the
  machine's load average was 20–40 (other builds). Interleaved runs of the base commit (e8410de) and this
  branch passed equally often (7/8 each), and one live `HuBackend::node` query (strategy + reach) takes
  about 0.02 ms, so the navigator does not hold the solver longer; it passed in the final ctest runs.

### Review fixes

* **Odd `.isol` headers** (major): `open_solution_info` / `browse_banner` used nlohmann `value()` on
  members that may have another type; a header with `"provenance": null` threw `type_error.306` on the
  event loop and aborted the app. They now read nested objects with `object_at` / `array_at` and strings
  with `string_of`. New test `app_solution_sheet_odd_header` (fails before the fix: it patches the golden
  file's header in place, same length, so the probe still succeeds).
* **Snapshot bound**: the answer handler kept a snapshot for any current entry, so Back through a long
  history re-attached one to every entry. It now stores only within the newest `kKeptSnapshots`; the
  history test walks a history of more than 64 entries back and forward and checks the bound.
* **Gate busy-rule timing**: replaced the 500 ms delay by `set_test_hold_queries` (no upper bound on when
  the check runs); the step waits until the bar shows, then releases. The check no longer reads
  `DocumentWindow.grid-dimmed` / `grid-cells` (which move to U4b's views) but `BrowserNav.dim` and the model.
* **Browse-mode gate input path**: the `.isol` opens through ⌘O and the scripted dialog, the start node is
  typed into the browse window's node field, Edit Spot as New is a pointer click on the banner button.
* **Merge notes** for the integrator: see "Integration with s2/u3 and s2/u4b" below.

## Integration with s2/u3 and s2/u4b

* **Grid dimming (u4b)**: on s2/u4b the grid lives in `ui/browser/views.slint` and is dimmed by
  `ViewsBridge.loading`, which `browser_views.cpp` sets with the old immediate rule
  (`bm.loading() && s && s->node().header.path != bm.path()`); u4b's `document.cpp` also sets
  `grid_dimmed` that way and no longer fills `DocumentWindow.grid-cells`. Resolution: in `views.slint`,
  `dimmed: BrowserNav.dim;` (import `BrowserNav` from `nav_state.slint`; keep `ViewsBridge.loading` for the
  "loading…" text if wanted), and in `document.cpp` keep U4a's `nav_->apply()` call (it writes
  `BrowserNav.busy` / `dim` and re-arms the 150 ms re-check timer, which calls `apply_browser()`). The U4a
  gate check reads `BrowserNav.dim`, the progress bar and the model, so it needs no change.
* **`kOwners` in `shell_catalog.cpp` (u3)**: both branches edit the same line (U4a drops its nine entries,
  u3 drops `file.save_range_as`), so git reports a conflict. Take U4a's `std::initializer_list<Owner>` form
  with u3's entry removed; an empty `{}` list compiles (a deduced `std::array` would not).
* **Banner instance (`browser_tab.slint`)**: `banner := BrowseBanner { visible: …; height: … }` replaces
  the former `if … : BrowseBanner {}`; it stays above `NavBar` in U4a's block, and `DocumentWindow`
  forwards `browse-edit-x/-y` and `browse-banner-visible` in U4a's delimited geometry block.

## Decisions

* Navigation state in a Slint global rather than properties threaded through DocumentWindow and BrowserTab:
  fewer lines in the shared windows; the gate's pointer geometry is the only thing forwarded.
* Typed cards: digits reach the browser as its take-action KeyBindings (1–9), so `NavController` takes them
  while a chance node is shown or a picker is open; ranks T J Q K A and suits come through the FocusScope's
  `key-pressed`. Either order of Slint's dispatch gives one card per key.
* Escape with a picker open closes the picker (its own KeyBinding, and `nav.clear` checks first).
* The Save Solution sheet is an in-window overlay (Slint has no sheets); its rows come from the app core.
* The busy rule is computed in the core from timestamps (testable without sleeping); the shell only
  re-asks after `recheck_ms`.

## Needed edits in documents owned elsewhere

* gui.md §6.2 / U4a: mark done; note that the live engine (E5) now resolves isomorphic cards and Pio ids
  through `src/nav` and fills `action_freq_real` / EQR.
* gui.md §2.8: record the two "deepest common node" cases above (a later deal of the same card; an action
  that does not exist under the new card) and that the note also appears under the node field.
* gui.md D9: "⌃ by setting" (Control instead of ⌘ for vertical browsing) is not implemented; Settings ▸
  Shortcuts has no such option yet.
* gui_contracts.md (C3): `BrowserModel` gained the card-navigation, chance-pick, busy and history-snapshot
  members listed above; `nav::ValueSource::fill` (C4/E3 seam).
* gui_s1_integration.md: the S1 gate's save-solution step now accepts the sheet first.
* README / PLAN: nothing required.

## Open issues

* **⌃ instead of ⌘ for vertical browsing** (D9 "⌃ by setting") is not implemented; needs a Settings ▸
  Shortcuts option (shared settings file) and a second shortcut per command.
* **Read-only Tree tab** in browse mode is the S1 / U3 tree tab with its banner and Edit Spot as New; U4a
  only switches a browse window to the Browser once the file is open. If U3 changes that tab, its browse
  state should stay read-only.
* **Isomorphic-card reach**: through an isomorphic turn card the live engine reports the display combo's
  own reach along the display path; on the flop the mirrored suits' average strategies differ by float
  noise, so reach differs from the solved instance's by up to ~6e-4 after 30 iterations (test tolerance
  5e-3). This is the nodeview.md semantics, noted for E7a / I1 comparisons.
* **Line view shift**: the card picker is placed under the clicked box by its index; when the line is wider
  than the view (LineView shifts the strip left) the popover is placed by the unshifted position, clamped to
  the browser. Harmless, but U4b / I1 may want the LineView to export each box's x.
* **The open panel** shows the probe's facts while an `.isol` opens; with the stub engine the open finishes
  within one frame, so the gate checks its data and the banner, not a screenshot of the panel.
* The Save Solution sheet's "Full (v0.2)" / "No rivers / No turns (v0.3)" rows are shown disabled; wiring
  them is E7b / later.
* `api_gqos_harness_smoke` is load-sensitive on a busy Mac (see Verification); unchanged by this branch.
* Merge points with s2/u4b (grid dimming) and s2/u3 (`kOwners`): see "Integration with s2/u3 and s2/u4b".
* No new third-party dependency.
