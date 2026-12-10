# UA6: stable layout while solving

Package UA6 of the unified app (unified_app.md §3.9 and §4; preflop_scope.md's UA6 row; added by the user
2026-12-09: "when solving, the numbers changing often shift the UI layout. We should prevent that"). Built
2026-12-09 on branch `wf/ua6`.

## 1. What was built

**The rule, in code.** A live number sits in a box whose width comes from a *template*, the widest text its
format gives ("8,888,888", "88 min 88 s", "888.88% pot", "88888 mbb/hand"), measured once in the field's own font,
size and weight by an invisible Text; never from the value. Numbers right-align in their box. A value past the
template's range gets a stable abbreviation from the format ("12.3M"), or, for a rare overflow, an ellipsis with
the whole text as its tooltip, never a wider box. Rows with live values keep a fixed number of lines. Columns split
by their stretch alone.

* **App core (`src/app/live_fields.hpp/.cpp`, `gs::app::live`).** The templates (`kIterationTemplate`,
  `kElapsedTemplate`, `state_template()` (the widest state over every split state, each phase in `kRunningPhases`
  and " · saving" where a save can run, Stopped and Finished: "Running (warming GPU)"), `kExploitTemplate`, `metric_template(MetricDisplay)`,
  `readout_metric_template(engine)`) and the formats that keep to them:
  `iteration()` (thousands below 10 M, then "12.3M" / "12.3G"), `elapsed()` (`NumberFormat::seconds` below 100 h,
  then "123 h"), `fixed_width(v, int_digits, decimals)` (fixed decimals while the integer part fits, then the
  decimals give way one by one, so the length holds as long as it can), `metric()` (`% pot` as fixed_width 3 + 2;
  other units with three significant digits as `format_metric`, then "123k" / "12M"). `readout()` splits the
  status bar's readout into iteration, metric, time and state while the job is Running, Stopping, Stopped or
  Finished (from iteration 0 on: just after Go it reads "it 0 · – · 0.0 s · Running"); the other states show the
  status line. `run_detail_rows()` gives Run details the same rows in the same order for the whole life of a job
  ("–" until reported; Gains only with locks). `widest_like(value, can_be_negative)` gives the widest text of a
  value's shape; `combo_tiles()` builds each tile line's `TileLine::value_template` from it part by part
  ("52%  24.10" -> "888%  -888.88": a frequency has no sign place, an EV has one). `fits()` is the tests' model of
  a box (no more digits and no more code points than the template).
* **Slint (`ui/components/live_text.slint`).** `LiveText` (a template-wide box, tooltip when elided), `LiveLines`
  (a caption of a fixed number of lines in a box that many of the font's own lines tall, measured from one and two
  lines of the caption font; wrapped then elided, tooltip when elided), `LiveRow` ("label  value", the value a
  LiveLines), `LiveLayout` (per window: the templates C++ pushes, the metric's per engine; the gate's probes) and
  `LiveProbe` (TreeProbeSlot's pattern; it reports whether its text is elided or wrapped, and reports again when
  the gate empties the slots).
