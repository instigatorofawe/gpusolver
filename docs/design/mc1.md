# MC1: shared poker core split (results, 2026-12-07)

Spec: docs/design/preflop_scope.md §7.1 and §8 (row MC1). Branch `mc/mc1-core-split`. MC1 is the first
package of the Monte Carlo / preflop plan; MC2 (poker core), MC3 (rule compiler) and MC4 (MCCFR core)
build on it.

## 1. What changed

Build structure only. No header or source file moved, no source line changed, no include changed.

| Target | Sources | Links | Owns the headers |
|---|---|---|---|
| `gs_platform` (new, static) | `src/core/arena.cpp`, `build_info.cpp`, `thread_pool.cpp`, `src/platform/platform_{apple,linux}.cpp` | nothing (std only) | `arena.hpp`, `build_info.hpp`, `platform.hpp`, `thread_pool.hpp` |
| `gs_poker` (new, static) | `src/core/range.cpp` | `gs_platform` PUBLIC | `cards.hpp`, `combos.hpp`, `hand_classes.hpp`, `range.hpp` |
| `gpusolver_core` | the other 13 `src/core/*.cpp` (unchanged list minus the five above) | `gs_poker`, `gs_platform`, OMPEval, Eigen PUBLIC (as before plus the two) | everything else in `include/gpusolver/` outside `api/` |

* The header and source ownership is written down once, in `CMakeLists.txt` (`GS_PLATFORM_HEADERS`,
  `GS_POKER_HEADERS`, `GS_PLATFORM_SOURCES_COMMON` / `_APPLE` / `_LINUX`, `GS_POKER_SOURCES`); the guard
  reads the same lists.
* `GPUSOLVER_HAS_METAL` / `_CUDA` / `_ACCELERATE` moved from `gpusolver_core` to `gs_platform` (PUBLIC, so
  they still reach every consumer): `build_info.cpp` prints them and `arena.hpp` sizes the GPU arena
  alignment from `GPUSOLVER_HAS_METAL`.
* Every consumer of `gpusolver_core` builds unchanged (it re-exports both libraries). No other CMake file
  changed: `cmake/Gpusolver*.cmake`, `bench/`, `apps/`, `src/app/` are untouched.

### 1.1 Guard (CTest)

* **`gs_core_header_check_gs_platform`, `gs_core_header_check_gs_poker`** (`cmake/core_header_check.cmake`):
  for one library, every owned header compiles alone (`-fsyntax-only -Werror`) and every source of this
  host compiles (`-fsyntax-only`), each twice, with the `GPUSOLVER_HAS_*` definitions at 0 and at 1. The
  include closure of each (`-H`) may hold only system headers and the gpusolver headers of the library's
  own layer and the layers below (`gs_platform` ⊂ `gs_poker`). Anything else is an error: an HU or
  higher-layer header, any other file of the checkout outside `include/` (`src/core/simd.hpp`, a test
  stub), Eigen, OMPEval, Metal, Foundation, Objective-C, CUDA or any macOS framework. The `#include`
  lines of every source are also checked as text, with `//` and `/* */` comments removed, against an
  allowlist: a quoted include must name an allowed header. The other OS's platform file is only scanned as
  text (CI compiles it on its own host). Paths are matched relative to the checkout, as in
  `api_header_check.cmake`, so a worktree's own path never matches a pattern.
* `SOURCE_THIRD_PARTY` (an argument of the script, set in `tests/CMakeLists.txt`) lists third-party include
  directories a library's sources may use; empty for both libraries today (decision 4).
* **Fixtures** (`tests/core_header_check/`), each negative one with a `PASS_REGULAR_EXPRESSION` on its own
  message. Headers: a `gs_poker` header including `isomorphism.hpp` (an HU header), a `gs_platform` header
  including `cards.hpp` (the layer above), a `gs_poker` header including OMPEval (rejected even with
  `SOURCE_THIRD_PARTY=omp`), a `gs_poker` header including `../../src/core/simd.hpp`. Compiled sources: one
  reaching `isomorphism.hpp` through another header, one including `<omp/HandEvaluator.h>` (rejected; the
  same file passes with `SOURCE_THIRD_PARTY=omp`). Scanned sources: `gpusolver/solver.hpp` between two
  block comments, `../core/solver_common.hpp` followed by a block comment.
