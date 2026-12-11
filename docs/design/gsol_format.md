# gs.sol: the solution file format (contract C9)

Status: **gs.sol/2 since MC0b (2026-12-07).** §1-7 were frozen in W0 as gs.sol/1 (gui.md §3.8, §6.1 C9) and
describe the container and the section encodings that gs.sol/2 keeps unchanged for heads-up postflop solutions
(§8.6): a heads-up postflop file is `version` 2, header `schema` `"gs.sol/2"`, `game` `"hu_postflop"`, `seats`
2, and its `spot` is the normalized gs.spot/2. gs.sol/1 files (`version` 1) are refused with `kFormat` and the
message "this solution was made by an older version of iSolver (gs.sol/1) and can no longer be opened; solve
the spot again"; there is no converter. §8 covers the MCCFR games. Files use the extension `.isol` (UTI
`local.gpusolver.solution`). Writers: `Job::save` (E7a). Readers: `probe_solution`, `solution_open`
(E7a), the library indexer (v0.2), the study app and the database importer later. The golden file
`tests/fixtures/gsol/golden_river.isol` (§7) was written by the hand-made writer in
`tools/gsol_golden/`; E7a's writer must reproduce it byte for byte from the same input.

## 1. Principles

- **One file, self-describing**: the spot, the explicit tree, the hand lists and the strategies are all in
  the file. A reader needs no engine to list the tree or read a strategy.
- **Required and optional sections.** Readers must understand every section marked `required`; they skip
  optional sections they do not know. v0.2+ adds optional sections (values, summaries, Full-mode state)
  without a version bump. A new required section means `version` 2.
- **Optional summaries are recomputable** from the required sections, so a v0.1 file gains them by being
  opened and re-saved, or by the indexer.
- Integers are **little-endian**; floats IEEE-754 binary32/binary64 little-endian.
- Every JSON text in the file is **canonical JSON** (schemas/README.md §3): sorted keys, no whitespace,
  null members omitted, shortest round-trip numbers. This makes the bytes reproducible.

## 2. File layout

| Offset | Size | Field |
|---|---|---|
| 0 | 6 | magic `"GSSOL\0"` (`47 53 53 4F 4C 00`) |
| 6 | 4 | u32 `version` = 2 (1 before MC0b: refused) |
| 10 | 8 | u64 `header_len` (bytes of the header JSON) |
| 18 | header_len | header JSON (UTF-8, canonical) |
| … | | zero padding to a multiple of 64 → `data_start` |
| data_start | | sections, each starting at a multiple of 64 **relative to data_start**, zero padding between |

`probe_solution` reads 18 bytes plus the header only (milliseconds, even for multi-GB files). Section
offsets are relative to `data_start` so the header never depends on its own length.

## 3. Header JSON

| Key | Type | Content |
|---|---|---|
| `schema` | string | `"gs.sol/2"` |
| `game` | string | `"hu_postflop"` (§8.6; the MCCFR games of §8.1 use others) |
| `seats` | number | 2 |
| `solution_id` | string | UUIDv7, lowercase, generated **per save** (JobCore draws a fresh ID on each save; `v02_w1.md §3`). Identity of the file (D36) |
| `save_mode` | string | `standard` (v0.1), `full`, `no_rivers`, `no_turns` |
| `spot` | object | the normalized `gs.spot/2` the tree was built from (schemas/gs.spot.v2.json) |
| `spot_key` | string | `"<v>:<hex>"` index key (D36), version 3 (`3:<hex>`, spot_v2.md §7); omitted when not computed |
| `provenance` | object | `engine`, `version`, `git`, `backend`, `options` (engine JSON), `iterations`, `metrics` (id → value), `trace` (array of `[iteration, seconds, value]`), `wall_s`, `machine`, `created` (RFC 3339 UTC); optional (v0.2, W1): `parent_solution_id`, the solution this one re-saves or continues (gui_contracts.md §4.5–§4.6); optional (MC11): `derived_from`, the blueprint flop root a heads-up solve was projected from (§3.1) |
| `tree` | object | `fingerprint` (`"fnv1a64:<16 hex>"` over the `tree` section bytes), `nodes`, `section` (`"tree"`) |
| `layout` | object | `hand_order` (`"engine"`: hands section order), `isomorphism` (bool), `quant` (`u16` / `u8`), `boards_fingerprint` (`"fnv1a64:<hex>"` over the `boards` section; omitted without chance nodes) |
| `sections` | array | `{name, offset, length, codec, required, street?}` in file order |
| `state` | object | Full saves only (v0.2, E7b): `{"dtype":"f32","iteration":n,"dcfr":{"alpha","beta","gamma","reset_at_powers_of_4"}}`; the iteration the state was saved at and the DCFR parameters it was solved with (a reader refuses others) |

Section codecs: `raw` (bytes as described), `json` (canonical JSON text), `chunked` (the section carries its
own chunk table with a codec per chunk, §4.4), `zstd` (the whole section is one zstd frame).

### 3.1 `provenance.derived_from` (MC11, 2026-12-09)

A heads-up postflop solve of a blueprint's projected flop root (`Solution::project`, gui_contracts.md §4.16) records
where its spot came from. The object is `Projection::derived_from_json`, passed to the `hu_postflop` engine as the
engine option `derived_from` and written unchanged (canonical JSON) to `provenance.derived_from` of the live solution
and of every save; a continued Full save keeps the file's when the request has none. The solve does not read it.

