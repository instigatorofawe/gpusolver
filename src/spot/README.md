# src/spot: the HU spot adapter (E4)

Empty in W0. E4 adds `gpusolver_spot`: the `gs.spot/1` parser (schemas/gs.spot.v1.json, C2), `check_spot`
diagnostics (schemas/diagnostics.md), normalization and the spot key (schemas/README.md §4), Pio size
syntax and global options (all-in threshold, add all-in, cap, don't 3-bet, force flop, min bet, one size
after a raise) → `TreeConfig`, and ranges → `PrivateHands`. The facade's `check_spot` / `estimate` and the
HU backend's `build` call it. It must round-trip the C2 goldens byte-identically after canonicalization.

Until then, the gs.sol/1 load path (E7a) and `convert_path` use the interim adapter in `src/gsol/hu_spot.cpp`
(`solfile::hu_spot_compiler()`), which rejects every option it does not implement. When `gpusolver_spot` lands,
E5 points `solfile::hu_spot_compiler()` at it (gui.md Appendix C, N-1).
