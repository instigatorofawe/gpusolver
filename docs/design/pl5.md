# PL5: gs.sol/2 saves and browse-only opens of exact PLO solutions

Package PL5 of the PLO roadmap (plo_scope.md §8.2 row PL5, §4.2.6, §7.2; contracts plo.md §3.3-§3.4, §6.1;
gsol_format.md §1-§8). Branch `pl/pl5` from main 8013fb98, 2026-12-11.

PL4b (pl4.md §11) put the exact heads-up postflop PLO engine `hu_postflop_omaha` behind the API; its saves answer
`kUnsupported` and `isolver solve` needs `--no-save`. PL5 saves those solutions in gs.sol/2 and opens them again for
browsing: river and turn roots in full (Standard), flop roots by default without the river street ("No rivers",
plo_scope.md §7.2), river subgames re-solved on demand when a No rivers file is browsed.

## 1. Scope

| Item | This package | Where |
|---|---|---|
| gs.sol/2 game `hu_postflop_omaha`: header `layout.hand_space`, u32 `hands`, the §4 sections otherwise unchanged, oversize records in their own chunk (plo.md §6.1) | yes | `src/gsol/omaha_sol.{hpp,cpp}` |
| Save modes: Standard (every root), No rivers (turn and flop roots); Full and No turns refused with a message | yes | `OmahaBackend::save` |
| Browse-only open through `solution_open` (NodeView range fields, line, navigate, chance, outline, root EVs and metrics from the file), `probe_solution` memory | yes | `OmahaBackend::open_file`, `src/api/registry.cpp` |
| No rivers files: river subgames re-solved on demand with the ranges that reach them | yes | `src/session/omaha_resolve.cpp` |
| Save As of an opened PLO solution (Standard from a Standard file, No rivers from either) | yes | same |
| CLI: `isolver solve -o` for PLO spots (flop roots default to `--save no-rivers`), `isolver info --open` | yes | `tools/isolver` |
| Estimate: the raw save size per mode in `Estimate::details_json` | yes | `src/spot/omaha_engine.cpp` |
| `OmahaSolver` browse-only storage (cumulative strategy only, chosen streets) | yes (additive option) | `solver_omaha.{hpp,cpp}` |
| File sizes for full-range PLO4 river / turn saves: estimated and measured | yes | §8 |
| PLO spot-key canonicalization (suit permutations of K-card range text, pl4.md §11.9 item 5) | **no**, decision 5 | |
| Library index (Store) rows for PLO files | **no**, decision 6 | |
| Full saves / continuing a PLO solve; per-hand node data (PL6); GUI (PL7) | no | |

Hold'em is untouched: no hold'em writer, reader, golden or fingerprint changes (gate G10).

## 2. Contracts and data formats

### 2.1 The file (gsol_format.md §8.8, added by this package)

A `hu_postflop_omaha` file is gs.sol/2 (`version` 2, the §2 container) with §3's header and §4's sections, and
these differences:

