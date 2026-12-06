# src/store: the solution library index (v0.2, E7b)

Empty until E7b. E7b adds `gpusolver_store` behind `gs::api::Store` (C1; the facade answers `kUnsupported`
until then, src/api/facade.cpp): a SQLite index at `<library root>/.index/index.sqlite` rebuilt from the
`.isol` files (gs.sol/1 headers and summary sections, docs/design/gsol_format.md), the `.ispot` documents and
`<root>/tags.json`, which stay the source of truth.

The contract is C11, written by W1: docs/design/gui_contracts.md §4.6 (semantics, Store API, search grammar),
`schemas/gs.index.v1.sql` (the DDL; embed this file, do not copy it; checked by CTest `gpusolver_index_schema`)
and `schemas/gs.store.v1.json` (the JSON of `list_json`, `get_json`, `tags_json` and `tags.json`; examples in
`tests/fixtures/store`). SQLite comes as the amalgamation through FetchContent at a pinned version (public
domain), statically linked.
