# PioSolver UX research: the gold standard to emulate

Status: research input for the SwiftUI GUI design (2026-12-05). All descriptions of PioSolver's interface are in
our own words. No PioSolver text, images, or layouts are copied verbatim, and nothing here comes from AGPL code.

## How to read this report

**Evidence levels.** Every claim carries one of these tags:
- **[S#]**: stated in a cited source (list at the end). PioSolver's own documentation and release notes are
  S1 to S13. Third-party reviews and tutorials are S14 and up.
- **[GK]**: general familiarity with PioViewer, from screenshots and tutorial videos that were not re-checked
  in this session. These are plausible but **unverified**. Confirm them against a PioSolver Free install (it
  runs under a Windows VM or Parallels) before treating them as a spec.

**Product names.** PioSOLVER is the solver engine, a console process that speaks the text protocol "UPI".
PioVIEWER is the Windows .NET GUI that drives it over UPI [S1][S5]. Here "Pio" means the pair.

**Caveat about the official docs.** Pio's online manual covers four areas in depth: tree-building options,
node locking, the meaning of numbers, and saving [S2–S4][S6]. Its browser and range explorer are explained
mostly through videos, Discord and release notes, which is why some layout details below are [GK].

---

## 1. Overall window layout and screen relationships

### 1.1 Main screens

PioViewer is one main window with top-level **tabs** and a menu bar. The core workflow uses two tabs:

1. **"Tree building and calculation"**: set up the spot (ranges, board, pot, stack, bet sizes), build the
   tree, run the solver and watch progress. The flow is:
   - choose a sample or saved configuration, or make your own;
   - click **Build tree**;
   - when the right-hand status says the build succeeded, click **Go**;
   - watch the periodic progress messages;
   - click **Stop** when accurate enough [S1].
2. **"Browser"**: a **tree view at the top** for navigating, a central hand grid, and **buttons on the right**
   that choose what is shown (strategy, EV, ranges, and so on) [S1][S15][S16].

Secondary tools are opened from menus or hotkeys. Since 3.3 most of them are dockable **plugins/panels** in the
browser layout:
- **Range Explorer**: range composition by hand class, EV per action per hand. It also works as a standalone
  equity calculator [S7][S15].
- **Hotness / runout report**: per turn or river card strategy and EV. Hotkey Ctrl+H in older versions [S19].
- **Aggregation reports**: across many flops (V3 flop aggregation plugin since 3.9) [S7][S11].
- **Node locking** window [S3].
- **GTO Trainer**: Ctrl+T [S16]. Since 3.8 it can show as tabs in the main view [S10].
- **Job queue / script generation** for batch solves [S19][S21].
- **PioViewer console**: type raw UPI commands [S7].

### 1.2 Menu structure (3.12, task-oriented)

The 3.12 menu bar is **File, Favorites, View, Navigate, Tree, Solver, Analysis, Trainer, Settings, Help** [S12]:
- the old catch-all "Tools" menu was dissolved;
- rarely used items moved into a per-menu "Legacy" submenu;
- labels are short, with longer explanations in tooltips;
- a "Classic" menu layout is still available;
- shortcuts and favorites work in both layouts.

**Lesson:** Pio itself found its menu sprawl a problem and reorganized it by task.

### 1.3 Browser layout evolution (most relevant for us)

- **3.3, "new browser layout"** [S8]: rich and customizable. It merged the old browser and the Range
  Explorer into one interactive view.
- **3.5, double grid** [S9]: OOP and IP grids side by side in the browser.
- **3.8** [S10]: default plugins can be set for 2-grid layouts.
- **3.12, adaptive layout** [S12]:
  - the browser switches between a large and a small layout as the window is resized, keeping the selected
    tab;
  - the small layout splits into two tabs: (a) grid + strategy + action buttons + zoom, and (b) graph + Range
    Explorer side by side;
  - splitter positions persist across layout switches and restarts;
  - minimum window sizes are lower for small and HiDPI screens.
- **Settings > Appearance** (3.12) [S12]:
  - "Browser layout" sits at the top;
  - the "Data presentation" settings tabs were merged into one;
  - a "Legacy" tab keeps the old-style views.
- **3.7** [S13]: the Tree Browser can optionally show the last visited node first. Separate settings control
  which tab and which plugins open after loading a file, and open plugins can persist across file loads.

### 1.4 How the screens relate

```
 [Tree building & calculation] --Build tree--> (tree in memory) --Go/Stop--> (solved tree)
          ^      |                                                        |
          |      +--Save config / Copy config to clipboard                 +--> [Browser] <--> plugins:
          |                                                                     Range Explorer, Hotness/
     File > Load config / Load tree (.cfr) ------------------------------------> runouts, Graph, Node lock,
                                                                                Aggregation, Trainer
```

Loading a saved `.cfr` tree skips setup and goes straight to browsing [S6].

### 1.5 ASCII sketch: Tree building and calculation tab (own rendering, [GK] layout)

```
+------------------------------------------------------------------------------------------------+
| File Favorites View Navigate Tree Solver Analysis Trainer Settings Help                        |
| [Tree building & calculation] [Browser] [Trainer]                                              |
+----------------------------------+-------------------------------------+-----------------------+
| RANGES                           | BET SIZES            OOP      IP    | [Load config][Save]   |
|  OOP [ text ......... ] [Edit]   |  Flop   bet      [ 33,75 ][ 33,75 ]  | [Copy to clipboard]   |
|  IP  [ text ......... ] [Edit]   |         raise    [ 3x    ][ 3x    ]  |                       |
| BOARD  [Ks][7d][2c] [ ] [ ]      |         donk     [       ]           | [Estimate tree size]  |
| POT [ 60 ]  EFF STACK [ 970 ]    |  Turn   bet/raise/donk ...           | [Build tree]          |
|                                  |  River  bet/raise/donk ...           | [Go]   [Stop]         |
| OPTIONS                          | [x] Add all-in  threshold [ 150 ]%   | Accuracy [0.3]% pot   |
|  All-in threshold [ 67 ]% stack  | [ ] Don't 3-bet                      | Threads  [ 12 ]       |
|  Merging threshold [ .. ]        | Cap [ 4 ]   Min bet [ ]c             |                       |
|  Force flop actions ...          | Use one size after a raise [ .. ]    | STATUS / LOG          |
|  Add/remove lines [visual editor]|                                     |  Build tree OK!       |
|                                  |                                     |  mem est: 3.1 GB      |
|                                  |                                     |  t=42s  explo 0.8%pot |
+----------------------------------+-------------------------------------+-----------------------+
```

### 1.6 ASCII sketch: Browser, large layout with double grid (own rendering, [GK] layout)

```
+------------------------------------------------------------------------------------------------+
| TREE VIEW / LINE:  Root(OOP) > Check > IP: [Check] [Bet 20] [Bet 45] [All-in]  | Ks7d2c  Pot 60  |
|   (each node = box with its actions; click an action to go down; click earlier box to go back)  |
|   turn/river chance node -> card picker (52 cards, dead/iso greyed)                             |
+---------------------------------------+---------------------------------------+----------------+
| OOP GRID (13x13)                      | IP GRID (13x13)                       | VIEW BUTTONS   |
|  AA  AKs AQs ...                      |  AA  AKs AQs ...                      | [Strategy]     |
|  each cell: vertical colour bands     |                                       | [Strategy+EV]  |
|  = action freqs; filled height or     |                                       | [EV] [Equity]  |
|  opacity = weight in range            |                                       | [Range OOP/IP] |
|                                       |                                       | [Compare EV]   |
+---------------------------------------+---------------------------------------+ [Hotness]      |
| ACTION SUMMARY: Check 58% | Bet20 30% | Bet45 12%   (range-level bar + EV)    | Filters:       |
+---------------------------------------+---------------------------------------+  suits, action,|
| COMBO DETAIL (hovered cell):  AhKh ##### EV 41.2  AdKd ### ...                | categories     |
| RANGE EXPLORER / categories: sets 3% | top pair 18% | FD 9% | ... per action  |                |
+------------------------------------------------------------------------------------------------+
```

---

## 2. Spot setup

### 2.1 Ranges and the range editor

**Entry points [S15][S1][S7]**
- Each player (OOP and IP) has a text field plus a button that opens the "standard range selector".
- Ranges can be saved, organized in folders (the `Ranges` folder) and shared [S1][S7].

**Range editor features**
- **13×13 grid with click and drag painting.** It is the familiar PokerStove/Flopzilla/Equilab convention
  that reviewers call "intuitive" [S15].
- **Weights:** arbitrary per-hand weights [S7]. Pio's text syntax writes a weight as `AKs:0.5` [GK]. UPI
  carries a range as 1,326 floats in a fixed hand order [S5].
- **Suit selection:** restrict to specific suits or combinations [S15]. The browser also lets you view
  individual suited combos instead of hand classes [S7].
- **Presets and import:** predefined ranges plus import or save from file [S15].
- **Invert range:** useful for building 3-bet and calling ranges [S7].
- **Expression box:** a text box that selects hands with a small expression language. The node-locking
  window shares this selection machinery [S3]. Board filter expressions use x/y/z rank variables [S11].
- Pio does not know which player was the preflop raiser [S15]. Ranges are just OOP and IP.

**Our design notes**
- Make paste the first-class path: accept Pio, GTO+ and postflop-solver text, plus clipboard ranges from
  common tools.
- Keep a preset library with folders and tags, and show a live combo count and % of hands.
- The tedium of entering ranges is a recurring complaint [S23], so a good importer pays off.

### 2.2 Board, pot and stacks

- **Board:** 3–5 cards; 4 or 5 cards give a turn or river solve [S15][S1].
- **Pot and effective stack** are set in chips. UPI splits the starting pot into OOP, IP and dead
  contributions [S5].
- **Rake:** a fraction of the final pot plus a cap [S5].

### 2.3 Tree builder (bet sizes)

This is the most thoroughly documented part [S2][S4].

**Model**
- The tree is a list of betting lines.
- Sizes apply to a line regardless of the runout. Pio cannot use per-card sizes.

**Size grid**
- One cell per **street (Flop/Turn/River) × player (OOP/IP) × kind (bet, raise, OOP donk)**.
- Each cell holds a comma-separated list of expressions.

**Size expressions**

| Expression | Meaning |
|---|---|
| `40` | % of pot |
| `20c` | fixed chips |
| `e` | geometric size |
| `a` | always add an all-in |
| `3x` | raises only: multiple of the bet faced (2x is the minimum raise) |

The geometric size `e` splits the remaining stack into equal-fraction bets over the remaining streets, with a
configurable count. On the river it equals all-in.

**Options**

| Option | Behaviour |
|---|---|
| "Add all-in" checkbox | Adds an all-in only where at least one size already exists, and only above a threshold. |
| "All-in threshold" | Converts a bet that would commit more than X% of the starting stack to an all-in. |
| "Don't 3-bet" | Removes IP's re-raise in the line check, bet, raise. |
| Minimum bet in chips | Smaller bets are raised to this minimum. |
| Max spread | For spread-limit games. |
| "Use only one bet/raise size if there was a raise before" | Replacement size lists for re-raised lines, to prune the tree. |
| Merging bet sizes | Among sizes within a threshold of each other, keeps only the largest. |
| Force flop actions | "Force OOP bet" removes OOP's check. "Force OOP check / IP bet" removes OOP's bet and IP's check. |
| Betting cap | Bets per street. In NL mode the last allowed bet becomes all-in; in limit mode only a call follows. |
| Add / remove lines | Text fields for extra or removed lines. The manual recommends the graphical "visual editor" instead. |

Up to **16 actions** per decision node since 3.12 (previously 10) [S12].

**Visual line editor [S2][GK]**
- Shows the tree as clickable nodes.
- Lets you add a size at one specific node, or delete a branch, without editing the global size strings.

**Memory feedback**
- An "Estimate tree size" button checks RAM before building [S15].
- Changing options shows the RAM requirement [S7][S17].
- UPI `estimate_schematic_tree` prints a human-readable estimate [S5].

**Sharing**
- Tree configurations are copied to the clipboard as text, to paste in chat or forums.
- The FAQ asks users to attach this text to bug reports [S7][S18].
- Configurations are saved in the `TreeBuilding` folder [S1].
- 3.5 added "betsize-only configs", which apply one sizing scheme to many subtrees [S9].

**Size-level rounding (post-solve)**
- Strategies can be rounded to human-friendly steps such as 0/25/50/75/100%, per street or for the whole tree
  [S7].
- UPI: `round_up_to` [S5].

### 2.4 Solver settings

| Setting | Detail |
|---|---|
| **Accuracy** (stop target) | In chips or as a fraction of the pot. The UPI default of 0 means never stop [S5]. Pio's author describes quality as exploitability, e.g. solving to about 1bb/100 [S26]. Tutorials commonly suggest stopping below about 0.5–1% of pot [GK]. |
| **Threads** | Up to 16 in Pro and 64 in Edge [S21]. Users are told fewer threads lowers CPU heat at little cost [S26]. |
| **Isomorphism** | On for flop, off for turn by default (UPI `set_isomorphism`) [S5]. |
| **Info frequency** | How often progress strings are emitted (UPI `set_info_freq`) [S5]. |
| **Recalc accuracy** | Accuracy used when re-solving the missing streets of small saves [S7]. |

---

## 3. Running the solver

**Controls**
- **Go** starts the solve and **Stop** ends it.
- The solver stops by itself when the target is reached, with a status line such as "stopped (required
  accuracy reached)" [S1][S16].
