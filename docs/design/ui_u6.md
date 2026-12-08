# U6: Full Range Editor (results)

Package U6 of [gui.md](gui.md) §6.3, branch `ui/u6`, built on L4's range editor frame ([ui_layout_plan.md](ui_layout_plan.md) §3.4, [ui_l4.md](ui_l4.md)) and the unbuilt-feature hide switch ([ui_hide_unbuilt.md](ui_hide_unbuilt.md)).

## 1. What Was Built

### 1.1 Feature Visibility Switches
- Flipped the five U6 switches in `src/app/features.hpp` from `false` to `true`:
  - `Feature::kRangePresets` (`More presets… ▾` popover with Replace / Add mode and 12 hand-class presets)
  - `Feature::kRangeArithmetic` (`Range Arithmetic ▾` menu and inline `+`, `−`, `Max`, `Min` controls)
  - `Feature::kRangeSuits` (two 4-suit filter rows + Reset, interactive combo tiles with pin-to-paint, per-combo editing, and per-combo / per-class locks)
  - `Feature::kRangeHandOrders` (`Preflop orders ▾` menu, `Preflop hand orders` tree, and bottom `Top [X] %` / `From–To` slider)
  - `Feature::kRangeSwap` (`Swap with <other seat>` button staged inside the sheet)
- All other unbuilt v0.2 / v0.3 switches (`kTreeEditor`, `kRunouts`, `kAdaptiveLayout`, `kFavorites`, `kLibraryWindow`, `kSaveFull`, `kEqrView`, etc.) remain `false` with zero user-visible version placeholders.

### 1.2 App Core (toolkit-free, unit-tested)
- **`src/app/range_import.{hpp,cpp}`**:
  - `import_range_text`: parses standard solver range syntax (`AA,KK:0.5`), colon percentage weights (`AKs:50%`), semicolon / whitespace / newline-separated tokens, and bracket-weight text syntax (`[w]hand,hand[/w]`). Auto-detects percentage scale (`0..100` → `0..1`) whenever any bracket tag uses `%`, a value `> 1.0`, or an integer `[1]` (no `.`) with no fractional decimal tag in `(0, 1)`, and fraction scale (`0..1`) otherwise (so `[1]72o[/1]` is `1%`, whereas `[1.0]72o[/1.0]` and `[0.5]AA[/0.5],[1]KK[/1]` use fraction scale); validates unclosed / empty / malformed tags with clear diagnostics and leaves the working range untouched on error.
  - `combine_ranges` and `arith_label`: implements `Add` (`+`), `Subtract` (`−`), `Max`, and `Min` against a parsed clipboard range, clamping weights to `[0, 1]` and skipping locked combos.
- **`src/app/hand_orders.{hpp,cpp}`**:
  - Four verified 169-class built-in hand orders covering every starting hand class exactly once: `Default`, `Equity vs Random`, `Playability (Suited & Connected)`, and `Pairs & High Cards`.
  - `format_hand_order`, `parse_hand_order`, `range_from_hand_order` (selecting a `from_pct..to_pct` percentile band over the active 169-class ranking with exact proportional boundary weight on the cutoff class), and library persistence under `<library_root>/PreflopOrders/*.txt` (`LibraryFolder::kPreflopOrders` in `src/app/paths.{hpp,cpp}`).
- **`src/app/pk_range.{hpp,cpp}`**:
  - Added `combo_matches_suits(combo, suit_masks)` and optional `suit_masks` filtering to `paint_class`, `RangeStroke::press`, and `RangeStroke::drag` so active 1st-card / 2nd-card suit filters restrict grid painting cleanly.
