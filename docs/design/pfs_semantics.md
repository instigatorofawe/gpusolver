# postflop-solver (pfs) solver semantics: independent specification

Source: https://github.com/b-inary/postflop-solver at commit `9d1509f` (a clean clone).
All file and line references are into
that tree. This document was derived only from pfs's own source and from black-box probes (section 8).
It contains no pfs code. pfs is AGPL-3.0, so implement from these formulas and do not copy its code.

Notation:
- `p` is the traversing ("updating") player: 0 = OOP, 1 = IP. `q = p ^ 1` is the opponent.
- `H_p` is the private-hand list of player p. `h`, `o` are hands of p and q.
- `w_p[h]` is the initial range weight (f32, in (0,1]).
- `t` is the 0-based iteration index passed to `solve_step(game, t)`.
- `A` is the number of actions at a node. Per-node arrays are action-major: element `a*|H| + h`.

---

## 0. Data conventions that the math depends on

- **Card id** = `4*rank + suit`, with rank 2..A mapping to 0..12 and suit c,d,h,s mapping to 0..3 (`src/card.rs`, `Card` doc).
- **Private hands** (`Range::get_hands_weights`, `src/range.rs:469`; `init_hands`, `src/game/base.rs:467`):
  every pair (c1 < c2) in lexicographic order of `(c1, c2)` with weight > 0 that does **not** intersect
  the *initial* board (flop, plus turn/river if they are given in `CardConfig`). Hands blocked by the
  initial board are removed from the arrays altogether. Hands blocked by a turn or river dealt later stay
  in the arrays (see 2.4).
- **num_combinations** `N` (f64), from `check_card_config` (`src/game/base.rs:~441`):
  `N = sum over h in H_0, o in H_1 with h ∩ o = ∅ of (f64)w_0[h] * (f64)w_1[o]`.
  This is the total joint weight of disjoint hand pairs given the initial board. Every terminal payoff
  is divided by `N`.
- **same_hand_index[p][h]**: index in `H_q` of the identical two-card hand, or a sentinel if absent
  (`init_card_fields`, `src/game/base.rs:488`). It is used for inclusion-exclusion (2.3).
- **Node amount** (`ActionTree::push_actions`, `src/action_tree.rs:~712`): `amount` is the per-player
  **matched** contribution since the start of the postflop game. A Bet/Raise/AllIn child gets
  `amount + to_call` (the bettor matched the earlier bet, and the new excess is not yet matched). A Call
  child gets `amount + to_call`. A Fold child keeps the parent's `amount`, so the uncalled excess is
  returned. Pot at a terminal: `pot = starting_pot + 2*amount`.
- **Tree after an all-in is called before the river** (`ActionTree::build_tree_recursive`,
  `src/action_tree.rs:486`): calling an all-in on the flop produces chance(turn) → chance(river) →
  showdown terminal. On the turn it produces chance(river) → showdown terminal. No action nodes appear in
  between. The game interpreter's `is_terminal_node()` reports such a node as terminal
  (`node.amount == effective_stack`, `src/game/interpreter.rs:75`), but the solver traverses the two
  chance levels (see 3.4).

---

## 1. Discounted CFR

### 1.1 Driver
`solve` (`src/solver.rs:43`) and `solve_step` (`src/solver.rs:109`):

```
expl = compute_exploitability(game)          # once before any iteration (uniform average strategy)
for t in 0..max_iter:
    if expl <= target: break                 # checked only at the top of the loop
    params = DiscountParams::new(t)
    for p in [0, 1]:                         # alternating: OOP pass first, then IP pass
        solve_recursive(root, p, cfreach = w_q (opponent's initial weights), params)
    if (t+1) % 10 == 0 or t+1 == max_iter: expl = compute_exploitability(game)
finalize(game)
```
- Both passes of iteration t use the same `params(t)`.
- The IP pass (p=1) sees OOP's regrets **already updated** in the same iteration, as in standard
  alternating CFR.
- `solve()` can therefore only stop at a multiple of 10 iterations (or at max_iter). The harness
  `tools/pfs_baseline/profile_flop.rs` calls `solve_step(&game, i)` for i = 0, 1, ..., checks every 10
  iterations itself, and never calls `finalize`.