* **`gs_core_link_check`** (`tests/core_link_check.cpp`): a program that links `gs_poker` (and through it
  `gs_platform`) and nothing else and touches every one of their translation units (range parse, class of
  a combo, `parallel_for`, an arena page, `build_info`, a platform query). A shared-core source that calls
  into the HU engine would stop it linking; the header check cannot see that.

## 2. Decisions and why

1. **No file moves** (spec: "headers stay where they are"). Moving the eight headers into
   `include/gpusolver/{platform,poker}/` would change includes in 105 files across `src/`, `include/`,
   `tests/`, `bench/` and `tools/` (none in `src/app` or `apps/isolver`, which use only `gs::api`), and
   conflict with every open branch that touches them. The CMake lists plus the guard give the same
   separation without touching them.
2. **Layering `gs_platform` ← `gs_poker` ← `gpusolver_core`** (`gs_poker` links `gs_platform` PUBLIC).
   §7.1 did not say whether the two shared libraries may depend on each other. Today `gs_poker` needs
   nothing from `gs_platform`, but MC2t's equity generators will want `ThreadPool`, and the reverse
   direction (platform code using cards) is never right. The guard enforces that direction.
3. **`hand_categories` stays in `gpusolver_core`** (not listed in §7.1). It includes
   `gpusolver/api/types.hpp` (the `MadeCategory` enum) and OMPEval directly; once MC2 adds `hand_eval`
   (the shared 7-card evaluator, GUI E6) it can move to `gs_poker` on top of it, if the api enum dependency
   is acceptable there (open question 2).
4. **Third-party headers are forbidden in both libraries for now**, including OMPEval in sources. MC2's
   `hand_eval.cpp` needs OMPEval: MC2 adds `target_link_libraries(gs_poker PRIVATE ompeval)` and, in
   `tests/CMakeLists.txt`, passes `omp` as the `gs_poker` check's `SOURCE_THIRD_PARTY` and OMPEval's include
   directory (the script does not change; headers stay OMPEval-free, a fixture keeps that). Kept strict
   here so the relaxation is a visible, reviewed change in MC2.
5. **Bench gate made stronger than timing.** Timings on the shared Mac are noisy (another package was
   compiling during the runs), so the gate also compares code: every object file common to both builds,
   and the `bench/solve` executable function by function.

## 3. Deviations from preflop_scope.md

* §7.1: `gs_poker` → `gs_platform` dependency stated (decision 2); the guard also scans sources, enforces
  the platform/poker layering and forbids third-party headers; the link check is new; `hand_categories`
  placement noted. preflop_scope.md §7.1 updated accordingly.
* No other deviation. The new libraries are named as in §7.1 (`gs_*`), unlike the existing `gpusolver_*`
  targets (open question 1).

## 4. Tests and results

### 4.1 Bench gate (bench/solve, S1–S3, one run per configuration, base and branch interleaved)

Base = `main` at b5833c6, branch = this package; same preset, compiler and flags, `--backend cpu`, all
cores, iso on. Method of mp_p4b_tuning.md §2: steady-state ms/iteration between the first and the last
check; S3 `--max-iters 50 --check-every 10`, S2 (`bench/data/pfs_ref/S2.pfsref`, git-ignored)
`--max-iters 410 --check-every 100 --targets 0.0001`, S1 `--max-iters 1010 --check-every 250
--targets 0.0001` (S1 is a river spot: 1 thread). `--bits` on: every exploitability check, the root values,
the arena hash and the current-strategy hash compared.

| Platform | Spot | Bits (5 checks, BITS line, EVs) | ms/iter base | ms/iter branch | Δ |
|---|---|---|---:|---:|---:|
| macOS, M4 Pro, 12 threads, load 2.7-3.7 (another package compiling) | S3 QsJh2d | identical | 71.08 | 66.60 | −6.3% |
| | S2 QsJh2h8d | identical | 0.300 | 0.310 | +3.2% |
| | S1 QsJh2h8d3c | identical | 0.036 | 0.025 | (timer resolution) |
| Linux box, Ryzen 7 9700X, 16 threads, idle before the runs, GPU unused | S3 | identical | 152.65 | 152.83 | +0.1% |
| | S2 | identical | 0.187 | 0.190 | +1.7% |
| | S1 | identical | 0.018 | 0.017 | (timer resolution) |

