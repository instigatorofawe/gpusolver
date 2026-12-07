# gs.sol/1: the solution file format (contract C9)

Status: **frozen in W0** (gui.md §3.8, §6.1 C9). Files use the extension `.isol` (UTI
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
| 6 | 4 | u32 `version` = 1 |
| 10 | 8 | u64 `header_len` (bytes of the header JSON) |
| 18 | header_len | header JSON (UTF-8, canonical) |
| … | | zero padding to a multiple of 64 → `data_start` |
| data_start | | sections, each starting at a multiple of 64 **relative to data_start**, zero padding between |

`probe_solution` reads 18 bytes plus the header only (milliseconds, even for multi-GB files). Section
offsets are relative to `data_start` so the header never depends on its own length.

## 3. Header JSON

| Key | Type | Content |
|---|---|---|
| `schema` | string | `"gs.sol/1"` |
| `solution_id` | string | UUIDv7, lowercase, generated per solve (JobCore at save). Identity of the file (D36) |
| `save_mode` | string | `standard` (v0.1), `full`, `no_rivers`, `no_turns` |
| `spot` | object | the normalized `gs.spot/1` the tree was built from (schemas/gs.spot.v1.json) |
| `spot_key` | string | `"<v>:<hex>"` index key (D36); omitted when not computed |
| `provenance` | object | `engine`, `version`, `git`, `backend`, `options` (engine JSON), `iterations`, `metrics` (id → value), `trace` (array of `[iteration, seconds, value]`), `wall_s`, `machine`, `created` (RFC 3339 UTC); optional (v0.2, W1): `parent_solution_id`, the solution this one re-saves or continues (gui_contracts.md §4.5–§4.6) |
| `tree` | object | `fingerprint` (`"fnv1a64:<16 hex>"` over the `tree` section bytes), `nodes`, `section` (`"tree"`) |
| `layout` | object | `hand_order` (`"engine"`: hands section order), `isomorphism` (bool), `quant` (`u16` / `u8`), `boards_fingerprint` (`"fnv1a64:<hex>"` over the `boards` section; omitted without chance nodes) |
| `sections` | array | `{name, offset, length, codec, required, street?}` in file order |

Section codecs: `raw` (bytes as described), `json` (canonical JSON text), `chunked` (the section carries its
own chunk table with a codec per chunk, §4.4), `zstd` (the whole section is one zstd frame).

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
**Loading in v0.1** rebuilds the tree from `spot` and compares the fingerprint (mismatch → `kFormat`); from
v0.2 (E8, tree edits) this section is the source of truth.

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
  Reference: `quantize_u16` in tools/gsol_golden/gsol_v1.hpp (tested for k ≤ 8 by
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
| `summary/nodes` | top-K node summaries (per-action freq / EV, per-seat EV / equity / EQR), json or chunked | v0.2 (E7b) |
| `summary/turns` | every turn card at the first decisions | v0.2 (E7b) |
| `summary/categories` | per-category frequency and share | v0.2 (after E6) |
| `values/<street>` | chunked: i16 EV + per-record f32 scale, u16 equity (flop / turn) | v0.2 (E7b) |
| `state/<street>` | Full saves only: regrets + cumulative strategy (f32 or f16), chunked | v0.2 (E7b) |

## 5. Reading rules

1. Bad magic, `version` ≠ 1, truncated header, header not JSON, `schema` ≠ `gs.sol/1` → `kFormat`.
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
6. Strategy records decode to `q / 65535` (the remainder action `(65535 − Σ q) / 65535`); hands blocked by an
   instance board get `1/k` (ignored by the solver). A combo whose live reach was below one u16 step can have
   reach 0 after loading, so `present` of a loaded node may lose such combos (nodeview.md §3).
7. `probe_solution` reads the preamble and header only, then sizes the CpuSolver layout without allocating:
   `open_bytes` = arena × 1.1 + 8 MiB (S3 QsJh2h: 1.85 GiB estimated, 1.72 GiB measured).

## 6. Writing rules

Atomic and crash-safe: write `<file>.tmp-<solution_id>`, flush it to the disk (`F_FULLFSYNC` on macOS), then
`rename`, then fsync the directory. Sections in the order `tree`, `hands`, `boards`,
`strategy/flop`, `strategy/turn`, `strategy/river`, `summary/root`, then optional ones. The header is built
last (offsets known) and written first.

## 7. The golden file

`tests/fixtures/gsol/golden_river.isol` (2.5 KB): the river spot `tests/fixtures/gsol/golden_river.spot.json`
(QsJh2h8d3c, pot 100, stacks 200, 50% pot bet, no raise; OOP `QQ,JJ,AQs,KQs,T9s,76s`, IP
`AA,KK,AJs,QJs,A5s`) solved by `RefSolver` for 300 iterations, fixed `solution_id` and provenance. It
contains `tree` (9 nodes), `hands`, `strategy/river` (one raw chunk), `summary/root`; no `boards` (no chance
nodes). Regenerate (only with a format change):
`cmake --build build --target make_gsol_golden && ./build/make_gsol_golden tests/fixtures/gsol/golden_river.isol`.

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