- **`src/app/range_sheet.{hpp,cpp}` & `src/app/tree_tab_model.{hpp,cpp}`**:
  - Added 12 hand-class presets (`Pocket Pairs (22+)`, `Suited Hands`, `Offsuit Hands`, `Broadways (T+)`, `Suited Broadways`, `Offsuit Broadways`, `Suited Connectors`, `Suited 1-Gappers`, `Suited Aces (A2s+)`, `All Aces (Ax)`, `All Kings (Kx)`, `No Pairs`) with `Replace` / `Add` mode, respecting brush weight (falling back to `1.0` when brush is `0`, preserving higher existing weights via `std::max` in `Add` mode), suit filters, and locks.
  - Added per-combo lock mask (`locked_`), `Selection ▾` lock / suit actions (`Lock In-Range Combos`, `Unlock All Combos`, `Reset Suit Filter`), pin-to-paint state (`pinned_class_`), per-combo weight click/erase (`click_combo`, `toggle_combo_lock`, `toggle_class_lock`), and suit toggle / Shift-solo / Reset (`toggle_suit`, `reset_suits`).
  - Added preflop hand orders state (built-in + `<root>/PreflopOrders` scan, `select_hand_order`, `save_hand_order`, `copy_hand_order`, `paste_hand_order`, `reset_hand_order`), plus `Top [X] %` and `From–To` percentile controls (`set_top_pct`, `set_from_to_mode`, `set_from_pct`, `set_to_pct`, `step_top_pct`, `step_from_pct`, `step_to_pct`, `set_*_pct_text`, with slider drag undo coalescing).
  - Added staged `Swap` (`swap_with_other()`): exchanges the working range with the other seat's range inside the sheet's own undo/redo stack (`other_weights_`, `swapped_`), so `Undo` inside the sheet reverses it, `Cancel` discards it without touching the document, and `OK` commits both seats atomically in a single document undo step (`"Edit & Swap Ranges"`).
  - Extended `RangeSheet::menus()` with `Preflop orders ▾` and `Range Arithmetic ▾` and expanded `Selection ▾` while keeping original indices `0..4` intact.

### 1.3 Slint UI & TreeTabController (100% Design Tokens)
- **`apps/isolver/ui/components/range_grid.slint`**:
  - Added `pinned-cell`, `locked-cells` (dashed `Status.warning` perimeter + crisp vector padlock badge), and `cell-pinned(int)` triggered on right-click or Cmd/Ctrl-click.
- **`apps/isolver/ui/tree/tree_state.slint`, `apps/isolver/ui/tree/tree_overlays.slint`, `apps/isolver/tree_tab.{hpp,cpp}`**:
  - Wired all 6 pull-down menus (`File ▾`, `Copy / Paste ▾`, `Preflop orders ▾`, `Selection ▾`, `View ▾`, `Range Arithmetic ▾`), `More presets… ▾` popover with `Replace`/`Add` toggle, inline `Arithmetic: + − Max Min` buttons, two 4-suit toggle rows (click toggle, Shift-click solo, `Reset`), `Preflop hand orders` tree (`best .. worst`, Built-in + user folder), `Top [X] %` / `From–To` slider bar, `Swap with <seat>` button, and interactive combo tiles (`2×2` suited, `3×2` pairs, `3×4` offsuit, all in one grid via `gs::app::tile_grid`/`tile_slot`) with `Pin` and `Lock` buttons, left-click paint, Alt-click clear, and right-click per-combo lock.
  - Reused the in-sheet `SaveRange` modal with a `save-hint` line for saving both ranges (`Library/Ranges/`) and preflop hand orders (`Library/PreflopOrders/`).
  - Preserved all existing `RangeSheet` probe indices (`0..37`) and added `TreeProbeSlot` entries (`300..318`) for pointer-driven gate testing.

### 1.4 Where Preflop and PLO Plug In
- The range editor keeps `RangeGrid` and the tile presenter decoupled from the 2-seat HU postflop setup: `Swap` reads its partner seat label from the model's seat list (and hides when fewer than two seats exist), and `RangeSheet` operates on generic weight/lock arrays and per-class tile slots so a preflop chart editor or a different hand-space grid (e.g., PLO) can swap the grid widget while keeping the editor frame, menus, arithmetic, clipboard importer, and undo stack.

## 2. Deviations from Reference (with Reasons)

| Reference behaviour | iSolver U6 | Reason |
|---|---|---|
| Separate modal dialog window with immediate seat swap | In-window modal sheet with staged `Swap` tracked in the sheet's own undo stack; `Cancel` leaves the document untouched and `OK` commits both seats in one document undo step | Matches iSolver's sheet undo contract (`gui.md` D29) so Cancel is always non-destructive. |
| Preset menu replaces the range directly | `More presets… ▾` popover includes a `Replace` / `Add` toggle and paints using the current brush weight while respecting locks and active suit filters | Makes composing multi-class mixed ranges fast without overwriting locked hands. |
| Single `Top X %` slider | `Top [X] %` slider by default plus an optional `From–To` checkbox revealing a percentile band (`From [a]%` – `To [b]%`) | Matches the U6 spec (`gui.md` §6.3, `ui_layout_plan.md` §3.4) for selecting capped/middle ranges directly over any hand order. |
| Separate hand-order import format | Four built-in 169-class rankings plus plain `.txt` orders under `Library/PreflopOrders/` (comma/whitespace-separated 169-class list), copyable/pasteable via `Preflop orders ▾` | Human-readable, portable, and consistent with `Library/Ranges/` and `Library/Trees/`. |
| Plain range text paste only | Clipboard importer (`From clipboard`, `Paste Range`, and `Range Arithmetic`) accepts standard solver syntax, colon percentages (`AKs:50%`), and bracket-weight syntax (`[w]hand,hand[/w]`) with automatic `%` vs `0..1` scale detection | Satisfies the U6 clipboard-importer spec without requiring a format-picker toggle. |
| Suit sub-grid beside/under the grid | Interactive combo tiles in the right column (`2×2` suited, `3×2` pairs, `3×4` offsuit, all in one grid) with right-click / Cmd-click grid pin-to-paint, left-click paint, Alt-click clear, and right-click per-combo lock | Meets the unified tile layout rule (`ui_browser_followup.md`) while providing full per-combo painting and locking. |