The Mac deltas are noise, not a regression: the code is the same (below), and nothing near a threshold
called for a repeat.

**Code identity.**

* macOS (`macos` preset, Metal offline toolchain): all 28 object files built by both trees for
  `bench/solve` are byte-identical, the five moved ones included. `bench/solve` itself differs only in
  layout: 887 functions on both sides, each identical after masking addresses and page offsets.
* Linux (`linux-clang-cuda` preset): 25 of 28 objects byte-identical; the three CUDA objects differ only in
  nvcc's path-derived anonymous-namespace hash (`_GLOBAL__N__xxxxxxxx`), with identical SASS and host code
  after masking it. `bench/solve`: 1,104 functions on both sides, each identical after masking addresses.

### 4.2 CTest

First round, before the review (the fix round's numbers are in §7.1).

| Platform | Build | Result |
|---|---|---|
| macOS 26 (M4 Pro), `macos` preset, Metal, `-j4` | full build, no warnings from the change (the one `ld: warning: ignoring duplicate libraries` line lists only pre-existing libraries) | 32 tests: 31 passed, `gpusolver_schema_validate` skipped (exit 77, as on `main`: no jsonschema) |
| Linux box (Ubuntu, Clang 18, CMake 3.28, CUDA 13, RTX 5070), `linux-clang-cuda` preset, `-j16` | full build, 0 warnings | 33 tests: 32 passed, `gpusolver_schema_validate` skipped (same reason); `gpusolver_cuda_tests` passed (16 s), the only GPU use |

The first box run failed the guard tests: in script mode CMake 3.28 does not enable `IN_LIST` (policy
CMP0057) without `cmake_minimum_required`; the script now sets it (Homebrew CMake 4 on the Mac had not
shown it). The final numbers above are after that fix. Linux arm64 (Docker) was not run: the change has no
architecture-specific part, and both platform sources are scanned by the guard on every host.

## 5. Open questions for the user

1. **Target names:** `gs_platform` / `gs_poker` as in preflop_scope.md, next to the existing
   `gpusolver_*` targets. Keep, or rename to `gpusolver_platform` / `gpusolver_poker` for consistency
   (a two-line change now, more later)?
2. **`hand_categories` in `gs_poker`** after MC2 (it depends on the `gs::api` category enum): move it, or
   keep made-hand categories with the HU engine and give `gs_poker` its own category type?
3. **Physical header split** (`include/gpusolver/poker/…`) is not planned; the guard replaces it. Agree?

## 6. Merge notes

* **No change in `apps/isolver/**` or `src/app/**`** (U7, in the `.worktrees/uxfu` worktree on
  `ui/browser-followup`, is editing those and `src/api/poker.cpp`, `src/nav/navigator.cpp`, `tests/app/*`):
  no file in common, no conflict expected, and no merge note for U7 beyond "rebuild". MC1 does not wait for
  U7, and MC2-MC4 can start in parallel with it once MC1 merges.
* On merge, change "on branch `mc/mc1-core-split`, pending merge" to "done" in preflop_scope.md (status
  line, §7.1, the §8 MC1 row) and "Retired by MC1 once merged" to "Retired (MC1)" in §9.2.
* Files touched: `CMakeLists.txt` (the core library block), `tests/CMakeLists.txt` (appended block),
  new `cmake/core_header_check.cmake`, `tests/core_link_check.cpp`, `tests/core_header_check/*`,
  `docs/design/mc1.md`, `docs/design/preflop_scope.md`. A branch that adds a `src/core/*.cpp` to
  `gpusolver_core` conflicts in the source list; resolve by keeping the new file in `gpusolver_core` (or in
  `gs_poker` / `gs_platform` if it is game-agnostic, then also in `GS_*_HEADERS` / `GS_*_SOURCES`).
* New code that needs only cards, ranges, threads or the arena (MC2-MC4, tools) links `gs_poker` /
  `gs_platform`, not `gpusolver_core`, and adds its headers to the lists so the guard covers them.
* MC2: see decision 4 (OMPEval in `gs_poker` sources); PLO note (plo_scope.md §8.1 item 4): the existing
  `gs_poker` headers are the 2-card Hold'em layer and stay so; `HandSpace` etc. are added beside them.

## 7. Fix round (review of 2026-12-07)

The review found no blockers or majors; it found two minors and four nits. Each was checked against the code
before fixing. All six are fixed (commits "Core guard: allowlist the shared-core includes; one source list"
and "Docs: MC1 fix round").

| # | Finding | Verified | Fix |
|---|---|---|---|
| 1 | Minor: the source scan was a denylist. A `gs_poker` source with `#include "../core/solver_common.hpp"`, `"simd.hpp"` or `"gpusolver/solver.hpp" /* HU */` passed, and so did a header that included `src/core/simd.hpp` by path | Yes, reproduced with the reviewer's probe files | Sources of this host are compiled with `-H` and get the header closure check. Any closure entry inside the checkout but outside `include/` is an error. The text scan removes `//` and `/* */` comments and is an allowlist (quoted includes must be allowed; computed includes are errors). Four new fixtures (§1.1). The reviewer's probes now fail with the right messages. |
| 2 | Minor: the guard had its own copy of the `gs_platform` source list | Yes | `GS_PLATFORM_SOURCES_COMMON` / `_APPLE` / `_LINUX` in `CMakeLists.txt` build both the library and the guard's lists (the host's OS file is compiled, the other one is scanned) |
| 3 | Nit: the `GPUSOLVER_HAS_METAL` branch of `arena.hpp` was never compiled by the check | Yes | Headers and sources are checked twice, with every `GPUSOLVER_HAS_*` at 0 and at 1 (the values the build defines). `build_info.cpp` needs them defined, so this is also what lets sources be compiled at all |
| 4 | Nit: the source ban regex was hard-coded, so MC2 would have had to edit the script | Yes | New script argument `SOURCE_THIRD_PARTY`, set per test in `tests/CMakeLists.txt`. A positive fixture shows that `omp` makes an OMPEval source pass; headers stay banned even with it |
| 5 | Nit: preflop_scope.md said "done" before review and merge; the status line did not wrap | Yes | "on branch `mc/mc1-core-split`, pending merge" in the status line (re-wrapped), §7.1 and the §8 row; §9.2 says "retired by MC1 once merged"; merge note (§6) for flipping them |
| 6 | Nit: mp_p4b.md said `GPUSOLVER_HAS_CUDA` is defined on `gpusolver_core` | Yes | Says it was then, and that since MC1 it is on `gs_platform` (PUBLIC, re-exported) |

