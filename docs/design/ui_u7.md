# U7: the graph and the Range Explorer (results)

Package U7 of gui.md §6.3, branch `ui/u7-range-explorer`, built from the revised brief (after the video
review of the reference product's 3.3 and 3.8 releases; the newest behaviour wins where they differ) and
the user's decisions of 2026-12-07:

- Q1: size grouping (All / Bucket / Simple) and the Grid Image export move to U15.
- Q2: the backdoor flush rows are split in the app core (2 cards / 1 card); no engine change.
- Q3 (final): the explorer's rows are not recounted per group (not faceted); see §3.1.

The Browser's middle column now has the graph, the right column's first (and default) tab is the Range
Explorer, and the suit rows filter the hands. gui.md §2.5 and §2.9 describe the result. Screenshots and logs
are in the session scratchpad only.

## 0. Equity cost (step 1, measured once)

Per-combo equity (`gs::api::kEquity`) is the only field the panels add that costs anything. One
`navigate()` per configuration on this Mac (M4 Pro, 12 threads), the e2e spot (S3_QsJh2h ranges), solved:

| Engine | Node | Without kEquity | With kEquity |
|---|---|---|---|
| hu_postflop (cpu and hybrid) | flop root | 0.2 ms | 97.6 ms / 97.9 ms |
| hu_postflop | turn (X/X/D8d) | 0.1 ms | 0.3 ms |
| hu_postflop | river (…/D3c) | 0.15 ms | 0.14 ms |
| stub | flop root / turn / river | 5.1 / 1.7 / 2.7 ms | 0.8 / 1.7 / 2.4 ms |

So equity is asked for only while something shows it (`BrowserModel::set_extra_fields`, from
`BrowserViews::update_extra_fields`): the graph with its Equity box on, the explorer tab with its equity
buckets, a hand filter that tests `eq`, or the Equity / EQR views. `kCategories` (7–40 µs per node,
v02_e6.md §2) is asked for in every mode. A field that the snapshot lacks re-queries the node once.

The panels' own models run on the UI thread once per node change, filter edit or hover. The gate times them
once per run (`u7-cost` info line; this Mac, the stub's root, inside the running app): `range_explorer` about
0.2 ms, and `range_graph` with four curves (Equity + EV) 4–5 ms per call. On the unit fixture outside the app,
the figures are 0.02 ms and 0.6 ms. The path strings are written without `snprintf`. Above 100 the graph's y
axis takes coarser steps (25, 50, 100, 250, …), so it never has more than 13 ticks.

## 1. What changed, per scope item

### 1.1 App core (toolkit-free, unit-tested)

- **`src/app/filter_set.{hpp,cpp}`, the hand filter.**
  - `FilterSet` holds the explorer's row picks (`RowPick{row, negated}`), a typed expression, and one suit
    mask per hole card. It is part of `ViewState` (`&picks=`, `&expr=`, `&suits=`), so it is saved with the
    window and persists across navigation.
  - Row ids: `made:<key>`, `draw:<key>`, `eq:<lo>-<hi>` (`eq:75-`, `eq:-25`), `ev:…`, `custom:<name>`.
  - Canonical expression, regenerated on each click: picks within a group OR, negated picks AND, groups
    AND, in the order made, draw, eq, ev, custom: `(two_pair || top_pair || underpair) && (flush_draw)`,
    `(!third_pair && !low_pair)`, `(eq >= 75 || (eq >= 50 && eq < 75))`.
  - Grammar: `||` / `|`, `&&` / `&`, `!`, parentheses (precedence `!` > `&&` > `||`).
    - Names: made keys, draw-row keys, `backdoor_draw` (the engine's class), `flag:<flag>`, `made:<key>`,
      `draw:<key>`, quoted custom group names.
    - Comparisons: `eq > 75`, `ev <= 25` (EV in % of the pot).
    - Hand text: a single rank (`A` = any hand holding an ace), then anything `gs::api::parse_range` reads
      (`AKs`, `QQ+`, `AhKh`, `A5s-A2s`).
    - Errors name a position; custom groups expand at parse time, with cycles rejected.
  - Draw rows: the engine's exclusive draw class, with the backdoor class split in the app core
    (`draw_row_of`). A backdoor flush draw with two suited hole cards is `bdfd_2card`, otherwise
    `bdfd_1card`; a backdoor without the flush flag is `backdoor_straight`.
  - Suit rows: row *k* is the k-th card by rank (high first). A pair passes when some assignment fits.
    Clicking a suit keeps only it, clicking the selected suit returns to any, and ⌘-click adds or removes.
    Suits are never part of the expression.
  - `HandFilter` compiles a `FilterSet` with the custom groups into masks per seat (`mask(node, seat)`) and
    names the fields it needs (`kEquity`, `kCategories`).
  - Custom groups: `parse_custom_groups` reads "Name; expression" per line (a line without `;` is its own
    name) and reports per-line errors.
- **Masked aggregation** (`hand_math`):
  - `class_grid` takes a mask and counts the in-range combos it leaves out (`filtered_combos`).
  - `range_summary` takes per-combo weights.
  - New: `action_weights` (the sum of the selected actions' strategy) and `matchup_weights`.
  - `class_detail` marks the left-out combos `filtered`.
- **Grid, tiles, combo table.**
  - `GridOptions::filter` masks the grid. A class whose in-range combos all fail draws as not in range
    (`GridCell::filtered`); the action boxes are the masked range's (`action_chips`).
  - In the tiles, a failing combo reads "filtered" and draws as not in range.
  - In the Combos table, a failing combo's status is "filtered".
- **`src/app/range_explorer.{hpp,cpp}`, the explorer.**
  - Groups (each left out when empty or without its data):
    - Made hands, strongest first (`category_defs`)
    - Draws (ten rows)
    - Equity buckets 75+ / 50-75 / 25-50 / 25-
    - EV buckets 100+ / 75-100 / 50-75 / 25-50 / 25- (% of the pot)
    - Custom groups (always listed)
  - Bucket edges come from the settings.
  - Each row has a cell per seat in node order: weighted combos, share, the text "6.0c" or "15.4%", the bar
    length, and the acting seat's action segments (palette colours in band order).
  - Visibility comes from the unfiltered range: a row stays at 0.0c under a filter.
  - Bars scale to the seat's largest row as counted. Full bars fill every non-empty bar.
  - An action selection (`action_weights`) weights the actor's rows and blanks the other seats.
  - The footer gives each seat's filtered combos and share, or "-" without a filter.
  - `explorer_row_mask` returns a row's combos (the hover preview).
- **`src/app/range_graph.{hpp,cpp}`, the graph.**
  - Per shown seat and metric, a sorted-value curve:
    - x: the combo's midpoint in the seat's range by matchup weight, 0–100
    - y: equity in %, or EV in % of the pot
  - Paths are in a viewbox with the plot's aspect ratio. The line is thinned to points ⅓ unit apart; marker
    circles that would cover the previous one are skipped, but the count keeps them.
  - Markers:
    - with no selection, every combo;
    - with a hand filter, the passing combos on every curve, and the curves thin;
    - with an action selection, radius ∝ the frequency, on the actor's curve only;
    - for a hovered row, its combos (∧ the filter) in the highlight colour.
  - Y axis 0–100 with ticks every 10; it grows in steps of 25 above 100. X ticks every 10, or every 25 when
    the plot is narrower than 320 px.
  - Legend: the in-position seat first, EQ before EV per seat; `seat_equity` / `seat_ev` in the current
    units. Its tooltip has the combos, EQR and the values stamp.
  - Notes: "No equity at this node", "No values yet: Refresh (⇧⌘R)".
  - `value_readout` (G5): "OOP Equity: 50.14", "OOP EV: …", or "172.4 combos · 14.66 %".
- **`src/app/node_export.{hpp,cpp}`, Node as CSV.**
  - One row per (seat, combo) in range, with these columns: seat, combo, class, reach, matchups, the actor's
    frequency and EV per action, EV, equity, EQR, made key, draw key, filter (1 / 0).
  - Four `#` header lines name the node, the strategy and values iterations, the EV units and the pot, and
    the filter.
- **Settings schema 5.**
  - `data.explorer`: equity / EV buckets shown, their edges, custom groups, full bars, c / %.
  - `data.graph`: hidden seats, Equity, EV.
  - The v4 → v5 migration only adds defaults. Malformed edges keep the defaults.
- **BrowserModel**:
  - `fields_for(mode, extra)` asks for `kCategories` always, plus the panels' and the filter's fields.
  - `set_extra_fields`, `set_custom_groups` (from Settings) and `hand_filter()`.
- **views**:
  - The cell menu's "Show AJs in Range Explorer" is live. It filters to the class or classes (typed
    `AJs || KK`) and shows the tab.
  - The dock tab tip describes the explorer.
  - `class_range_text` takes a mask.

### 1.2 UI (Slint draws, C++ wires)

- **Graph** (`ui/components/range_graph.slint`, `DistributionGraph`) in the middle column's graph slot:
  - the legend row (coloured per series) with the G5 readout on its right;
  - y labels, the plot with grid lines and the paths, and x labels;
  - the show boxes on the right: one per seat of the node, then Equity and EV, persisted in Settings.
  - The plot reports its size (`graph-resized`), and the model recomputes for the new aspect ratio.
- **Range Explorer** (`ui/browser/range_explorer.slint`) is the right column's first tab and its default
  (`BrowserViews::dock_tab_`).
  - Header: Clear, Full bars, %.
  - Seat heads, then one scrolling list with the group titles inline.
  - Rows:
    - With two seats, two-sided: seat 0's bar grows leftward, then its amount, the row's name, seat 1's
      amount, and seat 1's bar.
    - With any other seat count, a list: the name, then one line per seat.
    - A click toggles the row (green outline); a right click toggles it excluded (red outline). Hover
      previews the row.
  - Footer: "OOP: 3.0c (0.8%)   Filtered   IP: 9.0c (1.9%)".
  - The expression field:
    - it applies as it parses, and Return also applies;
    - an error keeps the last good filter, turns the border red, and shows a tooltip and a line naming the
      column;
    - a click elsewhere replaces its text unless it has focus.
  - Buttons:
    - Copy: the filtered range of the grid's seat as range text.
    - Customize…: an in-window sheet with "Name; expression" lines. Errors are listed and block OK, and
      Esc cancels.
    - ?: the syntax help.
- **Suit rows** are live, with one row per hole card from the model. An active row fades the suits it
  leaves out; ⌘-click adds a suit.
- **Action boxes**:
  - A right click copies the range taking that action, within the filter ("Copy Range Taking Bet 18").
  - A selected box (L2's action filter) now also weights the range. The explorer rows weight, the boxes show
    the weighted range's strategy, and the graph sizes the actor's markers.
  - While a row is hovered, the boxes show that row's strategy.
- **Menus**:
  - Analysis ▸ Range Explorer (⇧⌘X) is live: it shows the Browser, the right column and the tab.
  - File ▸ Export ▸ Node as CSV… (⇧⌘E) is live, through the file dialog.
  - New: Edit ▸ Clear Hand Filter.
  - Esc: the pin and focus cell, then the selection, then the action filter, then the hand filter.
- **Settings ▸ Data presentation** adds "Range Explorer: equity buckets" and "EV buckets" with their edges
  (comma lists). An invalid list turns the line red and is not applied.
- **Tokens**: `ChartColors` (series, highlight, track, bar, axis, pick-in, pick-out) in both themes;
  ux_tokens.md §2.1–2.2. New files have no layout px literals, and the lint baseline is unchanged at 117.

## 2. Deviations from the brief

- **Q3 counts.** Under a filter, every group counts the hands that pass the whole filter, including the
  clicked row's own group. The decision's wording ("other groups keep full-range counts") conflicts with
  the cited frame `d_222`: after clicking `top_pair`, `no_draw` reads 34.0c, not the full range's 191.3c.
  The sourced behaviour was built. If the wording was meant, the change is small (count the other groups
  over the unfiltered range); see open issues.
- **G8 stale EV curves are not dashed.** Slint's `Path` has no dash pattern. The values stamp, "(stale)" and
  "(estimated)" are in the legend's tooltip instead of appended to the line. Backlog.
- **G10 graph context menu** (line width, Copy Values, Hide): not built (tuning backlog T6). View ▸ Panels ▸
  Graph hides the graph.
- **G5 readout** sits at the right end of the graph's legend row, not beside the suit rows. The middle
  column has no free line there at 1280 × 840.
- **Series tones.** EQ uses each hue's strong tone and EV the light one; the reference product does the
  reverse. The light tones are below 3:1 on the light plot, and EQ is the default curve.
- **Highlight colour.** The reference product's cream would vanish on our light plot. The highlight is the
  ink colour (black on light, white on dark).
- **Row hover** shows a surface tint, not a thin outline.
- **Suit chips.** While a row is "any", all four suits show as on; a restricted row fades the suits it
  leaves out. The reference product highlights only the chosen suit.
- **Combos tab.** Filtered combos are not dimmed; their status reads "filtered", and Copy keeps it.
- **"Show in Range Explorer"** filters to the class with a typed expression (`AJs`, or `AJs || KK` for a
  selection), not a separate range clause.
- **Exports.** Node as CSV writes to the file dialog's path (the Solutions folder by default). "Copy range
  per action" is the action box's right-click menu. Grid Image moved to U15 (Q1).

## 3. Tests

### 3.1 Unit tests (`gpusolver_app_tests`, 175 tests)

- New `tests/app/test_app_filter_set.cpp`:
  - parse forms and errors with positions, and custom-group cycles;
  - canonical expressions from picks (OR / AND / negation, polarity swap, typed vs clicks);
  - masks against brute-force predicates for both seats on the fixture with categories, equity and EV;
  - the backdoor split partitions the engine's class, and clicked buckets equal the typed comparisons;
  - suit rows (high-card rule, pairs, any, ⌘-add, all four = any);
  - the ViewState codec (picks with `,` and `&` in names, typed text);
  - the custom-groups text.
- New `tests/app/test_app_range_explorer.cpp`:
  - Explorer:
    - each group sums to the seat's combos and to 100 %;
    - segments cover the actor's bars;
    - no made / draw groups without categories;
    - filtered counts: visibility is kept, other made rows read 0, the draws sum to the filtered total, and
      bars scale to the largest counted row;
    - full bars and %;
    - action weights (sum = Σ reach × w, other seats blank);
    - custom groups and row masks.
  - Graph:
    - monotone curves, weights summing to 1, and the area under the EQ curve = `seat_equity` (±0.2 %);
    - in-position seat first, ticks every 10 or 25, hidden seats;
    - filter markers = passing combos, action markers on the actor only, hover marks;
    - the no-equity note and the readouts.
  - Node CSV: the row count and header.
  - `fields_for` and `HandFilter::fields`.
- Edited: `test_app_settings.cpp` (v5 round trip, v4 defaults, malformed edges), `test_app_views.cpp`
  (the cell menu item is live), and `tests/app/fixtures.cpp` (now reads `made_category` / `draw_flags`).

### 3.2 Gate (`--gate`, stub engine) and e2e

- New steps in `apps/isolver/gate_u7.cpp`, after the follow-up steps:
  - `u7-layout`: ⇧⌘X shows the tab; the explorer, graph and field are on screen; made hands first; one
    column per seat; a curve per seat with the in-position seat first; categories and equity asked for;
    footer "-"; the cost info line.
  - `u7-row-filter`: a real click on a made row and a real right click on a draw row give
    `(set) && (!combo_draw)` in the model and the field, green / red outlines, other made rows at 0, footer
    "Filtered", filtered grid classes, and thin curves with the filter's markers.
  - `u7-row-hover` and `u7-row-hover-selected`: the pointer on a row marks its combos on the graph.
  - `u7-action-select`: a real click on box 0 weights the actor's rows, blanks the other side, and puts
    markers on the actor's curve only.
  - `u7-suits`: a real click on ♠ in row 0 keeps spades only; the suit stays out of the expression, the
    chips show it, classes drop out, and a second click returns to any.
  - `u7-expression`: `eq > 75` applies; `top_pair &&` shows "Column 12: expected a term" and keeps the last
    filter; typed expressions outline no rows.
  - `u7-navigate`: the filter is kept at the child; Esc clears it.
  - `u7-menu-explorer`: from the Combos tab, Analysis ▸ Range Explorer returns to the explorer.
  - `u7-customize`: the sheet opens, an error blocks OK, and "TRASH" is saved in Settings and listed.
  - `u7-exports`: Node as CSV through a scripted dialog (855 rows, the filter in the header), and Copy puts
    the range text on the clipboard.
  - `u7-screens`: light and dark.
- Changed: `u3-running-view-busy` first turns off the graph's Equity box and the explorer's equity buckets
  (restored afterwards). Otherwise equity is already in the snapshot and the Equity view needs no query to
  hold.
- e2e: new `e2e-u7-panels` at the solved root checks the explorer (made hands sum to OOP's combos) and the
  two equity curves, with the stub and with the real engine.

### 3.3 Results

| Check | macOS (arm64, this Mac) | Linux arm64 (Docker, Ubuntu 24.04, Xvfb) |
|---|---|---|
| Build, no new warnings | yes | yes (Slint's own Cargo manifest warning only, as before) |
| `ctest -R "gpusolver_app\|isolver"` | 17 / 17 | 17 / 17 |
| full ctest | 29 / 29 (schema validate skipped, as before) | not run |
| token lint `--strict` | OK, layout_px 117 (unchanged) | OK |
| smoke | not run (`--gate` covers it) | PASS |
| gate, stub engine | 0 failures | 0 failures (127 s) |
| e2e, stub engine | 0 failures | 0 failures |
| e2e, real engine | 0 failures | 0 failures |

`u7-cost` on Linux: `range_explorer` 46 µs and `range_graph` 245 µs. The macOS in-app figure (4–5 ms) is
higher than both the unit fixture there and Linux. It was not investigated further (backlog U7-b5).

## 4. Where preflop and PLO plug in

- **Seats.** Every list (explorer cells, graph curves and show boxes, legend, footer) comes from
  `NodeView::seats`. With a seat count other than two, the explorer draws its list form, and the series
  colours repeat modulo six.
- **No board (preflop).** Without categories, the made and draw groups are left out and the list starts with
  the buckets. Filter names that need categories simply match nothing.
- **PLO.** `suit_filter_rows(hand_cards)` gives four suit rows. `FilterSet::suits` and `toggled_suit` take
  any number of rows, but `suits_pass` applies hold'em's two-card rule over the 1,326 combo index. PLO needs
  a hand-indexed variant that tries the assignments of four cards, plus its own hand-text parser behind the
  same `FilterTerm::kCombos`. Copy uses the hold'em range text (`format_range`).
- **Engines.** The panels ask only for public fields (`kCategories`, `kEquity`, `kValues`). An engine
  without categories gets the bucket groups only.

## 5. Backlog (not built; each would grow U7 past its size)

| # | Item | Size |
|---|---|---|
| T1 | Grid highlight overlay on explorer-row hover | 0.04 |
| T2 | "Hovered share" segment in every explorer bar | 0.03 |
| T3 | Suit filter: suit-specific grid labels and reduced tiles | 0.04 |
| T4 | Square size ∝ filter / action weight (U15 weight modes) | 0.03 (U15) |
| T5 | Explorer amount format setting | 0.01 |
| T6 | Graph context menu (line width, Copy Values, Hide) | 0.02 |
| T7 | Custom grid geometry file | 0.15 |
| T8 | Blockers data view per seat | 0.2+ |
| T9 | Bet colours graded by size in % of pot | 0.06 |
| T10 | Faceted counts as an option | 0.03 |
| U7-b1 | Dashed stale EV curves (needs a dash-capable path or segmenting) | 0.02 |
| U7-b2 | PLO: hand text in filter expressions and the four-card suit rule (`FilterTerm::kCombos`, `suits_pass`) | 0.05 |
| U7-b5 | Profile `range_graph` inside the macOS app (4–5 ms per call vs 0.25 ms on Linux) | 0.01 |
| U7-b4 | Explorer keyboard navigation (rows are pointer-only; the accessible default action toggles) | 0.02 |
| notes §3(b) | (backlog as before; not built) | – |

## 6. Open issues

- Q3 wording vs evidence (§2): confirm the built behaviour.
- The explorer's Copy uses the grid's seat. At a node where the grid shows the actor, that is the actor's
  filtered range.
