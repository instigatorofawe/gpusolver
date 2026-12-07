# Presentation spec: palette, buckets, numbers, cell anatomy, band order (contract C6)

Status: **frozen in W0** (gui.md §2.13, §6.1 C6), after settling the Pio verification checklist (gui.md §2.14,
results and sources in §7 below). Consumers: PokerUI (U2), SpotSetupFeature (U3), BrowserFeature (U4a, U4b),
the study app later. Verified by `ImageRenderer` snapshot tests (U2). Every choice here has a setting, so a
wrong guess costs a default change, not a redesign.

**Superseded in part by [ux_tokens.md](ux_tokens.md) (UX-2a, approved and merged 2026-12-07; gui.md
decision 12 / D41):** action colours (§1: the Warm preset), heat ramps (§3: Red–green for values, yellow for
Range), not-in-range colours, cell label weight and per-action label ink (§5), light / dark themes and the
type scale come from ux_tokens.md §1 decisions and §2 token tables, which win where they disagree with this
file. The Classic and Colour-blind presets below stay selectable, and Classic, the standard heat ramps and the
two-colour deck stay the defaults until the layout packages L1–L4 migrate the screens and flip them
([ui_layout_plan.md](ui_layout_plan.md) §5). Buckets, number formats, cell anatomy and band order (§2, §4–§6)
are unchanged.

## 1. Action colour

Colour is a function of **(action kind, size as a fraction of the pot)**, never of the position in the
action list, so a 75% bet has the same colour at every node, in every solution and in both suite apps.
Semantics follow Pio (green check/call, red family for bets and raises with larger = darker, blue fold;
§7 items 1, 4); the hues below were ours in S0–S2. The Warm preset (Pio's colours, ux_tokens.md §2.5) is
the third preset since UX-2a and becomes the default in the layout packages.

| Key | Classic (default) | Colour-blind (Okabe–Ito based) |
|---|---|---|
| `fold` | `#3B78C9` | `#0072B2` |
| `check` | `#3DA35D` | `#009E73` |
| `call` | `#2C8048` | `#00745A` |
| `bet.le25` (≤ 25% pot) | `#F09A7A` | `#F5C27A` |
| `bet.le50` (25–50%] | `#E5674A` | `#E69F00` |
| `bet.le80` (50–80%] | `#D13A33` | `#D55E00` |
| `bet.le125` (80–125%] | `#A8212B` | `#9E4A00` |
| `bet.over` (> 125%) | `#7A1420` | `#6B3300` |
| `allin` | `#4A0A12` | `#3A2200` |

- `pot_fraction` (C1 `Action.pot_fraction`): a bet is size / pot before the bet; a raise is raise-to / pot
  after calling. Raises use the bet ramp. Shade edges are inclusive on the upper bound.
- **Pio's default shading is relative** (darker = larger among the sizes at this node; §7 item 4). Ours is
  absolute by design (gui.md §2.13, deviation register). Setting *Appearance ▸ Size shading*: `absolute`
  (default) | `relative (Pio)`; relative assigns the ramp's shades to the node's bets in size order, spread
  over the ramp.
- Overrides (Pio 3.8 has per-size colours): any key above or an exact size (`bet:75%`) can be overridden in
  Settings; overrides are stored as `{key → hex}` in the app's settings (preference
  `appearance.paletteOverrides`, a JSON object; editor in U4b / U8, gui.md U1-8), never in solution files.
- Contrast (corrected by U2, gui.md Appendix B U2-1): every swatch is ≥ 3:1 against at least one of the light
  (`#FFFFFF`) and dark (`#1E1E1E`) cell backgrounds, and its label colour (black or white, whichever is
  more legible) reaches 4.5:1 on it; checked by a unit test over both presets. (The first text asked for
  3:1 against both backgrounds, which no light-to-dark ramp can meet.)

## 2. Size buckets (grouping, reports, filters)

Separate from shades: `small` < 40%, `medium` 40–80%, `large` 80–125%, `overbet` > 125%, `all_in`; `none` for
fold / check / call. C1 `SizeBucket`, SuiteCore `SizeBucket`. Edges editable (*Data presentation*).

## 3. Value heat maps

| View | Scale | Palette | Centre |
|---|---|---|---|
| Range (weight / reach) | sequential | dark blue → teal → yellow | – |
| EV | diverging | purple ← grey → green | the seat's range EV at the node (U2-6) |
| Equity | diverging | purple ← grey → green | 50% |
| EQR (v0.2) | diverging | purple ← grey → green | 1.0 |
| Compare EV (v0.2) | diverging | purple ← grey → green | 0 |

