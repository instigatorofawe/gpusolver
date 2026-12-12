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
| Diagnostics (spot_v2.md §8, rule-layer rows) | Never thrown: JSON pointers and severities with gs::api::Diagnostic's fields. Errors for the document shape (wrong-typed members included), seats (count, duplicate ids, ids outside the schema's pattern, stacks), `/game/sb`, the cap, unknown keys, actions, predicates, positions and facings, bad sizes, more than 8 sizes, chips beyond 32 bits, a `seat` entry in a rules.postflop tree, a decision without a legal action (`/tree/preflop`, the message names the path), a multiway flop root (`/tree`, internal) and a tree past the node or line-depth budget (fix round, §8); warnings for positions the seat count lacks, unreachable rules, sizes without `raise`; info for rules no decision uses (a new row in spot_v2.md §8) | `src/mccfr/rules.cpp`, `rule_compiler.cpp` |
| Goldens: the 34 cases and 7 path vectors of MC0 | All reproduced, every count and every node field for field (`mccfr_rules_tree_counts`, `mccfr_rules_path_vectors`, CTest `gpusolver_mccfr_rules_goldens`) | `tests/mccfr_rules/` |
| Push/fold trees for N = 2..10 as goldens | Cases `pushfold_{4,5,7,8}_10bb` added (2, 3, 6, 9, 10 existed): 2^N − 2 decisions, 2^N − 1 terminals (N folds, C(N, k) k-way all-ins); a unit test checks the formula for every N | `tests/fixtures/mccfr/tree_counts.json` |
| Fuzz guarantees (rules 1-7 incl. 4a/4b, open_limps, the cap) against the interpreter | Node for node against `tools/mccfr/rules_tree.py` on random spots (`tools/mccfr/compiler_diff.py`, CTest `gpusolver_mccfr_compiler_diff`): 2-10 seats, caps 2-5, open limps on and off, antes, short blinds, chip units 1/10/25, profiles that offer nothing legal. A C++ property fuzz checks the guarantees on every node (`check_properties`, CTest `gpusolver_mccfr_rules_fuzz_cpp`) | `tools/mccfr/compiler_diff.py`, `src/mccfr/rules_testing.{hpp,cpp}`, `tools/mccfr/rules_compile.cpp` |
| mc0.md's open note on rule 4b | Decided with evidence: rule 4b applies to limps and checks only (§3); with open limps on, MC0's reading stays (user decision 2026-12-07, §3, §6). Interpreter, compiler and spot_v2.md changed; no MC0 golden changed (trees with short stacks do change, §3); new semantics case `pushfold_3_short_sb_btn` with its path vector | `tools/mccfr/rules_tree.py`, `docs/design/spot_v2.md` §5.3 |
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

