# Spot schemas (contract C2)

Status: version 2 since MC0b (2026-12-07): `gs.spot/2` / `gs.spotdoc/2` (docs/design/spot_v2.md) replaced the
W0 `gs.spot/1` / `gs.spotdoc/1`, which were deleted without a converter. JSON Schema draft 2020-12.

| File | Document | Used by |
|---|---|---|
| `gs.spot.v2.json` | `gs.spot/2`: one spot (game, seats, start, tree; ranges on the seats) | the C++ parser (`check_spot`, the HU adapter, the MCCFR rule layer), the `gs.sol/2` header, the GUI spot document |
| `gs.spotdoc.v2.json` | `gs.spotdoc/2`: the `.ispot` document (`{spot, engine, targets, solutions, ui}`) | the GUI spot document, templates |
| `examples/*.ispot` | the HU templates (gs.spotdoc/2): S3 QsJh2h, S4 QsJh2h (gui.md "S3"/"S4" bench spots), S3 QsJh2d (rainbow); the GUI's Tree ▸ Templates | round-trip tests, templates |
| `examples/v2/*.ispot` | the gs.spot/2 contract goldens: S3 QsJh2h, 6-max 100bb, push/fold 6-max 10bb, HU 100bb blueprint | schema and rule-layer tests |
| `diagnostics.md` | the JSON pointers `check_spot` reports, with their conditions | E4, SpotSetupFeature (inline errors) |
| `gs.store.v1.json` | v0.2 (W1, C11): the JSON crossing `gs::api::Store`: gs.store.query/1, gs.store.list/1, gs.store.tags/1, and `<library root>/tags.json` (gs.tags/1) | E7b, U5 (docs/design/gui_contracts.md §4.6) |
| `gs.index.v1.sql` | v0.2 (W1, C11): the SQLite DDL of the library index (`.index/index.sqlite`, a rebuildable cache) | E7b (embeds it), checked by `tools/schemas/check_index.py` |
| `gs.locks.v1.json` | v0.2 (E10, E10b): `gs.locks/1`, the node-lock document of `Job::check_locks` / `apply_locks` / `get_locks` and the gs.sol `locks` section | E10, U11 (docs/design/gui_contracts.md §4.13) |
| `gs.tree_provenance.v1.json` | v0.2 (E8b): `gs.tree_provenance/1`, the optional gs.sol `tree_provenance` section (bet-size provenance per tree node) | E8b, U9 (docs/design/gui_contracts.md §4.11.1) |

## 1. Shape and decisions

- **Seats are an array** (`seats`) in postflop action order: in a heads-up postflop spot `seats[0]` is OOP and
  `seats[1]` IP. Each seat carries its `id`, `stack`, `range` and (postflop-rooted) `committed`; size entries
  name a seat by `seat` (its id) or `role` (`OOP`/`IP`), not both. Roles are derived from the order, never
  stored on a seat (spot_v2.md §3, §6).
- **Chips** are numbers in the spot's unit (`game.chip_unit`, default 1); `start.pot` includes all pre-spot
  money; `seats[].committed` records what each seat put in before the spot (default: half the pot each; the
  HU engine needs only the pot).
- **Rake** is `game.rake {pct, cap, no_flop_no_drop, cap_tiers}` (cap in chips, null = none; `cap_tiers` since UA5:
  caps by players dealt in or players who saw the flop, docs/design/spot_v2.md §4). The HU engine applies it from E15 with
  postflop-solver's semantics (docs/design/rake.md): `TreeConfig::rake_rate = pct / 100`, `rake_cap = cap`
  (null = +infinity). As in pfs, `cap: 0` means no rake even when `pct > 0`.