| Key | Type | Content |
|---|---|---|
| `kind` | string | `"hu_flop_projection"` |
| `solution_id` | string | the source file's `solution_id`; `""` when projected from a live job (not saved yet) |
| `source_spot_key` | string | the source solution's `spot_key` (version 3; the blueprint's spot, not the projected one) |
| `engine`, `iteration` | string, number | the source's engine (`nlhe_mccfr`) and its iteration (rounds) when projected |
| `path` | string | the blueprint's flop decision `<prefix>/D<flop>`, canonical (node_paths.md §8; flop cards sorted) |
| `root` | string | the flop root (the preflop line, ending at the chance node) |
| `board` | string | the flop as dealt in `path` (`"QsJh2h"`) |
| `seats`, `seat_ids` | arrays | the source's seat numbers and ids of the projected seats, `[OOP, IP]` = the projected spot's seats 0 and 1 |
| `tree` | string | `"blueprint"` (the root's `tree.postflop` sizes tree) or `"chosen"` (another tree) |
| `abstraction` | string | the blueprint's abstraction fingerprint (absent without one) |
| `translation` | object | `prefix`: the blueprint path of the projected root (= `path`); `suit_map`: 4 numbers, `map[blueprint suit] = projected suit` (suits c d h s = 0..3; the identity as written by `project`) |

**How paths translate.** A blueprint path `<prefix>/D<flop>/<suffix>` is the projected path `<suffix>` (`-` at
the flop decision): the postflop trees are the same node for node (the projection compiles the blueprint's own
template, mc10.md §6), so action tokens carry over unchanged and every dealt card goes through `suit_map`. The
reverse prepends `prefix` and maps cards back. A solve reused for another blueprint flop of the same line with the
same `spot_key` (a suit-isomorphic flop) translates with the permutation between the two (`spot_suit_map`) in
place of the stored map; `to_projected_path` with no map finds it from the two flops itself
(preflop ranges are suit-symmetric, so any permutation carrying one flop onto the other will do). Readers ignore
unknown keys; a reader that does not know `derived_from` loses nothing but the link.

## 4. Sections

### 4.1 `tree` (required, raw)

`u32 node_count`, then one 32-byte record per node in the **engine's node-id order** (action_tree.hpp:
ordered by street, group, depth, DFS; the root is node 0). Chance nodes appear once (template tree).

| Off | Type | Field |
|---|---|---|
| 0 | u32 | parent id (`0xFFFFFFFF` for the root) |
| 4 | u8 | kind: 0 decision, 1 chance, 2 fold terminal, 3 showdown terminal |
| 5 | u8 | street (C1 numbering: 1 flop, 2 turn, 3 river; a chance node: the street it ends) |
| 6 | u8 | actor (decision) / folder (fold); `0xFF` otherwise |
| 7 | u8 | incoming action kind (engine `ActionKind`: 0 none, 1 deal, 2 fold, 3 check, 4 call, 5 bet, 6 raise, 7 all-in) |
| 8 | u8 | number of children |
| 9 | u8 | flags: bit 0 = all-in runout chance node |
| 10 | u8 | index of this node among its parent's children (action order); `0xFF` for the root |
| 11 | u8 | reserved 0 |
| 12 | i32 | incoming amount: street bet-to for bet / raise / all-in, else 0 |
| 16 | i32 | commit of seat 0 since the root (cumulative; Pio node-id amounts) |
| 20 | i32 | commit of seat 1 since the root |
| 24 | i32 | pot after the incoming action (starting pot + both commits) |
| 28 | u32 | reserved 0 |

Children of node *p* are the records with `parent == p`, ordered by the child-index byte. Canonical paths
(node_paths.md) are rebuilt from the incoming kinds and amounts.
**Loading in v0.1** rebuilt the tree from `spot` and compared the fingerprint (mismatch → `kFormat`). Since
E8 (v0.2, tree edits) this section is the source of truth: `solution_open` and `probe_solution` build the tree
from it (`ActionTree::from_stored`, with full structural validation) and the fingerprint still has to match
(§5 rule 5). Bet-size provenance (E8b) is a separate optional section (`tree_provenance`, §4.6) and does not
change this section or its fingerprint.

### 4.2 `hands` (required, raw)

For seat 0 then seat 1: `u32 n`, `n × u16` combo indices (1326 order, combos.hpp) in the **solver's hand
order** (the order of every per-hand record below), `n × f32` initial weights. Hands that conflict with the
spot's starting board are not listed.

### 4.3 `boards` (required when the tree has chance nodes, raw)

Board instances in the engine layout's order (tree_layout.hpp), solved (representative) cards:
`u32 turn_count`, `turn_count × u8` turn card; `u32 river_count`, `river_count × (u32 turn instance index,
u8 river card)` (for a turn-rooted spot, the turn part is absent: `turn_count` = 0 and river parents are 0).
With isomorphism (`layout.isomorphism`), instances are the canonical representatives (node_paths.md §2).

### 4.4 `strategy/<street>` (required for every street with decision nodes; chunked)

Average strategies of every decision node instance on that street.

```
u8  quant            1 = u16, 2 = u8
u8  reserved[3]
u32 record_count     decision nodes on the street x board instances of the street
u32 chunk_count
u32 reserved
chunk_count x 32 bytes: u64 offset (from section start) | u64 stored_len | u64 raw_len |
                        u32 first_record | u8 codec (0 raw, 1 zstd) | u8 reserved[3]
chunk data
```

- **Record order**: decision nodes of the street in node-id order; for each, its board instances in layout
  order (node-major). A record is: for each hand of the actor in `hands` order that does **not** conflict
  with the instance's full board (presence packing), `k − 1` quantized values for actions `0 … k−2` in action
  order; the last action is the remainder. Record lengths follow from tree + hands + boards, so there is no
  per-record index.