| Key / section | Content |
|---|---|
| `game` | `"hu_postflop_omaha"` (the hold'em reader refuses it: "the hu_postflop_omaha engine opens it") |
| `seats` | 2 |
| `save_mode` | `"standard"` or `"no_rivers"` |
| `spot`, `spot_key` | the normalized PLO gs.spot/2 (`game.variant` plo4 / plo5 / plo6) and its version-3 key as PL4b computes it (no suit canonicalization, decision 5) |
| `provenance` | §3's, `engine` `"hu_postflop_omaha"`, `backend` `"cpu"`, `options` the engine options |
| `layout` | §3's (`hand_order` `"engine"`, `isomorphism` false, `quant` `"u16"`, `boards_fingerprint`) plus **`hand_space`** `{"cards": K, "count": C(52, K), "order": "colex", "variant": "plo4"}` (plo.md §3.3) |
| `tree` | §4.1 unchanged (the `ActionTree` template; pot-limit amounts are ordinary amounts) |
| `hands` | per seat 0 then 1: `u32 n`, `n × u32` colex hand ids **ascending** (the engine's `HandSet` order), `n × f32` initial weights |
| `boards` | §4.3 unchanged: the solver's instances (every card, ascending; a flop root's rivers turn-major) |
| `strategy/<street>` | §4.4 unchanged (u16, largest remainder, presence packing by the instance board, node-major then board); No rivers files have no `strategy/river` |
| `summary/root` | §4.5 unchanged (pot-share EVs, MES, exploitability of the saved solve) |
| `tree_provenance` | optional, §4.6 unchanged |

Chunks: §4.4's rule as written already gives plo.md §6.1's oversize rule: a record that does not fit beside the
open chunk starts one, and a record above 1 MiB stays alone in its chunk. The reader's bound is 64 MiB raw per
chunk (unchanged), so the writer refuses (`kUnsupported`) a save with a record above 64 MiB: (k − 1) × 2 B ×
present hands > 64 MiB, i.e. PLO6 full ranges with 5+ actions (10.7M hands × 4 × 2 B = 86 MB). Hold'em records
are at most 1,326 × 7 × 2 B, so hold'em files never meet the rule.

A No rivers file: header `save_mode` `"no_rivers"`, sections `tree`, `hands`, `boards` (the river instances
included: they name the boards the re-solves run on), `strategy/flop`, `strategy/turn` (as the root has them),
`summary/root` (the full solve's values: rivers included). PL8b adds PLO preflop / blueprint games under other
names (`plo4_preflop`, `plo4_blueprint`); nothing here collides with them.

### 2.2 API and engine behaviour

- `EngineInfo` of `hu_postflop_omaha`: `save_modes` = Standard | No rivers (was 0); `resumable` false.
- Live job, `Solution::capabilities().save_modes`: river roots Standard; turn and flop roots Standard | No rivers.
- `Job::save` / `Solution::save` on a live PLO job: Standard and No rivers write the file atomically (§6 of
  gsol_format.md); Full → `kUnsupported` "Full saves (continuing a solve) are not available for PLO solutions;
  save Standard or No rivers"; No turns → `kUnsupported`; No rivers on a river root → `kUnsupported` "a river root
  has no rivers to leave out: save Standard".
- `solution_open(file)` of a `hu_postflop_omaha` file (`kLoadDefault` and `kLoadBrowseOnly` alike: a PLO file
  always opens browse-only): an `OmahaBackend` in loaded mode. Capabilities: `variants` / `limits` of the spot,
  `exact_values`, `exploitability`, `resumable` false, `save_modes` Standard (Standard files) | No rivers (turn /
  flop roots). Metrics from `summary/root` at its iteration. Queries as the live engine (pl4.md §11.3): navigate,
  line (with line frequencies), node (`seat_combos`, `action_freq`, `action_combos`; `seat_ev` at the root, from
  `summary/root`; `line_freq`, below), chance, outline (composed through the backend), canonical paths. `iterate` / `build` throw
  (JobCore never calls them on an opened solution).
- `probe_solution(file)`: `open_bytes` = `browse_bytes` = the loaded solver's bytes (§3.3), `resumable` false.
- Hold'em entry points (`read_info`, `open_solution`, the Store's indexer) keep refusing the game with `kFormat`.

### 2.3 Estimate

`estimate()` of `hu_postflop_omaha` adds to `details_json`: `"save_bytes": {"hands": B, "no_rivers": B,
"standard": B}`. `standard` / `no_rivers`: the raw `strategy/<street>` payload (u16 values before zstd) of each
mode, exact: per decision node and board instance, (k − 1) × 2 B × the actor's hands that miss the instance board,
counted from per-card and per-card-pair hand counts; `no_rivers` is absent for river roots. `hands` (added in the
review fix pass): the `hands` section, written uncompressed in every mode: 8 B + 8 B per hand of each seat (u32 id,
f32 weight). The strategy payload dominates a large converged save (a full-range turn root's rivers), but not a
small or No rivers file: at full PLO4 river ranges the hands section is 2.85 MB, about 95% of a 3.0 MiB river
file and nearly all of a No rivers turn file (§8.2). A file-size estimate is `hands` plus the compressed strategy
payload plus a few KB of header, tree and boards.

`line_freq` (E9; pre-existing PL4b gap fixed in the review pass): the hold'em navigator's definition, M(state) /
M(root) × the probability of each deal above the state (1 / (52 − board cards − 2K)), with M the joint reach mass
Σ r0[i] r1[j] over hand pairs without a common card (`OmahaSolver::joint_reach_mass`: inclusion-exclusion over the
subset index, the constructor's compatible weights). `node` and `navigate` with `kLineFreq` fill it for live and
opened solutions (before, the facade's hold'em fallback answered 0 for every PLO node).

## 3. Algorithms

### 3.1 Writing (on the job's worker, `OmahaBackend::save`)

`omaha_strategy_section(solver, street)` mirrors `strategy_section` (gsol.cpp) on `OmahaSolver`: for each decision
node of the street in node-id order and each board instance, the actor's average strategy (`average_strategy`),
quantized per present hand (`quantize_u16`), through `chunked_section(1, ...)`. `summary/root` from the solver:
one best response per seat (cached from the last `measure()` when the iteration is the same), the current values
with rake, `root_values()` for the EVs (as `summary_root`). The file is assembled by `save_container` (atomic,
F_FULLFSYNC, rename). Single threaded like the hold'em writer (E7a measured 1.75 s for 110 MB).

### 3.2 Opening

1. `read_omaha_info`: `read_container` (rules 1-3), `game` = `hu_postflop_omaha`, `seats` 2, `save_mode` standard
   or no_rivers, `layout.hand_space` consistent with the spot's variant (`cards`, `count`, `order` colex).
2. The stored spot through `spot::check` (a PLO spot, as `build`); the tree from the `tree` section
   (`load_stored_tree`: fingerprint and round trip); `tree_provenance` when present.
3. The hand sets from the spot's ranges (`omaha_hand_sets`), compared id for id and weight for weight with
   `hands` (`kFormat` "hands section does not match the stored spot's ranges").
4. The memory estimate (§3.3) against the available memory (`kOutOfMemory` above it).
5. `OmahaSolver` with `browse_only` (no regrets, no rank tables, no traversal workspaces) and, for No rivers
   files, no river rows; `boards` compared with the solver's instances; each strategy record decoded (`read_chunked`
   with the presence-packed record sizes) and loaded with `set_average_strategy`.
6. Metrics and root EVs from `summary/root` (no value pass: the solve's own values, not values recomputed from
   quantized strategies; a browse-only solver cannot traverse).

### 3.3 Memory of an open

`OmahaSolver::estimate_browse_bytes(tree, hands, k, store_rivers)` = 4 B × Σ over stored decision instances of k ×
padded(n actor) (the cumulative-strategy rows) + the subset index (needed for `num_combinations` and line
frequencies: M × 4 B per hand + bins) + 72 B per hand of inputs. `probe_solution` computes it from the header and
the `hands` section counts (no range evaluation). Re-solve caches (§3.4) add at most 4 river subgames on top, each
its average strategies (4 B × Σ k × reaching hands of the actor over the river decisions) and ranges (8 B per
reaching hand), freed oldest first; the training solver of a re-solve exists only while it runs.

### 3.4 River re-solve on demand (No rivers files)

A query whose walk reaches a river node of a No rivers solution needs that river subgame's strategy. The
subgame is identified by (river root node, river board instance). Construction:

1. **Ranges**: both seats' reach at the river root (path_state: initial weight × own average strategy along the
   line, 0 for hands touching the river board). Hands with reach > 0 form each seat's `HandSet` (ascending ids:
   a subsequence of the loaded set), weights = reach.
