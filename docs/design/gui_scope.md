# Standalone GUI (Slint) for the HU postflop solver: scope

Status: scoping (2026-12-05). This is not started. PLAN §9 has the long-term direction (PioSolver-like UX), and
§10 places this GUI in the larger suite as the "solve one spot" tool, separate from the GTO-Wizard-style
database browser.

## 1. Goal and non-goals

**Goal:** a native macOS app that sets up, solves and studies one heads-up postflop spot with the `hybrid`
(or `cpu`) backend. Its workflow follows PioSolver as closely as is practical:

1. Define the spot: board, ranges, pot, stack and bet tree.
2. See the tree size and memory, then solve with live progress.
3. Browse the solution node by node:
   - strategy grid;
   - per-combo detail;
   - EV / equity;
   - ranges at the node.

We emulate workflows, layout conventions and interactions, not PioSolver's branding or assets.

**Non-goals for the first versions:**
- multi-flop aggregate reports and the solution database (suite, §10);
- preflop and multiway;
- node locking (it needs engine work, so it goes in v0.3);
- Windows and Linux builds. The engine is Metal-only for `hybrid`, but `cpu` would allow ports later.

## 2. Toolkit: Slint (C++ API)

- **Integration:**
  - FetchContent with `GIT_TAG release/1` and `SOURCE_SUBDIR api/cpp`; `.slint` files are compiled by
    `slint_target_sources()`.
  - Needs CMake ≥ 3.21 and C++20 (we use both) and a Rust toolchain to build Slint (installed).
  - Put it behind `GPUSOLVER_BUILD_GUI` (default OFF), so the core and benchmark builds stay Rust-free.
- **Renderer:** Skia, which uses a Metal surface on macOS, or FemtoVG; both are stable renderers. Start with
  the default and switch only if rendering the grid is slow.
- **Threading:** the UI runs on the main thread. Solver progress and query results are posted to it with
  Slint's event-loop invocation API. Check the exact C++ name, `slint::invoke_from_event_loop`, against the
  current API reference.
- **Licensing (decide before distributing):** Slint is GPL-3.0 **or** Royalty-free 2.0 **or** commercial.
  - The royalty-free license allows closed-source desktop apps if the Slint attribution is shown, for
    example an "About Slint" widget in an accessible menu or dialog, or the badge on the download page.
  - Our engine depends on no AGPL code (postflop-solver is used only as an outside reference), so any of the
    three works.
- **Alternative kept open:** SwiftUI, for a more native Mac feel. The GUI only uses the session API in §4, so
  the toolkit can be swapped later.

## 3. Feature scope by version

### v0.1: solve and browse one spot (MVP)

**Setup panel**
- **Board:** a 52-card picker (3–5 cards; the starting street follows from the count).
- **Ranges:** OOP and IP as text in PioSolver/postflop-solver syntax (M1 parser). Each has a live, read-only
  13×13 preview with weights and a combo count.
- **Spot:**
  - pot and effective stack;
  - bet/raise size strings per street and player (M2 syntax), plus optional donk sizes;
  - add-all-in, force-all-in and merging thresholds;
  - presets for S3 and S4.
- **Options:** backend (`hybrid` / `cpu`), threads, isomorphism, target exploitability (% pot) and max
  iterations.
- **"Build tree" preview:** node counts per street and kind, plus memory from `estimate_memory()`, before
  anything is allocated. Warn above free RAM.

**Solve**
- Start / stop.
- Live readout: iteration, exploitability (% pot, checked every N iterations), elapsed time, iterations/s,
  memory.
- A small exploitability-versus-time sparkline.

**Results browser**
- **Navigation:**
  - one button per action at the current node, labelled PioSolver-style ("Check", "Bet 18 (33%)",
    "Raise 54", "All-in 975");
  - a breadcrumb of the action line ("OOP X · IP B18 · OOP C · 8d · …") with click-to-jump back;
  - at chance nodes, a 52-card picker where dead cards are disabled. Isomorphic cards are selectable and are
    shown through their representative, with the hand permutation applied.
- **Strategy grid (13×13):**
  - each cell is a stacked horizontal bar of action frequencies, weighted over that class's live combos and
    the acting player's range at the node;
  - one colour per action kind (check/call, bet sizes by size, fold), with a legend;
  - cell opacity proportional to the class's reach.
- **Combo detail** (hover or select a cell): each combo's strategy, EV, equity and reach weight, with
  board-blocked combos greyed out.
- **Range totals:** the share of the acting player's range taking each action, and that action's
  combo-weighted EV.
- **Node values:** each player's EV and equity at the node, and the pot.
- **Views:** strategy (default), EV and equity heat maps; switch between the acting player's range and the
  opponent's range at the node.

### v0.2: PioSolver parity on study features

- **Interactive range editor:** click or drag to paint weights, a weight slider, suit-specific sub-grids,
  and text round-trip with M1's formatter.
- **Hand-category filters and summary:** made hands (pair classes, two pair, sets, …) and draws (flush
  draws, OESD, gutshots, overcards), with strategy and EV per category. This needs a hand-classification
  module.
- **Save and load solved spots:**
  - v1 is the simplest workable format: a spot description plus the cumulative strategy (16-bit
    compression is optional), without regrets;
  - loading rebuilds the tree and allows browsing without solving;
  - the format should be the first step toward the suite's solution schema (§10).
