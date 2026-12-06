# src/store: the solution library index (v0.2, W1 / E7b)

Empty in W0. v0.2 adds `gpusolver_store` behind `gs::api::Store` (C1; W0 returns `kUnsupported` from the
stub): a SQLite index (`Library/.index/index.sqlite`, contract C11: tables `spots`, `solutions`, `nodes`,
`tags`; `spot_key` and `spot_key_v` as plain columns) rebuilt from the `.isol` files (gs.sol/1 headers,
docs/design/gsol_format.md), which stay the source of truth.