- Initial state: all regrets and all cumulative-strategy entries are 0 (zero-filled storage,
  `allocate_memory`, `src/game/base.rs:317`). Compressed scales start at 0.

### 1.2 Discount parameters (`DiscountParams::new`, `src/solver.rs:18`)
These are computed in f64 and cast to f32:
```
t_alpha = max(t - 1, 0)
alpha_t = t_alpha^1.5 / (t_alpha^1.5 + 1)           # computed as t_alpha*sqrt(t_alpha)
beta_t  = 0.5                                        # constant
P4(t)   = 0 if t == 0 else 4^floor(log4 t)           # 0,1,1,1,4,...,4,16,...  (nearest power of 4 <= t)
t_gamma = t - P4(t)
gamma_t = (t_gamma / (t_gamma + 1))^3
```
This is DCFR with alpha = 1.5, beta = 0 (factor 0.5), and gamma = **3**, not 2. It has two extra
twists:
- **The alpha index is shifted by one.** Iteration t uses `(t-1)`, so with 1-based iteration
  T = t+1 the exponent base is T-2. In particular `alpha_1 = 0`: the positive regrets accumulated in
  iteration 0 are **wiped** at iteration 1. Negative regrets are halved every iteration.
- **The average strategy restarts at every power of 4.** `gamma_t = 0` for t ∈ {0, 1, 4, 16, 64, 256,
  1024, ...}, so the cumulative strategy is replaced by that iteration's strategy. After that, the
  discount is `((t-P4)/(t-P4+1))^3`.

f32 values:

| t | P4 | alpha_t | gamma_t |
|---|---|---|---|
| 0 | 0 | 0 | 0 |
| 1 | 1 | 0 | 0 |
| 2 | 1 | 0.5 | 0.125 |
| 3 | 1 | 0.7387961 | 0.2962963 |
| 4 | 4 | 0.8386095 | 0 |
| 5 | 4 | 0.8888889 | 0.125 |
| 10 | 4 | 0.9642857 | 0.6297376 |
| 16 | 16 | 0.983078 | 0 |
| 63 | 16 | 0.9979558 | 0.9387931 |
| 64 | 64 | 0.9980042 | 0 |
| 100 | 64 | 0.9989858 | 0.9210905 |
| 256 | 256 | 0.9997545 | 0 |

Weight of iteration s in the average after the last iteration T (for s ≥ the last reset R ≤ T):
`prod_{u=s+1..T} gamma_u`. Iterations before R get weight 0.

### 1.3 Regret matching (`regret_matching`, `src/solver.rs:385`)
For each hand column h:
```
num_a  = max(R[a][h], 0)            # f32; max(x,0) returns 0 for NaN and for -0.0
den    = sum_a num_a                # f32, summed in action order 0..A-1
sigma[a][h] = (den bit-pattern == +0.0) ? 1/A : num_a / den
```
There is no epsilon. The only uniform fallback is an exactly-zero denominator. A positive regret of
1e-30 gives a pure strategy.

### 1.4 One traversal: `solve_recursive(node, p, cfreach)` (`src/solver.rs:136`)
`cfreach` has length `|H_q|`. It holds the opponent's reach × chance probability. **The traverser's own
reach is never tracked or used.** The return value is the counterfactual value vector `v[h]` (length
`|H_p|`).

1. **Terminal** → `evaluate(node, p, cfreach)` (section 2).
2. **Non-chance node with exactly 1 action** → return the child's value unchanged. No storage is
   updated.
