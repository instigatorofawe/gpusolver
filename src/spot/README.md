# src/spot: the HU spot adapter (E4)

`gpusolver_spot`: the `gs.spot/2` parser for heads-up postflop spots (schemas/gs.spot.v2.json,
docs/design/spot_v2.md; gs.spot/1 was deleted in MC0b and is refused with kFormat), `check_spot` diagnostics
(schemas/diagnostics.md), normalization and spot key version 3 (`spot_key.hpp`, spot_v2.md §7), the Pio size grammar and
global options (→ `TreeConfig::pio`, E4b), PioSOLVER tree configuration text import / export, `estimate()`,
the `hu_postflop` registry entry and engine options. Entry points: `spot.hpp`; design:
docs/design/spot_adapter.md. JSON: vendored nlohmann/json (third_party/json, MIT), private to this library.

The gs.sol/2 load path (`src/gsol/hu_spot.cpp`) and the HU session backend (`src/session/hu_spot.cpp`) both
compile spots through this library; their former interim adapters are gone.