Scale per node by default (min/max of present combos, symmetric around the centre for diverging); fixed
scales by option. EV centre (corrected by U2, gui.md Appendix B U2-6): C5 EVs are pot shares ≥ 0 (fold = 0),
so a centre of 0 left every class in the upper third of the scale; centred at the range EV, the map shows
which classes do better or worse than the range as a whole. Pio's classic EV scale is red → yellow → green from 0 to the pot (§7 item 4); offered as
preset *Pio heat* (setting), not the default (red collides with the bet family). As built (S2, U4b): *Pio
heat* (since UX-2a `HeatScale::Palette::kRedGreen`, "Red–green", 9 stops sampled from public screenshots; settings value
`"red-green"`, `"pio"` read as an alias; it becomes the default in the layout packages, ux_tokens.md decision
5) is sequential over 0..pot for EV, 0..100% for Equity and 0..2 for EQR (centre 1); Range always uses the
sequential range scale; the cells and the legend share one scale (`value_heat_scale`).

## 4. Numbers

| Quantity | Unit | Format |
|---|---|---|
| EV, action EV | chips | 2 decimals (`41.25`); `% pot` mode 1 decimal (`37.5%`); `bb` mode 2 decimals |
| Amounts (pot, stacks, sizes) | chips | integer when integral, else 1 decimal (`27.5`) |
| Frequencies, equity, EQR | % | 1 decimal (`44.7%`); EQR as % (`112%`) |
| Combos | combos | 1 decimal (`93.1`) |
| Exploitability | % pot + chips | 3 significant digits (`0.284%`, `0.16`) |
| Iteration | count | grouped (`1,240`) |
| Memory | bytes | binary units (`1.7 GiB`) |
| Time | s | `0.12 s`, `1 m 05 s`, ETA `~2 m` |

One shared `NumberFormat` in SuiteCore (locale-aware grouping and decimal mark). Data stays in fractions;
only views format. Values with `values_estimated` get a `≈` prefix; stale values show "values @ it N".

## 5. Strategy cell anatomy

```
 +---------------------------+   label top-left (class, e.g. "AKs"); optional corner value (Strategy+EV:
 |AKs                   41.3 |   class EV; EV/Equity views: the value)
 |RRRR|DDDDDDDD|GGGGGGGGGGGG |   bands: vertical stripes, full cell height, width ∝ frequency,
 |RRRR|DDDDDDDD|GGGGGGGGGGGG |   left → right in BAND ORDER (§6)
 |B121 0.39 B72 0.07 X 0.54  |   optional per-action numbers (cells ≥ 64 pt wide; Pio shows them)
 +---------------------------+
```

- **Default fill = Pio's**: the bands fill the whole cell whatever the weight in range (§7 item 2). Weight
  modes (setting *Appearance ▸ Cell weight*): `none` (default), `square size ∝ weight` (the cell shrinks
  around its centre, Pio option), `band width ∝ weight` (the bands occupy a weight fraction of the width,
  the rest empty, Pio option), `fill height ∝ weight` (ours, bottom-aligned). Opacity is not offered.
  v0.1 ships `none` and `fill height`; the two other Pio modes are v0.2 (U15). The weight modes apply to the
  strategy views only: in the value views (EV, Equity, EQR, Range heat maps) an in-range cell is coloured
  whole (S2, U4b; a heat colour at weight height was unreadable for small weights).
- Weight = Σ reach of the class's present combos / Σ initial weight of its live (not board-blocked)
  combos, from `SuiteCore.HandMath` over the 1326 arrays.