- **Export:** strategy and EV per combo at a node to CSV or the clipboard (PioSolver users rely on this).
- **Range comparison** (OOP vs IP at the node) and **EQR**.
- **Tree editor:** add or remove sizes at individual nodes (PioSolver's add/remove line). M2 currently builds
  trees only from size strings.

### v0.3 and later

- **Node locking:** lock a node's strategy, entirely or per hand class, and re-solve. Engine work: per-node
  lock masks in the regret/strategy update for both backends.
- **Scripting / UPI-style text command interface** shared with the CLI (PLAN M8).
- **Multi-spot batch and aggregate reports:** these belong to the suite and database tooling.

## 4. Architecture

```
app/gui/            Slint app (main.cpp, ui/*.slint, view models)
src/session/        gs::SolveSession: UI-agnostic, no Slint dependency (also usable by the CLI / UPI)
engine (existing)   ActionTree, TreeLayout, Solver {ref, cpu, hybrid}, estimate_memory, M1 ranges/iso
```

**`gs::SolveSession`** (new, core):
- **Configuration:** owns `SpotConfig` → `ActionTree` → `TreeLayout` → `Solver`.
- **Worker:** a worker thread runs `iterate(k)` in batches sized to about 100–200 ms. Between batches it
  serves queued queries and checks exploitability on schedule.
- **Commands:** `build()`, `start(target, max_iters)`, `pause()`, `stop()`, `estimate()`.
- **Progress:** a snapshot struct, either delivered by callback or polled. Mostly lock-free; it is one
  atomically published struct.
- **Queries:** asynchronous. Each takes a path (and cards) and returns a plain value struct. Queries are
  served between iteration batches, so reads of the arena are consistent without locking. When paused or
  finished, they are served immediately.
  - `NodeView`: actor, pot, actions (tokens and labels), per-hand average strategy, per-hand EV / equity /
    reach for both players, and 169-class aggregates.
  - `ChanceView`: dealt, isomorphic and blocked cards.

**GUI:** Slint models (`VecModel`) filled from the query results. 169 cells × ≤ 8 action segments is about
1.4k rectangles, which Slint handles. If profiling disagrees, draw the grid into a pixel buffer.

**Engine gaps the GUI needs.** Items 1–5 are needed for v0.1; their sizes are rough estimates:

1. **Async session** (above). Medium.
2. **Values at any node.** EV and equity per hand at an arbitrary (node, board) for the average strategy.
   This needs the reach at the node (one top-down pass along the path) and the cfv of the subtree below it
   (one evaluation pass). Normalization follows postflop-solver's `expected_values` / `equity`, as
   `root_values()` already does at the root. Medium: the evaluation passes exist inside the best-response
   code.
3. **Isomorphic card navigation.** `Solver::find()` returns nullopt for isomorphic cards. Map such a card to
   its representative's node plus the hand permutation (M1 `HandPermutations`), and apply the permutation to
   every per-hand vector in `NodeView`. Small.
4. **Hand-class aggregation.** 169-class reach-weighted averages, a combo list and blocked flags. Small.
5. **Thread setup next to a GUI.** A pool of 12 user-interactive workers starves other user-interactive
   threads for milliseconds (threading.md §3.6), which would make the UI stutter while solving.
   - Default: GUI sessions use threads = cores − 1 and/or utility QoS during interactive use, plus the
     between-batch query window.
   - Expose a "max performance" toggle.
   - Measure frame times while solving S4 on `hybrid`.
6. **(v0.2)** Save/load, hand categories, tree edits.
7. **(v0.3)** Node locking in both backends, including GPU river kernels that respect locks.

## 5. Plan and effort

Same delivery method as M1–M6: worktrees, an interface contract fixed up front, and an adversarial review
per component.

| Work package | Depends on | Size |
|---|---|---|
| A. `SolveSession` + node values + iso navigation + class aggregation (gaps 1–5), with tests against `root_values()` at the root and `RefSolver` | the engine on main after the M4/M6 merge | ~1 agent-cycle |
| B. Slint app shell: CMake integration, setup panel, tree/memory preview, solve controls, progress, against a mock session | the session interface contract only | ~1 agent-cycle (parallel with A) |
| C. Results browser: navigation, strategy grid, combo detail, values, views | A's interface (mock first) | ~1 agent-cycle (can start after B's shell) |
| D. Integration + polish: real session, responsiveness under `hybrid` load, attribution/about box, packaging (.app bundle) | A, B, C | small |

v0.1 is roughly 3–4 agent-cycles plus a merge. v0.2 is another 2–3, of which hand categories and save/load
are the largest.

## 6. Open decisions

1. **Slint license: resolved.** This is personal, non-commercial software, so GPL-3.0 and Royalty-free both
   impose nothing on private use; their obligations start only when the app is distributed. Revisit only if
   it is ever shared: GPL-3.0 means sharing the source too, and Royalty-free means showing the Slint
   attribution.
   - Toolkit alternatives considered:
     - Dear ImGui (MIT; best for dense custom visuals, fastest iteration);
     - SwiftUI/AppKit (most native);
     - Qt (LGPL; heavy);
     - Tauri (web UI; GTO-Wizard look; more moving parts);
     - wxWidgets.
   - All of them would sit on the same SolveSession API (§4).
2. **Timing:** start now, in parallel with the PoC wrap-up (A and B do not touch the solver internals), or
   after the PoC report.
3. **Visual reference:** PioSolver's colour conventions (fold blue, check/call green, bets red to dark red
   by size) or a palette of our own with the same semantics.
