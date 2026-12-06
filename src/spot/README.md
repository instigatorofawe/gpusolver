# src/spot: the HU spot adapter (E4)

`gpusolver_spot`: the `gs.spot/1` parser (schemas/gs.spot.v1.json, C2), `check_spot` diagnostics
(schemas/diagnostics.md), normalization and the spot key (schemas/README.md §3-4), the Pio size grammar and
global options (→ `TreeConfig::pio`, E4b), PioSOLVER tree configuration text import / export, `estimate()`,
the `hu_postflop` registry entry and engine options. Entry points: `spot.hpp`; design:
docs/design/spot_adapter.md. JSON: vendored nlohmann/json (third_party/json, MIT), private to this library.

The gs.sol/1 load path (E7a) and `convert_path` still use the interim adapter in `src/gsol/hu_spot.cpp`
(`solfile::hu_spot_compiler()`), which rejects every option it does not implement. E5 points it at
`gpusolver_spot` (gui.md Appendix D, N-1).