3. **Chance node** → section 3.
4. **Node of player p (the traverser)**:
   ```
   cfv[a] = solve_recursive(child a, p, cfreach)          for each a
   sigma  = regret_matching(R)                            # R from before this update
   v[h]   = sum_a sigma[a][h] * cfv[a][h]                 # f32: v = s0*c0; v += s1*c1; ... (no FMA)
   S[a][h] = S[a][h] * gamma_t + sigma[a][h]              # cumulative strategy, NOT reach-weighted
   R[a][h] = (R[a][h] * (R[a][h] sign-bit clear ? alpha_t : beta_t) + cfv[a][h]) - v[h]
   ```
   - The cumulative strategy accumulates the **unweighted** current strategy of each hand. No own-reach
     factor π_p and no iteration weight are applied, only the gamma discount. This differs from textbook
     CFR (8.1 shows that reach-weighting changes the result).
   - The regret discount checks the sign of the **old cumulative** regret. Positive regrets are scaled
     by alpha_t and negative ones by beta_t = 0.5, and then the instantaneous regret `cfv[a] - v` is
     added. In f32 the rounding order is: multiply, add cfv, then subtract v (`sub_slice` runs as a
     separate pass).
   - Instantaneous regrets are not weighted by own reach either. This is standard CFR: counterfactual
     values already contain only opponent and chance reach.
5. **Node of the opponent q**:
   ```
   sigma = regret_matching(R_node)                        # q's current strategy
   v = sum_a solve_recursive(child a, p, cfreach * sigma[a])   # elementwise over q's hands; f32 sum in action order
   ```
   The opponent's regrets and cumulative strategy are not touched in p's pass.

Every node is visited on every iteration: there is no pruning, and zero-reach hands are not skipped
except as a fast path inside terminal sums. Children may run in parallel (rayon, only when the river is
not yet dealt, `enable_parallelization`), but each child writes its own row and the reductions run
sequentially afterwards. Results are bitwise identical for 1 and 8 threads (8.4).

### 1.5 Average strategy (`normalized_strategy`, `src/utility.rs:749`)
`avg[a][h] = S[a][h] / sum_a S[a][h]`. The denominator is summed in f32 in action order. If its bit
pattern is +0.0, the result is `1/A`. This average is used for best response, current EV, finalize,
and `game.strategy()`.

### 1.6 `finalize` (`src/utility.rs:245`)
For p = 0, 1, it runs `compute_cfvalue_recursive(root, p, cfreach = w_q, save = true)`. This is a
traversal under the **average** strategies of both players that also stores counterfactual values:
- At p's action nodes, the per-action cfv rows `cfv[a][h]` are written into storage2. This
  **overwrites the regrets**, so solving cannot continue afterwards.
- At chance nodes whose `cfvalue_storage_player() == p`, the chance-node value is stored. That player
  is the opponent of the player whose action led to the chance node.
- At nodes that start a street (prev action None or Chance), IP's value vector is stored (storage3,
  `has_cfvalues_ip`).
Then the state becomes `Solved` and the interpreter history is replayed. Nothing about the strategy
changes.

---

## 2. Reach and terminal counterfactual values (`evaluate_internal`, `src/game/evaluation.rs:15`)

### 2.1 Initial reach
The root call of p's pass uses `cfreach = w_q` (the opponent's raw range weights, f32). p's own weights
are not used during traversal. They come in only when values are aggregated (`weighted_sum(cfv_p,
w_p)` in 4.1, and in the interpreter).

### 2.2 Payoff constants (per terminal node, f64)
```
pot        = starting_pot + 2*amount            # amount = matched per-player amount (section 0)
half_pot   = pot / 2
rake       = min(pot * rake_rate, rake_cap)     # 0 unless raked (rake.md)
amount_win  = (half_pot - rake) / N
amount_lose = -half_pot / N
```
Payoffs are therefore measured **relative to each player having already put starting_pot/2 into the
pot**. Winning is worth `+starting_pot/2 + amount` and losing `-(starting_pot/2 + amount)`. Without rake
the game is zero-sum, and the "bias" starting_pot/2 per player is subtracted throughout.

### 2.3 Fold terminal (node.player has the fold flag; folder = `node.player & 3`)
`payoff = amount_win` if the folder is q, else `amount_lose`. Let `V_q` be the opponent hands valid on
the node's current board (`valid_indices_flop/turn/river`, which excludes hands intersecting the dealt
turn/river). In f64:
```
S        = sum_{o in V_q} cfreach[o]
M[c]     = sum_{o in V_q, c in o} cfreach[o]          for each card c
for h in V_p (p's hands valid on the board):
    reach_h = S - M[h.c1] - M[h.c2] + cfreach[same_hand_index[h]]   # inclusion-exclusion; same hand subtracted twice
    v[h] = (f32)(payoff * reach_h)
v[h] = 0 for h not in V_p
```
If S == 0, every v is 0.

