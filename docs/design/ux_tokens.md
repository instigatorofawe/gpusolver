# iSolver design tokens

Status: design approved 2026-12-07; step 2a (token foundation, palette, lint) implemented on `ux/tokens`. Companion image: [ux_tokens_sheet.png](ux_tokens_sheet.png).

**Summary.** PioSolver's default palette has been unchanged from 1.0 to 3.x and is built from Windows/.NET named colours: check **and** call `#8FBC8B` (DarkSeaGreen), fold `#6DA2C0`, and bets/raises on a six-step salmon ramp from `#E9967A` (DarkSalmon) to `#9F4236` (plus extrapolated all-in `#8F3027`). Classes not in range are `#666666`, except pocket pairs `#888888`. The EV legend runs red → orange → yellow → green over `0 → pot` (nine sampled stops), and Range view paints in-range cells solid `#FFFF00`. Light chrome follows the Windows system palette (`#F0F0F0` window, `#FFFFFF` fields, `#E1E1E1` buttons, black text).

iSolver's token system has three layers: primitives (`Prim`), semantic globals (`Surface`, `Ink`, `Border`, `Accent`, `Status`, `GridColors`, `CardColors`, `Type`, `Space`, `Radius`, `Stroke`, `Size`, `Opacity`, plus `DataColors` populated from C++), and styled components (`Caption`, `Body`, `Emphasis`, `PanelHeader`, `Title`, `Display`, `Numeric`, `Panel`, `PkButton`, `PkField`, `PkTab`, `TableRow`, `ActionChip`, `LegendBar`, `TreeChip`). Two themes are supported: **Light** (settings value `light`, the approved sheet's light chrome) as the default, and **Dark** (`dark`, iSolver's existing dark chrome, tokenised).

**Naming (2026-12-07, after the 2a review).** The colours were sampled from public PioSolver screenshots (research notes in §4), but nothing in the tokens, the settings file or the UI carries that product's name: the theme is `light` / `dark` (`ThemeId.light`, `UiTheme::kLight`), the action preset is **Warm** (`PalettePreset::kWarm`, settings `"warm"`), the 9-stop heat ramp is **Red–green** (`HeatScale::Palette::kRedGreen`, settings `"red-green"`; the S2 value `"pio"` is still read as an alias and rewritten), the grey→yellow Range ramp is `kYellowRange`, and the primitives are `Prim.warm-*`, `Prim.heat-red-green-*`, `Prim.heat-yellow-range-*`, `Prim.suit4-*`.

**Theme default during the layout packages (L1, 2026-12-07).** L1 moved the window chrome onto the tokens, so the theme setting now changes what the user sees; the screens not migrated yet draw dark and are only readable on the dark std-widget scheme. A user who has not picked a theme therefore gets **Dark** (`kDefaultUiTheme` in `src/app/settings.hpp`) until L4 has migrated the last screen and makes Light the default. The theme is stored only once picked (`Settings::Appearance::theme` is optional; Settings ▸ Appearance ▸ Theme, Linux Settings ▸ Theme), so L4's change reaches everyone who never chose; settings schema 3 drops the theme that v2 builds wrote on every save. A user who picks Light before L4 gets the light chrome around tab contents that still draw dark. **Light is the default since the L2 + L4 integration (2026-12-07,** `kDefaultUiTheme = UiTheme::kLight`; ui_l2_l4_integration.md): every screen is on the tokens. No schema step was needed: a stored theme (schema 3 or 4) is the user's choice and stays, Dark included; an unpicked one (not stored, or a v2 value, which the 2 → 3 step drops) follows the new default (test `app_settings_theme_default_flip_keeps_a_choice`). L1 also added `Status.warning-surface` (`Prim.amber-50 #FFF4CE` light, `Prim.amber-900 #5A4A1E` dark: the stale-tree bar).

**Defaults until the layout packages (L1–L4).** Settings keep `palette: classic` and `heat_palette: standard` (and the two-colour deck) so that today's dark screens look unchanged; Warm is selectable in Settings ▸ Appearance ▸ Action colours. The layout packages switch the screens to the light chrome and then flip the defaults to Warm, Red–green and the four-colour deck (decisions 1, 5, 12) and say so. **L2 flipped them (2026-12-07):** settings schema 4 makes Warm, Red–green and the four-colour deck the defaults; the v3→v4 migration drops a stored `classic`, `standard` or two-colour deck (values written by earlier builds on every save, not picked), so the new defaults reach everyone (ui_l2.md). **The L2 + L4 integration flipped the theme** to Light (above), so every default of this sheet is now in place: Light chrome, Warm, Red–green, the four-colour deck. A ctest lint (`isolver_token_lint`) rejects raw hex colours and raw font sizes/weights outside the token files (hard error; since the L2 + L4 integration the legacy `Theme` / `PkStyle` aliases are deleted, every file is at zero and the ctest runs `--strict`) and ratchets raw layout `px` per file against a checked-in baseline.

---

## 1. Approved decisions (user, 2026-12-07)

The token sheet ([ux_tokens_sheet.png](ux_tokens_sheet.png)) was approved as drawn on **2026-12-07**, including the all-in colour `#8F3027` (extrapolated s6). Every decision below is approved by the user on **2026-12-07** (item 10 was revised explicitly by the user; items 1–9 and 11–16 adopt the recommended defaults approved without objection) and supersedes earlier sections of `docs/design/gui.md` (§2.13, D31) and `docs/design/gui_presentation.md` where they disagree:

1. **Size shading default (user, 2026-12-07).** Bet shading by pot fraction (absolute buckets as drawn in sheet §A) with Pio's colours is the default; Pio's rank-at-node relative shading remains available as an option (`SizeShading::kRelative`).
2. **All-in colour (user, explicit, 2026-12-07).** `#8F3027` (extrapolated s6 step of Pio's salmon ramp).
3. **Check and call share green (user, 2026-12-07).** Both `check` and `call` use `#8FBC8B` in the Warm preset (they never appear at the same node).
4. **Relative shading rule for 3–5 and >6 sizes (user, 2026-12-07).** Spread over `s0..s(max(3, n-1))`, capped at `s5` (with `n = 1` → `s0`, `n = 2` → `s0, s3`, `n = 6` → `s0..s5`).
5. **EV / Equity heat default (user, 2026-12-07).** Pio's 9-stop red → yellow → green ramp is the default in the light theme (`HeatScale::Palette::kRedGreen`, "Red–green"); the existing `kStandard` purple–grey–green / blue–teal–yellow ramps stay available as an option.
6. **Range view (user, 2026-12-07).** Pio's solid `#FFFF00` cells (legend `#999999 → #FFFF00`), with weight shown by square/fill size, in the light theme (`HeatScale::Palette::kYellowRange` legend; wired by L2).
7. **Equity heat (user, 2026-12-07).** Uses the Pio EV ramp over `0–100%` (marked as an assumption — no Equity-view Pio screenshot was found).
8. **Dark theme (user, 2026-12-07).** Keep iSolver's existing dark chrome (`#1E1E1E` base), tokenised.
9. **Not-in-range cells (user, 2026-12-07).** `#666666` for non-pairs and `#888888` for pocket pairs in light theme (`#4A4A4A` / `#5E5E5E` in dark theme).
10. **Cell labels & per-action label ink (user, explicit, 2026-12-07).** Regular weight (`400`, Pio style); ink chosen per action colour for contrast: **black unless white has the higher WCAG contrast ratio**, as in token sheet §A's last column. That gives **white** on `bet.le125` (`#B15B4A`), `bet.over` (`#9F4236`), and `allin` (`#8F3027`), and **black** elsewhere. Implemented as a per-action label-ink token recomputed whenever the palette or an override changes.
11. **Body font size (user, 2026-12-07).** `12 px` (Pio / Windows density, matching existing `Theme.font-normal`).
12. **Four-colour deck (user, 2026-12-07).** Four-colour deck by default with Pio's suit hues (`♠ #000000`, `♥ #8B0901`, `♦ #283AC4`, `♣ #0BAA29`).
13. **Widget style (user, 2026-12-07).** Pin one Slint widget style (`fluent`) on every OS so chrome matches across macOS and Linux.
14. **Pio 3.8+ defaults (user, 2026-12-07).** Treat Pio 3.8+ defaults as unchanged (no public lossless post-3.8 screenshot was found).
15. **Lint policy (user, 2026-12-07).** Hard error for raw colours and raw font sizes/weights outside the token files; raw layout `px` enforced as a per-file ratchet against a checked-in baseline.
16. **New dark theme tokens (user, 2026-12-07).** Approved: `Surface.sunken #171717`, `Border.control #4A4A4A`, `Border.field #5A5A5A`, `GridColors.nir-pair #5E5E5E`.

---

## 2. Token architecture and tables

Three layers. **Only layer 1 holds literals.** Layer 2 maps the active theme (`ThemeState`) onto primitives, and layer 3 builds reusable text and control components from layer 2. All dimensions are in logical `px` (Slint scales by the device pixel ratio, so 2× Retina is automatic and 1× Linux 96 dpi is the density baseline).

### 2.1 Layer 1: primitives (`apps/isolver/ui/tokens/primitives.slint`)

| Group | Tokens |
|---|---|
| Neutrals | `n0 #FFFFFF`, `n50 #F7F7F7`, `n100 #F0F0F0`, `n125 #E6E6E6`, `n150 #E1E1E1`, `n200 #D5D5D5`, `n300 #ADADAD`, `n400 #9A9A9A`, `n450 #888888`, `n500 #7A7A7A`, `n550 #6D6D6D`, `n600 #666666`, `n650 #6A6A6A`, `n680 #5E5E5E`, `n700 #5A5A5A`, `n750 #4A4A4A`, `n800 #3A3A3A`, `n850 #303030`, `n900 #262626`, `n950 #1E1E1E`, `n975 #171717`, `n1000 #000000` |
| Brand / status | `blue-win #0078D7`, `blue-link #0066CC`, `blue-ios #4C8DFF`, `yellow #FFFF00`, `yellow-25 #FFFF0040`, `amber #FFD54A`, `amber-50 #FFF4CE` (L1), `amber-700 #8A6100` (L3), `amber-900 #5A4A1E` (L1), `teal #2AD4C8`, `red-600 #C42B1C`, `red-300 #FF8A80`, `card-face #ECECEC`, `folded-dark #C8C8C8` |
| Data-colour defaults (placeholders until C++ pushes `DataColors`) | `warm-fold`, `warm-check`, `warm-bet-s0..s5`, `warm-allin`; `heat-red-green-0..8`; `heat-yellow-range-0..3` (+ `yellow`); `suit4-club/diamond/heart/spade` |
| Chart series (U7; Okabe–Ito hues, no red / green pair) | light: `series-blue #0072B2`, `series-blue-ev #56B4E9`, `series-orange #D55E00`, `series-orange-ev #E69F00`, `series-purple #882E72`, `series-purple-ev #CC79A7`; dark: `series-blue-dark #56B4E9`, `series-blue-ev-dark #A6D8F5`, `series-orange-dark #FF9A3C`, `series-orange-ev-dark #FFD280`, `series-purple-dark #E08FCF`, `series-purple-ev-dark #F2C4E6` |
| Type sizes | `size-10 10px`, `size-12 12px`, `size-14 14px`, `size-18 18px`, `size-24 24px` (5 levels) |
| Weights | `regular 400`, `semibold 600` (700 reserved; existing 700 uses migrate to 600) |
| Line heights (row pitch) | `line-13 13px`, `line-16 16px`, `line-18 18px`, `line-24 24px`, `line-30 30px` |
| Spacing (2/4 grid) | `s0 0px`, `s1 2px`, `s2 4px`, `s3 6px`, `s4 8px`, `s5 12px`, `s6 16px`, `s7 24px`, `s8 32px` |
| Radii | `r0 0px`, `r1 2px`, `r2 4px`, `r3 6px` (plus pill = `height / 2`, computed) |
| Strokes | `hairline 1px`, `thick 2px` |
| Sizes | `control-h 22px` (Pio buttons ≈ 23), `row-h 20px`, `toolbar-h 28px`, `icon 16px`, `cell-gap 1px` |
| Opacity | `dimmed 0.25`, `disabled 0.4`, `overlay 0.25`, `inactive 0.6` (L3: a group that does not apply, such as a street box before the board's street) |

Data colours (action presets, heat ramps, suits) stay in C++ (`src/app/palette.cpp`, §2.5) because they depend on presets, user overrides, and node actions.

### 2.2 Layer 2: semantic tokens (`apps/isolver/ui/tokens/theme.slint`)

| Token | Light (default) | Dark | Note |
|---|---|---|---|
| `Surface.base` | `#F0F0F0` | `#1E1E1E` | window, toolbars, panels |
| `Surface.raised` | `#FFFFFF` | `#262626` | separated panels, popovers, cards |
| `Surface.sunken` | `#FFFFFF` | `#171717` | fields, lists, log, tables |
| `Surface.control` | `#E1E1E1` | `#303030` | buttons, chips |
| `Surface.scrim` / `Surface.shadow` | `#000000` @ 25% | `#000000` @ 25% | L3: the dimming behind an in-window sheet, a sheet's drop shadow |
| `Ink.primary` | `#000000` | `#E6E6E6` | primary text |
| `Ink.muted` | `#6D6D6D` | `#9A9A9A` | captions, secondary labels |
| `Ink.link` | `#0066CC` | `#4C8DFF` | links |
| `Ink.on-accent` | `#FFFFFF` | `#FFFFFF` | text on `Accent.base` |
| `Border.subtle` | `#D5D5D5` | `#3A3A3A` | panel edges |
| `Border.control` | `#ADADAD` | `#4A4A4A` | button edges |
| `Border.field` | `#7A7A7A` | `#5A5A5A` | text field edges |
| `Accent.base` | `#0078D7` | `#4C8DFF` | primary button, selection, pinned outline |
| `Accent.focus` | `#0078D7` | `#FFD54A` | keyboard focus ring |
| `Accent.selection` | `#1F8A3A` | `#5FD47A` | ring outside a selected action box (Browser follow-up; 3.9:1 on `#F0F0F0`, 8.9:1 on `#1E1E1E`) |
| `Status.danger` | `#C42B1C` | `#FF8A80` | validation errors, danger buttons |
| `Status.warning` | `#8A6100` | `#FFD54A` | L3: warning text and the amber underline of a field accepted with a note (4.9:1 on `#F0F0F0`) |
| `Status.warning-surface` | `#FFF4CE` | `#5A4A1E` | L1: background of a warning bar (the stale-tree bar); text on it is `Ink.primary` |
| `GridColors.line` | `#000000` | `#000000` | 1 px grid lines in both themes |
| `GridColors.nir` | `#666666` | `#4A4A4A` | not-in-range non-pair cells |
| `GridColors.nir-pair` | `#888888` | `#5E5E5E` | not-in-range pocket pair cells |
| `GridColors.hatch` | `#888888` | `#6A6A6A` | board-blocked cells |
| `GridColors.blocked` / `GridColors.blocked-ink` | `Surface.control` / `Ink.muted` | `Surface.control` / `Ink.muted` | background and label of a board-blocked cell or combo tile under the hatch (range grid, strategy grid, strategy cell, tiles; L4, used everywhere since the L2 + L4 integration) |
| `GridColors.folded` | `#FFFFFF` (`Prim.n0`) | `#C8C8C8` (`Prim.folded-dark`) | Show Folded Hands outline (1 px); light on both themes' not-in-range greys, distinct from the black light-theme hover outline and grid lines (L2 + L4 integration) |
| `GridColors.ink` | `#000000` | `#000000` | ink on non-data colours (taken chip, hatch, not-in-range labels); cells and chips filled with an action colour use that colour's label ink (`DataColors.<key>.ink`) |
| `GridColors.hover` | `#000000` | `#FFFFFF` | 2 px hover outline |
| `GridColors.pinned` | `Accent.base` | `Accent.base` | pinned cell outline |
| `GridColors.multi-select` | `#FFFF00` @ 25% | `#2AD4C8` | multi-selection / node-lock highlight |
| `GridColors.taken` | `#FFFF00` | `#FFD54A` | taken action highlight in line view |
| `ChartColors.series` (U7) | `[series-blue, series-blue-ev, series-orange, series-orange-ev, series-purple, series-purple-ev]` | the `-dark` tones in the same order | the graph's curves and markers: index = seat × 2 + (EV ? 1 : 0) (`gs::app::GraphSeries::tone`, reduced modulo the length for more seats); the legend's text |
| `ChartColors.highlight` (U7) | `#000000` | `#FFFFFF` | the graph's markers of the hovered Range Explorer row (the reference product's cream would vanish on the light plot) |
| `ChartColors.track` / `ChartColors.bar` (U7) | `#D5D5D5` / `#9A9A9A` | `#4A4A4A` / `#7A7A7A` | the graph's grid lines / the explorer's grey bars (seats that do not act) |
| `ChartColors.axis` (U7) | `Border.control` | `Border.control` | reserved for axis lines |
| `ChartColors.pick-in` / `ChartColors.pick-out` (U7) | `#1F8A3A` / `#C42B1C` | `#5FD47A` / `#FF8A80` | the outline of a selected / excluded explorer row (reuse `green-700` / `green-300`, `red-600` / `red-300`) |
| `CardColors.face` / `CardColors.dead` | `#FFFFFF` / `#ADADAD` | `#ECECEC` / `#3A3A3A` | card picker / board slots |
| `Radius.control` / `Radius.panel` / `Radius.chip` | `2px` / `0px` / `2px` | `4px` / `6px` / `3px` | the light chrome is square |
| Std widgets | `ColorScheme.light` | `ColorScheme.dark` | `ThemeState.color-scheme`, applied to `Palette.color-scheme` by one `ThemeSync {}` per window |

Semantic scale globals exported alongside the colour globals: `Type`, `Space`, `Radius`, `Stroke`, `Size`, `Opacity`, and `DataColors` (populated from C++: one `ActionColor {fill, ink}` per action key `fold`, `check`, `call`, `bet-le25`, `bet-le50`, `bet-le80`, `bet-le125`, `bet-over`, `allin` from the active preset with its overrides; `ev-ramp` (9 samples) and `range-ramp` (5 samples) of the scales the EV/Equity and Range views use with the current heat palette; `suits` of the deck setting).

`ThemeSync` (component, `theme.slint`): place `ThemeSync {}` once in every window that uses the tokens. It sets `Palette.color-scheme` from `ThemeState` when the window is created and on every theme switch; it is the only token-side writer of `Palette.color-scheme` (lint T5).

### 2.3 Layer 3a: text styles (`apps/isolver/ui/tokens/text.slint`)

| Component | Size / line pitch | Weight | Default tone | Use |
|---|---|---|---|---|
| `Caption` | `10px` / `13px` | `400` | `Tone.muted` | legend ticks, units, status, per-action numbers outside grid |
| `Body` | `12px` / `16px` | `400` | `Tone.primary` | default UI text, table rows, field text |
| `Emphasis` | `12px` / `16px` | `600` | `Tone.primary` | selected row, active value, chip labels |
| `PanelHeader` | `14px` / `18px` | `600` | `Tone.primary` | panel and section titles, summary chip label |
| `Title` | `18px` / `24px` | `600` | `Tone.primary` | dialog titles, combo-detail class, summary values |
| `Display` | `24px` / `30px` | `600` | `Tone.primary` | hover combo (`K♠8♠`), About name |
| `Numeric` | `12px` / `16px` | `400` | `Tone.primary` | tables and numbers (`Type.family-mono` until tabular digits are supported) |

Line pitch: Slint 1.19 `Text` has no line-height length, so each style sets `min-height` to its line height (`Type.line-*`); `line-height-factor` stays `1.0`.
| Grid (computed) | label `clamp(0.30 × cell-h, 9px, 18px)`; numbers `clamp(0.75 × label, 8px, 13px)` | `400` | per-action ink | computed sizes only in `strategy_grid` / `range_grid` / `heat_map` |

### 2.4 Layer 3b: component styles (`apps/isolver/ui/tokens/controls.slint`)

- `Panel` (`Surface.raised`, `Border.subtle`, `Radius.panel`, padding `Space.md`)
- `PkButton` (`variant: primary | secondary | toolbar | danger`, height `Size.control-h`)
- `PkField` (wraps `LineEdit`: `Surface.sunken`, `Border.field`, error state `Status.danger`)
- `PkTab` (segmented view button)
- `TableRow` (`Size.row-h`, selection `Accent.base` + `Ink.on-accent`, no zebra striping)
- `ActionChip` (data colour + per-action label ink, `Radius.chip`)
- `LegendBar` (horizontal gradient ramp with `Caption` ticks)
- `TreeChip` (taken highlight `GridColors.taken`, `Radius.chip`)

### 2.5 Data colours (`src/app/palette.{hpp,cpp}`)

C++ (`src/app/palette.cpp`) is the single source of truth for data colours.

#### Action presets

| Key | `kWarm` ("Warm", the default since L2) | Label ink (`kWarm`) | `kClassic` (the default until L2) | `kColourBlind` (Okabe-Ito) |
|---|---|---|---|---|
| `fold` | `#6DA2C0` | `#000000` (7.6:1 vs 2.8:1) | `#3B78C9` | `#0072B2` |
| `check` | `#8FBC8B` | `#000000` (9.7:1 vs 2.2:1) | `#3DA35D` | `#009E73` |
| `call` | `#8FBC8B` | `#000000` (9.7:1 vs 2.2:1) | `#2C8048` | `#00745A` |
| `bet.le25` | `#E9967A` (s0) | `#000000` (9.1:1 vs 2.3:1) | `#F09A7A` | `#F5C27A` |
| `bet.le50` | `#DD8A70` (s1) | `#000000` (7.9:1 vs 2.6:1) | `#E5674A` | `#E69F00` |
| `bet.le80` | `#C16D59` (s3) | `#000000` (5.6:1 vs 3.8:1) | `#D13A33` | `#D55E00` |
| `bet.le125` | `#B15B4A` (s4) | `#FFFFFF` (4.5:1 vs 4.7:1) | `#A8212B` | `#9E4A00` |
| `bet.over` | `#9F4236` (s5) | `#FFFFFF` (3.3:1 vs 6.4:1) | `#7A1420` | `#6B3300` |
| `allin` | `#8F3027` (s6, extrapolated) | `#FFFFFF` (2.6:1 vs 8.0:1) | `#4A0A12` | `#3A2200` |

- `bet.le80` skips `s2` (`#CF7D65`) so common 33% / 66–75% pairs get `s1`/`s3` (ΔE 9.4) instead of neighbours (ΔE 4.1). `s2` remains in the 6-step warm ramp (`warm_bet_ramp()`, `s0..s5`) for relative shading (`SizeShading::kRelative`, spreading `n` sizes over `s0..s(max(3, n-1))` capped at `s5`, giving `n = 1 → s0`, `n = 2 → s0, s3`, `n = 6 → s0..s5`).
- Per-action label ink (`ActionPalette::label_ink(PaletteKey)`, `ActionPalette::label_inks(ActionVec)`, `Rgb::legible_text()`): black unless white has strictly higher WCAG relative-luminance contrast ratio, recomputed dynamically whenever the preset or any key/size override changes.
- Non-range grid colours: `not_in_range_color(UiTheme)` `#666666` / `#4A4A4A`, `not_in_range_pair_color(UiTheme)` `#888888` / `#5E5E5E`.
- Suits (`deck_suit_colors(four_colour)`): four-colour `♣ #0BAA29`, `♦ #283AC4`, `♥ #8B0901`, `♠ #000000`; two-colour black and the card components' red `#D0312D`.

#### Heat ramps

- **Red–green EV / Equity (`HeatScale::Palette::kRedGreen`, settings `"red-green"`)**: 9 sampled stops `t = 0, 0.125, …, 1`:
  `#EC2627`, `#F75F25`, `#FF8228`, `#FFC31D`, `#FFF205`, `#C2EC16`, `#68E71E`, `#4DCE39`, `#2AB44C`
  (Equity uses the same ramp over `0–100%`, marked as an assumption).
- **Yellow range (`HeatScale::Palette::kYellowRange`, light theme's Range view; wired by L2)**: in-range cells `#FFFF00`, legend ramp `#999999 → #FFFF00` (`#9C9C97`, `#B8B786`, `#D4D16F`, `#EAE853`, `#FFFF00`).
- **`HeatScale::Palette::kStandard`** (kept as option): diverging `#5B2A86 → #9A7CB8 → #8E8E8E → #7DBE7A → #1F8A3B`; sequential `#1B2A6B → #1F7A8C → #3FB59A → #F2D33B`.

### 2.6 Lint rules (`tools/isolver/lint_tokens.py`, ctest `isolver_token_lint`)

| Rule | Scope | Enforcement | Forbidden | Allowed |
|---|---|---|---|---|
| T1 colours | `apps/isolver/ui/**/*.slint` except `ui/tokens/` | Hard error (ratcheted for unmigrated legacy files during 2a → 0 in 2b, or see §5) | `#rgb[a]`, `#rrggbb[aa]`, `rgb(`, `rgba(`, `hsv(`, `oklch(`, `Colors.*`, bare CSS colour names (`red`) | token references, `transparent` |
| T2 font sizes / style lengths | same | Hard error for `font-size`; ratchet for layout/style `px` | `px`/`pt`/`rem` literals in `font-size`, `letter-spacing`, `spacing`, `padding*`, `border-radius`, `border-width`, `stroke-width` | tokens, `0`, arithmetic on tokens |
| T3 weights / families | same | Hard error | numeric `font-weight`, string `font-family` | `Type.*` |
| T4 layout geometry `px` | same | Per-file ratchet (`tools/isolver/token_lint_baseline.json`) | `px` literals in `x`, `y`, `width`, `height`, `min-/max-/preferred-*` | `Size.*`, computed expressions, `Stroke.hairline` |
| T5 colour scheme | same | Per-file ratchet (hard error after migration) | `Palette.color-scheme =` outside `ui/tokens/theme.slint` | |

- **Escape hatch**: `// token-lint: allow(<reason>)` in the line comment of the offending line (exempts that line from every rule). Hatches are counted per file in the baseline (key `allow`) and ratchet like the rules, so a new hatch needs an explicit baseline change.
- **How to update the baseline**: after reducing raw layout `px` (or migrating a file in step 2b), run:
  ```sh
  python3 -I tools/isolver/lint_tokens.py --update-baseline
  ```
  and commit the updated `tools/isolver/token_lint_baseline.json`. The lint fails whenever any file's count exceeds its baseline (or an unbaselined file introduces violations) and also when a count drops below it (stale baseline), so a removed literal cannot come back unnoticed. `--update-baseline` only lowers counts; raising one (a reviewed exception, e.g. merging a branch that predates the lint) needs `--update-baseline --allow-increase`, and the raised entries are printed for the PR description. Statements may span lines; lengths in `px`, `phx`, `rem` are counted; a length that reaches `font-size` through a custom property counts as `layout_px` (the lint has no type information).

---

## 3. Migration plan

Step **2a** (this package) builds the token foundation, the Warm action palette and label ink, theme setting plumbing, and `isolver_token_lint` without modifying existing screen `.slint` files (to avoid conflicts with parallel GUI work).

Step **2b** (screen migration, after 2a and S3c merge):

1. Make `Theme` (`ui/theme.slint`) and `PkStyle` (`ui/components/style.slint`) thin deprecated aliases onto the new token globals, and switch window `Palette.color-scheme` bindings to `ThemeState`.
2. Migrate `apps/isolver/ui/components/*` (grid typography first, regular weight `400`, per-action label ink, `DataColors` for suits/legends).
3. Migrate `browser/*`, `browser_tab.slint`, `tree_tab.slint`, `tree/*`, `files/solution_panels.slint`, and all top-level windows/dialogs (`document_window.slint`, `settings_window.slint`, `about_window.slint`, etc.).
4. Delete `ui/theme.slint` and `ui/components/style.slint` aliases, drive the colour/font/weight baseline to zero (strict hard error everywhere), tighten the layout `px` baseline, and update `docs/design/gui_presentation.md` and `docs/design/gui.md` (§2.13, §2.14).

Baseline counts from pre-migration tree (grep inventory from step 1): 36 `.slint` files containing 167 `Text` elements, 15 raw `font-size` literals, 41 numeric `font-weight` literals, 74 hex colour literals, 141 raw `spacing`/`padding` literals, 37 raw `border-radius` literals, and 621 geometry `px` literals. Exact per-file lint counts are recorded in §5 ("2a results").

---

## 4. Pio colour research & sources (step 1)

### 4.1 Sources

Every image was downloaded into an isolated scratch directory and analysed with `python -I` (Pillow, numpy). Videos were not decoded: frames are YouTube's published thumbnails and auto-frames (`maxresdefault`, `maxres1..3`).

| Id | What it shows | Pio version | Format | URL |
|---|---|---|---|---|
| S1 | Node-lock window, flop c-bet node with **6 bet sizes** (BET 11/18/28/47/85/180) + CHECK, summary boxes, grid, slider rows, hover tiles | current docs (2.x/3.x) | PNG, lossless | https://piosolver.com/assets/images/nodelock_hands_display-22c2bc249989643edb9d0f462780d768.png (page https://piosolver.com/docs/viewer/node_locking) |
| S2 | Same window, same node, all hands selected | current docs | PNG | https://piosolver.com/assets/images/nodelock_node_check-80b64aafe4df1b23331e77cc85089f69.png |
| S3 | Node-lock 1.0: RAISE 180 / RAISE 117 / CALL / FOLD | 1.0 docs images | PNG | https://piosolver.com/assets/images/nodelock_board_check_1.0-6137e9656176c11dbdb68b881e818cb8.png (identical values in `nodelock_strategy_bar_1.0-…png`) |
| S4 | Browser, BET 121 / BET 72 / CHECK, EV legend 0–180, EV-coloured hover tiles | classic layout (1.x/2.x) | WebP, lossy | https://www.vip-grinders.com/wp-content/uploads/2026/05/PioSolver.webp (page https://www.vip-grinders.com/poker-tools/piosolver-review/) |
| S5 | Browser facing a bet: BET 94/RAISE, /CALL, /FOLD, CHECK; four-colour hover tiles | 3.x layout | PNG | https://www.pokerlistings.com/wp-content/uploads/2025/05/PioSolver-browser.png (page https://www.pokerlistings.com/poker-tools/solvers/piosolver) |
| S6 | Browser, BET 40 / CHECK, Strategy+EV, EV legend 0–80 | 1.6.0 (Oct 2015) | JPEG 720p | https://img.youtube.com/vi/RYmaokU6NoU/maxres2.jpg (video https://www.youtube.com/watch?v=RYmaokU6NoU) |
| S7 | Browser, bet / fold strategy | 1.9 (official release) | JPEG | https://img.youtube.com/vi/zLGpcZavxeQ/maxresdefault.jpg |
| S8 | New browser layout, dark chrome, RAISE 260 / CALL / FOLD | PioViewer 3.3.15 | JPEG | https://img.youtube.com/vi/i6q94QdoSZI/maxresdefault.jpg |
| S9 | Two-grid view, dark chrome, EV heat | 3.5 | JPEG | https://img.youtube.com/vi/xJ10vxU9wqM/maxres2.jpg |
| S10 | Range Explorer with BET 132 / BET 66 / CHECK, light chrome | 3.x (blog post 2024-07-06) | PNG | https://bkushigian.github.io/assets/img/poker_diaries/002_solver_output.png (page https://bkushigian.github.io/2024/07/06/poker-diaries-volume-2.html) |
| S11 | Range view (yellow), preflop | official preflop quick start | JPEG | https://img.youtube.com/vi/LX8n2E3OGok/maxres2.jpg |
| S12 | Range-view legend (grey → yellow 0–1) | 1.6.0 official video | JPEG | https://img.youtube.com/vi/Jk4kWoA6UuI/maxresdefault.jpg |

Also inspected visually (not sampled): the 15 tree-building manual images (https://piosolver.com/docs/viewer/postflop_tree_building), the other node-lock images, frames of the official 1.6 (`F4-7v-dUVPw`), 1.8 (`gJEPGSIpIBM`), FAQ (`5Ozjfnatwms`, `VhG_YsEvfwU`), and quick-start (`QnzFpjSr3Lk`) videos, plus the 3.8 release notes (https://piosolver.com/blog/2025-09-19-localization) and 3.7 release notes (https://piosolver.com/blog/2025-08-15-small-qol-update).

### 4.2 Sampling method and key findings

1. Flat 9×9 pixel neighbourhoods (max channel range ≤ 4 PNG, ≤ 12–14 JPEG/WebP) exclude text, gridlines, and anti-aliasing.
2. Anchor points inside known UI regions collect up to 10 tile medians per colour per image; adopted values are medians of lossless PNG sources.
3. No hue change was observed across Pio 1.0 → 3.5 (S5 has +1 red colour-management offset; S9 has video-encoding spread up to 9/channel).
4. Pio bet ramp relative shading observed: 1 size → `s0`; 2 sizes → `s0, s3`; 6 sizes → `s0..s5`.

| Sampled colour | Adopted | Lossless spread / all spread | Confidence |
|---|---|---|---|
| `check` | `#8FBC8B` | 1 / 9 | high |
| `call` | `#8FBC8B` | 1 / 4 | high |
| `fold` | `#6DA2C0` | 1 / 5 | high |
| `bet.s0` | `#E9967A` | 1 / 10 | high |
| `bet.s1` | `#DD8A70` | 0 / 0 | high (2 images, 1 version) |
| `bet.s2` | `#CF7D65` | 0 / 0 | high (2 images, 1 version) |
| `bet.s3` | `#C16D59` | 0 / 3 | high |
| `bet.s4` | `#B15B4A` | 0 / 0 | high (2 images, 1 version) |
| `bet.s5` | `#9F4236` | 0 / 0 | high (2 images, 1 version) |
| `grid.nir` | `#666666` | 1 / 1 | high |
| `grid.nir-pair` | `#888888` | 0 / 0 | high |
| `range.in` | `#FFFF00` | 0 / 1 | high |
| `light.surface-base` | `#F0F0F0` | 1 / 4 | high |
| `light.surface-field` | `#FFFFFF` | 0 / 0 | high |
| `light.control` | `#E1E1E1` | 1 / 1 | high |
| `dark.surface-base` | `#3C4242` | 0 / 0 | medium (videos only) |

---

## 5. 2a results

Implemented on branch `ux/tokens` (worktree `.worktrees/ux2a`, base `41186a3`). No existing screen `.slint` file was migrated (deferred to step 2b).

### 5.1 Slint 1.19.1 feature check outcomes

Verified with `slint-compiler 1.19.1` (`--edition 1.19 --style fluent`) and verified at runtime in C++ via the headless `isolver_token_tests` executable (`SoftwareRenderer` + `TokenCheckWindow`):

| Capability | Status in Slint 1.19.1 | Details / Workaround |
|---|---|---|
| Runtime theme switch via global (`ThemeState`) | **Works natively** | `ThemeState.id` (`ThemeId.light` / `ThemeId.dark`) drives ternary bindings in semantic globals (`Surface`, `Ink`, `Border`, `Accent`, `Status`, `GridColors`, `CardColors`, `Radius`). Globals are per window in C++, so `App` pushes `ThemeState.id` (and `DataColors`) to every open window. The std widgets follow through `ThemeSync {}` (one per window): it writes `Palette.color-scheme = ThemeState.color-scheme` in `init` (a `changed` handler alone never fires for the initial value) and in `changed`. Windows that are not migrated yet keep their own `init` assignment (counted in the lint baseline, T5) and their dark std widgets. |
| Text styles as small components (`Body inherits ToneText`, `ToneText inherits Text`) | **Works natively** | Multi-level inheritance from `Text` compiles with zero warnings/infos when imported from `ui/tokens/text.slint`, preserves all `Text` properties (`horizontal-alignment`, `vertical-alignment`, `wrap`, `overflow`, `max-lines`, `font-italic`), and allows callers to override `tone` or `color`. |
| Line height or equivalent | **Workaround** | `Text` has **no** `line-height` length (`error: Unknown property line-height in Text`); Slint 1.19.1 has `line-height-factor` (a multiplier on the font's natural line height). The text styles set `min-height: Type.line-*` (13 / 16 / 18 / 24 / 30 px, the single-line row pitch) and leave `line-height-factor` at `1.0`; `TableRow` uses `Size.row-h`. |
| Pinning one widget style (`fluent`) on every OS | **Works natively** | Slint's CMake (`api/cpp/CMakeLists.txt`) reads `SLINT_STYLE` and passes `--style fluent` to `slint-compiler` via `SlintMacro.cmake`. Setting `set(SLINT_STYLE "fluent" CACHE STRING "The Slint Widget Style" FORCE)` in `cmake/GpusolverGui.cmake` before `FetchContent_MakeAvailable(Slint)` pins `fluent` on macOS, Linux, and Windows. |
| Per-action label ink | **Works natively** | `export struct ActionColor { fill: color, ink: color }` and `export global DataColors` compile cleanly to C++ setters in `app.h`, letting C++ push both fill and WCAG contrast-computed ink (`ActionPalette::swatch` / `label_ink`) whenever the preset or any override changes. |

### 5.2 Files added and modified

Added:
- `docs/design/ux_tokens.md` (this design doc + 2a results)
- `docs/design/ux_tokens_sheet.png` (approved token sheet)
- `apps/isolver/ui/tokens/primitives.slint` (Layer 1 literals)
- `apps/isolver/ui/tokens/theme.slint` (Layer 2 semantic globals, `ThemeId`, `ThemeState`, `ThemeSync`, `ActionColor`, `DataColors`)
- `apps/isolver/ui/tokens/text.slint` (Layer 3a text styles: `Tone`, `Caption`, `Body`, `Emphasis`, `PanelHeader`, `Title`, `Display`, `Numeric`)
- `apps/isolver/ui/tokens/controls.slint` (Layer 3b styled controls: `Panel`, `ButtonVariant`, `PkButton`, `PkField`, `PkTab`, `TableRow`, `ActionChip`, `LegendBar`, `TreeChip`)
- `apps/isolver/ui/tokens/tokens.slint` (barrel re-export)
- `apps/isolver/tests/token_check.slint` (headless test window instantiating every Layer 2/3 token; a test file, outside `ui/`)
- `apps/isolver/tests/test_tokens.cpp` (headless C++ runtime test, CTest `isolver_token_tests`)
- `tools/isolver/lint_tokens.py` (Python stdlib linter + self-tests, CTest `isolver_token_lint`)
- `tools/isolver/token_lint_baseline.json` (checked-in per-file ratchet baseline)

Modified (ownership + minimal additive plumbing):
- `src/app/palette.hpp`, `src/app/palette.cpp`: added `UiTheme` (`kLight`, `kDark`), `PalettePreset::kWarm`, `HeatScale::Palette::kYellowRange`, renamed the 9-stop heat palette to `HeatScale::Palette::kRedGreen` (`#EC2627` .. `#2AB44C`), the warm bet ramp + relative shading rule (decision 4), `not_in_range_color` / `not_in_range_pair_color` / `yellow_range_in_color` / `deck_suit_colors`, `ActionSwatch`, `ActionPalette::for_theme`, `label_ink`, `label_inks`, `swatch`, `swatches`.
- `src/app/settings.hpp`, `src/app/settings.cpp`: added `Settings::Appearance::theme` (`UiTheme::kLight` default, `"light"` / `"dark"` in JSON), the preset value `"warm"`, and the heat value `"red-green"` (S2's `"pio"` read as an alias). Defaults stay `palette: classic`, `heat_palette: standard`, two-colour deck until the layout packages.
- `tests/app/test_app_palette.cpp`, `tests/app/test_app_settings.cpp`: unit tests for the Warm preset, all 9 label inks (white on `#B15B4A`, `#9F4236`, `#8F3027`; black elsewhere), dynamic ink recomputation on key/size overrides, warm relative shading, the 9-stop heat ramp, the yellow range, deck suit colours, theme settings round-trip, the neutral persisted names and the `"pio"` heat alias.
- `tests/app/test_app_views.cpp`: updated 1 line (L377) for the new red–green heat endpoints (`#EC2627` .. `#2AB44C`; the old guess was `#C8302C` .. `#3A9A3E`), plus comments and the enum name.
- `apps/isolver/ui/app.slint`: added 1 export line exposing `ThemeId`, `ThemeState`, `ActionColor`, `DataColors`.
- `apps/isolver/ui/settings_window.slint`: the Action colours combo gains a third entry, "Warm" (index = `PalettePreset`).
- `apps/isolver/app.hpp`, `apps/isolver/app.cpp`: plumbing that pushes `ThemeState` and `DataColors` (per-key swatches, view heat ramps, deck suits) to every window on creation and on settings changes; the Settings combo maps its index straight to `PalettePreset`.
- `cmake/GpusolverGui.cmake`: pinned `SLINT_STYLE` to `fluent`, registered `isolver_token_lint` (Python 3 required for a GUI build; elsewhere a missing interpreter registers a failing test with a message) and `isolver_token_tests`.

### 5.3 Lint baseline counts per file (`tools/isolver/token_lint_baseline.json`)

Generated from the 42 `.slint` files under `apps/isolver/ui/` (`python3 -I tools/isolver/lint_tokens.py --update-baseline`). All files under `apps/isolver/ui/tokens/` have **0** violations and no escape hatches (the test window `token_check.slint` moved to `apps/isolver/tests/`).

| File | `color` | `font` | `layout_px` | `color_scheme` |
|---|---:|---:|---:|---:|
| `apps/isolver/ui/about_window.slint` | 0 | 4 | 19 | 1 |
| `apps/isolver/ui/app.slint` | 0 | 0 | 0 | 0 |
| `apps/isolver/ui/app_menu.slint` | 0 | 0 | 0 | 0 |
| `apps/isolver/ui/browser/nav_bar.slint` | 2 | 0 | 14 | 0 |
| `apps/isolver/ui/browser/nav_card_picker.slint` | 1 | 1 | 14 | 0 |
| `apps/isolver/ui/browser/nav_state.slint` | 8 | 0 | 0 | 0 |
| `apps/isolver/ui/browser/views.slint` | 1 | 12 | 74 | 0 |
| `apps/isolver/ui/browser_tab.slint` | 0 | 1 | 12 | 0 |
| `apps/isolver/ui/components/action_summary.slint` | 0 | 1 | 24 | 0 |
| `apps/isolver/ui/components/board.slint` | 4 | 3 | 6 | 0 |
| `apps/isolver/ui/components/card_picker.slint` | 7 | 5 | 26 | 0 |
| `apps/isolver/ui/components/combo_detail.slint` | 1 | 6 | 63 | 0 |
| `apps/isolver/ui/components/heat_map.slint` | 0 | 0 | 9 | 0 |
| `apps/isolver/ui/components/line_view.slint` | 1 | 6 | 32 | 0 |
| `apps/isolver/ui/components/range_grid.slint` | 2 | 1 | 18 | 0 |
| `apps/isolver/ui/components/sparkline.slint` | 0 | 0 | 8 | 0 |
| `apps/isolver/ui/components/strategy_cell.slint` | 0 | 0 | 2 | 0 |
| `apps/isolver/ui/components/strategy_grid.slint` | 1 | 1 | 33 | 0 |
| `apps/isolver/ui/components/style.slint` | 8 | 0 | 2 | 0 |
| `apps/isolver/ui/components/weight_bar.slint` | 0 | 0 | 7 | 0 |
| `apps/isolver/ui/confirm_dialog.slint` | 0 | 1 | 2 | 1 |
| `apps/isolver/ui/document_window.slint` | 1 | 1 | 21 | 1 |
| `apps/isolver/ui/files/solution_panels.slint` | 6 | 6 | 34 | 0 |
| `apps/isolver/ui/gallery.slint` | 1 | 1 | 121 | 2 |
| `apps/isolver/ui/log_pane.slint` | 0 | 1 | 7 | 0 |
| `apps/isolver/ui/numbers_window.slint` | 0 | 1 | 4 | 1 |
| `apps/isolver/ui/path_dialog.slint` | 1 | 0 | 8 | 1 |
| `apps/isolver/ui/platform/macos/app_window_base.slint` | 0 | 0 | 0 | 0 |
| `apps/isolver/ui/platform/other/app_window_base.slint` | 0 | 0 | 0 | 0 |
| `apps/isolver/ui/settings_window.slint` | 1 | 0 | 10 | 1 |
| `apps/isolver/ui/shortcuts_window.slint` | 0 | 0 | 2 | 1 |
| `apps/isolver/ui/theme.slint` | 9 | 0 | 3 | 0 |
| `apps/isolver/ui/tokens/*` (6 files) | 0 | 0 | 0 | 0 |
| `apps/isolver/ui/tree/tree_overlays.slint` | 2 | 8 | 68 | 0 |
| `apps/isolver/ui/tree/tree_state.slint` | 12 | 0 | 0 | 0 |
| `apps/isolver/ui/tree/tree_widgets.slint` | 3 | 2 | 9 | 0 |
| `apps/isolver/ui/tree_tab.slint` | 1 | 2 | 113 | 0 |
| `apps/isolver/ui/types.slint` | 0 | 0 | 0 | 0 |
| **Total (42 files)** | **73** | **64** | **765** | **9** |

### 5.4 Test results

- **macOS arm64 (`build/ux2a`, Apple Clang, Metal, Slint v1.19.1, `SLINT_STYLE=fluent`)**:
  - Full `ctest`: **28/28** runnable tests passed (`gpusolver_schema_validate` skipped — `jsonschema` not installed in system Python); `gpusolver_tests` 316/316 passed with Metal.
  - `ctest -R "gpusolver_app|isolver"`: **17/17** passed (`gpusolver_app_tests` 139/139, `gpusolver_app_include_check`, `isolver_token_lint`, `isolver_shell_tests` 8/8, `isolver_token_tests`, `isolver_components_input`, `isolver_components_gallery`, and all 10 `isolver_*` CLI tests).
  - `iSolver --engine hu_postflop_stub --smoke --auto-quit 60`: **SMOKE PASS** (2 grid updates, state finished).
  - `iSolver --engine hu_postflop_stub --gate`: **96 PASS, 0 failures** (46 s).
  - `iSolver --e2e`: **14 PASS, 0 failures** (11 s, hybrid Metal backend).
- **Linux arm64 (`gpusolver-dev:24.04` Docker, Clang 18.1.3)**:
  - Full `ctest`: **25/25** passed (1 skipped: `gpusolver_schema_validate`), 0 failures (`gpusolver_app_tests`, `gpusolver_app_include_check`, `isolver_token_lint`, `gpusolver_tests`, and all CLI tests).
- **Linux arm64 GUI (`gpusolver-gui:24.04` Docker, Clang 18.1.3, Rust 1.100.1, Slint v1.19.1, `SLINT_STYLE=fluent`)**:
  - Built `gpusolver_app_tests`, `isolver_gui`, `isolver_shell_tests`, `isolver_token_tests`, `isolver_components`, `isolver` (226/226 Ninja targets).
  - `ctest -R "gpusolver_app|isolver"`: **17/17** passed (7.19 s, 0 failures), including `isolver_token_lint`, `isolver_token_tests`, `isolver_components_input`, and `isolver_components_gallery`.
  - Note: `xvfb-run` `--smoke` inside the Linux arm64 container timed out (exit 137) after the 17/17 ctest pass; headless Slint software rendering (`isolver_token_tests`, `isolver_components_input`, `isolver_components_gallery`) passed cleanly.


### 5.5 Review fixes (2026-12-07)

An adversarial review of 2a led to these changes on `ux/tokens` (orchestrator decisions M1–M4):

- **Lint** (`72b898c`): whole-file scan (statements across lines), `phx`, `oklch()`, bare CSS colour names, integer literals anywhere in a `font-weight` expression, `Colors.rgb()` counted once; a hatch only counts in the line comment. Baseline: a count below the baseline fails (stale entry), hatches ratchet per file (`allow`), `--update-baseline` only lowers counts unless `--allow-increase`. The old regex had missed 10 `font-weight` literals (views.slint, line_view.slint, tree_overlays.slint), now in the baseline.
- **M1 defaults**: Settings keep `palette: classic`, `heat_palette: standard` and the two-colour deck, so today's dark screens are unchanged; Warm is selectable in Settings ▸ Appearance ▸ Action colours (third entry). The layout packages flip the defaults.
- **M2 names**: see "Naming" at the top; old settings files keep loading (`"pio"` heat read as `red-green`).
- **M3 DataColors**: per-key swatches from `ActionPalette::swatch` (presets and overrides honoured), `ev-ramp` / `range-ramp` sampled from `value_heat_scale` for the EV and Range views with the current heat palette, `suits` from the deck setting.
- **M4 ThemeSync**: one `ThemeSync {}` per window replaces `ThemeState.sync-palette`; it sets `Palette.color-scheme` in `init` and on `changed`, inside `theme.slint` (lint T5).
- **Minors**: text styles set `min-height` to their line heights; `GridColors.ink` documented as ink on non-data colours; `push_theme_and_data_colors` defined once and the confirm dialog included; Python 3 required for a GUI build (otherwise a failing `isolver_token_lint` with a message); `token_check.slint` moved to `apps/isolver/tests/`; the test's use of `slint::cbindgen_private::ColorScheme` (internal API) is commented.

Results after the fixes, on `ux/tokens` merged with `main` (2f66b14):

- **macOS arm64** (Apple Clang, Metal, `-j6`): full `ctest` 29/29 (`gpusolver_schema_validate` skipped), `ctest -R "gpusolver_app|isolver"` 17/17 (`gpusolver_app_tests` 139/139, `isolver_token_tests` all checks), `--engine hu_postflop_stub --smoke --auto-quit 60` SMOKE PASS, `--gate` 96 PASS / 0 failures, `--e2e` 14 PASS / 0 failures (screens look as on `main`: Classic actions, standard diverging EV heat).
- **Linux arm64 GUI** (`gpusolver-gui:24.04`, Clang 18, `docker run --init --rm`, container-local build): full `ctest` 29/29 (schema skipped), `ctest -R "gpusolver_app|isolver"` 17/17, and the CI-form headless runs: `xvfb-run -a -s '-screen 0 1600x1000x24' timeout 120 isolver-gui --engine hu_postflop_stub --smoke --auto-quit 60` SMOKE PASS (1 s), `--gallery --auto-quit 2` exit 0, `timeout 420 … --gate DIR` 94 PASS / 0 failures (39 s), `timeout 240 … --e2e DIR` 14 PASS / 0 failures (17 s).
- The earlier `--smoke` hang in the GUI image did not reproduce (main and this branch both pass in 1–2 s); run the headless checks in the CI form above (`xvfb-run -a`, inner `timeout`, `--auto-quit`, `docker run --init`).
