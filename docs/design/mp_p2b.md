# P2b: SIMD lane width of the CPU kernels (results, 2026-12-06)

Spec: docs/design/multiplatform.md §11.2. Branch `p2b/simd`. The integrator merges this file into
multiplatform.md (§11.2 / a new §11.5) and the README's CMake option table.

## What changed

* **`src/core/simd.hpp`** (new, internal). Width-generic helpers over Clang's `ext_vector_type`:
  `VF<V>` / `VI<V>` / `VU<V>` (V = 4, 8, 16 floats), `load<V>` / `store<V>` (memcpy, unaligned), `sel<V>`,
  `pos<V>`, `quad<G>` (lanes 4G..4G+3), `transpose4`, `dispatch<Max>(w, f)` (calls `f.operator()<V>()` with
  the run-time width capped at Max) and `for_each_index<N>`. It also holds the build's width,
  `kDefaultWidth`.
* **Node kernels** (`solver_cpu.cpp`): `push_opp_k<Clamp, K, V>` and `trav_k<Train, K, V>`. A V-wide loop is
  followed by a 4-wide loop (V > 4) and the scalar tail. `push_opp` / `trav_update` take the width and
  dispatch once per call (one switch per node and board, next to the existing switch on the action count).
* **Terminal kernels** (`terminal_eval.cpp`): `showdown_lanes<W, V, Raked>` and `fold_lanes<W, V>`, where W
  is the terminal count of the call (4 / 8 / 16, as before) and V the vector width (V ≤ W). The W lanes are
  W / V vectors; the lane-interleaved scratch is W / V planes of V-float entries (V = W: one plane, plain
  AoS). The interleave and the output stores still go through 4×4 register transposes (`quad<G>` extracts
  a 4-lane piece of a wider vector), so the memory access pattern of the reach and output rows is
  unchanged. Plane strides keep the old rule (a multiple of 64 bytes, odd in cache lines); at V = 4 they
  are exactly the old strides. The per-thread scratch is sized for 16 lanes at any V.