### 2.4 Showdown terminal, no rake (2-pass sweep)
The hand ranking comes from `hand_strength[pair(turn, river)]`: per player, a list of `(strength,
index)` sorted ascending, holding only hands that do not intersect the 5-card board. Strength is the
hand-evaluator rank + 1. Ties are exactly equal strengths. In f64:
```
win_reach[h]  = sum over o valid, disjoint from h, strength(o) <  strength(h) of cfreach[o]
lose_reach[h] = sum over o valid, disjoint from h, strength(o) >  strength(h) of cfreach[o]
v[h] = (f32)(amount_win * win_reach[h])  then  v[h] += (f32)(amount_lose * lose_reach[h])   # two f32 roundings
```
The disjointness is again handled by inclusion-exclusion on per-card sums, where the per-card sums
cover only the opponent hands already swept (strictly weaker in pass 1, strictly stronger in pass 2).
The identical hand has equal strength, so it is never in either set and needs no correction. **Ties
contribute 0**: no rake, each player gets half_pot back, net 0 relative to the bias.
Hands blocked by the board get v = 0.

### 2.5 Rake (implemented in E15, docs/design/rake.md)
If `rake > 0`, a 3-pass version applies: win `(half_pot - rake)/N`, tie `-rake/2/N` (the
same-hand-corrected tie reach), lose `-half_pot/N`. Fold also uses `half_pot - rake` for the winner.
`is_raked()` requires both `rake_rate > 0` and `rake_cap > 0`. Rake changes the exploitability
formula (4.1).

### 2.6 Card removal summary
- Opponent hands that conflict with the dealt board are excluded **at terminals only** (valid_indices /
  hand_strength). Their cfreach is not zeroed on the way down: at opponent nodes their reach is still
  multiplied by the opponent's strategy, which is uniform for them because their regrets stay 0.
- Opponent hands that conflict with the traverser's hand are removed per hand by inclusion-exclusion.
- The traverser's hands that conflict with the board get cfv 0. Their regrets stay 0, they play
  uniform, and the cumulative strategy collects uniform values. This is harmless, but it does show up in
  `game.strategy()` (the docs call it "undefined").

---

## 3. Chance nodes

### 3.1 Weighting (`solve_recursive`, chance branch, `src/solver.rs:~170`)
```
k = chance_factor(node) = 45 if turn not yet dealt else 44        (src/game/base.rs:54; minus bunching dead cards = 0)
cfreach' = cfreach * (f32)(1.0 / k)          # multiply by f32 reciprocal, not divide
v = sum over the existing children c of solve_recursive(c, p, cfreach')   # summed in f64, child-index order
  + for each isomorphic (skipped) card i: swap_p(row of representative child ref_i)   # added in f64, list order
v = (f32) v
```
Why 45 and 44: for a fixed disjoint pair (h, o), exactly 52 - 3 - 4 = 45 turn cards and 52 - 4 - 4 = 44
river cards are possible. pfs does not divide by the number of children (49 or 48, or fewer after
isomorphism). It divides by the count conditional on both hands. A child card that conflicts with h
gives v[h] = 0 there (2.6), and one that conflicts with o drops o at that child's terminals. So each
(h, o) pair is weighted exactly 1/45 × 1/44 over its compatible runouts. The same scaling is used in
the best-response and cfvalue traversals.

### 3.2 Isomorphism (`CardConfig::isomorphism`, `src/card.rs:~265`)
- Suits s1 and s2 are interchangeable only if **both** ranges are invariant under swapping s1↔s2 over
  all 1326 combos (`Range::is_suit_isomorphic`, `src/range.rs:660`) **and** the board ranksets match:
  - Turn deal (flop game): `flop_rankset[s1] == flop_rankset[s2]`.
  - River deal: in a flop game, the flop ranksets are equal and the ranksets after the turn
    (flop + turn) are equal too. In a turn-start game, only the turn-board ranksets are checked.
- For each suit s1 that has an equivalent lower suit s2, the turn/river cards of suit s1 are **not
  built** as children (`push_chances`, `src/game/base.rs:712`, skips `isomorphism_card_*`).
  `isomorphism_ref` gives the child index of the same-rank card of suit s2.