So rule 4b is now purely the open-limp machinery, as spot_v2.md §5.8 intended. With the defaults
(`open_limps: false`, cap 2) the new rule 4b never binds, but that does not leave default trees unchanged: where
stacks are short, the all-in calls MC0's reading removed come back (the new golden `pushfold_3_short_sb_btn`
uses the defaults). The alternative (MC0's reading) is a one-line revert in the interpreter and the compiler;
the new golden would then go back to 3 decisions, 5 actions.

**The trade-off (found in review): forced big-blind jams behind a limp.** With open limps on, an all-in call
for less that MC0 removed can now leave the big blind with a level-0 check that rule 4b removes (the check
would make a multiway flop root); rule 7 then leaves it only its all-in, with every hand. Example (profile
`limps`, seats SB, BB, CO 100bb and BTN 0.5bb): the CO limps, the BTN calls all-in for 0.5bb, the SB folds,
and the BB's only action is `A10000`. Under MC0 the BTN could only fold at `C`, so the line did not exist:
MC0 forced a short stack to fold, MC3 can force the big blind to jam. Census (old vs new interpreter, seed 7,
3,990 random spots compared: 2,799 with open limps off, 1,191 on; single-action decisions):

| | MC0 | MC3 | Hybrid (MC3 with open limps off, MC0's counting with them on) |
|---|---:|---:|---:|
| Spots whose tree differs from MC0, limps off / on | - | 708 / 393 | 708 / 0 |
| Fold-only decisions, limps off / on | 5,596 / 2,338 | 4,634 / 1,665 | 4,634 / 2,338 |
| All-in-only decisions, limps off / on | 48 / 3 | 164 / 181 | 164 / 3 |
| of these: the BB at level 0 (limps on) | 0 | 137 | 0 |
| of these: 10bb or more behind, limps off / on | 21 / 2 | 74 / 78 | 74 / 2 |

So 294 of MC3's all-in-only decisions are new, 137 of them the big blind at level 0, all with open limps on.
With open limps off every all-in-only decision (MC0's and MC3's alike) is a small blind with sb = bb whose
level-0 check is a limp that rule 4a removes when it is not folded to (the random spots draw sb = bb a
quarter of the time); none is a big blind. The hybrid gives MC3's trees with open limps off and MC0's with
them on; it is a one-line condition in the interpreter and the compiler.

**Decided (user, 2026-12-07): the hybrid** (open question 1, option (c)), applied on `mc/int-mc2-mc4`: rule
4b counts every passive entry with open limps on (MC0) and only limps and checks with them off (MC3), in
`rules_tree.py` (the arbiter), `rule_compiler.cpp` and spot_v2.md §5.3. No golden or path vector changed
(the open-limps goldens are MC0's trees; `pushfold_3_short_sb_btn` has open limps off). Checks after the
change (Mac): `rules_tree.py --check` and `mccfr_rules --check` 39 cases, 0 mismatches; `--check-paths` up to
date; compiler vs interpreter 2 × 4,000 spots (about 30 % with open limps on) plus 2,000 with 34 % wide spots,
0 mismatches in 1.3 million nodes; compiler property fuzz 50,000 spots, 0 failures; interpreter fuzz
2 × 10,000 spots, 0 failures. Census (every spot interpreted with open limps off and on, 2 × 4,000 spots,
seeds 7 and 8, `random_spot` and 20 % `wide_spot`): with open limps off the hybrid's tree equals MC3's in
every spot (it differs from MC0's in 875 and 901); with open limps on it equals MC0's in every spot (it
differs from MC3's in 1,178 and 1,219). Big-blind decisions at level 0 whose check rules 4b-6 removed, leaving
only the all-in: hybrid 0 and 0, MC3 776 and 682, MC0 0 and 0. The other all-in-only big-blind decisions
at level 0 (a few per run, identical in all three readings) come from `wide_spot` profiles whose matching
rule allows only the all-in.

## 4. Deviations from the plan

| Plan | Now | Why |
|---|---|---|
| §7.1: the rule compiler inside `gpusolver_mccfr` (`src/mccfr/`) | Its own library `gs_mccfr_rules`, namespace `gs::mccfr::rules`, sources still in `src/mccfr/` | Narrowest dependency (std only, no link deps, guarded); MC4 named its core `gs_mccfr` and uses `gs::mccfr` short names |
| spot_v2.md rule 4b as MC0 wrote it | Limps and checks only with open limps off; MC0's reading with them on (user decision 2026-12-07) | §3 |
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

1. **Rule 4b** (§3). **Decided (user, 2026-12-07): (c), the hybrid**, applied at the MC2-MC4 merge (§3).
   The question was: limited to limps and checks, so a short stack may always call all-in for less, and a deep
   stack may call seats that are all in. No MC0 golden changed, but default-setting trees with short stacks
   gain calls (708 of 2,799 random limps-off spots differ). The cost: with open limps on, the big blind can be
   left with only a jam behind a limp and a short all-in call (137 such decisions in 1,191 random limps-on
   spots), where MC0 forced the short stack to fold instead. Options: (a) keep MC3's reading; (b) restore
   MC0's; (c) the hybrid of §3 (MC3's reading with open limps off, MC0's with them on: no forced big-blind
   jams, short stacks keep their calls under the defaults). Recommended: (c); each is a one-line change.
2. **Unused rules** are reported as info diagnostics (`/tree/preflop/<r>`): useful for the rules editor (MC7),
   noisy for profiles shared across seat counts. Keep them, or drop them in check_spot?
3. `max_postflop_players`: the compiler accepts 2-10 and is fuzzed up to 5; the schema still caps it at 3
   (MC14). Raise the schema maximum only with a multiway postflop engine (no action now).

## 7. Merge notes

- Four code commits and the results-doc commit, then the fix round (§8: five code commits and its doc commit)
  on `mc/mc3-rule-compiler`; merged to main 2026-12-07 with MC2 and MC4 (4450fc5f). `git merge-tree` merges it cleanly with main `8b2b7e9`,
  with `mc/mc2-poker-core` (`fedfb1b`) and with `mc/mc4-mccfr-core` (`03cb954`).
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
- **Names (MC4's merge note, carried for MC6):** `gs::mccfr::rules::NodeKind` (kDecision, kFold, kShowdown,
  kFlopRoot) sits beside MC4's `gs::mccfr::NodeKind` (kDecision, kChance, kTerminal); inside
  `gs::mccfr::rules` the unqualified name means this package's. The MC6 code that turns a `PreflopTree` into
  a `PublicTree` writes `rules::NodeKind` and `mccfr::NodeKind` in full. At the MC2-MC4 merge
  (`mc/int-mc2-mc4`) no such code exists yet: MC4's benchmark game reads the stub's `McTree` (`McKind`), not
  `PreflopTree`, so nothing was renamed or requalified. The list for MC6 is in preflop_scope.md §8.
- **For MC6:** build the NLHE `Game` over `PreflopTree` (decisions → `PublicNode` with 169 classes, `exited`
  = the folded seats, `~live_mask`; terminals and flop roots → terminals or chance nodes; utilities from
  `commit()` + `dead()`); route check_spot's preflop diagnostics through `parse_rules_spot` + `compile`
  (same fields as `gs::api::Diagnostic`; `compile` never throws and needs no large call stack, so a GUI
  worker may run it on rules-editor input); write and check `tree/v2` with `tree_v2_bytes` / `fnv1a64`;
  replace the stub's `McTree` with `PreflopTree` directly.
- **For MC0b:** nothing: the stub and the compiler read only gs.spot/2.
- **Goldens:** if another branch regenerates `tree_counts.json` or a path vector, rerun
  `rules_tree.py --check`, `--check-paths` and `mccfr_rules --check` after the merge; new vectors come from
  `rules_tree.py --case-paths`.

## 8. Fix round (review of `4f3a5de`)

The review found no blocker, one major, three minor and two nit findings; each was checked against the code
first, and all were confirmed.

| Finding | Done | Commit |
|---|---|---|
| M1: `RuleCompiler::expand` recursed once per action, so a rule that re-raises by the minimum with neither fold nor call (lines as long as stack / min-raise) overflowed the call stack (SIGSEGV with 1e9-chip stacks on the main thread, from 1,600 chips on a 512 KB macOS `std::thread`) before `max_nodes` | Iterative: the open decisions of the line on an explicit stack (state, node id, actor, next child); node ids stay pre-order, every golden and fingerprint is unchanged. New `CompileOptions::max_depth` (10,000 actions on one line; about 250 bytes of heap each): past it a `/tree/preflop` error, `too_large` set. Unit test `mccfr_rules_deep_lines`: an 8,000-action line on a thread with 256 KB of usable stack, the depth diagnostic with a tight budget and with 1e9-chip stacks. spot_v2.md §8 gained the budget row | `5d9e811`, `3f33330` (the test's thread on glibc) |
| m1: `round_chips` cast any schema-valid size to int64, undefined past 2^63 (x86-64 wrapped and offered R200, arm64 saturated and dropped it: two trees, two fingerprints) | Sizes at or past 2^53 chips, inf and NaN saturate at 2^53, past every effective all-in, so they are dropped as the interpreter drops them. Unit test `mccfr_rules_huge_size` (23-digit bb, 37-digit x, a per-caller term that is inf x 0 = NaN); the reviewer's probe gives `[F, C]`, `[X]` on the Mac and the box | `35e6347` |
| m2: `parse_rules_spot` threw nlohmann's type_error.302 on a non-string `schema`, `start.street`, `tree.kind` or `ante.mode` | `is_str()` checks the type first; the four cases are in `mccfr_rules_diagnostics` | `db81059` |
| m3: §3 said the defaults were unaffected and left out the forced big-blind jams | §3 and open question 1 corrected and extended with the census (MC0, MC3 and a hybrid) and the forced-jam example; §1's "no golden changed" now says no MC0 golden. No code change: the rule is the user's call | this commit |
| n1: `gpusolver_mccfr_compiler_diff` stops at 3,000 nodes, so 7-10 seat trees were rarely compared, and both generators fix bb = 100 and a stack palette | `compiler_diff.py --wide-pct` adds `wide_spot` (bb 2 to 250, sb anywhere or left out, chip units 1 to 100, integer stacks from one chip to 300bb, every predicate, caps 2-10, postflop entries); new CTest `gpusolver_mccfr_compiler_diff_wide` (600 spots, a third wide, max-nodes 20,000, about 4 s). `random_spot` itself is unchanged, so earlier seeds reproduce | `62b49ba` |
| n2: the parser took a single string for `allow`, `position`, `seat`, `pot_type` and any seat id | Arrays where the schema wants arrays (`facing` may still be a string, as the schema allows); seat ids must match `^[A-Za-z][A-Za-z0-9_+]{0,15}$` (spot_v2.md §8 row). `max_postflop_players` 2-10 stays as it is: a deliberate setting for later multiway engines (open question 3), the schema caps it for documents | `db81059` |

Verification (one run per configuration):

| Check | Result |
|---|---|
| macOS (`build/mc3`, -j3) | full ctest 48/48 passed, 2 schema validators skipped (no `jsonschema`), at `62b49ba`; after `3f33330` (test helper only) `gpusolver_tests mccfr_rules` 13/13 |
| Linux box (`linux-clang-cuda` Release, -j6) | full ctest 49/49 passed (validators skipped), incl. `gpusolver_cuda_tests` (17.3 s; GPU idle before: 0 %, 108 MiB) and both compiler-diff CTests; load 5.1 at the start, 2.9 at the end. The first run found the glibc TLS problem of the deep-lines test (fixed in `3f33330`) |
| Goldens | `mccfr_rules --check` 39/39; tree/v2 fingerprint of 6-max v1 unchanged (`e915a633469c2ef3`) |
| Compiler vs interpreter, wide generator only, 3 x 15,000 spots (seeds 41-43, max-nodes 20,000) | 0 mismatches; 26.0M nodes compared; 2,557 too large for both, 2,912 with the same diagnostic. Load 2.3-4.5 |
| The reviewer's independent generator (seed 15, 15,000 spots, max-nodes 20,000) | 0 mismatches; 9.2M nodes; 0 interpreter exceptions |
| C++ property fuzz, 200,000 spots, 2-10 seats, caps 2-5 (seed 51) | 0 failures; 114M nodes; 117 s |

Compile time after the iterative expansion (`mccfr_rules --bench`, median of 20; Linux box, load 2.6), next to
the review's run of the recursive compiler on the same box (load 3.0):

| Spot | Nodes | Recursive (review) | Iterative |
|---|---:|---:|---:|
| 6-max v1 100bb | 1,126 | 0.054 ms | 0.054 ms |
| 6-max limps 100bb | 1,582 | 0.068 ms | 0.074 ms |
| 10-max push/fold 10bb | 2,045 | 0.295 ms | 0.309 ms |
| 10-max v1 100bb | 20,164 | 2.94 ms | 3.06 ms |
| 10-max alt 100bb | 22,202 | 3.30 ms | 3.33 ms |
| 10-max v1, 2 sizes per level | 58,012 | 7.40 ms | 7.67 ms |

Within 0-9 %, about the spread of single runs on that box (§5's report and the review differ by 8-32 %); the
tree stays far from a bottleneck.

