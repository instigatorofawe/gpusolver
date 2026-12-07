# Spot schemas (contract C2)

Status: **frozen in W0** (gui.md §5.1, §6.1 C2). JSON Schema draft 2020-12.

| File | Document | Used by |
|---|---|---|
| `gs.spot.v1.json` | `gs.spot/1`: one spot (game, players, start, ranges, tree) | E4 (C++ parser, `check_spot`, the HU adapter), `SpotSpec` (Swift), `gs.sol/1` header, deep links `isolver://solve` |
| `gs.spotdoc.v1.json` | `gs.spotdoc/1`: the `.ispot` document (`{spot, engine, targets, solutions, ui}`) | `SpotDocument` (Swift, `ReferenceFileDocument`), templates |
| `examples/*.ispot` | goldens: S3 QsJh2h, S4 QsJh2h (gui.md "S3"/"S4" bench spots), S3 QsJh2d (rainbow) | round-trip tests |
| `diagnostics.md` | the JSON pointers `check_spot` reports, with their conditions | E4, SpotSetupFeature (inline errors) |
| `gs.store.v1.json` | v0.2 (W1, C11): the JSON crossing `gs::api::Store`: gs.store.query/1, gs.store.list/1, gs.store.tags/1, and `<library root>/tags.json` (gs.tags/1) | E7b, U5 (docs/design/gui_contracts.md §4.6) |
| `gs.index.v1.sql` | v0.2 (W1, C11): the SQLite DDL of the library index (`.index/index.sqlite`, a rebuildable cache) | E7b (embeds it), checked by `tools/schemas/check_index.py` |
| `gs.locks.v1.json` | v0.2 (E10, E10b): `gs.locks/1`, the node-lock document of `Job::check_locks` / `apply_locks` / `get_locks` and the gs.sol/1 `locks` section | E10, U11 (docs/design/gui_contracts.md §4.13) |
| `gs.tree_provenance.v1.json` | v0.2 (E8b): `gs.tree_provenance/1`, the optional gs.sol/1 `tree_provenance` section (bet-size provenance per tree node) | E8b, U9 (docs/design/gui_contracts.md §4.11.1) |

## 1. Shape and decisions

- **Seats are arrays** (`players`), referenced by `id` everywhere (`ranges`, `committed`, `sizes[].seat`);
  `role` (`OOP`/`IP`) is a label only. HU postflop needs exactly 2 players; multiway engines reuse the shape.
- **Chips** are numbers in the spot's unit (`game.chip_unit`, default 1); `start.pot` includes all pre-spot
  money; `start.committed` records what each seat put in before the spot (the HU engine needs only the pot;
  multiway and preflop-rooted engines need the split).
- **Rake** is `game.rake {pct, cap}` (cap in chips, null = none). The HU engine applies it from E15 with
  postflop-solver's semantics (docs/design/rake.md): `TreeConfig::rake_rate = pct / 100`, `rake_cap = cap`
  (null = +infinity). As in pfs, `cap: 0` means no rake even when `pct > 0`.