2. **Tree**: the template's subtree below the turn → river chance node, re-rooted with `ActionTree::from_stored`:
   `starting_pot` = the chance node's pot, `effective_stack` = stack − its commitment, `initial_street` river,
   commitments minus the chance node's, other config fields (rake, limit, chip unit) unchanged. Payoffs are the
   same: (pot' / 2 + commit') = (pot + 2c) / 2 + commit − c, and rake depends on the final pot only.
3. **Solve**: `OmahaSolver` on the river board, the open's thread count; iterate in batches of 50 until the
   subgame exploitability is ≤ 0.3% of the river pot or 500 iterations. Deterministic: OmahaSolver's results are
   bitwise independent of the thread count (pl4.md P1), and the stopping test reads its exploitability.
4. **Use**: when the solve ends the subgame keeps each river decision's average strategy (unpadded, k × reaching
   hands of the actor), the subsequence maps and the weights; the training solver (regrets, workspaces, rank
   tables, its thread pool) is freed. A river node's strategy for the loaded hand order is the stored one
   scattered through the subsequence map; hands outside the subgame get 1/k (their reach is 0 there).
5. **Edge cases**: a seat with no reaching hand, or no compatible hand pair → the subgame is unreachable: uniform
   strategies, `seat_combos` 0 (as the live engine shows unreachable nodes). All-in runouts reach river showdowns
   only (no river decisions): nothing to solve.
