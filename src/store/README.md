# src/store: the solution library index (v0.2, E7b)

`gpusolver_store` behind `gs::api::Store` (C1; the noexcept facade is src/api/store_api.cpp): a SQLite index
at `<library root>/.index/index.sqlite` rebuilt from the `.isol` files (gs.sol/1 headers and summary sections,
docs/design/gsol_format.md), the `.ispot` documents under `Trees/` and `<root>/tags.json`, which stay the
source of truth.

* `library.{hpp,cpp}`: opening (and rebuilding) the index, `scan`, `list_json` / `get_json`, `set_tags` /
  `tags_json`, `remove`. Errors inside are `StoreError` (a status code and location); the facade turns
  every exception into a `Status` or a gs.store.* document with that status.
* `search.{hpp,cpp}`: gs.store.query/1 parsing, the search-text grammar, matching and ordering of records.

The contract is C11, written by W1: docs/design/gui_contracts.md §4.6 (semantics, Store API, search grammar),
`schemas/gs.index.v1.sql` (the DDL; embedded at build time as `store/index_sql.inc` by
cmake/GpusolverAPI.cmake, never copied; checked by CTest `gpusolver_index_schema`) and
`schemas/gs.store.v1.json` (the JSON of `list_json`, `get_json`, `tags_json` and `tags.json`; examples in
`tests/fixtures/store`). SQLite comes as the amalgamation through FetchContent at a pinned version (public
domain), statically linked (cmake/GpusolverSqlite.cmake). Results and decisions: docs/design/v02_e7b.md.