- **Tree** is a tagged union on `kind`: `sizes` (Pio-style size lists per street and seat: postflop-rooted
  spots) and `rules` (the N-seat rule layer of preflop-rooted spots, solved by the MCCFR engines; spot_v2.md
  §5). Inside `sizes`:
  - size strings use Pio syntax by default (`syntax: "pio"`): a bare number is % of the pot, `c` chips,
    `x` a raise multiple of the bet faced, `e` geometric (`2e` = two streets), `a` all-in; `syntax:
    "engine"` takes the engine's own syntax (`33%`, `3x`, `e`, `a`, tree_config.hpp);
  - engine thresholds `add_allin_spr`, `force_allin_spr`, `merging` (0 = off);
  - Pio's global options: `allin_threshold_pct_stack` (all-in threshold, % of the starting effective
    stack), `add_allin` (`{max_pot_pct}`: add an all-in only where another size exists and the all-in, over the
    call, is less than that % of the pot after the call), `raise_cap` + `cap_mode` (betting cap per street; `nl`: the last bet is
    all-in, `limit`: call only, `max`: the largest legal bet, which is `nl` under no-limit and the only
    maximum spelling under `game.limit: "pl"`, PL3), `dont_3bet`, `force_flop`, `min_bet` (chips), `one_size_after_raise`
    (replacement sizes after a raise); E4 additions: per street and seat `add_allin` / `dont_3bet` overrides in
    `sizes.<street>[]` (Pio's flags are per street and player) and the donk size `"none"` (no leading bet,
    Pio's empty donk field; `""` keeps meaning "OOP's regular bet sizes");
  - `edits` is reserved for tree edits (v0.2, E8). Since W1 its items have a schema: ops `add_size`,
    `remove_action`, `replace_sizes`, `raise_cap`, each keyed by a template path (`D*` for chance steps;
    docs/design/gui_contracts.md §4.7). `check_spot` still warns that a non-empty list is ignored until E8.
- Unknown keys are rejected (`additionalProperties: false`) except under `engine.options` in the spotdoc
  (engine-specific JSON, D37) and `ui`.

## 2. Versioning

`schema` is `gs.spot/2` / `gs.spotdoc/2`. Adding an optional field with a default that preserves meaning is
a minor change (same version, schema file updated, goldens unchanged). Changing a meaning or adding a
required field makes a new major version. Readers reject an unknown major version; a `gs.spot/1` or
`gs.spotdoc/1` is refused with `kFormat` and a message saying it was made by an older version of iSolver
(no converter, no back-compat: the user's decision of 2026-12-07).

## 3. Canonical form

The canonical form is the byte form used to compare documents across C++ and Swift, to write JSON inside
`gs.sol/2`, and (after normalization, §4) to hash the spot key. Rules (`tools/schemas/canonicalize.py`,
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
`gpusolver_schema_validate`, skipped without the `jsonschema` package) and the C++ spot tests.

## 4. Normalization (E4)

`check_spot` returns `normalized_json`: the canonical form after filling every default explicitly (`sb`,
`ante`, `rake.no_flop_no_drop`, each seat's `committed`), sizes rewritten in engine syntax with `seat` ids,
ranges in the engine's compact text form, board cards sorted within the flop. The spot key (version 3,
spot_v2.md §7) is `"3:"` + the first 32 hex digits of the SHA-256 of the normalized spot after suit
canonicalization (board canonicalized, dead combos stripped, ranges permuted with the stabilizer tie-break):
`3:286e481d05ad6994041b450747c1558f` for S3 QsJh2h. Only the `<version>:` prefix is contract, since keys are an
index column (D36); the library index rebuilds rows of another key version. The full normalization rules are in docs/design/spot_adapter.md §4. Normalization never changes meaning: the
tree built from the original and from the normalized spot is identical (tree fingerprint, gsol_format.md).

## 5. gs.spot/2 and gs.spotdoc/2 (MC0, MC0b)

`gs.spot.v2.json` and `gs.spotdoc.v2.json` are the clean redesign for 2 to 10 seats (contract:
docs/design/spot_v2.md, MC0). MC0b (docs/design/mc0b.md) moved every reader and writer to them and deleted
gs.spot/1 and gs.spotdoc/1 with their schemas; there is no converter. `tools/schemas/validate.py` validates the
templates (`examples/*.ispot`), the goldens (`examples/v2/`), every spot of
`tests/fixtures/mccfr/tree_counts.json` and of `tests/fixtures/path/preflop`, and checks that broken variants
are rejected (CTest `gpusolver_schema_validate`). Keys 1 and 2 (gs.spot/1's) are gone; gs.spot/2 keys are
version 3, `3:<hex>`.