* **Public API** (source compatible; no signature used by the hybrid changed):
  * `showdown_scan<W>`, `fold_scan<W>`, `showdown_scan_raked<W>` gain a trailing `int simd_width = 0`
    (0 = the build's width).
  * `int default_simd_width()` (terminal_eval.hpp).
  * `CpuSolverOptions::simd_width` (0 = the build's width; 4 / 8 / 16; anything else throws
    `std::invalid_argument`) and `CpuSolver::simd_width()` (the effective width). The hybrid builds its
    `CpuSolverOptions` field by field (`engine_options()` in solver_hybrid.mm), so it gets the build's width
    without a change. `cpu_engine.hpp` is unchanged (the engine reads `opts.simd_width`, resolved in the
    constructor).
* **Showdown lane groups** follow the width: 8 terminals at V = 4 and 8 (unchanged), 16 at V = 16 (one
  AVX-512 register). Folds stay at 16. The private macro `GPUSOLVER_SHOWDOWN_LANES` (8 or 16) overrides it
  for A/B builds.
* **CMake**: `cmake/GpusolverSimd.cmake` (one `include` line in CMakeLists.txt) adds the cache variable
  `GPUSOLVER_SIMD_WIDTH` (0 = automatic, or 4 / 8 / 16), passed to `gpusolver_core` as a private define.

### Width choice

`kDefaultWidth` = `GPUSOLVER_SIMD_WIDTH` if non-zero, else `auto_width(PlatformTraits::kSimdBytes)`.
`kSimdBytes` comes from the target macros, so it is 64 on Zen 5 with `GPUSOLVER_NATIVE` (`-march=native`
defines `__AVX512F__`), 32 on AVX2 targets, and 16 on NEON and on portable x86-64 builds (SSE2).
`auto_width` maps 16 → 4, and from the measurement below 64 → 8 and 32 → 8. So the Linux box
(znver5) builds with W = 8 by default, macOS and Linux arm64 with W = 4, portable x86-64 builds with 4.
AVX2-only machines get 8 unmeasured: on Zen 5 the W = 8 path is the same 256-bit code an AVX2 target gets.

Every width is compiled into every build (the instantiations exist for 4, 8 and 16 whatever the
default), and `ext_vector_type(8 / 16)` compiles on NEON and SSE by splitting into 2 / 4 registers. That is
what lets the tests run all widths on every platform.

On x86-64 targets narrower than a width (SSE2 / portable builds: V = 8 and 16; AVX2: V = 16), Clang emits a
`-Wpsabi` warning for every function that passes or returns such a vector by value ("AVX vector return of
type 'VF<16>' without 'avx512f' enabled changes the ABI"): ~270 warnings in a portable build, ~130 with
`-march=x86-64-v3`, none on znver5, NEON or macOS. It is harmless here, because the vector types are
internal to solver_cpu.cpp / terminal_eval.cpp and never cross a translation-unit boundary, so caller and
callee are always compiled alike. `cmake/GpusolverSimd.cmake` therefore adds `-Wno-psabi` to
`gpusolver_core` (private, Clang / GCC only), and simd.hpp says why and that VF / VI / VU must not appear
in an exported signature. Checked on the box: the portable and the `x86-64-v3` builds of `gpusolver_core`
now compile with 0 warnings.

## Numerics: every width is bitwise identical

§11.2 expected a different W to change the summation order inside the terminal scans. It does not, and
the implementation keeps it that way on purpose:

* The lanes of the terminal kernels are terminals, not partial sums of one value. Each lane does exactly
  the operations of the 4-wide kernel, in the same order (including the two-accumulator prefix loop, whose
  even / odd split is over concat entries, not lanes). So a terminal's values depend neither on V nor on
  W, nor on which terminals share its call.
* The node kernels are element-wise per hand (true divisions, no FMA: `#pragma clang fp contract(off)`
  stays), and the 4-wide / scalar tails repeat the same per-element operations.

So results are deterministic per width and also identical across widths (and therefore across the
showdown lane grouping). The f64 `RefSolver` and the pfs-rounding terminals (check 3) do not use these
kernels and are unchanged. The f32 pfs checks keep their tolerances and now run at every width.

## Verification

**W = 4 is bitwise identical to main on macOS.** A driver linked against main's `libgpusolver_core.a`
(e01707d, built from `git archive` in a scratch dir) and against this branch's, running `CpuSolver` with
8 threads and isomorphism on three spots with the SRP ranges:

* river QsJh2h8d3c, 200 iterations;
* turn QsJh2h8d with 5% rake capped at 3 (raked showdown kernels), 60 iterations;
* flop QsJh2h (33% / 75% / 75%, 3x raises), 12 iterations.

Every check point printed best-response values, current values (`%.17g`) and an FNV-1a hash of the whole
arena (regrets, cumulative strategies, scratch rows). The output of main and of this branch at
`simd_width` 0, 4, 8 and 16 is byte for byte identical (`cmp`). On macOS the 4-wide kernels compile to
nearly the same code as before (e.g. `showdown_scan<8>` 578 → 580 instructions, `fold_scan<4>` 389 → 392;
the difference is the width dispatch).

**Across platforms.** The same driver on the Linux box (default W = 8; also run at 0 / 4 / 16, all
identical) prints the same best-response and current values (`%.17g`) as main on macOS at all 17 check
points. Only the arena hashes differ, because `tree_layout` rounds sections to the platform's arena page
(16 KiB / 4 KiB, §11.1), so the padding differs.

**Tests** (new or extended; all seconds):

* `terminal_eval_simd_widths_bitwise_identical`: showdown, fold and raked showdown, W = 4 / 8 / 16 at
  simd 4 / 8 / 16 / default, in and out of place, on random ranges (250×300, 13×29, 1×1, 1326×1326),
  identical ranges and a board that plays: every row bitwise equal to the W = 16, simd 4 reference.
* `solver_cpu_bitwise_independent_of_simd_width`: turn (iso, segmented), raked turn, river and flop spots,
  12 iterations at 4 / 8 / 16 / default: arena, best-response values, current values and root EVs bitwise
  equal; invalid widths throw.
* `solver_cpu_matches_pfs_S1_river` / `_S2_turn` run at 4, 8 and 16 with the old tolerances.

| Platform | Tests |
|---|---|
| macOS arm64 (M4 Pro) | ctest 15/15 (1 skipped as before) |
| Linux x86-64 (the box, clang 18, `-march=native` = znver5; default W = 8) | ctest 15/15 (1 skipped as before) |
| Linux arm64 (gpusolver-dev:24.04, clang 18) | ctest 15/15 (1 skipped as before) |

After the review fixes (`-Wno-psabi`, docs) the same three were rerun: macOS ctest 15/15 (1 skipped);
the box's native build (znver5, W = 8) 0 warnings, ctest 15/15 (1 skipped); Linux arm64 0 warnings,
ctest 15/15 (1 skipped); and `gpusolver_core` in a portable (`GPUSOLVER_NATIVE=OFF`) and an
`-march=x86-64-v3` build on the box, 0 warnings each (273 / 132 before).

## Zen 5 A/B

Linux box (Ryzen 7 9700X, clang 18, `-march=native`), 2026-12-06 00:20. `uptime` first: the 1-minute
load was 3.5 right after my builds, so I waited; 2.52 when the runs started (the user's own `awbw`
process was using ~1.5 cores and the GPU throughout). Not under `nice`.

* Four builds of `bench/solve` (`-DGPUSOLVER_SIMD_WIDTH=4 / 8 / 16`, and 16 with
  `-DGPUSOLVER_SHOWDOWN_LANES=8`), otherwise identical.
* Spot: flop QsJh2d, pot 55, stack 975, flop 33%, turn 75% / 3x, river 75% / 3x, SRP ranges, iso on;
  arena 2.95 GB. `--backend cpu --threads 8 --max-iters 60 --check-every 60` (one best response at the
  end, excluded from `solve_s`). Every run ends at the same exploitability, 1.36919% pot.
* Four interleaved rounds, each in the same fixed order (w4, w8, w16, w16sd8: W = 4 always ran first);
  2 min 50 s of run time plus a 2 s calibration run. The load was falling during the session (I had
  waited for it to drop from 3.5), so in this first run the position in a round is confounded with the
  width; see the rerun below.

ms per iteration:

| Round | W = 4 | W = 8 | W = 16 (showdowns 16 lanes) | W = 16, showdowns 8 lanes |
|---|---|---|---|---|
| 1 | 180.1 | 169.3 | 171.2 | 165.2 |
| 2 | 181.8 | 176.0 | 172.9 | 163.8 |
| 3 | 181.1 | 166.2 | 164.6 | 162.9 |
| 4 | 164.3 | 159.9 | 165.8 | 172.6 |
| mean | 176.8 | 167.8 | 168.6 | 166.1 |
| median | 180.6 | 167.7 | 168.0 | 164.5 |

* W = 4 was slower than W = 8 in every round (paired differences 10.8, 5.8, 14.9, 4.4 ms), but not the
  slowest configuration in every round: in round 4 it was second fastest (W = 16 and W = 16 with 8-lane
  showdowns were slower). On the means the wider widths are about 5% (median 7%) faster. That gain is
  smaller than W = 4's own spread across rounds (164.3 to 181.8 ms, ~10%), and with the fixed order and
  the falling load it is not cleanly separated from the run position.
* W = 8, W = 16 and W = 16 with 8-lane showdowns are not distinguishable at this noise level (the user's
  job was running; round 4 shows a few percent of drift).

**Rerun with the order alternated (review follow-up).** 2026-12-06 00:47, `uptime` first: 1-minute load
1.38. W = 4 vs W = 8 only (the same two binaries as above; the review fix changes only a warning flag),
same spot and options, four rounds in ABBA order (w4 w8 / w8 w4 / w8 w4 / w4 w8), so a linear drift in
the background load cancels. 1 min 24 s of run time (4 min 16 s for both A/B runs together). The load
rose during this run (8.7 at the end, the 8 solver threads plus the user's job), the opposite of the
first run.

| Round | order | W = 4 | W = 8 | W4 − W8 |
|---|---|---|---|---|
| 1 | 4, 8 | 164.4 | 159.5 | 4.9 |
| 2 | 8, 4 | 169.8 | 159.6 | 10.3 |
| 3 | 8, 4 | 179.1 | 171.4 | 7.7 |
| 4 | 4, 8 | 178.4 | 165.9 | 12.6 |
| mean | | 172.9 | 164.1 | 8.9 (5.1%) |

W = 8 was faster in all four pairs, whichever ran first, and by the same ~5% as in the first run, while
the load moved the other way. So the gain is small but real on this box; it is still a short run on a
shared machine, so the size (5% ± a few) is approximate. Every run again ended at 1.36919% pot.

* Decision (from both runs): x86-64 default W = 8 on AVX-512 and AVX2 targets (`kAutoWidthFor64` / `kAutoWidthFor32` in
  simd.hpp). 8 rather than 16, because 16 shows no further gain and 8 is the same code an AVX2 target
  runs; the showdown lane groups stay at 8 there. The 16-lane showdown grouping at W = 16 stays in the
  code (it is free when someone picks 16 explicitly), and a longer A/B on a quiet box could revisit 16.
* The gain is modest because most of the river time is gathers (the terminal kernels' `P[...]` lookups
  per hand and the concat-order loads) and L2 traffic, not arithmetic; wider vectors cut the instruction
  count, not the number of cache lines touched.

## CPUID dispatch for portable x86-64 builds

Not implemented (the gain is ~5% and only for portable builds, which are not the default:
`GPUSOLVER_NATIVE` is on). The plan, if a portable x86-64 release build is wanted:

* Every width is already compiled and selected at run time (`simd::dispatch`), so only two things are
  missing: target attributes on the wide instantiations and a run-time `resolve(0)`.
* Wrap each wide kernel body in a per-width entry point with `__attribute__((target("avx2")))` (V = 8) or
  `target("avx512f,avx512vl")` (V = 16) that calls the kernel template marked `always_inline`, so that
  the helpers (`load`, `sel`, `transpose4`, the lambdas) are inlined and compiled for that target. Clang
  inlines a callee whose features are a subset of the caller's, so the helpers need no attributes. Lambdas
  do not inherit target attributes, so `hand()` in the terminal kernels must be inlined too (it is today).
* `resolve(0)` returns `__builtin_cpu_supports("avx2") ? 8 : 4` once (static) when the build is portable
  (`kSimdBytes == 16` on x86-64).
* Without the target attributes, V = 8 / 16 in a portable build still work but run on SSE registers
  (2 / 4 per vector), which is no faster than V = 4; that is why `auto_width(16)` is 4.

## Notes for the integrator

* multiplatform.md §11.2 "Numerics" should say the results are bitwise identical across widths (see
  above), not that they differ in the last bits; "Tests run every width the build machine supports" can
  become "tests run every width on every platform".
* README CMake table: add `GPUSOLVER_SIMD_WIDTH` | `0` | CPU kernel vector width in floats (0 =
  automatic from the target; 4, 8, 16).
* The x86-64 default W = 8 rests on two short A/B runs on one shared Zen 5 box (~5%, W = 8 faster than
  W = 4 in all 8 pairs, both run orders). W = 8 vs W = 16 is not resolved, and AVX2-only targets are
  unmeasured; results are bitwise identical at every width, so a wrong default costs only speed.
* `gpusolver_core` is built with `-Wno-psabi` (cmake/GpusolverSimd.cmake) because of the wide vectors on
  narrower x86-64 targets; see "Width choice".
* solver_cpu.hpp's header comment now mentions `showdown_scan<16>` at 16-float SIMD; docs/design/m4.md
  (lane groups 8 / 16) is still right for macOS.