- `swap_list[s1][p]` is the list of hand index pairs (i, j), with i < j, where hand j is hand i with
  s1↔s2 swapped (`isomorphism_swap_internal`, `src/card.rs:363`). Applying the swaps permutes a value
  vector in place. In p's traversal, the skipped child's value vector equals the representative child's
  vector permuted by `swap_list[...][p]`. This vector is added to the chance sum, and the row is then
  swapped back.
- The representative child is solved with the **unpermuted** opponent reach. This is exact only because
  the reach at the chance node is itself symmetric under s1↔s2: the ranges are symmetric and the board
  above is symmetric. Without isomorphism, results agree to f32 rounding (8.2, 8.3).
- Lookup in the river table: `isomorphism_card_river[turn & 3]` and `isomorphism_swap_river[turn &
  3][card & 3]`. These are keyed by the turn's suit only, which is valid because the equivalent suits
  depend only on which suit the turn added a rank to.
- Only the representative child carries regrets and strategy, so the swapped child effectively
  **shares** the representative's strategy under the permutation.

### 3.3 Node count / ordering
Turn children are cards in ascending id, skipping flop cards and isomorphic cards. River children are
built the same way per turn.

### 3.4 All-in before the river
An all-in that is called on the flop gives chance(45) → chance(44) → showdown. On the turn it gives
chance(44) → showdown. Each level is weighted exactly as in 3.1, and isomorphism applies at both
levels. The showdown uses the 5-card board. There is no closed-form equity shortcut: it is a plain
expectation over runouts, and the payoff uses `amount = effective_stack`. Verified in 8.3.

---

## 4. Best response and exploitability (`src/utility.rs:279-357, 566`)

### 4.1 Definitions
```
cfvBR_p = compute_best_cfv_recursive(root, p, cfreach = w_q)
   - opponent nodes: q plays its AVERAGE strategy (normalized S); values summed over actions
   - p's nodes: elementwise max over actions of the child cfv, per hand (f32 max)
   - chance and terminal: as in sections 2-3 (same 1/45, 1/44, isomorphism)
   - single-action non-chance nodes: pass-through
mes_ev[p]     = (f32) sum_h (f64)w_p[h] * (f64)cfvBR_p[h]          # weighted_sum, f64 accumulate
current_ev[p] = same with compute_cfvalue_recursive (both play the average strategy)
exploitability = (mes_ev[0] + mes_ev[1]) * 0.5                    # in f32, no rake
               = ((mes_ev[0]-cur_ev[0]) + (mes_ev[1]-cur_ev[1])) * 0.5   # if raked
```
- **Units: chips** (the same units as `starting_pot`), as an expectation over the joint distribution
  of disjoint hand pairs weighted by `w_0[h] w_1[o] / N`. Because of the `/N` in every payoff,
  `sum_h w_p[h] cfv_p[h]` is already that expectation.
- Without rake, `current_ev[0] + current_ev[1] = 0`, so the no-rake formula equals
  `((mes0 - cur0) + (mes1 - cur1)) / 2`. That is the **mean** of the two players' best-response gains,
  not the sum.
- The best response is computed against the **average** strategy (normalized cumulative S), not the
  current regret-matching strategy.
- With an empty cumulative strategy (before any iteration), the average is uniform. `solve()` computes
  this value once at t = 0.

### 4.2 "% of pot"
`tools/pfs_baseline/profile_flop.rs` prints `100 * exploitability / starting_pot` with `starting_pot =
tree_config.starting_pot` (55 in that harness). pfs's own `examples/basic.rs` uses the same base:
target = `starting_pot * 0.005` means 0.5% of pot. The base is the pot at the root of the postflop
game. It is not the pot at any later node, and it does not include stacks.

---

## 5. Reported values (interpreter, `src/game/interpreter.rs`)

### 5.1 Interpreter weights
`weights[p]` starts as `w_p`. At an action node with more than one action, `play(a)` multiplies the
acting player's weights by that player's **average** strategy row `a`. Chance plays do not multiply
anything. `assign_zero_weights` (`:1009`) sets to 0 the weights of hands that intersect the dealt
turn/river. It also zeroes hands that collide with every remaining opponent hand (`dead_mask` logic).