6. **Cache**: the last 4 subgames (LRU; a lookup by any query counts as a use), guarded by a mutex (queries of an
   opened solution run inline). The mutex covers the cache list and an in-flight map only: a re-solve runs outside
   it (review fix), so `memory_bytes()` (the facade's and the registry's memory polls) and lookups of other rivers
   do not wait for a 1-80 s solve. A second strategy query of a river being solved waits on that solve's
   `shared_future` (one solve per river; an exception reaches both); a reach-only query does not wait (no range
   fields below that river yet).
7. **Only strategy queries re-solve** (added in implementation): `node` / `navigate` with `kStrategy` or
   `kLineFreq`, `line`, and the test hook. Header and reach-only queries (`outline`, which walks every line of the tree, and `kReach` views)
   use cached subgames only: below a river decision whose subgame is not solved yet they return the header
   without range fields. Without this an outline of a flop root would re-solve every river line.

The re-solved river is an equilibrium of the river subgame given the ranges, not the original solve's river
(equilibria are not unique; plo_scope.md §7.2 "river re-solve on demand"). NodeView has no field to say so in C1;
the GUI marks it in PL7 (follow-up).

### 3.5 CLI

`isolver solve SPOT -o OUT.isol`: PLO spots save (`--save standard | no-rivers`); without `--save`, flop roots
save No rivers and other roots Standard ("Saved ... (no-rivers)"). `--save full` on a PLO spot: exit 1 with the
engine's message before solving (the live capabilities do not list it). `isolver info FILE --open` opens a PLO
file and prints the root's actions, frequencies and EVs.

## 4. Gates (numeric)

| Id | Check | Threshold |
|---|---|---|
| G1 | River root round trip (PLO4, narrowed ranges, 60 iterations, 3 threads): every decision instance's strategy from the opened file vs the live solver | \|Δ\| ≤ 1/65535 + 1e-6 per action and hand; root `action_freq` within 2e-5; `summary/root` metrics equal to the live `measure()` (exploitability, MES) and the root value pass (EVs) bitwise |
| G2 | Turn root round trip, every one of the 48 river boards and the turn | as G1 |
| G3 | Flop root No rivers: no `strategy/river`, `save_mode` `no_rivers`; flop and turn instances as G1; a river node query re-solves; the re-solve's strategy equals an `OmahaSolver` run directly on the extracted subgame (reach weights, re-rooted tree, same iteration count) | bitwise; sub-solve exploitability ≤ 0.3% river pot or 500 iterations |
| G4 | Re-solve determinism: the same river query at 1 and 4 threads | bitwise equal `action_freq` |
| G5 | Flop root Standard round trip (small ranges) | as G1 |
| G6 | Writer determinism and Save As: two saves with the same id and provenance give identical bytes; Save As (Standard) of an opened Standard file has `strategy/*` sections byte-identical to the source; No rivers Save As of a Standard file opens and matches on flop / turn | equal bytes |
| G7 | Refusals: Full, No turns; No rivers on a river root; a record above the cap (test hook) | `kUnsupported` with the messages of §2.2 |
| G8 | Robustness: truncations at 16 lengths, 200 single-byte flips, a hands mismatch, a wrong `hand_space`, the file given to the hold'em reader | an error status or a valid open, never a crash; `kFormat` for the named cases |
| G9 | Probe and memory: `probe_solution` `open_bytes` vs `memory_bytes()` after the open | open ≥ actual, ≤ 1.25 × actual + 8 MiB |
| G10 | Hold'em unchanged: `api_gsol*`, E7a / E7b / E7c golden and round-trip tests, every hold'em CLI test | all pass unchanged (no golden regenerated) |
| G11 | CLI: `solve -o` on a PLO4 river spot exits 0 and saves; `info --open` prints the root; a flop spot saves No rivers by default; `--save full` exits 1 | as stated |
| M1 | Sizes and times: full-range PLO4 river (Th8h4s3c2h, 178,365 hands each) and full-range PLO4 turn root (one bet size, cap 1), box, one run each under the measure lock | reported (file bytes, raw strategy bytes, save s, open s, open memory) |