* **C++ (`apps/isolver/live_layout.hpp/.cpp`).** The probe slots (`live_slot`), `init_live_layout` (sizes the
  probes, on for `--gate` / `--e2e` / `--perf`, sets the fixed templates) and `push_live_templates` (the metric
  template of the window's engine; Slint skips equal values).

## 2. The audit: every live field and what changed

"Live" = changes while a job runs (iterations, measurements, the in-run value refresh of the Browser).

| Where | Field | Before | Now |
|---|---|---|---|
| Status bar | Readout ("it 439 · 0.10% pot · 4.7 s · Finished") | one Caption at its preferred width: every new digit moved the message's right edge and the readout's left edge | four LiveTexts (iteration, metric, time right-aligned; state left-aligned) in a box as wide as their templates, while the job is Running, Stopping, Stopped or Finished (from iteration 0 on); in the other states the same box holds the status line (right-aligned, elided, tooltip) |
| Status bar | Busy mark "…" | inserted when building / stopping / saving: shifted the divider and the message | a LiveText that keeps its place when empty |
| Status bar | Message | stretch 1, but its preferred width fed the bar's layout | a stretch box with preferred width 0; the text elides inside (a LiveLines: tooltip when elided) |
| Status bar | Sparkline, Go, Stop | fixed sizes | unchanged (probed) |
| Status bar | Connection, profile | change at Build only | unchanged (probed) |
| Tree tab | Columns (52 / 20 / 28) | split from their contents' preferred widths (a live Title in the left column could take width from the others) | `preferred-width` = `min-width`: the stretch alone splits the width |
| Tree tab | "Exploitable for 0.123 % of the pot per hand" | Title at its preferred width: the detail beside it moved with each digit | LiveText as wide as `kExploitTemplate` in the Title font; the number is `fixed_width(v, 3, 3)` |
| Tree tab | Detail ("it 412 · 31.4 s · gains · reason") | Caption without elide (its text could set the row's minimum) | stretch box, preferred width 0, elided with a tooltip (LiveLines); `live::iteration` / `live::elapsed` |
| Tree tab | State text ("Solving: …", "Finished: <reason>.") | word-wrapped Caption: one or two lines by its length, moving everything below | a LiveLines of two lines, as tall as two lines of the caption font (28 px with Noto Sans on the box, not the token's 2 × 13 px, which elided the second line away), wrapped then elided with a tooltip |
| Tree tab | Run details | rows appeared as values were first reported (Exploitability, Speed, ETA, Values, Stopped), each word-wrapped | `run_detail_rows`: fixed rows, `LiveRow` one line each (tooltip when elided) |
| Tree tab | Sparkline, log | fixed / stretch | unchanged (probed) |
| Tree tab | Estimate rows | change on setup edits, not while solving | unchanged |
| Preflop tab | Columns (46 / 20 / 28) | as the tree tab | `preferred-width` = `min-width` |
| Preflop tab | Metric ("115 mbb/hand") | Title at its preferred width | LiveText as wide as the engine's metric template ("88888 mbb/hand"), right-aligned; `live::metric` |
| Preflop tab | Metric detail | elided but sized by its text's preferred width | stretch box, preferred width 0, elided with a tooltip (LiveLines); `live::iteration` / `live::elapsed` |
| Preflop tab | State text | word-wrapped | as the tree tab's (LiveLines, two lines) |
| Preflop tab | Tree rows (Engine, Tree, Memory, Traversals) | the Traversals row appeared at the first measurement; values word-wrapped | Traversals from the Build on for engines that count them ("–" until counted); `LiveRow` two lines |
| Preflop tab | Node locks rows (MC18: Locked, Gain, "<seat> exploit") | word-wrapped: a gain or exploit value one digit longer could add a line | `LiveRow` two lines each, elided with a tooltip |
| Preflop tab | Stop targets (fields, unit) | change on edits only | unchanged |
| Preflop tab | Run details | as the tree tab | as the tree tab |
| Browser | Strategy grid numbers | already sized from a template (`numbers_sample`, "0.00") | unchanged |
| Browser | Action boxes (combos, frequency, EV) | fixed boxes computed from the width; texts elided | unchanged (probed: views slots 90-97) |
| Browser | Combo table | fixed columns, right-aligned values | unchanged |
| Browser | Combo tiles (a line's label form: full, short, swatch) | chosen from the value's current width: "5%" -> "100%" could switch "Bet 18" to "B18" mid-solve | chosen for `value-template` (`TileLine::value_template`: the widest value of the same shape, a sign place only for the parts that can be negative, a "~" place where an EV has an error, every reaction of a react line) when that fits; else as before |
| Browser | Top row: node info ("strategy @ it 1,246"), line view, "Frequencies vs one combo" and "across runouts" boxes | split by stretch from their texts' preferred widths: the iteration stamp gaining a digit moved all four (the first gate run caught it) | fixed preferred widths (`nav_bar.slint`), so the stretch alone splits the row |
| Browser | Range Explorer rows | fixed amount columns, right-aligned | unchanged (probed: slots 170-193) |
| Node Locking window | banner, gains | the window shows no per-iteration values; its banner changes on state | unchanged |

Not changed on purpose: prose that contains numbers inside a stretch box (the detail lines) keeps its
left-aligned text; the box no longer moves, the glyphs after a changing number still do. Splitting those
sentences into fields was not worth the reading cost.

**Tabular digits.** Slint 1.19's Text has no OpenType feature switch, so tabular figures cannot be asked for. The
reserved widths carry the rule; most UI fonts (DejaVu Sans on the box) have tabular digits by default, so there the
digits do not even shift inside their box. The template's slack (a quarter of the font size) covers proportional
digits that are wider than '8'.

## 3. The gate

`gate_ua6.cpp` (after MC18's steps; `add_ua6_steps`), on Linux under Xvfb:

| Step | What |
|---|---|
| `ua6-hu-open`, `ua6-hu-build` | a heads-up stub window (S3_QsJh2h, no target, 40 s limit, 1280 × 840), Build, Run details opened by a click, Go |
| `ua6-hu-setup-tab` | once the solve has iterations and a metric: 24 samples or more (one a tick, 150 ms; on until a field has changed length, at most 80) of every LiveLayout probe of the status bar and the tab, every TreeState control and field probe; screenshot |
| `ua6-hu-browser` | the Browser, the first class of the range clicked (the combo tiles show), the pointer out; 24 samples of the status bar, every ViewsBridge probe and the tile line fits; screenshot |
| `ua6-hu-stop`, `ua6-hu-state-text`, `ua6-hu-state-text-narrow` | back on the setup tab, Stop (or the time limit's Finish), then the setup edited after the build: the state text is its longest usual form ("Stopped: Go resumes; the strategies are browsable. The setup changed since the build: Rebuild to apply it."). At the default window size (1280 × 840) it fits one line and its box must report it not elided; at the window's minimum (960 × 640) it must still show whole; the preflop tab's column (381 px there) is narrow enough that it wraps, and its box must report it on two lines and not elided (the 26 px box failed exactly this; the heads-up tab's column, 556 px, still fits it on one line); screenshots; the window goes back to 1280 × 840 |
| `ua6-preflop-*` | the same on a 6-max 100bb preflop stub window whose stop metric is a seat's gain, so the Node locks rows show |
| `ua6-*-close` | the window closes without questions |

A sample fails the step if any rectangle moves or resizes by more than 0.5 px, appears or goes, or a tile line's
fit changes. After each sample the gate empties the LiveLayout slots and bumps `probe-epoch`, so every live probe
still in the window reports again before the next tick and one that went away leaves its slot empty ("gone"); the
reference sample is taken one tick after a first emptying, so it holds no rectangle of an earlier tab. The step also
needs at least 10 samples while Running, four different readouts and a readout field (iteration, metric or time)
that changed length meanwhile, so it cannot pass on a frozen screen. The setup tab step needs a Run details row in
its reference (the click opened the section); the Browser step needs the clicked class pinned and combo tile lines
to watch.

Before it reads a probe (the Run details header it clicks, each sample) the gate dispatches a pointer exit to the
window (`settle()`): Slint instantiates a newly shown `if` or `for` (the estimate rows after Build, the Node locks
rows after Go, the Run details rows) only when the window draws or takes an input event, and only then do those
probes report and the layout around them settle. On Linux (Xvfb) the window draws every frame; on macOS a window
the system does not redraw (covered, or the display asleep) kept stale probes: the header's rectangle from before
the estimate rows showed, so the click landed above it and the section stayed closed (heads-up), and rows whose
probes never reported (preflop: the section open, no row in the reference). Found on the Mac gate of 2026-12-10
(`ua6-hu-setup-tab`, `ua6-preflop-setup-tab`: "no Run details row in the window").

## 4. Files

New: `src/app/live_fields.{hpp,cpp}`, `tests/app/test_app_ua6.cpp`, `apps/isolver/live_layout.{hpp,cpp}`,
`apps/isolver/gate_ua6.{hpp,cpp}`, `apps/isolver/ui/components/live_text.slint`, this note.
Changed (small, additive where shared): `chrome/status_bar.slint`, `document_window.slint` (two properties),
`app.slint` (one export), `tree_tab.slint`, `preflop_tab.slint`, `components/combo_detail.slint` (one struct
field, the fit rule), `document.cpp` (readout fields, Run details), `tree_tab.cpp`, `preflop_tab.cpp`,
`browser_views.cpp` (one line), `browser/nav_bar.slint` (three preferred widths), `src/app/preflop_tab_model.cpp` (Traversals row), `gate.cpp` (an include and one
call), `cmake/GpusolverGui.cmake` (three list lines), gui_contracts.md §4.23. The review fixes (§8) also touch
`src/app/pk_combo.{hpp,cpp}` (`TileLine::value_template`), `src/app/node_lock.cpp` (the Mistake line's template),
`src/app/preflop.cpp` (`format_metric`'s decimals), `src/session/job_core.cpp` (a comment) and
`tests/app/test_app_pk_combo.cpp`.

## 5. Tests

`gpusolver_app_tests app_ua6` (9 tests): the fits model; iteration, elapsed and every metric unit over sweeps
of values (decade edges included) stay within their templates, and the metric's decimals drop exactly at each
boundary; `fixed_width` keeps decimals and gives them up one by one; the readout's fields (split from iteration 0
on) and its single-text states; every split state, running phase and saving fits `state_template()`; a
`hu_postflop_stub_warmup` solve reports only listed running phases; `widest_like` keeps its shape through a tile
value's range, with a sign place only where asked and words' digits left alone; Run details keeps its labels
through a stub Build, Go and finish while its values change. `app_pk_combo_tiles` checks the tile lines'
templates ("888%", "888%  -888.88").

Results on the box (2026-12-09, first round): `app_ua6` 8/8; full `ctest -j4` 110/110; GUI gate 297 PASS, 0
failure(s). Before the fixes the first run caught the Browser's top row (node info, line view, the two frequency
boxes) re-splitting by its texts' preferred widths as the iteration stamp grew ("strategy @ it 999" -> "@ it
1,000").

Results on the box after the review fixes and the merge of main (2026-12-10): `app_ua6` 9/9; full
`gpusolver_app_tests` 296/296; full `ctest -j4 --output-on-failure` 119/119 passed (20 skipped by their own
conditions), token lint included; the GUI gate under Xvfb (`xvfb-run -a -s "-screen 0 1600x1000x24"
./build-gui/isolver-gui --engine hu_postflop_stub --gate gate --report gate.txt`) 301 PASS, 0 failure(s). The UA6
steps: heads-up setup tab 135 rectangles steady, Browser 84 rectangles and 6 tile lines; preflop setup tab 61
rectangles, Browser 73 rectangles and 12 tile lines (24 to 31 samples each, every slot emptied and reported again
between samples); the state text whole in a 28 px box (two lines of the caption font) on both tabs at 1280 × 840,
and on two lines, whole, in the preflop tab's 381 px column at 960 × 640.

## 6. Deviations from the plan

* §3.9 asks for the geometry gate on Linux and macOS. It ran on Linux (Xvfb) only: this package does not build
  or test on the Mac. To run it there: `cmake --preset macos -DGPUSOLVER_BUILD_GUI=ON -B build-gui && cmake
  --build build-gui && ./build-gui/iSolver.app/Contents/MacOS/iSolver --engine hu_postflop_stub --gate /tmp/g
  --report /tmp/g.txt` and check `grep ua6 /tmp/g.txt` and the summary's 0 failure(s).
* "Tabular digits where available": not available in Slint 1.19 (§2); reserved widths only.
* The magnitude rule "switch only with hysteresis" is met by thresholds placed where the rounded text would gain
  a digit (one switch each way per decade, at the same place every time); no stateful hysteresis. Decided
  2026-12-10: fixed thresholds are fine.
* `solve_readout` (status_text.cpp) stays for its tests; the window uses `gs::app::live::readout`.

## 7. Decisions (2026-12-10; not reopened)

* Rows that appear on a job's one-off state changes (the Gains row when locks are applied, the Node locks section
  when a seat's gain becomes the stop metric, the exploit rows once values exist before and after a lock) count as
  layout changes from a user action and are allowed; the gate watches the steady running phase only.
* Detail lines with numbers in their prose stay as they are (left-aligned text whose tail shifts by a glyph); a
  follow-up wording pass may split them into fields.
* Fixed thresholds instead of stateful hysteresis are fine (§6).
* The Browser top row's fixed preferred widths (`nav_bar.slint`) stay, pending the user's look at the Mac build.

Still open: Node Locking and Compare Nodes windows have no per-iteration values today; if they gain some, they
need probes.

## 8. Review fixes (2026-12-10)

The independent review (1 major, 4 minor, 1 nit) and what changed:

* **Major: the two-line state text box was too short.** It was `Type.line-caption * 2` = 26 px; two lines of the
  10 px caption font need 28 px with Noto Sans on the box (13.62 px a line, ceiled), and the second line of any
  wrapping text (an engine's error, "… Rebuild to apply it.") was elided away without a tooltip. Now both tabs' state
  text is a `LiveLines` (live_text.slint) whose height is measured from one and two lines of the caption font in
  the window's own font (so a Mac font with a shorter line keeps the token's minimum), with a tooltip when elided;
  the detail lines and the status message are LiveLines too (tooltip when elided), and `LiveRow` uses it for its
  value (an exact elided test instead of the old width estimate). Gate: `ua6-*-state-text` (§3).
* **`metric_number`'s decimals.** The thresholds were a decimal place off (99.97 mbb gave "100.0", 9.997 gave
  "10.00"). The decimals are now chosen on the rounded text (three significant digits), in `format_metric` too,
  which `metric()` calls below 100,000, so the status bar and the tabs agree. Tests: each boundary (9.9949, 9.9951,
  9.997, 10.02, 99.949, 99.951, 99.97, 100.2, 99999.4, 99999.6, negatives) and a sweep that the number never gains
  a decimal or loses an integer digit on the way up.
* **The state template.** "Running (warm-up)" named a phase no engine reports. `kRunningPhases` lists the phases a
  running job reports ("warming GPU", job_core.cpp; the build phases are cleared before Running) and
  `state_template()` is the widest state over all of them. Tests: every split state × phase × saving (where a save can run) fits it; a
  `hu_postflop_stub_warmup` solve through JobModel reports only listed phases while Running, "warming GPU" among
  them.
* **`widest_like`.** It took a sign place for every number and treated a word's digits as numbers. It now takes
  `can_be_negative` and leaves digits that touch a letter ("As2c", "B18") alone; the tile lines build their
  templates part by part in `combo_tiles()` (frequencies, equities, weights, buckets and mistakes unsigned; EVs,
  ΔEV and EQR signed). Tests: app_ua6_widest_like and the pk_combo tile tests ("888%", "888%  -888.88").
* **The gate's "appears or goes" check.** A LiveLayout slot kept its last rectangle when its probe went away. The
  gate now empties the slots after each sample and the probes report again on the epoch bump (§3); the setup tab
  step requires the Run details rows, the Browser step the clicked class pinned.
* **Wording.** The readout splits for Running, Stopping, Stopped and Finished from iteration 0 on, not "once a
  solve has iterations": fixed here, in gui_contracts §4.23, live_fields.hpp and status_bar.slint.