### 5.2 `cache_normalized_weights` (`:439`)
Let `B` = the turn/river cards dealt so far (the flop is already excluded from the hand lists). For
each p and each hand h not intersecting B:
```
opp(h) = sum over o not intersecting B, o ∩ h = ∅ of weights[q][o]        # f64 via inclusion-exclusion:
       = Wsum_q - Wminus_q[h.c1] - Wminus_q[h.c2] + weights[q][same_hand_index[h]]
normalized_weights[p][h] = weights[p][h] * (f32)opp(h)                     # f32 product
```
Hands intersecting B get 0. Interpretation: the joint weight of all (h, o) deals consistent with
reaching this node, summed over o. At the root, `sum_h normalized_weights[p][h] = N`.

### 5.3 `expected_values_detail(p)` / `expected_values(p)` (`:713`, `:661`)
Take a raw stored cfv vector `c[h]` for player p at the current node, chosen by node type:
- Terminal: freshly evaluated with `cfreach = weights[q]`.
- Chance node storing p: the stored chance cfv.
- Street-start node and p = IP: storage3.
- p to act: the per-action rows stored by finalize.
- Otherwise: the parent's action row cached during `play`.

The stored cfv already contain `1/N` and the chance factors `1/45` and `1/44` from every chance node
traversed since the root. Then:
```
chance_factor = (45 if the turn was dealt inside the game) * (44 if the river was dealt inside the game)
normalizer    = N * chance_factor          (normalizer = N at a terminal node, because it is re-evaluated without chance scaling)
bias          = max(total_bet[p] - total_bet[q], 0)       # p's uncalled excess bet, if p is the aggressor
EV[h] = 0                                                  if normalized_weights[p][h] == 0 (or the action is Fold, in the detail view)
EV[h] = c[h] * normalizer * (weights[p][h] / normalized_weights[p][h])
        + starting_pot/2 + node.amount + bias              otherwise   (f32 arithmetic)
```
Since `weights[p][h] / normalized_weights[p][h] = 1 / opp(h)`, this works out to:

**EV[h] = E[payoff | p holds h, node reached] + starting_pot/2 + amount + bias**

The expectation is over opponent hands weighted by their reach to this node, under the average
strategies and with card removal. In words, EV is the expected number of chips p collects from the pot
from this point on, treating chips already invested as sunk. At the root, EV is p's equity share of the
starting pot in chips. `expected_values` (p to act) is `sum_a avg_strategy[a][h] * EV_detail[a][h]`. If
p is not the player to act, it is the detail vector itself. Verified at the root and after an OOP bet
(bias = 50) in 8.2.

### 5.4 `equity(p)` (`:602`)
```
tmp[h] = sum over possible remaining boards of f * (sum_{o weaker, valid, disjoint} weights[q][o] - sum_{o stronger, ...} weights[q][o])
         f = 0.5 (river dealt), 0.5/44 per river (turn dealt), 1/(45*44) per unordered (turn, river) pair (flop)
equity[h] = tmp[h] * weights[p][h] / normalized_weights[p][h] + 0.5     (0 if normalized weight is 0)
          = P(win) + 0.5 * P(tie)   against the opponent's current reach-weighted range, all-in to the river
```
Equity uses the opponent's interpreter weights, not the strategy beyond this node. It is a pure
showdown equity.

### 5.5 Range-weighted game value
`compute_average(values, normalized_weights[p])` (`src/utility.rs:62`) gives
`sum_h nw[h]*EV[h] / sum_h nw[h]` (f64 accumulate). At the root this equals
`starting_pot/2 + current_ev[p]`, verified to 1e-6 in 8.2. Without rake, the root average EVs of OOP and
IP sum to `starting_pot`. Use `normalized_weights`, not raw weights: the normalized weights carry the
card-removal-correct joint probability.

---

## 6. Numeric details that affect agreement

- **Storage precision:** regrets, cumulative strategy and cfvalues are f32 (uncompressed) or 16-bit
  (compressed). Reach vectors and cfv vectors are f32.