## 3. Gate Steps, E2E Checks, and Tests

### 3.1 Token Lint
- `python3 -I tools/isolver/lint_tokens.py --strict`: **PASS** (`52 .slint files; baseline totals: color=0, font=0, layout_px=117, color_scheme=0; escape hatches=0` — zero new raw `px`, `#hex`, font, or color-scheme literals added).

### 3.2 Unit & Integration Tests
- `tests/app/test_app_range_u6.cpp`: unit tests covering bracket-weight and percentage clipboard import (both percentage and fraction scales, error rejection), range arithmetic (`+`, `−`, `Max`, `Min` with clamping and lock preservation), 12 presets in Replace and Add modes, suit toggles / solo / reset filtering grid paints, pin-to-paint + per-combo tile paint / erase / lock, all 4 built-in hand orders (169 unique classes each) + file save/load round-trip + Top-X % and From–To boundary weighting, and staged Swap (Undo inside sheet, Cancel discards, OK commits both seats in one document Undo step).
- `ctest -R "gpusolver_app|isolver"`: **17/17 PASS** (4.75 s; includes 196/196 `gpusolver_app_tests`, `gpusolver_app_include_check`, `isolver_token_lint`, `isolver_shell_tests`, `isolver_token_tests`, `isolver_components_input`, `isolver_components_gallery`, and all CLI tests).
- Full `ctest`: **69/70 targets PASS** (7 skipped by environment flags; the only failed target inside the sandbox is `gpusolver_tests` solely on the 25 Metal GPU subtests due to `No Metal device available` in the sandbox, with all 417 CPU/API subtests passing).

### 3.3 macOS GUI Verification (via launcher)
- `--engine hu_postflop_stub --smoke --auto-quit 60`: **SMOKE PASS**.
- `--engine hu_postflop_stub --gate`: **176 PASS, 0 failures**, including updated `uihide-tree-and-range` and 6 new pointer-driven U6 gate steps in `apps/isolver/gate_tree.cpp`:
  - `u6-presets`: `More presets… ▾` popover (`Pocket Pairs` at 1.0 in Replace mode, `Suited Aces` at 0.5 in Add mode) + Undo.
  - `u6-clipboard-brackets`: `From clipboard` importing bracket-weight syntax `[50]AA,KK[/50],[100]AKs[/100]` and verifying exact combo counts and per-class weights.
  - `u6-arithmetic`: inline `+`, `−`, `Max`, `Min` against clipboard range with clamping and Undo.
  - `u6-suits-and-tiles`: 1st/2nd card suit toggle filtering a grid paint, `Reset` suits, pinning a class (`AA`), left-clicking a combo tile to paint at brush weight, right-clicking a combo tile to lock it, and verifying `None` preserves the locked combo while clearing unlocked combos.
  - `u6-hand-orders-and-top-pct`: switching between built-in hand orders, setting `Top [X] %` (`20%`), toggling `From–To` (`10%..30%`), and verifying range updates and Undo.
  - `u6-swap`: clicking `Swap with IP (BTN)`, confirming `Cancel` leaves both document ranges unchanged, then re-opening, swapping, clicking `OK`, verifying both seats swapped, and confirming a single document Undo restores both seats.
- `--engine hu_postflop_stub --e2e`: **0 failures**.
- Real-engine `--e2e` (`hu_postflop` hybrid GPU): **0 failures**.
- Linux arm64 Docker verification was skipped in this sandboxed macOS environment and should be run during review.

## 4. Screenshots (Scratchpad Only, Not Committed)