- A saved tree can be loaded and solved further [S1].

**Progress display**
- A text log/status pane, not a chart [S1].
- Messages arrive about once a minute on flop spots and every few seconds on turn and river spots [S1].
- The summary (UPI `calc_results`) holds running time, EV OOP, EV IP, OOP MES, IP MES and "exploitable for"
  [S5].
- Exploitability = ((MES_OOP − EV_OOP) + (MES_IP − EV_IP)) / 2 [S4].
- **Gap:** no built-in graph of exploitability over time is documented. A sparkline is an easy improvement.

**Saving** (all saves are `.cfr`) [S6][S12]

| Save type | Contents | Notes |
|---|---|---|
| Full | Everything; can resume solving | Large; compressed by default since 3.10 |
| Small (`no_rivers`) | Rivers dropped | Recomputed in about 200 ms when browsed [S7] |
| Very small (`no_turns`) | Turns dropped | |

- 3.12 halved small and very small saves again, and added "File > Convert saves" for whole folders [S12].
- **Fast load mode:** reads parts of the tree from disk on demand. Some operations ("Show all lines", "Show
  line frequency", solve, node lock) ask to load everything first. The modes are Full, Fast and Auto [S6].
- **Re-solving small saves:** not fully deterministic, slower on rarely reached lines, and node locking is
  limited [S6].
- Since 3.12, re-solves longer than 0.5 s show a progress window with elapsed time, so the viewer does not
  look frozen [S12].

**Batch / job queue**
- Queue many boards or flop subsets to run overnight [S7][S21].
- The script generation panel offers random flops, preflop-weighted subsets or all 22,100 flops, an accuracy,
  a save size, an output folder and an optional pause between solves [S19].

---

## 4. Results browser

### 4.1 Tree navigation

**Tree view and line**
- A tree view sits at the top of the browser [S1][S16]. It works like a breadcrumb: each decision node is a
  box listing its actions.
- Clicking an action descends. Clicking an earlier node returns to it.
- The current line is also shown as text in Pio's node-ID form [GK].

**Node IDs (UPI) [S5]**
- Root `r`, then colon-separated actions: `r:0:c:b30:...`.
  - `c` is check or call;
  - `bN` is a bet or raise **to a cumulative amount N** in chips;
  - `f` is fold.
- Cards appear inline: `r:0:c:c:5h:b120`.
- `?` stands for "the first runout" in line templates.

**Chance nodes**
- After the turn or river is dealt, the user picks the card from a card picker [GK].
- **Vertical browsing:** **Ctrl+Up/Down** steps the runout card's rank and **Ctrl+Left/Right** its suit,
  keeping the same line and view. This is the most praised navigation feature [S7][S19].

**Settings and extras**
- Refresh the view on hover or only on click [S7].
- "Show all lines" and "Show line frequency" give a frequency overlay of how often each line is reached [S6].
- Favorites save nodes or spots for quick access [S12].
- A **PioViewer URI protocol** links into a spot or node from outside the app [S2b].

### 4.2 Strategy view (13×13 grid)

**Strategy button**
- Each cell aggregates the hand class's combos at the current node for the acting player.
- The cell is split into **coloured segments proportional to action frequencies** [S16][S22].
- The cell's filled area or opacity reflects how much of the class is still in range. Classes not in range
  are empty or grey, and a toggle shows or hides "folded combos" [S16][GK].

**Strategy + EV**
- Adds the EV of each action per hand class, so you can see how close the alternatives are.
- Tutorials call it the single most useful view: check EV gaps before reading frequencies [S19].

**Hover and frequency semantics**
- Hovering a hand shows its per-combo breakdown and stats [S16][S17].
- Hovering an action square shows both the **combo-weighted** and the **real**, card-removal-adjusted,
  frequency. A setting picks the default [S4].
- **Holding Alt** freezes the hover detail panel, so you can move the mouse to it [S3].

**Colours**
- The commonly reported defaults: **green = check/call, red/orange = bet/raise (darker = larger), blue =
  fold** [S24][GK].
- Since 3.8, users can customize the colours of individual bet and raise sizes [S10].
- The colour scheme and "strategy display style" are user settings [S7].

**Action summary**
- A range-level bar shows the whole range's frequency per action, plus each action's EV [S3][GK].

### 4.3 Hand and combo detail

- **Suit-specific values:** each individual combo (AhKh, AdKd, ...) has its own strategy and EV, not only
  hand classes such as AKs [S7].
- A detail panel or table for the hovered or selected class shows per-combo bars, EV, equity and weight [GK].
- In the browser, imported hand histories are marked with the EV lost per mistake [S16].

### 4.4 EV, equity and EQR views; ranges at the node

**Value views**
- EV, Equity and Range buttons recolour the grid as a heat map; Range can be shown for either player [S1][S7].
- With the double grid, OOP and IP are shown side by side [S9].
- **EV units:** % of pot or absolute chips. The default convention is "fold is always 0" [S7].
- Range Explorer offers "EV rescaled", which treats the pot as 100 [S22].

**How the numbers are defined [S4]**
- Equity counts **matchups**, which include card removal and weights.
- EV is per hand, averaged over matchups.
- Both combo counts and real frequencies are explained, and users do confuse them. Label them clearly.

**EQR**
- Not a named view in Pio's docs. It is derivable as EV / (equity × pot).
- We should offer EQR explicitly. GTO Wizard popularized it, and it is in our PLAN §9.

### 4.5 Filters, hand categories and blockers

**Range Explorer [S7][S15][S19]**
- Breaks a range at a node into **made-hand** and **draw** categories, by action.
- Pio's own category vocabulary (UPI `show_category_names`) [S5]:
  - made hands: nothing, king high, ace high, pair classes, two pair, sets/trips, straights, flushes, full
    houses, quads, straight flush;
  - draws: no draw, 4-out straight draw, 8-out straight draw, flush draw, combo draw.
- Answers questions such as "how many sets/flushes/air does each range have and what does each do".
- Shows EV per action per hand.

**Filters**
- Betting filters and **suit filters** narrow the grid to particular holdings [S22].
- The Hotness grid gained equity filters in 3.7 [S13].

**Blockers**
- Not a named Pio feature in the sources. Pio users read blockers per combo with suit-specific display [GK].
- We should add an explicit "blockers / unblockers" panel. GTO Wizard has popularized one.

### 4.6 Compare views

**Hotness / runout comparison**
- Turn or river cards in one view, colour-coded by a chosen metric: strategy frequency per size, EV or
  equity [S19][S22].
- Example finding: on one board a high heart turn was barrelled small about 15%, while a low brick was
  barrelled big about 55% [S19].
- The graph's width is configurable [S13].

**Other comparisons**
- **Compare EV** across actions with the Strategy+EV view.
- **Double grid** for OOP vs IP side by side.
- **Vertical browsing** to flip quickly between runouts.

### 4.7 Sorting and tables

- Range Explorer and the hand tables are sortable [GK].
- 3.7 made trainer hand histories sortable, with "Total EV mistake" and "Max EV mistake" columns [S13].
- Aggregation tables are sortable by flop and metric (see §5.2).

### 4.8 ASCII sketch: per-combo detail and categories (own rendering)

```
 AKs at node r:0:c (IP to act)               Categories (IP range at node)
 combo  Check  Bet20  Bet45   EV   Eq   W    Made hands      %range  X    B20  B45
 AhKh   ##..   ####   ..      41.2 62  1.0   Top pair TK     12.1    20%  55%  25%
 AdKd   ###.   ###.   #...    39.8 60  1.0   Overpair         4.0    ...
 AcKc   (blocked by board: Kc on board)      Flush draw       9.3    ...
 AsKs   ...                                  Nothing/air     31.0    ...
```

---

## 5. Advanced features

### 5.1 Node locking (interface 2.0) [S3]

**Two operations**
- **Change strategy:** edit the strategy stored at a node.
- **Lock range:**
  - **full lock**: all hands fixed;
  - **combo lock**: selected combos fixed, while the solver keeps optimizing the rest. UPI `combo_lock_node`
    takes a 1,326-entry mask [S5].

**Workflow**
1. Select hands. All are selected by default.
2. Drag the action sliders or type frequencies.
3. Lock some hands, then keep adjusting others.
4. Click "Save and Close". Changes apply to the tree only at this step.
5. Re-solve the rest of the tree.

**Window layout**
- **Top menu:**
  - Util: operations on the selection;
  - Select: opens the selection in Range Explorer;
  - View options: what the 13×13 grid shows;
  - Copy/Paste strategy;
  - Settings.
- **Node info** sits below the top menu.
- **Grid:** highlights selected, locked and unlocked hands. Hovering shows the category detail panel, and
  **Alt** freezes it.
- **Five ways to select:**
  - click the grid or individual combos;
  - the standard range selector;
  - the expression box;
  - Range Explorer;
  - "Clear selection".
  - A criterion limits any of these to locked or unlocked hands.
- **Sliders:** per action, each with a "don't touch this action" checkbox.
- **Strategy bars:** a top bar for the whole range and a smaller bar for the selection. The grid can preview
  "Adjusted strategy".
- **Buttons:** lock all / unlock all at the bottom; lock, unlock and revert-to-original for the selection on
  the right.

**Smart redistribution**
- When an action's frequency rises, the hands with the **smallest EV loss** for that action change first.
- Hands within 1% of pot EV difference are mixed together; the threshold is configurable.
- A request is therefore turned into a plausible, EV-aware strategy rather than a uniform scale-down.

**Interface 1.0**
- Simpler: proportional or fixed adjustment modes.
- "Set strategy and close", with the choice: don't lock / lock all / lock selected combos.

**Constraints**
- Compressed full saves must be rebuilt before locking or rounding [S6].
- Small saves offer limited locking [S6].

**Community view:** GTO Wizard's AI-assisted node locking is praised as faster than Pio's [S23]. Pio's lock is
powerful but takes many clicks [S22].

### 5.2 Aggregated reports (multi-flop) [S7][S11][S20][S25]

**Inputs and results**
- Solve a **flop subset** (from a few dozen to all 1,755 isomorphic flops) with the same tree, via the job
  queue.
- Then run an aggregation over the saves.
- Output: a table with one row per flop and columns for each player's equity and EV, and frequencies per
  action. CSV export is used widely [S25].

**V3 flop aggregation plugin (3.9)**
- An analysis view with aggregated strategy, EV and EQ.
- Grouping by fine board texture or by hand category.
- Board filter expressions; x/y/z express rank relations.
- Example questions it answers:
  - average c-bet on Q-high boards;
  - how AK plays when it misses;
  - where top pair without a draw bets [S11].

**Runout reports** (turn or river aggregation within one solve) cover the Hotness use case [S7].

Reviewers rate aggregation as Pio's most valuable study tool but say it "takes practice to read" [S20].

### 5.3 Scripting / UPI

- **Text protocol**, one command per line [S5].
- **Main commands:**
  - setup: `set_range`, `set_board`, `set_pot`, `set_eff_stack`, `set_rake`;
  - lines: `add_line`, `remove_line`, `force_line`, `clear_lines`;
  - build and settings: `build_tree`, `set_accuracy`, `set_threads`, `set_isomorphism`, `set_info_freq`;
  - solving: `go`, `stop`, `wait_for_solver`;
  - browsing: `show_node`, `show_children`, `show_strategy`, `show_range`, `calc_ev`, `calc_eq`,
    `calc_results`;
  - locking: `lock_node`, `unlock_node`, `combo_lock_node`, `set_strategy`;
  - saving: `dump_tree [full|no_turns|no_rivers]`, `load_tree [full|fast|auto]`;
  - partial work: `solve_partial`, `explo_partial`, `rebuild_tree`;
  - rounding: `round_up_to`.
- **Scripts:** `load_script`, labels, and `skip_if_done` for resumable batches.
- **GUI integration:** the GUI itself is a UPI client. A console inside PioViewer exposes UPI [S7].
- **Logging:** under Tools > Configuration (now Settings) [S18].

### 5.4 Saving and loading

- **Trees:** `.cfr` (see §3).
- **Configurations:** in the `TreeBuilding` folder, also copyable as text.
- **Ranges:** in the `Ranges` folder, with subfolders [S1].
- **Subtree configs:** from any node, spawn a new spot that re-solves only that part at high accuracy in
  seconds [S19]. Most users use this to solve a turn spot precisely.

### 5.5 Keyboard shortcuts (documented)

| Shortcut | Action |
|---|---|
| Ctrl+↑/↓ | Change the runout card's rank (vertical browsing) |
| Ctrl+←/→ | Change the runout card's suit [S7][S19] |
| Ctrl+H | Hotness / runout comparison (older versions) [S19] |
| Ctrl+T | GTO Trainer [S16] |
| Alt (hold) | Freeze the hover detail panel [S3] |

- Shortcuts work in both menu layouts [S12].
- A review criticizes the tree builder for relying on shortcuts "most users won't bother to learn" [S20]. The
  fix is to make shortcuts discoverable (menus, tooltips, a cheat sheet) rather than to drop them.

### 5.6 Copy and export

- Copy and paste a tree configuration as text [S7][S18].
- Copy and paste a strategy in the node-locking window [S3].
- Aggregation report tables export to CSV [S25].
- Raw per-hand data is available through UPI (`show_strategy`, `calc_ev`, `show_range`) [S5].
- Preflop chart editor that exports images [S7].
- Hand-history export: self-play hand histories for a database [S13][S27].

---

## 6. What users praise and criticise

### 6.1 Praised (keep)

- **Power and depth:** custom trees, arbitrary sizes, deep node locking, aggregation reports, scripting.
  Reviewers call it the reference for building custom trees offline [S14][S20][S22].
- **Vertical browsing and Hotness:** comparing runouts quickly [S7][S19].
- **Hover-driven browsing:** "hovering over hand stats speeds up single-tree browsing" [S22].
- **Strategy+EV view:** EV next to frequency is the most useful learning tool [S19].
- **Tree builder:** "powerful and easy to use" [S22] and "simple and smooth" [S17]. Its expression syntax
  (`%`, `c`, `x`, `e`, `a`) is compact and expressive.
- **Shareable configs:** copy and paste of the text config. Reproducible and good for forums and bug
  reports [S7][S18].
- **Save-size choices and fast load** [S6][S7].
- **Configurability:** colours, display style, refresh on hover or click, EV units, layouts and splitters.

### 6.2 Criticised (fix)

- **Steep learning curve; "not a shiny user-friendly toy"; "extremely complicated"** [S15][S22]
  [S20].
  → Use progressive disclosure, sensible presets and good empty states. Show inline explanations of the
  numbers (combo vs real frequency, MES, EQR).
- **Dated look, buttons arranged awkwardly, visuals not modernized since 2018** [S20].
  → Use a native macOS look (SwiftUI) with consistent toolbars and a clear visual hierarchy.
- **Hidden shortcuts** [S20].
  → Show every shortcut in its menu item and add a ⌘/ cheat sheet. A command palette is optional.
- **Tedious range entry and sim setup** [S23].
  → Paste-anything range importer, a preset library, quick spot templates (SRP/3BP × positions), and saved
  tree templates.
- **Windows only.** Mac users run it through Parallels or Boot Camp [S14][S20].
  → Native Apple Silicon is our core advantage.
- **Menu sprawl and many floating windows.** Pio itself moved to task menus in 3.12 and merged views in 3.3
  [S8][S12].
  → Start with a single window, dockable panels and task-oriented menus.
- **Viewer appears frozen during re-solves.** Fixed in Pio 3.12 with a progress window [S12].
  → Never block the UI thread. Show progress for anything over about 200 ms. For our engine, keep worker
  threads off the user-interactive QoS (see threading.md §3.6).
- **Aggregation reports are hard to read** [S20].
  → Add charts (frequency vs flop texture) on top of tables, with click-through to each flop's solve.
- **Clunky trainer** [S20]. Out of scope for now.
- **Huge saves and RAM needs** [S14][S17]. Partly fixed by Pio 3.10/3.12 compression.
  → Our save format should be compact from day one, as suite database blobs.
- **Users confuse combo-weighted and real frequencies** [S4].
  → Label both and default to one clearly, with a toggle.

---

## 7. Prioritised emulation list

The tiers follow our engine's state and docs/design/gui_scope.md, re-targeted to SwiftUI. "Must emulate" means
the same workflow and interaction model, not the same pixels.

### v1 (MVP: solve and browse one spot, Pio-familiar)

1. **Two-mode main window**, "Spot / Solve" and "Browser", in one window with a sidebar or segmented control.
   Pio's tab split is kept as a mental model.
2. **Range input:**
   - text field accepting Pio and postflop-solver syntax, including `:weight`;
   - 13×13 grid editor with click and drag painting and a weight slider;
   - combo count;
   - save and load presets in folders;
   - invert range.
3. **Board picker** for 3–5 cards. **Pot** and **effective stack**.
4. **Size grid:**
   - street × player × {bet, raise, donk};
   - Pio expression syntax: `%` as a bare number, `c`, `x`, `e`, `a`;
   - options: "Add all-in" with its threshold, all-in threshold (% of stack), merging threshold, cap;
   - live tree stats (nodes per street) and a **memory estimate** before building.
5. **Copy and paste the spot config as text**. Pio users expect it, and it is a precursor to the suite's spot
   description.
6. **Solve controls:**
   - Build, Go, Pause/Stop;
   - an accuracy target in % of pot, threads and backend;
   - a live readout (iteration, exploitability % pot, EVs, elapsed time, it/s, memory) **plus an
     exploitability sparkline**, an improvement on Pio's text log;
   - auto-stop at the target.
7. **Browser navigation:**
   - breadcrumb or tree view of the line with action buttons;
   - Pio-like action labels and node-ID text (`r:0:c:b30` style);
   - a runout card picker at chance nodes;
   - **Ctrl+arrow vertical browsing** (⌃ or ⌘ on Mac; pick one and show it in the menu).
8. **Strategy grid:**
   - per-cell stacked action bands with reach-weighted fill;
   - default colours: green check/call, blue fold, red family for bets darkening with size;
   - legend and range-level action summary bar with EVs.
9. **Hover / select combo detail:** per-combo strategy, EV, equity and weight, with blocked combos greyed, and
   **Alt to freeze**.
10. **Strategy+EV view**, plus EV and Equity heat maps. Switch between OOP and IP ranges at the node. EV
    units: chips or % pot.
11. **Save and load solved spots** (first version of the suite solution format). Loading browses without
    solving.

### v2 (Pio parity on study features)

1. **Double grid** (OOP | IP side by side) and resizable, persistent panes, including an adaptive small
   layout.
2. **Range Explorer equivalent:**
   - made-hand and draw categories per action, with frequency and EV;
   - category filters for the grid;
   - suit filters;
   - blockers panel;
   - sortable tables.
3. **Hotness / runout comparison:** next-card grid or table coloured by strategy, EV or equity.
4. **EQR view.** Show combo vs real frequency on hover, with a setting for the default.
5. **Visual tree editor:** add or remove sizes at specific nodes ("add/remove line"). Include Pio's
   "one size after a raise", force flop actions, don't 3-bet, and min bet.
6. **Export:** per-combo strategy and EV for the node to CSV or the clipboard. Copy a grid image.
7. **Strategy rounding** for study.
8. **Subtree re-solve** ("solve from this node at higher accuracy").
9. **Line frequency overlay** (how often each line is reached).
10. **Customizable action and size colours.** Configurable display (refresh on hover or click, dead-hand
    display, EV units).
11. **Favorites / bookmarks** and **deep links** (`gpusolver://...` URL to a spot and node), like Pio's URI
    links. This is the suite browser's link format.

### Later (suite-level)

1. **Node locking 2.0-style:**
   - selection by grid, expression or category;
   - sliders with "don't touch" checks;
   - EV-aware redistribution with a mixing threshold;
   - lock all / selected / revert;
   - "Save and Close", then re-solve.
   - Needs engine lock masks.
2. **Job queue / batch** over flop subsets (the suite's batch pipeline), and **aggregation reports**:
   - per-flop table;
   - grouping by texture or hand category;
   - board filter expressions;
   - charts;
   - click-through to individual solves;
   - CSV.
   - These sit on the shared solution DB.
3. **Text command interface (UPI-like)** shared by the GUI and CLI, plus an in-app console.
4. **Small / partial saves** with on-demand re-solve of dropped streets, and a fast or lazy load.
5. **Trainer**, preflop chart editor and hand-history import with EV-loss markers: GTO-Wizard-browser
   territory.
6. Preflop and multiway engines plug into the same browser through the common engine interface. The grid and
   node views must not assume two players or postflop-only trees: see the next section.

### Design implications for suite expansion (from this research)

**Node addressing and links**
- Adopt **Pio-style action-path node IDs** (`r:0:c:b30:5h:...`) as the canonical address.
- They are readable, script-friendly and fit PLAN §10's "canonical action-path node IDs".
- They also make deep links and favorites trivial.

**Panel architecture**
- Pio's 3.x direction, plugins and dockable panels in one adaptive browser, maps naturally onto a SwiftUI
  module architecture.
- A panel reads a `NodeView` and never touches the engine directly.
- The same panels then serve the HU solve app and the database study browser.

**Engine-neutral views**
- Keep the range grid, the action summary and the category breakdown engine-neutral:
  - actions as a list of `{kind, amount, label, colour}`;
  - players as a list, with HU as the 2-entry case.
- Preflop multiway nodes (all-in or fold rules) then render with the same components.

---

## Sources

PioSolver's own documentation and release notes (behaviour described in our own words):
- S1: PioSOLVER Quick Start Guide: https://piosolver.com/docs/
- S2: User manual, Postflop Tree Building: https://piosolver.com/docs/viewer/postflop_tree_building
- S2b: User manual index (lists the node locking, numbers, saving, URI links and trainer themes pages): https://piosolver.com/docs/viewer/
- S3: User manual, Node Locking interface: https://piosolver.com/docs/viewer/node_locking
- S4: User manual, Meaning of numbers in PioSOLVER: https://piosolver.com/docs/viewer/numbers_in_piosolver
  - The same tree-building, node-locking and numbers text is in the PioSOLVER 2.0 Viewer manual:
    https://piofiles.com/docs/viewer_manual/
- S5: UPI command reference: https://piosolver.com/docs/upi/commands/ (UPI 2.0 flat docs:
  https://piofiles.com/docs/upi_documentation/flat.html)
- S6: User manual, Saving trees: https://piosolver.com/docs/viewer/saving_trees
- S7: Feature Overview: https://piosolver.com/docs/feature_overview
- S8: Blog, PioSOLVER 3.3, new browser layout: https://piosolver.com/blog/2024-07-03-new-browser-layout
- S9: Blog, PioSOLVER 3.5, double grid: https://piosolver.com/blog/2025-03-14-double-grid
- S10: Blog, PioSOLVER 3.8, localization, UI improvements, size colours: https://piosolver.com/blog/2025-09-19-localization
- S11: Blog, PioSOLVER 3.9, flop aggregation reports: https://piosolver.com/blog/2026-02-04-flop-aggregation-reports
- S12: Blog, PioSOLVER 3.12, new menu, smaller saves, adaptive layout: https://piosolver.com/blog/2026-10-28-piosolver-3.12
- S13: Blog, PioSOLVER 3.7, quality of life: https://piosolver.com/blog/2025-08-15-small-qol-update
- S18: PioSOLVER FAQ: https://piosolver.com/docs/faq/
- S21: Product comparison: https://piosolver.com/docs/product_comparison
- S26: Technical details: https://piosolver.com/docs/technical_details
- S27: Blog, PioSOLVER 3.0: https://piosolver.com/blog/2023-10-02-piosolver-3.0
- Video index (not watched in this session; useful for verifying [GK] items): https://piosolver.com/docs/videos

Third-party reviews, tutorials and forums:
- S14: PokerCorner, "PioSOLVER review: GTO study, Pro or Edge?": https://pokercorner.io/en/tools/piosolver
- S15: PokerVIP, "PioSolver poker tool review" (2016): https://www.pokervip.com/strategy-articles/expected-value-ev-calculations/piosolver-poker-tool-review
- S16: HisHands, "PioSolver: How to use": https://handhistorypoker.com/blog/software-en/piosolver-how-to-use/
- S17: ICMIZER, PioSolver review: https://www.icmizer.com/en/blog/piosolver-review/
- S19: "The Ultimate Guide to GTO Poker Solvers: 6 ways to study more efficiently with PioSolver" (2019): https://bitbcash.com/2019/04/02/the-ultimate-guide-to-gto-poker-solvers-6-six-ways-to-study-more-efficiently-with-piosolver/
- S20: VIP-Grinders, "PioSolver Review 2026": https://www.vip-grinders.com/poker-tools/piosolver-review/
- S22: PokerListings, "PioSolver Review for Live Poker": https://www.pokerlistings.com/poker-tools/solvers/piosolver
- S23: LiquidPoker forum, "GTO Wizard vs PIO Solver?": https://www.liquidpoker.net/poker-forum/1177308/GTO_Wizard_vs_POI_Solver_.html
- S24: ElitePokerGuide, "How to Use PioSolver in Real Games" (source of the colour key): https://elitepokerguide.io/how-to-use-piosolver-in-real-games/
- S25: B. Kushigian, "Poker Diaries vol. 2" (PioSOLVER Range Explorer screenshot; aggregation CSV columns): https://bkushigian.github.io/2024/07/06/poker-diaries-volume-2.html

Not usable this session: mypokercoaching.com (HTTP 403) and the 2+2 PioSolver thread (HTTP 403).

## Open verification items (before treating [GK] as spec)

Check these against PioSolver Free under a Windows VM, or against the official videos (S1 quick-start video,
3.3 browser-layout video):
1. Exact browser button set and default colour palette, including how bet sizes map to shades.
2. Whether the grid encodes in-range weight as fill height or as opacity.
3. Exact range-text weight syntax (`AKs:0.5`) and the suit-selector UI.
4. The visual line editor's interaction (how a size is added at one node).
5. The full hotkey list: Pio 3.12 shows shortcuts in its menus.
