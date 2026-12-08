# Exact push/fold charts (M1a)

Exact class-level push/fold equilibria from `pushfold_exact` (MC5; method, checks and measurements in
`docs/design/mc5.md`). Regenerate with `tools/pushfold_ref/make_refs.sh <pushfold_ref> --no-fixtures --charts
docs/charts/pushfold` (about 15 minutes on 16 threads; the three-way tables must be in the gs_equity cache).

**Game:** blinds 0.5/1, no ante, rake-free, equal stacks of 5 to 25 bb in 1 bb steps (the stack is what each
seat has before posting). Each seat either folds or goes all-in; the first all-in can be called or folded to.
Heads-up seats are BB and SB. Three-handed seats are SB, BB and BTN, and the BTN acts first. Values are chip
EV in big blinds per hand. Strategies are given per hand class, as a fraction of the 1,326 combos. All three
files are plain text.

| File | Content |
|---|---|
| `hu.csv`, `hu.txt`, `hu_summary.csv` | heads-up (no third hand, so there is one model) |
| `3max_true_game.*` | three-handed, **true card removal** (the reference: a folded hand's cards are dead, so a pot between the other two uses E2[i, j \| k]) |
| `3max_independent_classes.*` | three-handed, chart convention (a two-player pot uses the heads-up equity and ignores the folded hand; the portfolio's model), for comparison only |
| `compare_portfolio.csv` | the portfolio's CFR+ solutions (e5e558b, 10,000 iterations, evaluated on its own tables) against ours, depth by depth (heads-up, and three-handed in the independent_classes model) |
| `compare_models.csv` | three-handed: independent_classes against true_game, depth by depth |

The two `compare_*.csv` files (from `tools/pushfold_ref/compare_refs.py`) give per pair of files the NashConv
of each, the max |value diff|, the max |range % diff| and where (`at_range`), the max |probability diff| over
all classes and where (`at_p`), and over the classes whose action-value gap is above 1e-3 bb and where
(`at_p_gap`).

* **`<name>.csv`**: one row per depth, decision and action. Columns: `depth_bb`, `position`, `path` (the
  actions before it, `-` at the root, e.g. `F/A1000` = BTN folds, SB all-in for 1,000 chips = 10 bb; 100 chips
  per bb), `action` (`F` fold, `A<chips>` all-in, `C` call), `range_pct` (% of the 1,326 combos), then the
  probability of the action for each of the 169 classes (AA, AKs, AQs, ... in the 13 x 13 grid order: row rank
  A..2, suited above the diagonal, offsuit below).
* **`<name>.txt`**: per depth, the NashConv and the seat values, then each decision's all-in or call range as a
  13 x 13 grid of percentages (`.` = under 0.5 %).
* **`<name>_summary.csv`**: per depth, the NashConv (bb per hand; the sum of every seat's best-response gain,
  so heads-up exploitability is half of it), the iterations and seconds, the seat values and the range % of
  each decision.

**Exploitability:** heads-up NashConv is at most 8.2e-8 bb per hand at every depth (10,000 DCFR
iterations). Three-handed it is at most 1e-7 at every depth; the largest is true_game at 23 bb, 9.8e-8 after
12,500 iterations. The three-handed solver stops at the first check every 500 iterations at or below 1e-7,
with a cap of 30,000 iterations (true_game 23 bb hit the earlier 10,000 cap at 1.4e-7 and was re-solved in
the fix round, docs/design/mc5.md §12). Three seats have no convergence guarantee, but every run converged.

The pushes and calls are a mixed strategy only in a few classes, which are near-indifferent between the
actions. Equilibria are not unique there, so compare values and range %, not single-class frequencies.

Generated on the Linux box (Ryzen 7 9700X, 16 threads), 2026-12-07. sha256 of the committed files is in
docs/design/mc5.md §5.