Captured in both Light and Dark themes under the session scratchpad (`v02/u6/gate/`):
- `u6_range_presets_light.png` (`More presets… ▾` popover open)
- `u6_range_editor_tiles_light.png`, `u6_range_editor_tiles_dark.png` (suit filter active, pinned class, interactive combo tiles with locked combo and padlock badge)
- `u6_range_editor_fromto_light.png`, `u6_range_editor_fromto_dark.png` (`Preflop hand orders` tree with all 4 built-in orders visible and `From–To` percentile band controls active)
- Updated L4 baseline editor views in both themes: `l4_range_editor_light.png`, `l4_range_editor_dark.png`, `l4_range_editor_suited_light.png`, `l4_range_editor_suited_dark.png`, `l4_range_editor_offsuit_light.png`, `l4_range_editor_offsuit_dark.png`, `l4_range_editor_menu_light.png`

## 5. Tuning Backlog

- **Drag-to-paint across combo tiles**: clicking individual combo tiles paints/clears cleanly; extending pointer drag across tiles in the same class would speed up per-combo editing.
- **Custom hand-order editor / drag reorder**: user hand orders can currently be pasted, copied, and saved to `Library/PreflopOrders/`; an interactive drag-to-reorder list could be added during a hands-on UX pass.
- **Weighted preset percentages per class**: presets currently paint all classes in the preset at the active brush weight; a future enhancement could allow saving custom multi-weight templates as presets.
- **Suit-filter visual indicator on grid cells**: when a suit filter is active, grid cells already reflect partial combo weights after painting; adding a subtle badge or tooltip reminder when painting with a partial suit filter could help avoid accidental partial paints.

## 6. Open Questions

- Should `Preflop hand orders` support nested subfolders under `Library/PreflopOrders/` in the future (matching `Library/Ranges/`), or stay a flat list of `.txt` rankings? Currently scans `<root>/PreflopOrders` recursively just like `Ranges` so nested folders already work out of the box if created on disk.

## 7. Merge Notes

- Branch: `ui/u6` (branched from `ui/u11` at `17567ec`).
- Ownership:
  - New app-core files: `src/app/range_import.{hpp,cpp}`, `src/app/hand_orders.{hpp,cpp}`, `tests/app/test_app_range_u6.cpp`.
  - Modified app-core & build files: `src/app/features.hpp`, `src/app/pk_range.{hpp,cpp}`, `src/app/range_sheet.{hpp,cpp}`, `src/app/tree_tab_model.{hpp,cpp}`, `cmake/GpusolverGui.cmake`, `tests/app/test_app_commands.cpp`, `tests/app/test_app_tree_setup.cpp`.
  - Modified GUI files: `apps/isolver/ui/components/range_grid.slint`, `apps/isolver/ui/tree/tree_state.slint`, `apps/isolver/ui/tree/tree_overlays.slint`, `apps/isolver/tree_tab.{hpp,cpp}`, `apps/isolver/gate_tree.cpp`.
  - Docs: `docs/design/ui_u6.md`, `docs/design/gui.md`.
- Minimal additive edit outside direct range-editor files: `src/app/paths.{hpp,cpp}` (+1 enum value `LibraryFolder::kPreflopOrders` and its `"PreflopOrders"` subdirectory mapping).
- Linux arm64 Docker runs were skipped in the sandbox and should be executed by the reviewer.

## 8. Fix Round

All review findings from `review.md` were verified against the code and resolved:

| Finding | Action |
|---|---|
| **M1** (macOS `⌘`-click pin missing `e.modifiers.meta`) | Updated `apps/isolver/ui/components/range_grid.slint` to check `e.modifiers.control \|\| e.modifiers.meta`; wired `range-cell-pinned` on `ComponentTestbed` (`apps/isolver/ui/gallery.slint`) and added Ctrl-click, Meta/Cmd-click, and right-click pin-without-paint checks in `apps/isolver/component_gallery.cpp` (`isolver_components_input`). |
| **M2** (Slider release double undo; stale `slider_applied_` / `top_*` after `Undo`) | Always pass `coalesce = true` in `TreeTabController::on_sheet_top_changed` before calling `end_slider()` on release (`apps/isolver/tree_tab.cpp`). Added `RangeSheet::SliderState` (`from`, `to`, `applied`, `from_to`) snapshotted and restored across all undo/redo operations in `src/app/range_sheet.{hpp,cpp}` so undoing `Top-X %` clears `slider_applied_` and prevents subsequent hand-order switches or `From–To` toggles from overwriting the restored range. Added regression tests in `tests/app/test_app_range_u6.cpp`. |
| **M3** (`apply_preset` Add mode erases when brush is `0` and lowers higher existing weights) | Unified `target = brush_ > 0.0f ? brush_ : 1.0f` across Replace and Add modes and changed Add mode to `std::max(w[c], target)` in `src/app/range_sheet.cpp`. Added regression tests in `tests/app/test_app_range_u6.cpp`. |
| **m1** (`Preflop hand orders` `LegendBar` gradient inverted) | Reversed the 5-stop `DataColors.range-ramp` array passed to `LegendBar` in `apps/isolver/ui/tree/tree_overlays.slint` so bright yellow aligns with `"best"` and muted grey aligns with `"worst"`. |
| **m2** (Pasted/saved preflop orders unselected; `sheet-order-title` unused) | Rendered `TreeState.sheet-order-title` in the `Preflop hand orders` header (`tree_overlays.slint`), added a transient selected row in `fill_hand_order_list()` for `"custom"` pasted orders, and added `RangeSheet::set_hand_order_identity` called on save in `tree_tab.cpp` so newly saved orders immediately highlight in the list and header. Verified in `gate_tree.cpp` and `test_app_range_u6.cpp`. |
| **m3** (Doc inaccuracies in `ui_u6.md` and `gui.md`) | Synced the 12 preset names, `Selection ▾` item labels, `combine_ranges` lock behavior, and `Top [X] %` / `From–To` control descriptions across `docs/design/ui_u6.md` and `docs/design/gui.md`. Updated `gate_tree.cpp` to keep a suit filter active during `u6_range_editor_tiles_{light,dark}.png` capture so the screenshots match the caption. |
| **m4** (Whitespace-only `From clipboard` clears range; lone `[1]` bracket scale ambiguity) | Rejected blank/whitespace-only clipboard text in `sheet.paste` and `sheet.order.paste` (`apps/isolver/tree_tab.cpp`, verified in `gate_tree.cpp`). Updated `import_range_text` (`src/app/range_import.{hpp,cpp}`) so an integer `[1]` tag without fractional decimal tags in `(0, 1)` uses percentage scale (`1%`), while `[1.0]` and `[0.5]..,[1]..` remain fraction scale; added unit tests in `tests/app/test_app_range_u6.cpp`. |
| **m5** (Dark-theme off-state `♠` `SuitToggle` low contrast; lock+pin border clipping weight text) | Switched off-state `SuitToggle` glyph color to `Ink.muted` in `tree_overlays.slint` (crisp on `Surface.control` in both themes) and inset `RangeGrid` bottom-right weight text by `Space.xs` on both axes in `range_grid.slint`. |
| **n1** (Dead `format_weight_token`, unused Slint properties, silent identical-range `Swap`) | Removed `format_weight_token` (`src/app/range_import.cpp`) and the four unused `top-*` private properties (`tree_overlays.slint`); emitted a status line when `swap_with_other()` is a no-op (`tree_tab.cpp`). |
| **n2** (Unit/gate coverage gaps) | Added unit tests for `close_sheet(true)` rejecting an empty swapped partner range and for `RangeSheet::paste_hand_order` (`test_app_range_u6.cpp`), plus pointer clicks on `Preflop orders ▾` and `Range Arithmetic ▾` pull-down menus in `gate_tree.cpp`. |

### Final Verification (Fix Round)
- `python3 -I tools/isolver/lint_tokens.py --strict`: **PASS** (`52 .slint files; color=0, font=0, layout_px=117, color_scheme=0; escape hatches=0`).
- `ctest -R "gpusolver_app|isolver"`: **17/17 PASS** (4.98 s; includes `gpusolver_app_tests`, `isolver_components_input` with Ctrl/Meta/right-click pin checks, `isolver_components_gallery`, `isolver_token_lint`, `isolver_shell_tests`, `isolver_token_tests`, and all CLI tests).
- Full `ctest`: **69/70 PASS** (7 skipped; `gpusolver_tests` 417/442 pass — the 25 failures are sandbox `No Metal device available` on Metal GPU subtests).
- `iSolver.app --engine hu_postflop_stub --smoke --auto-quit 60`: **SMOKE PASS**.
- `iSolver.app --engine hu_postflop_stub --gate`: **189 PASS, 0 failures** (updated `u6_range_editor_tiles_{light,dark}.png` and `u6_range_editor_fromto_{light,dark}.png` visually verified in both themes).
- `iSolver.app --engine hu_postflop_stub --e2e`: **0 failures**.
- `iSolver.app --e2e` (real `hu_postflop` hybrid GPU engine): **0 failures** (439 iterations, root EV sum 55.0000).

## 7. Review and fix round (Claude, on `ui/int-v02`)

- Locked combos now keep their weight under typing, From clipboard, Load Range and Swap. Clear, Invert, presets, arithmetic, Top-X % and painting already kept them. On Swap, this seat's locked combos stay and the other seat gets this seat's whole range. Unit test: `app_u6_locks_survive_typing_paste_and_swap`.
- The padlock in the grid moves to the bottom-left corner of the cell, clear of the hand label and the weight number.