- **Tree** is a tagged union on `kind`: `sizes` (Pio-style size lists per street and seat, implemented) and
  `rules` (reserved for an MCCFR engine, D26). Inside `sizes`:
  - size strings use Pio syntax by default (`syntax: "pio"`): a bare number is % of the pot, `c` chips,
    `x` a raise multiple of the bet faced, `e` geometric (`2e` = two streets), `a` all-in; `syntax:
    "engine"` takes the engine's own syntax (`33%`, `3x`, `e`, `a`, tree_config.hpp);
  - engine thresholds `add_allin_spr`, `force_allin_spr`, `merging` (0 = off);
  - Pio's global options: `allin_threshold_pct_stack` (all-in threshold, % of the starting effective
    stack), `add_allin` (`{max_pot_pct}`: add an all-in only where another size exists and the all-in, over the
    call, is less than that % of the pot after the call), `raise_cap` + `cap_mode` (betting cap per street; `nl`: the last bet is
    all-in, `limit`: call only), `dont_3bet`, `force_flop`, `min_bet` (chips), `one_size_after_raise`
    (replacement sizes after a raise); E4 additions: per street and seat `add_allin` / `dont_3bet` overrides in
    `sizes.<street>[]` (Pio's flags are per street and player) and the donk size `"none"` (no leading bet,
    Pio's empty donk field; `""` keeps meaning "OOP's regular bet sizes");
  - `edits` is reserved for tree edits (v0.2, E8). Since W1 its items have a schema: ops `add_size`,
    `remove_action`, `replace_sizes`, `raise_cap`, each keyed by a template path (`D*` for chance steps;
    docs/design/gui_contracts.md §4.7). `check_spot` still warns that a non-empty list is ignored until E8.
- Unknown keys are rejected (`additionalProperties: false`) except under `engine.options` in the spotdoc
  (engine-specific JSON, D37) and `ui`.

## 2. Versioning

`schema` is `gs.spot/1` / `gs.spotdoc/1`. Adding an optional field with a default that preserves meaning is
a minor change (same version, schema file updated, goldens unchanged). Changing a meaning or adding a
required field makes `gs.spot/2` with a converter. Readers reject an unknown major version.

## 3. Canonical form

The canonical form is the byte form used to compare documents across C++ and Swift, to write JSON inside
`gs.sol/1`, and (after normalization, §4) to hash the spot key. Rules (`tools/schemas/canonicalize.py`,
Swift `CanonicalJSON`, C++ E4):

1. Object members whose value is `null` are **dropped** (null and absent mean the same: the default).
2. Object keys sorted by Unicode code point; array order kept.
3. No insignificant whitespace; UTF-8 output.
4. Strings: escape only `"`, `\`, and control characters (`\b \f \n \r \t` short forms, others `\u00XX`
   lowercase hex); everything else literal (no `\/`, no non-ASCII escapes).
5. Numbers: an integral value with magnitude below 2^53 is written as an integer (`27.0` → `27`, `-0` →
   `0`); any other value in the shortest form that round-trips a binary64 (`0.15`, `27.5`).
   `true`/`false` as such.

Vectors: `tests/fixtures/spot/vectors.json` (`{in, out}` pairs), and the canonical forms of the goldens
`tests/fixtures/spot/<name>.canonical.json`. Tests: `tools/schemas/validate.py` (CTest
`gpusolver_schema_validate`, skipped without the `jsonschema` package), Swift `CanonicalJSONTests`
(vectors, decode → encode → canonicalize == committed canonical form). E4's C++ parser must pass the same.

## 4. Normalization (E4)

`check_spot` returns `normalized_json`: the canonical form after filling every default explicitly, sizes
rewritten in engine syntax, ranges in the engine's compact text form, board cards sorted within the flop.
The spot key is `"<version>:<hex digest of normalized_json>"`; E4 fixed the digest: the first 32 hex digits
of SHA-256 (`1:394a6d0198e185f18cfc5174502304f8` for S3 QsJh2h); only the `<version>:` prefix is contract,
since keys are an index column (D36). The full normalization rules are in docs/design/spot_adapter.md §4. Normalization never changes meaning: the
tree built from the original and from the normalized spot is identical (tree fingerprint, gsol_format.md).

## 5. gs.spot/2 and gs.spotdoc/2 (MC0, 2026-12-07)

`gs.spot.v2.json` and `gs.spotdoc.v2.json` are the clean redesign for 2 to 10 seats (contract:
docs/design/spot_v2.md). Per the user's decision of 2026-12-07 there is **no converter**: gs.spot/1 is
deleted outright by package MC0b (docs/design/preflop_scope.md §8) after the GUI package U7 merges; until
then v1 is what the code reads and §2's "converter" sentence does not apply. Goldens: `examples/v2/`
(S3 QsJh2h as a postflop-rooted HU spot, the 6-max 100bb game, push/fold 6-max 10bb with antes, an HU 100bb
blueprint). `tools/schemas/validate_v2.py` validates them, every spot of `tests/fixtures/mccfr/tree_counts.json`
and of `tests/fixtures/path/preflop`, and checks that broken variants are rejected (CTest
`gpusolver_schema_validate_v2`, skipped without the `jsonschema` package). Canonical form is §3's; gs.spot/2 keys are
version 3, `3:<hex>` (spot_v2.md §7; versions 1 and 2 are gs.spot/1's).