## 5. Test plan

`tests/api/test_api_pl5.cpp` (prefix `api_pl5_`, globbed into `gpusolver_tests`): G1-G9, and (review fix pass)
turn-root re-solves, cache eviction, unreachable rivers, re-solves outside the cache mutex, rake on re-rooted
subtrees, `line_freq`. The heavy cases are in `tools/sanitizers/fast_skip.txt` (nightly only under ASan). `tests/cli/isolver_test.cmake`
case `plo`: G11 (the PL4b refusal checks become save checks). G10: the existing suites. M1: `isolver solve -o` and
`isolver info --open` on the box under `flock ~/gpusolver/.measure.lock`, `/usr/bin/time -v` for memory. Full
`ctest` on the box (linux-clang); the Mac builds every target and runs `gpusolver_tests api_ plo_ spot_ gsol` (no
GUI or Metal source changes).

## 6. Risks

1. **PL4v suit isomorphism** would change the solver's board instances; the `boards` section and the record
   counts follow the solver, and `layout.isomorphism` becomes true then. Files written before it open only with
   the non-isomorphic instances (the open must then build the file's layout, as hold'em does with
   `layout.isomorphism`).
2. **PL6 `query_hands` on an opened file**: the loaded backend is an `OmahaBackend`, so PL6's backend method
   serves it, but per-hand values need traversals the browse-only solver cannot run; PL6's merge must answer
   values from a value pass on a solver with workspaces, or `kUnsupported` on opened files.
3. **Re-solve latency**: a full-range PLO4 river is 30-160 ms per iteration (pl4.md §11.10), so 100-500
   iterations take 3-80 s for the first query of a river; the narrowed ranges a real line reaches make it much
   less. The cache keeps the last 4.