- **f64 accumulators** are used only in:
  - Terminal evaluation: the opponent reach sums S and M[52] in f64, `payoff*reach` in f64 and then cast
    to f32. In the no-rake showdown, the win and lose parts are cast separately and added in f32.
  - Chance-node sums over children, including isomorphic children, cast to f32 at the end.
  - `weighted_sum` / `compute_average` (EV, exploitability aggregation).
  - `cache_normalized_weights` opponent sums.
  - `N`, the payoff constants, and the DCFR parameters, which are computed in f64 and cast to f32.

  Everything else is f32.
- **Fixed summation orders:**
  - Action sums (`fma_slices`, `sum_slices`) run sequentially in action index order: `d = x0*y0; d +=
    x1*y1; ...`.
  - Rust never contracts `a*b+c` into an FMA. A C++ build on clang/arm64 uses `-ffp-contract=on` by
    default and **will** fuse `R*coef + cfv` or `s*c + d` inside one expression. Use
    `-ffp-contract=off`, or `#pragma clang fp contract(off)` on reference code, if you want
    bit-level agreement. Metal uses fast-math by default.
  - Terminal sweep order (ascending or descending strength), chance-child order (ascending card id,
    then the isomorphic list).
- **The chance scale is multiplied, not divided:** `cfreach * (f32)(1/45)`.
- **Uniform fallbacks** trigger only on an exactly-zero f32 denominator (bit test `to_bits()==0`).
- **Regret sign test** uses the sign bit of the *old* cumulative regret (`is_sign_positive`): +0.0
  takes alpha and -0.0 takes beta. This makes no numeric difference.
- **Indifferent hands are rounding-sensitive.** When all actions of a hand have the same value
  mathematically, `cfv_a - v` is ±ulp noise. Regret matching then turns that noise into an arbitrary
  pure strategy, which can move the opponent's best response, and so the exploitability, by a visible
  amount at early iterations. Observed: 1.7e-3 chips (4e-5 relative) at t = 3 in a flop probe, while
  current EVs agreed to 1e-6, and the discrepancy had gone by t = 5 (8.3). Expect exact agreement only
  up to this kind of noise.
- **Compressed mode** (`allocate_memory(true)`; `src/solver.rs:~235`, `encode_*_slice`
  `src/utility.rs:207/219`). Each node has **one scale per array**, covering all actions × hands.
  - Cumulative strategy (u16):
    - decoded `S = u * (gamma_t * scale_S / 65535)`, with the gamma discount folded into the decoder;
    - `S_new = sigma + S_decoded`;
    - `scale_S = max(S_new)`;
    - `u = trunc(S_new * 65535/scale + 0.49999997)`.
  - Regrets (i16):
    - decoded `R = i * (alpha_t or beta_t) * scale_R / 32767`, choosing alpha for `i >= 0`;
    - `R_new = cfv_a + R_decoded - v`;
    - `scale_R = max|R_new|`;
    - `i = round(R_new * 32767/scale)`, rounding half away from zero.
  - Regret matching uses the raw integers: `max(i,0) as f32`, where the scale cancels. The average
    strategy uses the raw u16 values.
  - Effect: hands whose regrets are below about `scale/65534` of the node's largest regret quantize to
    0, so they play uniform, or pure if only one action is nonzero.
  - Finalize stores cfvalues as i16 with their own scale.
  - Observed exploitability difference against f32 on a small river spot: below 0.1% at 10 to 100
    iterations, and +7.6% at 200 iterations (3.26e-3 vs 3.03e-3 chips, pot 100).
- **Node locking:** `locking_strategy` overrides σ for locked hands, and the locked entries are zeroed
  in the compressed path. This is not relevant to us.
- **Bunching:** a separate O(n²) evaluator applies only if `set_bunching_effect` was called, and it
  changes `N` and the chance factors. This is not relevant to us.

---

## 7. Formula summary (reimplementation checklist)