- **States**: not in range (zero reach) = dark grey fill `#4A4A4A` (Pio's look; light theme `#9A9A9A`), label
  kept; fully board-blocked = diagonal hatch; hover = 2 pt white outline; pinned = 2 pt accent outline;
  filtered out = 25% opacity; locked (v0.2, U11 with E10) = padlock + dashed border. *UX-2a:* not in range is
  `GridColors.nir` / `nir-pair` (`#666666` / `#888888` light, `#4A4A4A` / `#5E5E5E` dark; ux_tokens.md §2.2).
- Text: label 11 pt semibold at 100% zoom, numbers 9 pt monospaced digits; label colour picks black/white
  for ≥ 4.5:1 against the band under it. *UX-2a (ux_tokens.md decision 10, §2.3):* labels are regular weight
  (400) with computed grid sizes, and the ink is per action colour (black unless white has the higher WCAG
  contrast), applied as the layout packages migrate the grids.

## 6. Band order

**Pio order (default)**: most aggressive first: all-in, then bets / raises by size descending, then check or
call, then fold last (§7 item 1: `BET 121 | BET 72 | CHECK`, `RAISE 25 | FOLD`; the tree view lists
`RAISE … CALL FOLD`). The engine's action list is passive-first (`X`, `B18`; `F`, `C`, `R…`), so the view
maps through a permutation; data arrays keep engine order. Setting *Appearance ▸ Band order*: `aggressive
first (Pio)` | `passive first (engine order)`. The same order is used by the action summary chips, the
combo detail columns, the line view boxes and the legend.

## 7. Pio verification checklist: results and sources

Settled in W0 from screenshots and videos available on the web (decision 1). The screenshots show the
classic PioViewer layout (1.x/2.x); Pio 3.3 introduced a "new, rich, customizable browser layout" [Pio S8]
that may differ in details, which is why each choice keeps a setting.

Sources (images were downloaded and inspected; behaviour described in our own words):
- **[Shot-A]** PioViewer browser screenshot (flop QsJh2h, OOP decision `r:0`), VIP-Grinders review:
  https://www.vip-grinders.com/wp-content/uploads/2026/05/PioSolver.webp
  (page https://www.vip-grinders.com/poker-tools/piosolver-review/).
- **[Vid-QS]** Pio "Quick Start Guide" video (listed at https://piosolver.com/docs/videos), browser frame
  in its thumbnail: https://www.youtube.com/watch?v=QnzFpjSr3Lk (https://img.youtube.com/vi/QnzFpjSr3Lk/maxresdefault.jpg).
- **[Vid-19]** Pio "Feature Overview for 1.9", browser frame: https://www.youtube.com/watch?v=zLGpcZavxeQ
  (https://img.youtube.com/vi/zLGpcZavxeQ/maxresdefault.jpg).
- **[TB-img]** Tree building manual screenshots (Betting_basic_betsizes, Betting_allin_threshold,
  Betting_dont3bet): https://piosolver.com/docs/viewer/postflop_tree_building
- [Pio S1] https://piosolver.com/docs/ · [Pio S3] https://piosolver.com/docs/viewer/node_locking ·
  [Pio S5] https://piosolver.com/docs/upi/commands/ · [Pio S7] https://piosolver.com/docs/feature_overview ·
  [Pio S12] https://piosolver.com/blog/2026-10-28-piosolver-3.12

| # | Item | Result | Status | Source |
|---|---|---|---|---|
| 1 | Cell band order and orientation | Vertical stripes over the full cell height, width ∝ frequency, left → right in Pio's action order: bets/raises largest first, then check/call, fold last. Cells also print per-action frequencies under the label | **settled** | [Shot-A], [Vid-QS], [Vid-19], [TB-img] |
| 2 | In-range weight | Default: no weight encoding, full cells; not-in-range classes dark grey. Options: "square size proportional to weight", "bars width proportional to weight", "normalize squares" (all off by default in [Shot-A], [Vid-QS]). Not opacity, not fill height | **settled** | [Shot-A], [Vid-QS], [Vid-19] |
| 3 | View buttons; default after Stop | Classic set: Range OOP / IP, Equity OOP / IP, EV OOP / IP, Strategy + EV, Strategy; plus Clone (full / zoom), Range Explorer, two rows of suit toggles. Default view after Stop: not visible in any source (ours: Strategy) | **settled** (set) / **open** (default) | [Vid-QS], [Vid-19], [Shot-A] |
| 4 | Default colours, size → shade | Check/call green, fold blue, bets/raises salmon → dark red with larger = darker; shading is relative to the sizes at the node (three bets at 11%, 40%, 62% get three shades; a lone raise gets the base shade). EV heat: red (0) → yellow → green (pot). Size-specific colours customizable since 3.8 [Pio S10] | **settled** | [TB-img], [Shot-A] |
| 5 | Tree view boxes; re-branch | Top strip: `ROOT` then one column of action boxes per node, coloured by action, the taken action highlighted (yellow); preview labels carry size and % pot (`BET 111 (61.7%)`). Node info: actor + node id (`OOP Decision: r:0`), board, `Pot: 0 0 185 (185)` (committed OOP, IP, pot), starting stacks; a "Frequency across runouts" box (line %, per action). No frequencies inside the boxes. Re-branch behaviour: not visible | **settled** / **open** (re-branch) | [Shot-A], [Vid-QS], [Vid-19], [TB-img] |
| 6 | Vertical browsing | Ctrl+↑/↓ rank, Ctrl+←/→ suit. Turn + river on the line and broken lines: not documented (ours: gui.md §2.8 rule) | **partly** | [Pio S7] |
| 7 | Hover panel; Alt; refresh | Hover shows the class's combos as suit tiles (A♠T♠, A♥T♥, …), each with its action bands and per-action frequency (Strategy) or EV (Strategy+EV, tiles coloured by EV). Checkbox "refresh on new selection"; refresh on hover or click is a setting. Alt freezing is documented for the node-locking window only (ours keeps ⌥ freeze in the browser) | **settled** / **partly** (Alt) | [Shot-A], [Vid-QS], [Vid-19], [Pio S7], [Pio S3] |
| 8 | Range weight syntax; suit UI | UPI takes 1326 floats; the text syntax for weights is not shown in any public source (ours accepts `AKs:0.5`, Pio's commonly quoted form). Suit selection: two rows of ♣♦♥♠ toggles in the browser panel | **open** (syntax) / **settled** (suit UI) | [Pio S5], [Vid-QS] |
| 9 | Tree-config clipboard format | "Copy to clipboard" exists (3.12: save / copy / open subtree configuration); the text format is not public | **open** (importer stays optional) | [Pio S12] |
| 10 | Tree building tab | Fields: Starting Pot, Effective Stacks, "Change only betting structure when loading configuration", Clear all; boxes Flop / Turn / River **IP** (top row), "Copy from IP to OOP", then Flop / Turn / River **OOP**; each box: Bet sizes, Raise sizes (OOP turn/river also Donk sizes), Add allin, Don't 3-bet (IP boxes); below: Preview Tree, "All-in threshold … % of the initial effective stack", "'Add allin' only if less than … % of pot"; extra-lines editor. Flow: Build tree → "Build tree OK!" → Go → Stop. Build runs the memory check (and the benchmark on first build), consistent with D34 (Build allocates). Greying and browsing during a solve: not visible | **settled** / **open** (greying) | [TB-img], [Pio S1], [Pio S12], [Pio S5] |
| 11 | Full hotkey list | Only Ctrl+arrows (vertical browsing) and Alt (lock window) are documented; 3.12 shows shortcuts in its menus but no list is public | **open** | [Pio S7], [Pio S3], [Pio S12] |
| 12 | Size syntax | Bare number = % of pot (`40` → `BET 72 (40%)` at pot 180); `c` chips (`20c` → `BET 20`); `x` raise multiple (`2x` = min legal raise); `e` geometric (`e` → `BET 111 (61.7%)`); `a` all-in | **settled** | [TB-img], [Pio S2] |
| 13 | Range Explorer categories | UPI `show_category_names` examples: made `nothing`, `king_high`, `ace_high`, …, `top_fullhouse`, `quads`, `straight_flush`; draws `no_draw`, `4out_straight_draw`, `8out_straight_draw`, `flush_draw`, `combo_draw`. The full list is elided in the docs | **partly** (E6 completes) | [Pio S5] |
| 14 | Node locking window | Top menu (Util, Select, View options, Copy/Paste, Settings), node info, 13×13 grid, whole-range strategy bar on top and selected-range bar on the right, right panel lock / unlock / revert, bottom lock-all / unlock-all; selection by grid click, single combos, range selector, expression box, Range Explorer; "Selection criterion" (locked / unlocked); highlight selected / locked / unlocked; "Adjusted Strategy" display; sliders with per-action pin checkboxes; Alt keeps the displayed group; "Save and Close" applies | **settled** | [Pio S3] |

Consequences recorded in gui.md (§2.6 cell anatomy and band order, §2.14 checklist and deviation register):
band order default becomes Pio's (aggressive first); the cell default becomes Pio's full cell with weight
options; Pio's Browser tab is the **first** tab in both classic layouts ([Shot-A], [Vid-19]) while ours opens
new spots on the Tree tab (deviation added); relative shading and the red-yellow-green EV scale are offered
as Pio presets.