4. **Large saves**: a full-range turn root is 0.5-1.8 GB raw (plo_scope.md §7.2) and the writer holds one street
   section in memory while writing (as hold'em).
5. **Contract drift with PL8b**: both add games to gs.sol/2; the changes are additive (new `game` values, the
   optional `layout.hand_space`), so the merge only meets in docs.

## 7. Decisions taken by default (conservative)

1. **No Full saves for PLO** (no resume). A full-range turn root's state is 2 × the strategies (6.6 GB).
2. **No rivers is the default for flop roots in the CLI only**; the API caller always names the mode; Standard
   stays allowed for every root (with the size in the estimate).
3. **Opened PLO solutions are browse-only and show the solve's saved metrics and root EVs** (no value pass at open).
4. **River re-solve budget**: 0.3% of the river pot or 500 iterations, last 4 subgames cached.
5. **No PLO spot-key canonicalization**: the save layer does not need it (the file stores the spot and the key as
   PL4b computes it); suit-isomorphic PLO spots keep different keys until a later package.
6. **The Store does not index PLO files** (its indexer reads hold'em headers): they appear as scan errors naming
   the engine until PL7 (GUI) adds them.
7. **Records above 64 MiB are refused** rather than split (PLO6 full ranges with 5+ actions).

## 8. Results

Done on branch `pl/pl5` (2026-12-11); merged to main the same day (e0843840). Code: `src/gsol/omaha_sol.{hpp,cpp}` (writer, reader),
`src/session/omaha_resolve.{hpp,cpp}` (re-rooted river subtree, re-solve), `OmahaBackend` loaded mode and saves,
`OmahaSolver` browse-only mode with optional river rows, the estimate's `save_bytes`, registry / facade routing,
CLI defaults. Tests: `tests/api/test_api_pl5.cpp` (8 tests, 12 after the review fix pass, §8.4), the CLI `plo`
case, `api_pl4b` updated (it checked the refusal PL5 lifts).

### 8.1 Gates

| Id | Result |
|---|---|
| G1 | River root (narrowed ranges, 60 its): max \|Δ\| 1.01e-5 over every instance (tol 1.63e-5); root `action_freq` within 2e-5; exploitability, MES and EVs bitwise. **Pass** |
| G2 | Turn root (48 rivers, 40 its): max \|Δ\| 7.69e-6. **Pass** |
| G3 | Flop root No rivers: no `strategy/river`; flop / turn max \|Δ\| 7.63e-6; the river re-solve (43 / 229 hands, 50 its, 0.297% of the river pot) equals a direct `OmahaSolver` on the extracted subgame bitwise at every river decision; its ranges equal an independent walk of the reach over the opened strategies; the re-rooted subtree's `tree` section equals that of a river spot with the same pot and stacks. **Pass** |
| G4 | The same re-solve opened at 1 and 4 threads: bitwise equal strategies and iteration counts; after the review fix pass the cached subgames also have equal bytes (7,576 B: strategies and ranges only). **Pass** |
| G5 | Flop root Standard (small ranges, 20 its): max \|Δ\| 7.69e-6. **Pass** |
| G6 | `omaha_file_bytes` twice: equal; Save As (Standard) of an opened file: `tree`, `hands`, `boards`, `strategy/*`, `summary/root` sections byte-identical, `parent_solution_id` set; No rivers Save As opens with flop / turn strategies identical; a No rivers file refuses Standard. **Pass** |
| G7 | Full, No turns, No rivers on a river root, a record above the cap (test hook 1,000 B): `kUnsupported` with §2.2's messages, no file left. **Pass** |
| G8 | 16 truncations refused; 200 byte flips: 90 refused, the rest opened, no crash; a changed hand weight → `kFormat` "hands section"; `hand_space` naming plo5 → `kFormat`; the hold'em `read_info` names the engine. **Pass** |
| G9 | `probe_solution().open_bytes` vs `memory_bytes()`: river 4.6 / 2.8 MB, turn 58.4 / 56.6 MB, flop 97.7 / 97.6 MB, flop No rivers 1.33 / 1.25 MB (re-solves not counted: they add on use). **Pass** |
| G10 | Mac: `gpusolver_tests api_ plo_ spot_ gsol` 303 / 303 (E7a / E7b / E7c goldens and round trips unchanged, no golden regenerated); box (linux-clang) full `ctest` 137 / 137. **Pass** |
| G11 | CLI `plo`: `solve -o` saves Standard, `info --json` shows the game and `hand_space`, `info --open` prints the root, `--save full` and No rivers on a river root exit 1, a flop spot saves no-rivers by default. **Pass** |

Oversize records: a full-range PLO4 river with 4 root actions has a 1,070,190 B root record (178,365 × 3 × 2 B),
which forms its own chunk; the file opens (`api_pl5_oversize_record`).

### 8.2 M1: sizes and times (box, 8 threads, one run each under the measure lock, 2026-12-11)

| Spot | Solve | Raw strategy (estimate) | File | Save + build overhead | Open (`info --open`) |
|---|---|---|---|---|---|
| PLO4 river Th8h4s3c2h, full ranges (178,365 hands each), 50% / pot, raise pot | 100 its, 4.8 s, 0.079% pot | 5.7 MB | 3.0 MiB | 0.2 s | 0.08 s, 64 MB RSS (probe 62.7 MiB) |
| PLO4 turn Th8h4s3c, full ranges (194,580), pot bets, cap 1, Standard | 10 its, 17.5 s, 5.37% pot | 207.0 MB | 17.5 MiB | 3.0 s | 0.60 s, 911 MB RSS (probe 910 MiB) |
| same, No rivers | 10 its (20.6 s wall in all) | 1.56 MB | 3.1 MiB | not split out | 0.07 s, 28 MiB (scratch program) |

The file column is not a strategy compression ratio: the `hands` section is written uncompressed (8 B per hand
per seat, `save_bytes.hands`), 2.85 MB of the 3.0 MiB river file and 3.1 MB of the 3.1 MiB No rivers turn file
(whose strategy payload is 1.56 MB raw, less compressed). For the Standard turn file, zstd compresses the strategy
records about 13× (the 17.5 MiB file less 3.0 MiB of hands, for 207 MB raw) because a 10-iteration solve's strategies are close to
uniform for most hands; a converged solve compresses less (plo_scope.md §7.2's 0.5-1.8 GB raw is the planning
bound), and the hands section is the floor of any file at these ranges. Re-solve latency on the No rivers turn
file (scratch program over the public API, 8 threads): the first strategy query of a river (X/X/D2c, full ranges)
1.14 s, of B100/C/D2c 1.05 s, cached 1-2 ms; memory 28 → 189 → 350 MiB with two subgames cached (each ≈ 160 MiB
at full ranges, as the cache then kept each re-solve's training solver). After the review fix pass (§8.4; box,
same spot, a scratch test case over the public API under the measure lock, the open's default thread count of
16): first queries 0.70 s (X/X/D2c) and 0.64 s (B100/C/D2c), cached 1 ms; `memory_bytes()` 29.7 → 37.9 →
46.1 MB, i.e. 8.1-8.2 MB per cached full-range subgame (four cached ≈ 33 MB); RSS 129 → 289 → 302 MiB (the first
re-solve's freed training solver stays in the allocator's pools and is reused by the next one).

### 8.3 Open items

- PLO spot-key canonicalization (decision 5) and suit isomorphism (PL4v): files keep `isomorphism` false.
- Store / library indexing of PLO files (decision 6) and the GUI's marking of re-solved rivers: PL7.
- `query_hands` (PL6) on opened files: per-hand values need a value pass the browse-only solver cannot run.
- Re-solve memory is not in the probe's `open_bytes` (it grows with use, bounded by 4 cached subgames: ≈ 8 MB
  each at full PLO4 turn ranges after §8.4), and no memory check runs before a re-solve (its training solver is
  transient: ≈ 160 MiB at full ranges and 8 threads).
- The `hands` section could be compressed (ascending ids as deltas, weights mostly 1.0): a format change, left for
  a later package; it sets the floor of small and No rivers files (§8.2).
- Merges: `docs/design/plo_scope.md` (PL5 / PL6 rows) conflicts with main, and `src/api/registry.cpp` with
  `pl/pl8b` (both add a routing line to `open_backend`); both are additive. PL6's `omaha_query_data` (on main) calls
  `root_values()` / `average_strategy()`, which throw on a browse-only or No rivers solver: its `Solution` wiring
  must check `OmahaBackend::loaded()` (decision 3 / §6 risk 2).
- A long full-range turn save (converged, hundreds of iterations) to measure the real compression ratio: a
  follow-up longer than this package's 15-minute run limit.

### 8.4 Review fix pass (2026-12-11)

The independent review (verdict ready) had seven findings; all were checked against the code and are fixed or
answered here.

| Finding | Check | Fix |
|---|---|---|
| New cases add ≈ 6 min to the ASan fast subset | confirmed (times below) | `api_pl5_flop_round_trip` saves both modes from one solve (one job solve and one Direct solve instead of two each); the cases of 8 s and more under ASan are in `tools/sanitizers/fast_skip.txt` (they run nightly) |
| A re-solve holds `sub_mu_`, so `memory_bytes()` blocks | confirmed | the solve runs outside the mutex; an in-flight map of `shared_future`s makes a second query of the same river wait for the first solve (§3.4 item 6). Test `api_pl5_resolve_outside_lock`: from inside a re-solve (test hook `ResolveParams::on_batch`) `memory_bytes()` answers on another thread, and a concurrent query of the same river gets the same subgame with one solve's batches. TSan (macOS) clean on the re-solve cases |
| Cached subgames keep a training solver and its thread pool | confirmed | a subgame keeps per-decision average strategies, the subsequence maps and the weights; the solver is freed when the solve ends (§3.4 item 4). 7,576 B per cached subgame in G3 at 1 and 4 threads alike; ≈ 8.1 MB instead of ≈ 160 MiB at full PLO4 turn ranges (§8.2) |
| File-size wording leaves out the uncompressed hands section | confirmed (2,853,848 of 2,858,155 B in `api_pl5_oversize_record`) | §2.3 and §8.2 corrected; `save_bytes.hands` added to the estimate and checked against the section length; the `browse_bytes` name in §3.3 corrected |
| Re-solve paths without tests | confirmed | `api_pl5_resolve_turn_root_cache`: a turn root saved No rivers re-solves on X/X and bet/call lines, LRU eviction (an evicted river answers reach-only queries without range fields, a re-solve brings it back), an unreachable river (a seat's only hand takes the river card: no subgame, 1/k strategies, `seat_combos` 0). `api_pl5_raked_river_subtree`: every terminal of a raked flop tree's re-rooted river subtrees keeps its pot, rake and both payoffs |
| Merge conflicts (plo_scope.md with main, registry.cpp with pl/pl8b) | confirmed | not resolvable on this branch (no merges); noted in §8.3 for whoever merges second |
| `line_freq` always 0 for PLO (pre-existing, PL4b) | confirmed: the tree-only navigator leaves it unset and the facade's fallback measures hold'em 1,326-combo reach, which PLO views do not have | `OmahaSolver::joint_reach_mass` and `OmahaBackend::line_freqs` (§2.3); `kLineFreq` also re-solves the river a line needs. Test `api_pl5_line_freq`: the mass against brute force on random reaches, and a turn → river line (bet, call, deal, check, all-in) through `navigate` and `node` equal to a brute-force walk within 1e-9, the live job within the save's quantization |

ASan+UBSan on the box (linux-clang-asan, `GPUSOLVER_TEST_TIME_SCALE=4`, 4 cores by `taskset`, one run each):
`api_pl5_flop_round_trip` 56.9 s (169.6 s in the review, with two solves and a busier box), `turn_round_trip`
53.5 s, `writer_and_save_as` 39.8 s, `robustness` 24.1 s, `no_rivers_resolve` 13.5 s (these five are in
`fast_skip.txt`), `river_round_trip` 2.4 s, `oversize_record` 0.8 s, `line_freq` 0.6 s, `refusals` 0.4 s,
`resolve_turn_root_cache` 0.3 s, `resolve_outside_lock` 0.3 s, `raked_river_subtree` < 0.1 s; no ASan or UBSan
report. The fast subset keeps ≈ 5 s of PL5 cases.

Gates after the fix pass: G1-G11 pass as in §8.1 (same values). Box (linux-clang): full `ctest` 137 / 137 (the
12 `api_pl5_` cases inside `gpusolver_tests`). Mac (release): `gpusolver_tests api_ plo_ spot_ gsol` 307 / 307
and the `isolver_plo`, `isolver_usage`, `isolver_solve_info` CLI cases; macOS TSan: `api_pl5_no_rivers_resolve`,
`api_pl5_resolve_turn_root_cache`, `api_pl5_resolve_outside_lock`, `api_pl5_line_freq` pass with no report.