```
init:  R = 0, S = 0 (all nodes); N = sum_{disjoint (h,o)} w0[h] w1[o]
for t = 0,1,2,...:
  a = max(t-1,0)^1.5 / (max(t-1,0)^1.5 + 1);  b = 0.5;  g = ((t-P4(t))/(t-P4(t)+1))^3
  for p in (0, 1):
    cfr(root, p, reach = w_{1-p})
cfr(node, p, r):
  terminal: fold -> ±(starting_pot/2 + amount)/N * sum_{o valid, o∩h=∅} r[o]
            showdown -> (starting_pot/2+amount)/N * (sum_{weaker o} r[o] - sum_{stronger o} r[o]); ties 0
  chance:   sum_children cfr(child, p, r/45 or r/44)   (+ suit-swapped copies for isomorphic cards)
  p's node: σ = RM(R); v = Σ σ cfv_a; S = g*S + σ; R = (R>=0 ? a : b)*R + cfv_a - v
  q's node: σ = RM(R_q); v = Σ_a cfr(child_a, p, r ⊙ σ_a)
exploitability = ½ Σ_p Σ_h w_p[h] * BR_p[h]   (BR against normalized S; chips; "% pot" = /starting_pot)
```

---

## 8. Black-box verification (probes under `/private/tmp/claude-501/s/590796259784/scratchpad/audit/probe/`)

`pfs/examples/audit_probe.rs` (scratch only) builds a small game and dumps hands, weights and the
action tree. At selected iterations it dumps `compute_exploitability`, `compute_mes_ev`,
`compute_current_ev` and the root average strategy. After `finalize` it dumps the root and one child's
normalized weights, EV and equity. `probe/ref.py` is an independent float64 Python implementation
of this spec. It has its own 7-card evaluator, no isomorphism, and explicit enumeration of every
chance card.

All probes use pot 100, stack 100 (60 for the flop probes), one bet size, no raises, and ranges with
fractional weights:

| # | Spot | What it checks | Result vs pfs |
|---|---|---|---|
| 8.1 | River KsKh7c2d4s, 40 iterations | DCFR schedule, unweighted average, alternation, payoffs, exploitability | max abs diff in exploitability/mes/cur EV ≤ 1.3e-5 (relative ≤ 9e-7); root strategy ≤ 9e-7 |
| 8.1 | Same, with variants | alpha with t instead of t-1; no gamma reset; gamma exponent 2; own-reach-weighted average | all diverge: exploitability at t=10 is 2.32 / 1.35 / 1.55 / 1.99 vs pfs 2.03 |
| 8.2 | Same river | root EV, normalized weights, equity; EV after OOP Bet(50) (bias = 50 for OOP) | EV ≤ 1.5e-5, NW exact, equity ≤ 3e-8; child EV ≤ 1.4e-5 |
| 8.2 | Turn KsKh7c2d, 20 iterations | /44 chance factor, river isomorphism on h~s | all ≤ 5e-5 abs |
| 8.3 | Flop Ks9h7c, all-in 60 into 100 | chance → chance → showdown after an all-in | matches ≤ 5e-6, except t=3 BR (1.7e-3, see section 6) |
| 8.3 | Monotone flop Ks9s7s | turn isomorphism (c~d~h) | see note below |
| 8.4 | Flop probe, RAYON_NUM_THREADS 1 vs 8 | determinism | outputs byte-identical |

Note for 8.3, monotone flop: pfs builds only the spade turns plus one representative per rank for the
c/d/h turns, while the reference enumerates all 49 turns explicitly. Exploitability, mes and current EV
agree to at most 3.4e-6 abs at t = 0, 2 and 5. The root strategy agrees to 1.1e-7, root EV to 5e-6, and
the EV after OOP's check to 1.9e-5. This confirms the swap-list semantics in 3.2.

Reproduce:
`cd /private/tmp/claude-501/s/590796259784/scratchpad/audit && BOARD=KsKh7c2d4s target/release/examples/audit_probe > probe/river.txt && python3 -I probe/ref.py probe/river.txt`.
The pfs build uses `RUSTFLAGS="-A dangerous_implicit_autorefs" CARGO_TARGET_DIR=.../audit/target cargo build --release --no-default-features --features rayon --example audit_probe`.
Use `BOARD=... STACK=60 BET=100% OOP=... IP=... ITERS=5 DUMP_ITERS=0,2,5` for the flop probes.

