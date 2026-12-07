# MC3: the rule compiler (results, 2026-12-07)

Spec: docs/design/preflop_scope.md §8 (row MC3), §2, §7.3; spot_v2.md §5. Branch `mc/mc3-rule-compiler`, from
main `67f172f` (MC0 + MC1 merged). Ran in parallel with MC2 (`mc/mc2-poker-core`) and MC4
(`mc/mc4-mccfr-core`); nothing from either was needed.

## 1. What was done

| Scope item | Result | Files |
|---|---|---|
| Rule compiler: a gs.spot/2 rules tree → the N-seat preflop public tree | Library `gs_mccfr_rules` (namespace `gs::mccfr::rules`): the spot model and its JSON reader, validation, and `compile()`, which expands the rule semantics of spot_v2.md §5 into a flat tree: node ids in depth-first pre-order with children in action order, per node kind (decision, fold terminal, k-way all-in showdown, flop root), actor, level, facing, live seats and every seat's commitment, the rule that gave the menu, the pot type and matching `tree.postflop` entry of flop roots; per edge the action kind and street bet-to | `include/gpusolver/mccfr/{rules,preflop_tree}.hpp`, `src/mccfr/{rules,rule_compiler,preflop_tree}.cpp`, `cmake/GsMccfrRules.cmake` |
| C4 path tokens | `token()`, `path()`, `walk()` (seat prefixes checked, the stub's error cases as an enum) | `preflop_tree.hpp` |
| Terminal kinds, dense indices | Fold, showdown with its player count, flop root with pot type; decision index and action offsets for dense per-class tables (mccfr.md §5) | `preflop_tree.hpp` |
| Diagnostics (spot_v2.md §8, rule-layer rows) | Never thrown: JSON pointers and severities with gs::api::Diagnostic's fields. Errors for the document shape, seats (count, duplicate ids, stacks), `/game/sb`, the cap, unknown keys, actions, predicates, positions and facings, bad sizes, more than 8 sizes, chips beyond 32 bits, a `seat` entry in a rules.postflop tree, a decision without a legal action (`/tree/preflop`, the message names the path), a multiway flop root (`/tree`, internal) and a tree past the node budget; warnings for positions the seat count lacks, unreachable rules, sizes without `raise`; info for rules no decision uses (a new row in spot_v2.md §8) | `src/mccfr/rules.cpp`, `rule_compiler.cpp` |
| Goldens: the 34 cases and 7 path vectors of MC0 | All reproduced, every count and every node field for field (`mccfr_rules_tree_counts`, `mccfr_rules_path_vectors`, CTest `gpusolver_mccfr_rules_goldens`) | `tests/mccfr_rules/` |
| Push/fold trees for N = 2..10 as goldens | Cases `pushfold_{4,5,7,8}_10bb` added (2, 3, 6, 9, 10 existed): 2^N − 2 decisions, 2^N − 1 terminals (N folds, C(N, k) k-way all-ins); a unit test checks the formula for every N | `tests/fixtures/mccfr/tree_counts.json` |
| Fuzz guarantees (rules 1-7 incl. 4a/4b, open_limps, the cap) against the interpreter | Node for node against `tools/mccfr/rules_tree.py` on random spots (`tools/mccfr/compiler_diff.py`, CTest `gpusolver_mccfr_compiler_diff`): 2-10 seats, caps 2-5, open limps on and off, antes, short blinds, chip units 1/10/25, profiles that offer nothing legal. A C++ property fuzz checks the guarantees on every node (`check_properties`, CTest `gpusolver_mccfr_rules_fuzz_cpp`) | `tools/mccfr/compiler_diff.py`, `src/mccfr/rules_testing.{hpp,cpp}`, `tools/mccfr/rules_compile.cpp` |
| mc0.md's open note on rule 4b | Decided with evidence: rule 4b applies to limps and checks only (§3). Interpreter, compiler and spot_v2.md changed; no golden changed; new semantics case `pushfold_3_short_sb_btn` with its path vector | `tools/mccfr/rules_tree.py`, `docs/design/spot_v2.md` §5.3 |
| Arbitrary trees later | Restrictions stay settings: `max_postflop_players` 2-10 (the schema allows 3 today) and `open_limps` are spot fields; the compiler holds no seat count, no HU case beyond the blind seats of spot_v2.md §3, and is fuzzed with caps up to 5 | |
| The stub | `nlhe_mccfr_stub`'s tree now comes from the compiler (its own port of the semantics is gone); C7 seeds reproduce byte for byte | `src/api/stub/mccfr_stub*.{hpp,cpp}` |
| Extra for MC6 | gs.sol/2 `tree/v2` bytes of the preflop tree (gsol_format.md §8.2, preflop_only form) and the FNV-1a fingerprint, pinned for 6-max v1 | `tree_v2_bytes()`, `fnv1a64()` |
| Tool | `mccfr_rules`: `--counts`, `--paths` (the interpreter's output shapes), `--check`, `--batch`, `--fuzz`, `--emit`, `--bench` | `tools/mccfr/rules_compile.cpp` |

## 2. Interfaces

```cpp
namespace gs::mccfr::rules {
struct RulesSpot {  // game, seats (postflop action order, button last), tree settings and rules
  int64_t chip_unit, bb, sb, ante; AnteMode ante_mode;
  std::vector<std::string> ids; std::vector<int64_t> stacks;
  int max_postflop_players = 2; bool open_limps = false;
  std::vector<PreflopRule> preflop; std::vector<PostflopRule> postflop;
};
ParsedSpot parse_rules_spot(std::string_view json);   // gs.spot/2 or gs.spotdoc/2; diagnostics, never throws
Diagnostics validate(const RulesSpot&);
CompileResult compile(const RulesSpot&, const CompileOptions& = {});   // {ok, too_large, tree, diagnostics}
CompileResult compile_json(std::string_view, const CompileOptions& = {});
class PreflopTree {  // nodes(), edges(id), commit(id), dead(), behind(id, s), pot(id), is_live(id, s),
                     // decision_nodes(), action_offset(d), counts(), token(e), path(id), walk(path)
};
std::vector<uint8_t> tree_v2_bytes(const PreflopTree&);  uint64_t fnv1a64(std::span<const uint8_t>);
}
```

- **Layering.** `gs_mccfr_rules` links nothing (not even `gs_poker`: the rule layer needs no cards); its
  headers use the standard library only, its sources add the vendored nlohmann JSON. CTest
  `gs_core_header_check_gs_mccfr_rules` (the MC1 guard script) enforces it; `cmake/core_header_check.cmake`
  gained one branch so `SOURCE_THIRD_PARTY=json` admits `third_party/json` in sources, never in headers
  (negative fixture `tests/core_header_check/rules_header_includes_json.hpp`). The `mccfr_rules` tool links
  the library alone, so a call into the HU engine would fail to link.
- **Namespace.** MC4's core (`gs_mccfr`) defines `gs::mccfr::NodeKind`, `PublicNode`, … in the same include
  directory; the compiler lives in `gs::mccfr::rules` so one translation unit can include both.
- **Node ids** are the interpreter's visit order, which is also gs.sol/2 tree/v2's order; a decision's edges
  are contiguous, so MC4's `PublicTree` (children as a contiguous run per node) can be filled 1:1.
- **State.** Fixed-size (10 seats: arrays and 16-bit masks), so the compiler never allocates per node beyond
  the output vectors.
- **Path walk errors** map onto C1 codes: `kMalformed`, `kSeatMismatch` → `kInvalidArgument`;
  `kNoSuchAction`, `kPastTerminal`, `kPastFlop` ("postflop is not part of this solution"), `kNotChance` →
  `kNotFound`.

## 3. Rule 4b: limited to limps and checks (decision, with evidence)

mc0.md §8.3 left open whether rule 4b (a level-0 passive entry counts the seats that can still check, the big
blind) over-restricts level-0 all-in calls when other seats are all in. It did: it also removed all-in calls
and calls no other seat can follow, which cannot open a flop. Example (new golden `pushfold_3_short_sb_btn`,
stacks SB 0.9bb, BB 100bb, BTN 0.9bb, push/fold): the BTN calls all-in for 90 chips; the 0.9bb SB could only
fold, because the BB's free check was counted against its all-in call, although the BB then has nobody to
play a flop with. Now rule 4b applies to a limp (spot_v2.md rule 4a's definition) or a check, and only those.

Why it is safe: an all-in call puts no live seat with chips into a flop by itself; a call that no other seat
can follow ends the hand. Every seat that could later open a multiway flop is still held, by the cap (rule
1), by rules 5-6 under the cap, or by rule 4b on its own check. Evidence:

| Check | Result |
|---|---|
| 34 goldens, 7 path vectors | unchanged (interpreter and compiler) |
| Interpreter fuzz (`rules_tree.py --fuzz`, no multiway flop, no empty decision, no limp without open limps) | 100,000 spots (seeds 1, 2), 0 failures (Linux box) |
| Compiler property fuzz, 2-10 seats, caps 2-5 | 1,200,000 spots, 0 failures (§5) |
| Compiler vs interpreter | 250,000 spots, 0 mismatches (§5) |
| What changes (20,000 random spots, seed 11, old vs new interpreter) | 5,596 of 19,861 spots (28 %; the random spots are full of sub-blind stacks); 8,939 nodes gain a call, none loses an action: 6,286 level-0 all-in calls with other seats still holding chips, 2,240 calls that keep chips against seats all in, 413 all-in calls with nobody else holding chips. New subtrees: 18,807 decisions, 25,615 showdowns, 12 flop roots (all 3-way under cap 3) |
| Where rule 4b still binds (20,000 spots, seed 5) | with open limps off: never (the only limp is then the SB's completion into a heads-up pot); with open limps on: 2,594 limps by non-blind seats, 1,822 by the SB, 851 BB checks, 376 SB checks (sb = bb) |

So rule 4b is now purely the open-limp machinery, as spot_v2.md §5.8 intended; the defaults
(`open_limps: false`, cap 2) are unaffected. The alternative (keep it) is a one-line revert in the
interpreter and the compiler; the new golden would then go back to 3 decisions, 5 actions.

## 4. Deviations from the plan

| Plan | Now | Why |
|---|---|---|
| §7.1: the rule compiler inside `gpusolver_mccfr` (`src/mccfr/`) | Its own library `gs_mccfr_rules`, namespace `gs::mccfr::rules`, sources still in `src/mccfr/` | Narrowest dependency (std only, no link deps, guarded); MC4 named its core `gs_mccfr` and uses `gs::mccfr` short names |
| spot_v2.md rule 4b as MC0 wrote it | Limps and checks only | §3 |
| tree/v2 encoding: MC6 | `tree_v2_bytes()` in MC3 | gsol_format.md §8.2 says the reader checks the preflop part against the compiler's tree; one encoder next to the tree avoids a second copy |
| — | `rules_tree.py`: an absent `sb` defaults to bb / 2 rounded down to the chip unit (was bb // 2) | spot_v2.md §4's text; no golden or fuzz spot omits `sb` with a chip unit above 1 |
| — | Five golden cases (39) and one path vector (8) added; MC0's files otherwise unchanged | push/fold for every N; the rule 4b case |
| — | `cmake/core_header_check.cmake`: vendored third-party in sources via `SOURCE_THIRD_PARTY` | the compiler's JSON reader |
| MC3 1.0 cycle | as planned | |

## 5. Tests and measurements

| Platform | Result |
|---|---|
| macOS (M4 Pro, `macos` preset, Ninja, `build/mc3`, -j3, `TOOLCHAINS` set for offline Metal) | full ctest 47/47 passed, 2 schema validators skipped (no `jsonschema` in the system Python); run directly with a jsonschema 4.26 venv: `validate_v2.py` all ok (39 golden cases, 8 path-vector spots). Load 4.0-4.8 |
| Linux box (Ryzen 7 9700X, RTX 5070, CUDA 13; `linux-clang-cuda`, -j6, `~/gpusolver/mc3`) | full ctest 48/48 passed (validators skipped), `gpusolver_cuda_tests` 22.3 s; GPU idle before (0 %, 108 MiB); load 10-19 during the run (other work on the box) |

New tests: `mccfr_rules_{position_names, raise_sizes, tree_counts, path_vectors, pushfold_2_to_10, paths,
tree_v2, diagnostics, settings, postflop_match, fuzz}` in `gpusolver_tests`; CTests
`gpusolver_mccfr_rules_goldens`, `gpusolver_mccfr_rules_fuzz_cpp` (5,000 spots, about 4 s),
`gpusolver_mccfr_compiler_diff` (3,000 spots, about 4 s), `gs_core_header_check_gs_mccfr_rules`,
`gs_core_header_check_negative_rules_json`. The stub's tests (`api_mccfr_stub_*`) and
`gpusolver_mccfr_fixtures_reproduce` now exercise the compiler too.

Long runs (Linux box; one run per configuration):

| Run | Result | Load |
|---|---|---|
| C++ property fuzz, 2-10 seats, caps 2-5, 4 × 250,000 spots (seeds 11-14, commit `64640e6`) | 0 failures; 580M nodes; 153-169 s per process; 0.6 % of spots skipped past 200k nodes | 4.5-6.6 |
| same, final commit, chip units 1/10/25, 200,000 spots (seed 31) | 0 failures; 114M nodes; 146 s | 8-19 |
| Compiler vs interpreter, 4 × 50,000 spots (seeds 21-24, at most 5,000 nodes) | 0 mismatches; 23.0M nodes compared; 3,683 spots with a diagnostic in both, 2,759 too large for both | 5.8-6.2 |
| same, final commit, 50,000 spots (seed 32) | 0 mismatches; 5.5M nodes; 913 with a diagnostic, 738 too large | 8-19 |
| Interpreter fuzz with the new rule 4b, 2 × 50,000 spots | 0 failures | 6 |

Compile time (`mccfr_rules --bench`, median of 20 compiles, one core, parse excluded; Linux box, load 4.5):

| Spot | Nodes | Median |
|---|---:|---:|
| 6-max v1 100bb | 1,126 | 0.041 ms |
| 6-max limps 100bb (open limps) | 1,582 | 0.054 ms |
| 10-max push/fold 10bb | 2,045 | 0.237 ms |
| 10-max v1 100bb | 20,164 | 2.59 ms |
| 10-max alt 100bb | 22,202 | 2.77 ms |
| 10-max v1, 2 sizes per level | 58,012 | 6.83 ms |

The tree is never the bottleneck: MC6 builds it once per job. `bench/solve` was not run: no file of the HU
engine or the shared core (`gs_platform`, `gs_poker`, `gpusolver_core`) changed; the build only gained a
target, and `gpusolver_api` links it for the stub.

## 6. Open questions for the user

1. **Rule 4b** (§3): limited to limps and checks, so a short stack may always call all-in for less, and a deep
   stack may call seats that are all in. No golden changed. Keep it (recommended), or restore MC0's stricter
   reading?
2. **Unused rules** are reported as info diagnostics (`/tree/preflop/<r>`): useful for the rules editor (MC7),
   noisy for profiles shared across seat counts. Keep them, or drop them in check_spot?
3. `max_postflop_players`: the compiler accepts 2-10 and is fuzzed up to 5; the schema still caps it at 3
   (MC14). Raise the schema maximum only with a multiway postflop engine (no action now).

## 7. Merge notes

- Four code commits plus the results-doc commit on `mc/mc3-rule-compiler`; not pushed, not merged. `git merge-tree`
  merges it cleanly with main `0d4af12` (GUI follow-up merged since the branch point), with
  `mc/mc2-poker-core` (`72013dc`) and with `mc/mc4-mccfr-core` (`fe28ade`).
- **Shared files:** `CMakeLists.txt` (one `include(GsMccfrRules)` after `GpusolverSimd`; MC4 adds
  `include(GsMccfr)`, order-independent), `tests/CMakeLists.txt` (one `add_subdirectory(mccfr_rules)`; MC4
  adds `tests/mccfr`), `cmake/core_header_check.cmake` (one branch, §2), `cmake/GpusolverAPI.cmake`
  (`gpusolver_api` links `gs_mccfr_rules` PRIVATE), `src/api/stub/mccfr_stub*`, `tools/mccfr/rules_tree.py`
  (rule 4b, sb default), `tests/fixtures/mccfr/tree_counts.json`, `tests/fixtures/path/preflop/`, docs
  (`spot_v2.md` §5.3, §8, §10, `node_paths.md` §8, `preflop_scope.md` §2.3, §7.1, §7.3, §8 row MC3,
  `mc0.md` §8.3, `tests/fixtures/mccfr/README.md`). MC2 edits the status line and its own row of
  preflop_scope.md, not these lines.
- **After merging with MC4:** compile one translation unit that includes `gpusolver/mccfr/game.hpp` and
  `gpusolver/mccfr/preflop_tree.hpp` (MC6's preflop game will); the namespaces keep them apart.
- **For MC6:** build the NLHE `Game` over `PreflopTree` (decisions → `PublicNode` with 169 classes, `exited`
  = the folded seats, `~live_mask`; terminals and flop roots → terminals or chance nodes; utilities from
  `commit()` + `dead()`); route check_spot's preflop diagnostics through `parse_rules_spot` + `compile`
  (same fields as `gs::api::Diagnostic`); write and check `tree/v2` with `tree_v2_bytes` / `fnv1a64`;
  replace the stub's `McTree` with `PreflopTree` directly.
- **For MC0b:** nothing: the stub and the compiler read only gs.spot/2.
- **Goldens:** if another branch regenerates `tree_counts.json` or a path vector, rerun
  `rules_tree.py --check`, `--check-paths` and `mccfr_rules --check` after the merge; new vectors come from
  `rules_tree.py --case-paths`.