One more gap came up while fixing #1: a macOS framework header (for example
`Metal.framework/Headers/MTLPixelFormat.h`) did not match the `/Metal/` pattern, because the SDK path has
no `Metal/` directory. Any `.framework/` path in a closure is now a third-party/GPU error.

The §6 merge note named the U7 branch wrongly (`ui/u7-range-explorer`). U7 is in the `.worktrees/uxfu`
worktree, on `ui/browser-followup`. It still has no file in common with MC1.

No compiled code changed in this round: the only `CMakeLists.txt` change replaces the `$<IF:…>` on the
platform source with an `if(APPLE)` that builds the same list in the same order. Every other change is in
the CTest script, the test registrations, the fixtures and the docs. So the bench gate (§4.1) was not
re-run. Instead, the core library objects of the Linux build were compared with `main`'s (§7.1 below).

### 7.1 Re-verification after the fix round

| Platform | Build | Result |
|---|---|---|
| macOS 26 (M4 Pro), `macos` preset, Metal, `-j4` | full build; the only warning is the existing `ld: warning: ignoring duplicate libraries` line | 37 tests: 36 passed, `gpusolver_schema_validate` skipped (exit 77: no jsonschema on the Mac) |
| Linux box (Clang 18, CUDA 13, RTX 5070), `linux-clang-cuda` preset, `-j16`, clean tree from `git archive` | full build, 0 warnings | 38 tests: 37 passed, including `gpusolver_cuda_tests` (17 s; GPU idle before the run, the only GPU use). `gpusolver_schema_validate` skipped: the system jsonschema 4.10 has no `referencing` |
| Schemas, box, jsonschema 4.26 in a scratch venv, `validate.py` run directly | n/a | all 8 files ok, "schema checks: ok" (MC1 changes no schema) |

New in the counts: 5 guard tests (11 `gs_core_header_check_*` + `gs_core_link_check`, up from 7). On both
hosts, the 18 object files of `gs_platform`, `gs_poker` and `gpusolver_core` are byte-identical to
`main`'s build (b5833c6, the §4.1 base trees).
