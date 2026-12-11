# gs.abs/1: the card-abstraction file

Status: **MC9, 2026-12-07** (docs/design/mc9.md; preflop_scope.md §5.2, §5.4). Writer and reader:
`gs::cardabs::Abstraction` (`include/gpusolver/abs/abstraction.hpp`, `src/abs/abstraction.cpp`); generator: `gsabs
build` (tools/gsabs). Extension `.gsabs`. A blueprint names the abstraction it was trained on by its
fingerprint (mccfr.md §6 option `abstraction`, gsol_format.md §8 header `abstraction`); a changed abstraction
is a different fingerprint, so a blueprint never silently pairs with other tables.

## 1. Principles

- **Content-addressed.** The fingerprint is a hash of the bucket tables (and what makes them meaningful: the
  indexer, the class and bucket counts), not of the file bytes: how the tables were produced (seed, thread
  count, machine, commit, timings) does not enter it.
- **The gs.sol framing** (gsol_format.md §2): magic, version, canonical JSON header, 64-byte aligned sections.
- Integers little-endian. JSON canonical (sorted keys, no whitespace; schemas/README.md §3). Counts and sums
  that may pass 2^53 (inertia) are decimal strings.
- **Reproducible bytes** when the optional `provenance` member is omitted (`gsabs build --no-provenance`): the
  same tables give the same file, byte for byte (zstd is pinned, cmake/GpusolverZstd.cmake).

## 2. File layout

| Offset | Size | Field |
|---|---|---|
| 0 | 6 | magic `"GSABS\0"` (`47 53 41 42 53 00`) |
| 6 | 4 | u32 `version` = 1 |
| 10 | 8 | u64 `header_len` |
| 18 | header_len | header JSON (UTF-8, canonical) |
| … | | zero padding to a multiple of 64 → `data_start` |
| data_start | | sections, each at a multiple of 64 relative to `data_start`, zero padding between |

## 3. Header

| Key | Content |
|---|---|
| `schema` | `"gs.abs/1"` |
| `fingerprint` | `"sha256:<64 hex>"` = sha256 of the canonical JSON of `identity` (as stored) |
| `identity` | `{schema, indexer, streets}`; `indexer` = `{name: "waugh2013", cards, streets: {flop: "[2,3]", turn: "[2,4]", river: "[2,5]"}}`; `streets.<street>` = `{buckets, classes, table_sha256}`, `table_sha256` = sha256 of the street's bucket table as u16 little-endian, in class-index order |
| `features` | the feature definitions (mc9.md §2): `hand_strength`, per street `{kind, bins, runouts, scale, dim, metric, weights}`, `ochs` |
| `clustering` | `preset`, `seed` (string), `seed_derivation`; per street: `{k, metric, seed, points, max_iters, init, init_sample, lloyd_sample (the sample actually used: max(the configured sample, lloyd_per_bucket × k); 0 = Lloyd on all points), lloyd_per_bucket, iterations, converged, inertia (string), empty, reseeds}`; `ochs`: `{k, metric, seed, iterations, converged, inertia}` |
| `checks` | per street `{samples, what}` and `failures` (always 0 in a written file: the generator refuses to write otherwise) |
| `streets` | per street `{centroid_dim, hs_denominator, nonempty_buckets}` |
| `provenance` | optional: `{tool, git, created, machine, threads, peak_rss_bytes, timings}`; no host name |
| `sections` | `[{name, offset, length, codec, sha256}]` in file order; `sha256` of the stored bytes |

## 4. Sections

| Name | Codec | Content |
|---|---|---|
| `buckets/flop`, `buckets/turn`, `buckets/river` | `chunked` | the bucket table: entry i = bucket of hand class i of `hand_indexer(3/4/5)` (1,286,792 / 13,960,050 / 123,156,254 u16) |
| `centroids/<street>` | `raw` | u32 buckets, u32 dim, buckets × dim u16 (the feature's fixed point: CDF bins for flop and turn, OCHS equities for the river) |
| `stats/<street>` | `raw` | u32 buckets, u32 hs_denominator, then per bucket u64 mass (raw hands), u64 hs_sum; mean equity = hs_sum / (mass × hs_denominator) |
| `ochs` | `json` | `{k, cluster_of_class: [169, 13×13 grid order], centres: [k × 48]}` (the river feature's opponent clusters) |

`chunked`: a 32-byte head (u32 entry bytes = 2, u32 chunk count, u64 entries, u64 entries per chunk = 524,288,
u64 reserved), then per chunk 32 bytes (u64 offset from the section start, u64 stored length, u64 raw length,
u8 codec 0 raw / 1 zstd, 7 reserved), then the chunk data. A chunk is zstd level 3 (single frame) unless that
does not shrink it.

## 5. Reading rules

A reader refuses (`FormatError`) a wrong magic, a version other than 1, a header that is not JSON or not
`gs.abs/1`, a section out of bounds or not 64-aligned, a missing section, a chunk table that does not add up, a
chunk that does not decode to its raw length, a bucket id ≥ its street's bucket count, and a `fingerprint` that
is not the sha256 of `identity`. Sizes are checked before anything is allocated from them: a street's
`identity` class count must not exceed its indexer's (and must equal it for a full-size reader), the bucket
section's entry count must equal it, a bucket count must be 1-65,535. It also refuses a centroid dimension
other than 48 (flop, turn) or 8 (river), an `ochs` `k` other than 8 and a `cluster_of_class` entry outside
0..k−1. With verification on (the default) it also recomputes every section's sha256
and every table's sha256 and compares the recomputed identity with the stored one. `Abstraction::load(fingerprint)` reads `<cache>/<hex>.gsabs` and also
refuses a file whose fingerprint is not the requested one (a renamed or mis-cached file).

## 6. Location

Generated files are never committed. `gsabs build` writes `<cache>/<fingerprint hex>.gsabs`, cache =
`$GPUSOLVER_ABS_DIR`, else `~/Library/Caches/gpusolver/abstractions` (macOS) or
`${XDG_CACHE_HOME:-~/.cache}/gpusolver/abstractions` (Linux): the same convention as the equity tables (mc2t.md
§5). The repository holds golden subsets (`tests/fixtures/abs/*.golden`: fingerprint, table hashes, sampled
entries). The app's `Library/abstractions/` (preflop_scope.md §5.4) is the same content-addressed naming; wiring
the app library to it is MC10's (the blueprint loader).

## 7. Merged-index (Omaha) files (PL9)

Omaha abstractions (docs/design/pl9.md §5, `gs::cardabs::OmahaAbstraction`, `include/gpusolver/abs/omaha_abstraction.hpp`)
use this framing, version and cache unchanged, with `identity.indexer.name = "merged"` (PL1m's flush-dead merged
index: `id_space`, `numbering_version` 1, `hole_cards`, per street `board_cards`), a per-street coverage (every
board class or a sorted list), board-local or global buckets, and the sections `coverage/`, `buckets/`,
`centroids/`, `cells/`, `stats/` per street. Each reader refuses the other kind with a `FormatError` naming the
right class; hold'em files and their fingerprints are unchanged.