- **u16** (Standard), per hand, **largest-remainder rounding** over all `k` actions (byte-exact rule, so
  every writer produces the same bytes): clamp each `p_a` to [0, 1]; `S = Σ_a p_a` (if `S = 0`, use
  `p_a = 1/k`); `x_a = p_a / S × 65535` in double precision; `q_a = floor(x_a)`; then hand the remaining
  `65535 − Σ_a q_a` units (fewer than `k`) one at a time to the action with the largest `x_a − q_a`, ties to
  the lower action index, an action's fraction becoming 0 once it got a unit. Store `q_0 … q_{k−2}`.
  Decode `p_a = q_a / 65535`, last = `(65535 − Σ stored) / 65535`. Error < 1/65535 for **every** action,
  the last included (relative to `p_a / S`; the float strategy's row sum differs from 1 by ~1e-7).
  Reference: `quantize_u16` in tools/gsol_golden/gsol_v2.hpp (tested for k ≤ 8 by
  `api_gsol_quantize_u16`). **u8** (small, v0.3): same with 255.
- **Chunks** hold whole records, ≤ 1 MiB raw each, filled greedily in record order: a record starts a new
  chunk when appending it would take the current chunk above 1 MiB (E7a; the byte-exact rule). A record
  without present hands (zero bytes) stays in the current chunk and never starts one: chunk 0's
  `first_record` is always 0 (leading zero-byte records belong to it), and a street whose records are all
  empty has one empty raw chunk. Chunk data follows the table contiguously. A chunk is zstd-compressed (level 3, single frame,
  content size set, no checksum, no dictionary) unless its raw size is < 4096 bytes or compression does not
  shrink it, in which case it is stored raw. Readers decompress chunks independently (random access per
  node range). Compressed bytes are reproducible only with the same zstd release: the build always uses
  the pinned **zstd 1.5.7** (cmake/GpusolverZstd.cmake fetches it, SHA-256 checked, never a system
  libzstd), so byte-for-byte writer tests (E7a's zstd golden) do not depend on the developer's machine. A
  zstd upgrade is a deliberate change that regenerates the compressed goldens. Readers accept any zstd
  frame.

### 4.5 `summary/root` (required, json)

`{"ev":[seat0,seat1],"exploitability_chips":x,"exploitability_pct":y,"iteration":n,"mes":[seat0,seat1]}`
(+ optional `equity`). **One convention for every value: the pot share** of nodeview.md §5, the same
numbers as the Progress metrics (`ev_seat<s>`, `mes_seat<s>`, `exploitability_*`):

- `ev[s]` = `RootValues.game_value[s]`; the two sum to the starting pot without rake and to the starting
  pot minus the expected rake with rake (E15).
- `mes[s]` = `Solver::best_response_values()[s] + starting pot / 2` (the engine's best-response values are
  relative to half the starting pot); `mes[s] ≥ ev[s]`.
- `exploitability_chips` = `Solver::exploitability()` = ((mes[0] − ev[0]) + (mes[1] − ev[1])) / 2
  (postflop-solver's definition, raked included); without rake this equals (mes[0] + mes[1] − starting
  pot) / 2, with rake that shorter form is wrong (too low by half the expected rake).
  `exploitability_pct` = 100 × that / starting pot.

### 4.6 Optional sections (v0.2+)

| Name | Content | From |
|---|---|---|
| `summary/nodes` | top-K node summaries (per-action freq / EV, per-seat EV / equity / EQR), json | v0.2 (E7b) |
| `summary/turns` | every turn card at the first decisions (flop spots), json | v0.2 (E7b) |
| `summary/categories` | per-category frequency and share | v0.2 (hook in E7b; contract and encoding still open, `v02_wave_a.md §3.7`) |
| `values/<street>` | chunked: per seat f32 scale, i16 EV, u16 equity (flop / turn) | v0.2 (E7b) |
| `tree_provenance` | which inputs produced each bet / raise / all-in size, json (`gs.tree_provenance/1`) | v0.2 (E8b) |
| `locks` | the node locks in effect, json (normalized `gs.locks/1`) | v0.2 (E10, E10b) |
| `state/<street>` | Full saves only: regrets + cumulative strategy, f32, chunked | v0.2 (E7b) |

Every optional section is written with `required: false`, so a v0.1 reader opens a v0.2 Standard file
unchanged. Writers (E7b, `src/gsol/summaries.cpp`; `HuBackend::save` and the opened solution's
`Solution::save` add `tree_provenance` and `locks`) put them after `summary/root` in the order of the table;
a section that cannot be computed is left out (the save still succeeds).

**`summary/nodes`** (json): `{"iteration": n, "nodes": [record...]}` for the decision nodes of the
spot's first street, in node-id order, at most 64 (the root first). A record is the NodeView of that node
(nodeview.md) reduced to: `path` (canonical display path, `-` = root), `street`, `kind`, `actor`, `pot`,
`actions` (canonical tokens), `action_freq` (range frequency), `action_ev` (`action_ev_avg`), `seat_ev`,
`seat_equity`, `seat_eqr`. Values follow nodeview.md §5 (pot share). The library index (C11) copies these
rows into its `nodes` table.

**`summary/turns`** (json): the same record shape, one per live turn card below every flop line that ends
in a dealt turn (`<line>/D<card>`, the chance node's first decision), at most 32 flop lines; flop spots only.

v0.2 chunked sections (`values/<street>`, `state/<street>`) use the §4.4 layout with the head's byte 0 as the
record kind and **byte 1 as flags**: bit 0 (`kChunkFlagCrc32`) = the head's last u32 holds the **CRC-32**
(ISO-HDLC, the zlib / PNG `crc32`) of the raw record bytes in record order, i.e. of every chunk decoded and
concatenated. Readers check it after the last record and refuse a mismatch (`kFormat`); other flag bits
are refused. `state/<street>` always sets it (a state section without it is malformed); `values/<street>`
does not (values are recomputable and only displayed).

**`tree_provenance`** (json, E8b; schema `schemas/gs.tree_provenance.v1.json`): `{"nodes": [...], "pool":
[...], "schema": "gs.tree_provenance/1"}`. `nodes` has one entry per node of the `tree` section, in node-id
order: an index into `pool`, or `-1` (no provenance: non-decision nodes). A `pool` entry is one node's
`ActionProvenance`: optional `merging_threshold`, and `sources`, the `SizeSource` records of its actions
(`kind`, `street`, and when set `seat`, `expr`, `original_amount`, `edit_index`, `merged`, `clamped_min`;
gui_contracts.md §4.11.1 has the semantics). Written by every save mode whenever the built tree has
provenance, kept by Save As of an opened file, read by `solution_open` and `build_from_file`. The section only
annotates the tree: it changes neither the `tree` section nor `tree.fingerprint`, and a file without it opens
with empty provenance. A malformed section, a wrong `schema` or a
`nodes` length different from the tree's node count → `kFormat`.

**`locks`** (json, E10; schema `schemas/gs.locks.v1.json`): the normalized gs.locks/1 document in effect when
the solve was saved (compact, floats `%.9g`; gui_contracts.md §4.13). Written by every save of a locked job and
kept by Save As of an opened file. The strategy sections already hold the locked strategies; this section
records which rows are locked. `build_from_file` re-applies it after restoring the state (so a continued
locked Full save equals the job that went on, bit for bit) and logs "Restored N node lock(s): M locked rows";
`solution_open` keeps it for `Solution::locks_json()`. **Entries with `"lock": false` (E10b: a strategy set
once without locking it) are not stored:** they are dropped from `get_locks()` and from this section, because
the rows they set evolve freely afterwards and their effect is already in the saved state. A rebuild drops
the locks, so a job rebuilt from a changed spot saves no `locks` section until locks are applied again. A
section that is not a JSON object → `kFormat`; on continue, a document that no longer resolves → `kFormat`.

**`values/<street>`** (chunked, record kind 4): one record per decision instance of the street (node-id
order, boards in instance order, as `strategy/<street>`). A record is, for seat 0 then seat 1: `f32 scale`
(max |EV| / 32767 over the hands with matchups), `i16 ev[nh]` (EV / scale; `-32768` = no value: no
matchups), `u16 equity[nh]` (equity × 65535). All hands of the seat, in `hands` order (no presence packing).
Readers decode `ev = q × scale` (NaN for -32768), `equity = q / 65535`. River values are recomputed on
demand and not stored.

**`state/<street>`** (chunked, record kind 3, zstd level 1): one record per decision instance (as
`strategy/<street>`): the regret rows of actions `0 … k−1`, then the cumulative-strategy rows of actions
`0 … k−1`, each `f32[nh]` of the actor's hands (the arena rows without their stride padding). Full saves stay
full-precision `f32` (user decision 2026-12-06/07: S3 ~730 MiB at 3 iterations is expected; `state.dtype`
stays in the header). An opt-in 16-bit storage option for the `cpu` solver follows after v0.2 (user decision
2026-12-07, gui.md decision 18, eng_cpu_x86.md §8 item 1); f32 stays the default, and that package defines how
a 16-bit state is recorded (`state.dtype`). With the
header's `state.iteration`, the regrets and cumulative strategies are the whole DCFR training state:
discount factors are recomputed from the iteration, scratch rows are rewritten every traversal. Loading
it into a `CpuSolver` and iterating on reproduces the run that never stopped, bit for bit (E7b tests,
`tests/api/test_gsol_e7b.cpp`). A Full file has one `state/<street>` per street with decisions; the
regular sections are those of a Standard save, so a Standard reader opens it as one. Integrity: besides
the CRC-32, the reader refuses a non-finite regret and a negative or non-finite cumulative strategy, so a
damaged state fails the load (`kFormat`, the job `kFailed`) instead of continuing from garbage.

## 5. Reading rules

1. Bad magic, `version` ≠ 2, truncated header, header not JSON, `schema` ≠ `gs.sol/2`, `game` ≠
   `hu_postflop` or `seats` ≠ 2 (the HU reader) → `kFormat`; `version` 1 (gs.sol/1) → `kFormat` with the
   "older version" message above.
2. A section outside the file, an unaligned offset, or an unknown section marked `required` → `kFormat`.
3. Unknown optional sections are ignored. Unknown header keys are ignored.
4. Record arithmetic that does not consume a chunk exactly → `kFormat`. Never crash on hostile input
   (fuzzed in E7a).
5. v0.1 `solution_open` (E7a, `src/gsol/hu_solution.cpp`): compile the stored spot, rebuild the tree and
   compare it with the `tree` section (fingerprint and bytes), rebuild the hand lists from the ranges and
   compare them with `hands`, construct a `CpuSolver` (the full arena, gui.md §3.7), compare the rebuilt board
   instances with `boards` (and `layout.boards_fingerprint`), bulk-load strategies through
   `Solver::set_average_strategy`, recompute values (one value pass; v0.1: the root through
   `Solver::root_values()`, E2's per-node pass plugs in through `nav::ValueSource`). Status codes: `kIo`
   (cannot read), `kFormat` (everything above, malformed sections, a stored spot the engine cannot build),
   `kUnsupported` (a save mode other than `standard`), `kOutOfMemory`.
   v0.2 (E7b): `standard` and `full` open (a Full file through its Standard sections; `resumable` is set);
   values come from E2's per-node `ValueEvaluator` (one pass at open), so loaded solutions answer node
   values everywhere. With `kLoadBrowseOnly` the CpuSolver layout aliases the regret region to the
   cumulative strategy (`LayoutOptions::alias_regrets`: no regret memory; the solver refuses to iterate).
   Continuing (`Job::build_from_file`): the header's `save_mode` must be `full`; the stored spot is compiled
   with the file's isomorphism, the tree, hands and boards are checked as above, then `state/<street>` is
   loaded into the arena and the iteration counter set to `state.iteration`.
   Since E8 the tree is built from the stored `tree` section (`ActionTree::from_stored`, structural
   validation; a bad fingerprint or structure → `kFormat`) instead of from the spot, so a spot with
   `tree.edits` opens as saved. Since E7c continuing runs on `cpu` or `hybrid` with the backend options of a
   fresh solve, and refusals arrive through `Progress::error` with these codes (jobcore.md §3). Since E8b /
   E10 `tree_provenance` and `locks` are read when present (§4.6). Save As of an opened solution
   (`Solution::save`, E7c) writes a new file from the loaded strategies: Standard from any file, Full only
   from a Full file (its `state/<street>` sections and header `state` are copied unchanged after checking the
   source file has not changed on disk), with a new `solution_id` and `provenance.parent_solution_id` = the
   opened one; `tree_provenance` and `locks` are kept.
6. Strategy records decode to `q / 65535` (the remainder action `(65535 − Σ q) / 65535`); hands blocked by an
   instance board get `1/k` (ignored by the solver). A combo whose live reach was below one u16 step can have
   reach 0 after loading, so `present` of a loaded node may lose such combos (nodeview.md §3).
7. `probe_solution` reads the preamble and header only, then sizes the CpuSolver layout without allocating:
   `open_bytes` = arena × 1.1 + 8 MiB (S3 QsJh2h: 1.85 GiB estimated, 1.72 GiB measured). v0.2 (E7b)
   adds the per-node value rows (flop / turn decision instances × (nh0 + nh1) × 8 bytes) to both, and
   `browse_bytes`, the same with the browse-only layout (S3 QsJh2h: 1.87 GiB / 0.95 GiB).

## 6. Writing rules

Atomic and crash-safe: write `<file>.tmp-<solution_id>`, flush it to the disk (`F_FULLFSYNC` on macOS), then
`rename`, then fsync the directory. Sections in the order `tree`, `hands`, `boards`,
`strategy/flop`, `strategy/turn`, `strategy/river`, `summary/root`, then optional ones (§4.6 table order:
summaries, `values/<street>`, `tree_provenance`, `locks`, then `state/<street>` for Full). The header is built
last (offsets known) and written first.

## 7. The golden file

`tests/fixtures/gsol/golden_river.isol` (2.5 KB): the river spot `tests/fixtures/gsol/golden_river.spot.json`
(QsJh2h8d3c, pot 100, stacks 200, 50% pot bet, no raise; OOP `QQ,JJ,AQs,KQs,T9s,76s`, IP
`AA,KK,AJs,QJs,A5s`) solved by `RefSolver` for 300 iterations, fixed `solution_id` and provenance. It
contains `tree` (9 nodes), `hands`, `strategy/river` (one raw chunk), `summary/root`; no `boards` (no chance
nodes). Regenerate (only with a format change):
`cmake --build build --target make_gsol_golden && ./build/make_gsol_golden tests/fixtures/gsol/golden_river.isol`.
MC0b regenerated both goldens as gs.sol/2 (the spot as gs.spot/2); their sections are byte-identical to the
gs.sol/1 goldens.

**Turn golden (E7a).** `tests/fixtures/gsol/golden_turn.isol` (55 KB): the turn spot of
`tools/gsol_golden/turn_golden.hpp` (QsJs2s8h, clubs and diamonds interchangeable on the river; pot 100,
stacks 300) solved by `RefSolver` with isomorphism for 60 iterations and written by the **production** writer.
It contains `boards` (35 isomorphic river instances instead of 48), `strategy/turn` and a zstd-compressed
`strategy/river`. It freezes the compressed bytes (pinned zstd); `api_gsol_e7a_turn_golden` regenerates it,
parses it with the W0 structural reader and the production reader, and checks every strategy against the
solver. Regenerate (only with a format or zstd change):
`cmake --build build --target make_gsol_golden_turn && ./build/make_gsol_golden_turn tests/fixtures/gsol/golden_turn.isol`.

**Measured (E7a, S3 QsJh2h, isomorphism, 100 iterations, M-series, 8 threads):** Standard file 110.8 MB,
save 1.75 s (single-threaded quantization + zstd level 3), open 0.76 s (arena 1.72 GiB, strategy load and root
values), root query 0.1 ms.

Tests (`tests/api/test_gsol.cpp`): the writer reproduces the committed bytes; an independent read-back checks
the header, the section table and alignment, the tree fingerprint against a rebuilt tree, the hands, every
strategy value (the remainder action included) within 1/65535 of the solver's, root EVs summing to the pot,
and MES in the same convention (MES ≥ EV, (Σ MES − pot) / 2 = exploitability); corrupt / truncated input is
rejected. `api_gsol_quantize_u16` checks the rounding rule for k ≤ 8 (the golden has k ≤ 2). E7a's tests (`tests/api/test_gsol_e7a.cpp`): the production writer reproduces
`golden_river.isol` byte for byte from the same input and the reader opens it; the turn golden above; a
turn round trip (every instance within one u16 step, root EVs within 1e-4 pot, navigation equal on the live
and loaded solutions); the JobCore worker save hook followed by `solution_open`; tree / hands mismatch →
`kFormat`; truncated and byte-flipped files → an error or a valid open, never a crash; canonical JSON vectors.

## 8. gs.sol/2: blueprints and preflop solutions (MC0 addendum, contract; MC6 implements)

Status: **contract, MC0 (2026-12-07); the `hu_postflop` game is implemented (MC0b), `nlhe_preflop` by MC6
(writer and reader in `src/mccfr_engine/preflop_solution.*`), `nlhe_blueprint` by MC10 (same files; mc10.md
§4).** MC10 implementation notes: `strategy/<street>/buckets` use chunk record kind 5 (f32), bucket-major
(`B × (k − 1)` per record); postflop tree/v2 records put the actor's seat at offset 6 (decision), the live
count for a showdown (2 heads-up; MC14 three-way pots: 3, or 2 after a postflop fold) and `0xFF` for a fold,
the incoming kinds and amounts of §4.1 (ActionTree codes, street bet-to), the pot after the action (MC14: the
contested pot, without chips no other seat can match any more; equal to the sum heads-up) and every seat's
commitment since the hand began, all in chips like the preflop records (the template's engine units x chip_unit;
files saved before that fix with a chip unit other than 1 held engine units there and no longer match the rebuilt
tree; a postflop path step's amount is the record's amount / chip_unit, node_paths.md §8); the flop root's
record becomes kind 1 with one child and flags bit 1. `state/*` of a blueprint hold every decision node of the
public tree in node-id order (169 × k preflop, B × k postflop). A `preflop_only` save of a blueprint is an
`nlhe_preflop` file. The header's `abstraction.fingerprint` may be `"synthetic:mod:F,T,R"` (a test abstraction without a
file). MC6
implementation notes: `strategy/preflop` uses chunk record kind 5 (f32 strategy values) and
`state/averages` record kind 6 (f64), `state/regrets` kind 3 as `state/<street>`; the `state` header object
also carries every trainer option a restore checks (`traversals_per_iteration`, `epoch_iterations`,
`discount_until`, `pass_every`, `average_policy`); provenance adds `engine_version`, `showdown` and
`options` (the engine options as given, which `build_from_file` starts from). `preflop_only` writes the same
sections as `standard` until flop roots have postflop subtrees (MC10). `summary/preflop` is written;
`ev/preflop` is not yet (node values are sampled on demand). gs.sol/2 is the file of the MCCFR engines
(docs/design/mccfr.md): N seats, a preflop-rooted gs.spot/2, preflop strategies per class and, for
blueprints, abstracted postflop strategies per bucket. Heads-up postflop solutions move to it too and
gs.sol/1 goes away with gs.spot/1 (user decision 2026-12-07, §8.6 option B, done in MC0b). The `nlhe_mccfr_stub`
does not save (mccfr.md §9).

### 8.1 Container and header

The container is §2's unchanged (magic `GSSOL\0`, u32 `version` = **2**, header length, canonical JSON
header, 64-byte aligned sections relative to `data_start`, codecs `raw` / `json` / `chunked` / `zstd`, §4.4
chunk tables with the CRC-32 flag). Header keys (§3's, with these changes):

| Key | Content |
|---|---|
| `schema` | `"gs.sol/2"` |
| `game` | `"nlhe_preflop"` (preflop-rooted, flop roots are leaves) or `"nlhe_blueprint"` (with abstracted HU postflop); `"hu_postflop"` for heads-up postflop solutions (§8.6, from MC0b); `"nlhe_postflop3"` for standalone three-way postflop spots (§8.7, MC14) |
| `seats` | N (2-10) |
| `spot`, `spot_key` | the normalized gs.spot/2 and its version-3 key `3:<hex>` (spot_v2.md §7) |
| `save_mode` | `full`, `standard`, `preflop_only` |
| `rules_fingerprint` | `"sha256:<hex>"` of the canonical JSON of the normalized `spot.tree` (the bet abstraction) |
| `abstraction` | blueprints: `{"id", "fingerprint": "sha256:<hex>", "file_hint"}` of the gs.abs/1 file (preflop_scope.md §5.4; format: gsabs_format.md, MC9); a reader needs it only to expand bucket strategies to combos (`gs::cardabs::Abstraction::bucket`, `board_buckets`) |
| `provenance` | §3's plus `sampler` (`es`), `mode` (`hogwild` / `deterministic`), `seed`, `threads`, `batch`, `traversals_per_iteration`, `terminal_model`, the equity-table hashes, and `metrics` in explicit units (`avg_pos_regret_mbb`, `samples`, `ev_seat<s>` in mbb/hand; never `exploitability_pct`) |
| `tree` | `{"fingerprint": "fnv1a64:<hex>" over the tree/v2 bytes, "nodes", "section": "tree/v2"}` |
| `layout` | `{"classes": 169, "quant": "f32" or "u16", "buckets": {"flop": B, "turn": B, "river": B}}` |
| `state` | Full only: `{"regret": "f32", "average": "f64", "t": MCCFR iterations, "round": n, "epoch": k, "mode", "seed", "batch"}` |

### 8.2 Required sections

**`tree/v2`** (raw): `u32 node_count`, `u32 seats` (N), `u32 record_size` (= 32 + 4N), then one record per
node of the template tree in node-id order: the preflop tree in depth-first pre-order with children in
action order (the order of `tools/mccfr/rules_tree.py`), then, for blueprints, each flop root's postflop
template (§4.1's order within the root; turn and river chance nodes once). Record:

| Off | Type | Field |
|---|---|---|
| 0 | u32 | parent (`0xFFFFFFFF` for the root) |
| 4 | u8 | kind: 0 decision, 1 chance (a dealt flop with postflop below, or a turn / river), 2 fold terminal, 3 all-in showdown (k-way), 4 flop-root leaf (no postflop in this file or this spot) |
| 5 | u8 | street (0 preflop … 3 river; a chance node: the street it ends) |
| 6 | u8 | actor (decision) or the number of live seats (showdown, flop root); `0xFF` otherwise |
| 7 | u8 | incoming action kind (§4.1's codes) |
| 8 | u8 | number of children (preflop at most 12: gs.spot/2 caps `raise` at 8 sizes; a chance node at most 49 cards) |
| 9 | u8 | child index in the parent (`0xFF` root) |
| 10 | u8 | flags: bit 0 all-in runout chance node, bit 1 cards per deal is 3 (a flop), bits 2-4 pot type at a flop root (0 limped, 1 srp, 2 3bp, 3 4bp, 4 5bp+) |
| 11 | u8 | reserved 0 |
| 12 | i32 | incoming amount: street bet-to for raise / all-in, else 0 |
| 16 | i32 | pot after the incoming action (antes included) |
| 20 | u32 | reserved 0 |
| 24 | u64 | decision nodes: index of the node's first **value** (one f32 or u16 entry) in its strategy section's uncompressed payload (`strategy/preflop` for preflop nodes, `strategy/<street>/buckets` for postflop ones: the values of all earlier nodes of that section, 169 × (k − 1) or B × (k − 1) each); else 0. u64 because rich blueprints pass 2^32 values (scope §2.4: about 5.9e9 infoset-actions at B = 5,000) |
| 32 | N × i32 | commitment of each seat since the hand began (blinds and bets; antes are in `spot`) |

Node paths (node_paths.md §8) are rebuilt from kinds, amounts and the seat order; the reader checks the
preflop part against the rule compiler's tree of `spot` (count, fingerprint) like §5 rule 5.

**`strategy/preflop`** (chunked, §4.4 layout): per preflop decision node in node-id order, 169 classes in
class-id order (hand_classes.hpp), `k − 1` values per class for actions `0 … k−2` (the last is the
remainder). `layout.quant` `f32` (default, scope §3.6) or `u16` (§4.4's largest-remainder rule). No presence
packing: every class is stored. Size for 6-max v1: (1,125 − 522) × 169 × 4 B = 0.41 MB.

**`strategy/<street>/buckets`** (blueprints; chunked): per flop root in node-id order, per postflop decision
node of that street in node-id order, per bucket `0 … B−1`, `k − 1` values. One record = one decision node
(all its buckets). 6-max at B = 1,000: (83,040 − 31,892) × 1,000 values × 4 B ≈ 0.20 GB (k − 1 values per
node and bucket).

**`summary/root`** (json): `{"ev": [N values, mbb/hand], "iteration": rounds, "samples": n, "metrics": {...}}`,
plus `"ev_se": [N values, mbb/hand]` when the EVs are sampled estimates (MC6 fix round: the standard errors of
`ev` over `provenance.ev_estimate.deals` deals; absent where the EVs are exact).

### 8.3 Optional sections

| Name | Content |
|---|---|
| `summary/preflop` | json: per preflop decision node (at most all of them; 6-max 522): `path`, `actor`, `actions`, range `action_freq`, `seat_combos`, `action_ev` estimates (MC6 writes every member but `action_ev`: a sampled action-value pass per decision node costs too much at save time; readers treat it as optional, mc6.md §7). The library index (C11) and the browser's lists read it without touching strategy payloads |
| `ev/preflop` | chunked: per preflop decision node and seat, 169 f32 EV estimates (Pio convention, nodeview.md §5) |
| `state/regrets`, `state/averages` | Full only, chunked, zstd level 1, CRC-32: f32 regrets and f64 averages in store order (mccfr.md §5) |
| `locks` | json (MC18, mc18.md): the normalized gs.locks/1 document in effect, as §4.6; written by every save of a locked `nlhe_mccfr` job, re-applied by a continued Full save, kept by Save As; `strategy/preflop` already holds the locked rows |

### 8.4 Save modes

- `full`: everything; continues bit for bit in deterministic mode (V2: N + checkpoint + N = 2N), statistically
  in Hogwild mode. Also the format of the autosave checkpoints (mccfr.md §8).
- `standard`: no `state/*`.
- `preflop_only` (MC6 adds `SaveMode::kPreflopOnly`): the preflop part of `tree/v2` with every flop root
  written as kind 4, `strategy/preflop`, summaries; small (KB to MB) for charts and sharing.

### 8.5 Reading rules

§5's rules 1-4 with `version` 2 and `schema` `gs.sol/2`. A required section the reader does not know →
`kFormat`. Continuing (`build_from_file`) needs `full`, the same `rules_fingerprint`, the same abstraction
fingerprint (`kUnsupported` otherwise) and the same terminal model. Browsing postflop needs the gs.abs/1 file
(`probe_solution` reports whether `file_hint` or the library holds it); without it, preflop browses and
postflop nodes answer `kUnsupported` with the message "abstraction file not found".

### 8.6 Heads-up postflop solutions: gs.sol/1 or gs.sol/2? (decided: option B)

The user decided that gs.spot/1 is deleted outright (preflop_scope.md §9.1 #8). Every gs.sol/1 header embeds
a gs.spot/1 spot (§3), so after MC0b a gs.sol/1 file can only be read if a v1 spot parser survives somewhere.
Options:

| Option | What | Cost |
|---|---|---|
| A. HU keeps gs.sol/1 | v1 files keep their sections; the header's `spot` becomes gs.spot/2 | A v1 file whose `spot` changed meaning is a silent format change: old files fail, new files claim v1. Goldens regenerate anyway. Not recommended |
| **B. One gs.sol/2 for every engine (recommended)** | HU solutions are gs.sol/2 with `game: "hu_postflop"` and §4's section set, encodings unchanged (`tree`, `hands`, `boards`, `strategy/<street>`, `summary/root`, every §4.6 section); `spot` is gs.spot/2; gs.sol/1 reading is deleted with gs.spot/1 | src/gsol writer and reader (version, schema string, spot handling; the sections are untouched): about 0.25 cycle. Regenerate `golden_river.isol`, `golden_turn.isol` and `tools/gsol_golden` (byte-exact tests keep their meaning). Probe, open and the Store index accept only v2; the index rebuilds (spot keys move to version 3 anyway). **Existing `.isol` files stop opening** (no converter, the same policy as #8); the user re-solves what they want to keep |
| C. Keep a hidden v1 reader | gs.sol/1 files open through an in-memory v1 → v2 spot conversion | Keeps the v1 spot parser alive, contradicting #8; about 0.25 cycle plus its tests |

**Decided (user, 2026-12-07): option B.** One gs.sol/2 for every engine: HU postflop solutions move to
gs.sol/2 (`game: "hu_postflop"`, §4's sections unchanged) in MC0b (+0.25 cycle, preflop_scope.md §8), and
gs.sol/1 reading is deleted together with gs.spot/1: one breaking change instead of two. Sections 1-7 stay
the description of the section encodings that gs.sol/2 reuses for HU. **Done in MC0b** (docs/design/mc0b.md):
the writer, the reader, `probe_solution`, the stub's header-only files and the Store index use gs.sol/2 only,
and the goldens (`golden_river.isol`, `golden_turn.isol`, `tools/gsol_golden`) were regenerated: every
section's bytes are unchanged, only the preamble version and the header (`schema`, `game`, `seats`, `spot`)
differ.

### 8.7 Standalone three-way postflop solutions: `nlhe_postflop3` (MC14 review fix, 2026-12-09)

Written and read by `src/mccfr_engine/flop_backend.cpp` (nlhe_mccfr; mc14.md §6.3). The §8.1 container and
header, with:

| Key | Content |
|---|---|
| `game` | `"nlhe_postflop3"` |
| `seats` | 3 |
| `spot`, `spot_key` | the normalized three-seat gs.spot/2 (starts on the flop, turn or river) and its key |
| `save_mode` | `full` or `standard` |
| `abstraction` | as blueprints (`id`, `fingerprint`, `file_hint`); required |
| `provenance` | as §8.1 (`engine` `nlhe_mccfr`, `game`, `sampler`, `mode`, `seed`, `batch`, `traversals_per_iteration`, `mccfr_iterations`, `options`), plus `best_response_estimate` `{"kind": "sampled", "deals": n}` once measured; `metrics` may hold `exploitability_pct` / `exploitability_chips` here: sampled estimates (mc14.md §7), not exact |
| `tree` | `{"fingerprint": "fnv1a64:<hex>" over the tree/mw bytes, "nodes", "section": "tree/mw"}` |
| `layout` | `{"buckets": {"flop": B, "turn": B, "river": B}, "quant": "f32"}` |
| `state` | Full only, as §8.1 |

Required sections:

* **`tree/mw`** (raw): one 28-byte record per node of the spot's `spot::MultiwayTree` in node-id order: u32
  parent (`0xFFFFFFFF` root), u8 kind (gs::NodeKind: 0 decision, 1 chance, 2 fold, 3 showdown), u8 street (1 flop
  … 3 river), u8 player (the actor at decisions), u8 incoming action kind (gs::ActionKind), u8 children, u8 flags
  (bit 0 all-in runout), u16 folded-seat mask, i32 incoming amount (street bet-to), 3 × i32 each seat's
  commitment since the spot's start (engine chips). The reader rebuilds the tree from `spot` and refuses a file
  whose bytes differ (`kFormat`).
* **`strategy/flop/buckets`, `strategy/turn/buckets`, `strategy/river/buckets`** (chunked, record kind 5, f32):
  per decision node of that street in node-id order (every street is written; a turn spot's flop section has no
  records), B × (k − 1) values, bucket-major (the last action is the remainder).
* **`summary/root`** (json): `{"ev": [3 values, engine chips relative to the root], "iteration": rounds,
  "metrics": {...}}`.

Full saves add `state/regrets` (kind 3, f32) and `state/averages` (kind 6, f64), zstd level 1, CRC-32: every
decision node in node-id order, `B × k` values (the trainer's store order). Continuing needs a Full save, the
same abstraction fingerprint and the same tree; options given to `build_from_file` overlay the stored ones.

### 8.8 Exact heads-up PLO solutions: `hu_postflop_omaha` (PL5, 2026-12-11)

Written and read by `src/gsol/omaha_sol.cpp` (pl5.md §2.1 has the full table). §3's header and §4's sections,
with these differences: `game` `"hu_postflop_omaha"` (the hold'em reader refuses it and names the engine);
`save_mode` `"standard"` or `"no_rivers"` (no Full saves); `layout.hand_space`
`{"cards": K, "count": C(52, K), "order": "colex", "variant": "plo4"}` (plo.md §3.3) and `layout.isomorphism`
false; `hands` per seat `u32 n`, `n × u32` colex ids ascending, `n × f32` weights; `strategy/<street>` as §4.4
with the oversize rule of plo.md §6.1 (a record above 1 MiB forms its own chunk; the writer refuses a record
above the reader's 64 MiB bound with `kUnsupported`). A `no_rivers` file has no `strategy/river`: the reader
re-solves a river subgame when a strategy below it is asked for (pl5.md §3.4). Hold'em files are unchanged.
