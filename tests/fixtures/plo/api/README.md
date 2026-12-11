# C7 fixtures: PLO4 hand tables (`HandTablePage`, PL6w)

`Solution::query_hands` pages of the exact PLO engine (`hu_postflop_omaha`), written field by field in the JSON
form of `tests/fixtures/api/README.md` (keys are the C++ field names, floats with 7 significant digits). The spots
are pl5's test spots (pot 100, stacks 300, pot-limit), solved on a job for a fixed number of iterations
(`tools/dump_fixtures/plo_fixtures.cpp`). Every query asks for `kFreq | kEv | kActionEv | kEquity | kEqr`.

| File | Spot | Query | Shows |
|---|---|---|---|
| `query_hands_plo4_river.json` | river root Th8h4s3c2h, 40 iterations | `-`, OOP, `group_by ["made"]` | every column (`available` 31) |
| `query_hands_plo4_river_within.json` | the same | `-`, OOP, `group_by ["hand"]` within the largest made row, top 20 by EV | a drill-down page (leaf rows) |
| `query_hands_plo4_turn.json` | turn root Jc8d5d2s, 20 iterations | `X`, IP, `group_by ["made"]` | turn equity over the 48 rivers |
| `query_hands_plo4_flop.json` | flop root Jc8d5d, 10 iterations | `-`, OOP, `group_by ["made"]` | no flop equity: `available` 7 (`freq`, `ev`, `action_ev`), equity columns 0 |

Units: chips (`ev`, `action_ev`: the pot share at the node, nodeview.md §5), combos (`combos`, `reach`), fractions
(`freq`, `equity`). Real-engine floats are not byte-stable across compilers, so the check is a tolerance:
`api_pl6w_fixtures` regenerates the pages and compares them (strings, booleans and counts exactly, other numbers
within 1e-5 relative). Regenerate with

```
cmake --build build --target dump_fixtures
./build/dump_fixtures --plo tests/fixtures/plo/api
```
