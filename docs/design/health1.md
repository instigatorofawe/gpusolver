# Code-health sprint 1

## Flaky test and backend wrapper

Branch `health/flaky-wrapper`. Two fixes: a test that failed under load is now deterministic, and the
hand-written wrapper that forwarded every `SolveBackend` method for nlhe_mccfr is gone.

### A. `api_e2b_job_core_fix_round_fake_clock` (tests/api/test_api_e2b.cpp)

**Why it failed.** The JobCore under test already ran on a fake clock (`JobCoreOptions::clock_seconds`; the
fake backend advances it in `iterate`, `measure` and `value_pass`), so no result depended on real time. The
Minor #4 block failed because it depended on thread scheduling. It checks that a continuous stream of pending
queries does not starve automatic value refresh: once values are older than 2x `min_interval_s`, a pass runs
even with a query waiting. A free-running query thread raced the worker, which slept 250 us per iteration (80
iterations, about 20 ms of real time), and the test asserted at least 40 answered queries (`q_done >= 40`). On
a loaded machine the query thread got too few time slices, so it failed in 2 of 3 runs on a loaded box.
Whether a query was pending at each auto-pass decision was also a matter of luck, so the test did not reliably
cover the path it was named for.

**Fix: a query relay.** Two query threads take turns. While the worker runs one thread's query, the query gives
the turn to the other thread and returns only once that thread's query is queued
(`JobCore::queries_pending()`). Once the first query has been answered (the test waits for that before Go), a
query is pending whenever the worker is outside a drain. That includes every automatic-pass decision in
`run_batch`. The worker's 250 us sleep is gone. The outcome is now exact: 7 automatic passes, at iterations
14, 24, ..., 74 (the first one waits for the 10 % budget against the 1.5-iteration estimate), and at least two
queries answered per batch. The test now checks:

- at least 2 x 80 queries answered (one in the worker loop's drain and one in the drain after `iterate`, per
  batch);
- at least 5 automatic passes, with a share of at most 10 %;
- every automatic pass is at least 10 iterations (10 s of fake solve and refresh time, 2x `min_interval_s`)
  after the previous one. This is the new check: it proves a query was pending at each decision.

Mutation checks (run by hand, then reverted). With `query_pending` forced to false in
`JobCore::maybe_auto_value_pass`, passes run every 5 iterations (14 of them) and the spacing check fails. With
the 2x "overdue" escape removed from `ValueRefreshSchedule::should_refresh`, there are 0 passes and the count
check fails.

**Seam.** No new seam was needed: `clock_seconds` already existed. The one place in JobCore that still read
`steady_clock` with a clock injected was the build time in the `Allocated ... in x s` log line. It now uses
`now_seconds()` like everything else, so an injected clock covers all of JobCore's time. Production, where no
clock is injected, is unchanged.

**Same pattern, also fixed:**

| Test | Problem | Fix |
|---|---|---|
| e2b fix-round 6c (query-triggered pass counts toward `max_seconds`) | `on_iter` slept 5 ms "to give the query thread a moment"; the checks were loosened to `iteration <= 3`, `elapsed_s >= 7` to tolerate the race (and a query delayed past iteration 6 would still fail) | `on_iter` at iteration 2 waits until the query is queued, so the drain right after batch 2 runs it; the checks are now exact: iteration 2, elapsed 7.0 s |
| e2b `wait_core_state`, Nit 5's wait loop | 5000 x 1 ms polling; under load a run that takes longer than about 5 s failed | waits on `JobCore::wait_progress` with a 120 s deadline, which only guards against a hang |
| session `api_query_queue_watermark_cancels_waiting_and_new` | `CHECK(ms < 50)` on the time to wake a cancelled query | removed: nothing drains the queue, so `join()` returns only if the cancellation woke the query (a hang is the failure) |
| session `api_progress_board_log_cursor` | `wait(seq, 2000 ms)` while another thread updates after 20 ms; it failed if that thread was not scheduled within 2 s | timeout 120 s; `wait` returns as soon as `seq` moves |
| session `api_job_core_*` state waits (3 loops) | 5000 x 1 ms polling | a `wait_job_state` helper on `wait_progress` with a 120 s hang guard |

**Load loop.** 200 iterations of five filters (the fix-round test, the auto-refresh test, `api_job_core_`,
`api_query_queue`, `api_progress_board`), with 12 `yes > /dev/null` processes loading every core of the
12-core Mac, while other agents were also building (load average 30 to 42): 0 failures in 1000 runs. The
loop was run twice, once before and once after a formatting-only rebuild, with the same result.

**Not changed: real-time checks outside scope** (other files in tests/api):

- `test_spot.cpp:1013` asserts `ms < 500` for a spot operation ("generous for Debug and a loaded machine").
- `test_api_wave_b.cpp`, `test_api_e7c.cpp`, `test_api_e10_integration.cpp` and others poll with `sleep_for`
  and bounded loops (about 5 to 10 s). These are liveness bounds on real solves, not timing assertions. None is
  known to be flaky, but a heavily loaded machine could push some of them past the bound.

### B. The nlhe_mccfr backend wrapper (src/mccfr_engine/preflop_backend.cpp)

**Why the wrapper existed.** For nlhe_mccfr, which backend is right depends on the spot: the preflop backend
(`PreflopBackend`), or, for a standalone three-way postflop spot (MC14), the three-way postflop backend
(`Flop3Backend`). JobCore's factory sees only the engine id, so `make_mccfr_backend` returned `MccfrBackend`,
which picked the backend in `build()` and forwarded the other 30 methods by hand. Methods with a default
in `SolveBackend` that the wrapper did not forward fell back to the default ("unsupported") without any error.
This happened three times (`project()`, `abstract_policy()`, `lbr_runner()`), and each was found only by a later
package.

**Fix: the wrapper is removed.** `SolveBackend` gains one virtual:

```cpp
virtual std::unique_ptr<SolveBackend> route(const BuildRequest& req);  // default: nullptr (build this one)
```

`JobCore::do_build` calls it once, after `prepare` and before `build`, and replaces the factory's backend with
the one it returns. From then on JobCore builds, runs and queries only that backend, and does not ask it to
route again. `PreflopBackend` (kind nlhe_mccfr) returns `make_flop3_backend()` for a three-way postflop spot
(the old wrapper's test, `is_three_way_postflop_spot`), and `make_mccfr_backend` returns the `PreflopBackend`
directly. Nothing forwards any more, so a method that is added to the interface later reaches the real backend
with no extra code.

Behaviour is the same as before:

- the same backend is chosen for the same spot;
- errors from the check propagate the same way (they were raised inside `build`, and are now raised inside
  `do_build`'s try block, which handles them identically);
- every method reaches the same object that the wrapper forwarded to.

The only other `SolveBackend` implementations are direct ones (HU, stub, loaded solutions, Flop3, test
doubles), so no forwarding code is left.

**Test.** `api_job_core_route_serves_the_routed_backend` (tests/api/test_session.cpp) uses a probe backend
that records every call. It builds without routing and with routing, runs 2 iterations, and queries `node`,
`project`, `abstract_policy` and `lbr_runner`. It checks the exact sequence of calls: `route` once on the
factory's backend, then everything (the defaulted methods included) on the backend that serves the job, and
never `route` on the routed one. The nlhe_mccfr suites (MC11 project and bridge, MC12a LBR, MC14 three-way
postflop) cover the real routing end to end.

## Conflict hotspots

Branch `health/hotspots`. Every recent package (U-, UA- and MC-packages) edited the same few lines, so every
integration resolved the same conflicts by hand (ui_v02_integration.md: "both branches appended gate
registrations at the end of gate.cpp"; UA3 and MC18 both extended the preflop tab's choice chains). This item
removes those hotspots without changing behaviour: the GUI gate reports the same PASS steps in the same order,
and every test passes (results at the end).

| Hotspot | Before | After: what a new package touches |
|---|---|---|
| GUI gate step list | `Gate::build_steps()` in gate.cpp called 17 `add_<pkg>_steps(h)` and `add_tree_tab_gate_steps`, with an include per package and declarations spread over headers (`add_ua2/3/5_steps` in gate_mc7.hpp) | its own `gate_<pkg>.cpp`, which registers itself |
| Source lists | one shared `add_library` / `add_executable` list per target (cmake/GpusolverGui.cmake 3, cmake/GpusolverMccfr.cmake, tests/CMakeLists.txt, tests/api, tests/mccfr_engine) | nothing: the directory is globbed |
| Preflop tab choices | `choice_items`, `choice`, `choice_enabled`, `set_choice` (and the flags) each an if-chain on the id | one entry in one table |
| gate.cpp (2,761 lines) | the S1 gate and the L1, L4, U4b, L2 and follow-up steps in one function | gate.cpp 239 lines (helpers, hooks, registry, `run_gate`), gate_core.hpp, one file per step set |
| preflop_backend.cpp (2,635 lines) | one class with every member inline | preflop_backend.cpp 694 lines plus one file per package |

The conventions for later packages are in gui_contracts.md §3.5.

### 1. Self-registering gate steps

`apps/isolver/gate_steps.hpp` holds `GateHooks` (moved from gate_nav.hpp; it gained `dir`, `events` and `gate`)
and a registry. A gate file registers each of its step sets at namespace scope:

```cpp
const GateStepRegistration kGateSteps(2300, "ua6", add_ua6_steps);
```

`Gate::build_steps()` builds one `GateHooks` and calls every registered set in ascending key order.

**Design choice: an explicit order key.** The order of static initialisation across translation units is
unspecified (in practice link order, here the alphabetical glob order), and the gate's order matters: MC7 must
run after the macOS app-window menu steps, U4a on the saved first document, MC18 after UA2. So each registration
names its place with a number. The keys reproduce the old order exactly:

| Key | Set | File | Key | Set | File |
|---|---|---|---|---|---|
| 100 | s1 (shell, L1) | gate_s1.cpp | 1300 | u10 | gate_u10.cpp |
| 200 | l4 | gate_l4.cpp | 1400 | u8 | gate_u8.cpp |
| 300 | u4b | gate_u4b.cpp | 1500 | u11 | gate_u11.cpp |
| 400 | l2 | gate_l2.cpp | 1600 | u15 | gate_u15.cpp |
| 500 | followup | gate_followup.cpp | 1700, 1710, 1720 | mc7, mc7b, ua1 | gate_mc7.cpp |
| 700 | u7 | gate_u7.cpp | 1800 | ua2 | gate_ua2.cpp |
| 800 | s1-windows (S1 after U7) | gate_s1_windows.cpp | 1900 | ua3 | gate_ua3.cpp |
| 900 | u3 | gate_tree.cpp | 2000 | ua5 | gate_ua5.cpp |
| 1000 | u4a | gate_nav.cpp | 2100 | ua4 | gate_ua4.cpp |
| 1100 | u5 | gate_u5.cpp | 2200 | mc18 | gate_mc18.cpp |
| 1200 | u9 | gate_u9.cpp | 2300 | ua6 | gate_ua6.cpp |

Packages get hundreds; the sets of one file get tens. A package that must run last takes the next free hundred,
one that must run between two sets takes a key between theirs, without touching either. The S1 gate's own steps
are registered sets too (100-800), so a package can also slot in between them. Two sets with one key abort the
gate at start with both names: two packages that picked the same key on parallel branches fail the first gate
run after the merge, they do not silently run in an arbitrary order. There is no shared table of keys to edit;
`grep -n GateStepRegistration apps/isolver/*.cpp` lists them.

The headers that only declared `add_<pkg>_steps` for gate.cpp are gone (gate_u5/u7/u8/u9/u10/u11/u15/ua4/ua6/
mc18.hpp; their comments moved into the .cpp where it had none). gate_mc7.hpp keeps `make_gate_solution`,
gate_nav.hpp `accept_save_sheet`, gate_tree.hpp `TreeGateHost` (gate_tree.cpp builds one from the hooks).

### 2. Per-directory sources

**Options.** (a) Per-package list files (`cmake/sources/<target>/<pkg>.cmake`, included in order) or (b) a
per-directory glob plus a check.

**Choice: (b), the glob.** The deciding failure mode is a file that is not built. This codebase registers by
static initialisation in two places: the tests (`gs::test::registry()`, tests/test_framework.hpp) and now the
gate's step sets. A test or gate file left out of a list compiles nowhere, links nowhere and fails nothing: its
tests or steps just vanish. With per-package list files that mistake stays possible (the list moves, the
forgetting does not), and adding a package still means adding a list file per target. With a glob, a file in
the directory is built, full stop; the remaining failure modes are loud (a stray or half-written file breaks the
compile or the link). The usual objection to globs, a new file not noticed until CMake re-runs, is answered by
`CONFIGURE_DEPENDS`: Ninja and Make re-check the globs at each build (a few milliseconds here).

`gs_glob_sources(<var> <dir> [PATTERNS ...] [EXCLUDE ...])` (cmake/GsSources.cmake) returns the directory's
`*.cpp` (or the given patterns) sorted, minus the named exclusions. **The check:** every `EXCLUDE` entry must name
an existing file, or the configure step fails, so the exclusions stay an exact list of the files that belong to
another target or platform, and an exclusion cannot outlive its file and later hide a new file of the same
name. Exclusions are the only names left in the build files:

| Target | Directory | Excluded (owner) |
|---|---|---|
| gpusolver_app | src/app | none |
| gpusolver_app_tests | tests/app (+ tests/test_main.cpp) | none |
| isolver_gui | apps/isolver | isolver_shell's four files, component_gallery.cpp (isolver_components), the Linux / other-OS dialog and platform files (added per platform as before) |
| gpusolver_mccfr | src/mccfr_engine (+ src/api/stub/mccfr_stub_game.cpp) | none |
| gpusolver_mccfr_tests | tests/mccfr_engine (+ tests/test_main.cpp) | none |
| gpusolver_tests | tests/ (*.cpp; *.mm with Metal), tests/api (+ tools/dump_fixtures/compose_v02.cpp) | core_link_check.cpp (gs_core_link_check) |

Each globbed set was checked against the old explicit list: equal, file for file. **The order is not the same:**
the globs are sorted, while the old lists were in the order packages appended to them. The test runners run
`gs::test::registry()` in static-initialisation order, which is the order of the objects on the link line, so
gpusolver_tests, gpusolver_app_tests and gpusolver_mccfr_tests now run their cases in a different order than
before (isolver_gui's static initialisation order changed too; it has no cross-file initialisers, and the gate's
registry does not depend on it). CTest passed with the new order; a hidden dependency between tests (a shared
cache, a temp file, a global counter, a slow first-use table load moving which test hits a timeout) would show up
as a new flake on another platform or build after this change, and a bisect should land here. Not converted, because they
are not shared hotspots or not one target per directory: cmake/GpusolverAPI.cmake (src/api feeds six libraries
from one directory tree), the top-level `gpusolver_core` list, bench/CMakeLists.txt and the tests/cli case list.

### 3. Table-driven preflop choices

`PreflopTabModel::find_choice(id)` returns the entry of a static table `{id, items, get, enabled, set}` (captureless
lambdas inside a member function, so they read the model's private state); `choice_items`, `choice`,
`choice_enabled` and `set_choice` are now lookups. `set` returns whether the tab re-reads the document, which keeps
the old early returns (profile "Custom", the abstraction's extra item, an out-of-range stop seat) exact. The flags
(`pf.open_limps`, `pf.postflop`) have the same shape (`find_flag`). Unknown ids behave as before. A new choice is
one entry; two packages adding choices add two entries, which merge as two separate hunks or, at worst, one
trivial adjacent-lines conflict, instead of interleaving four if-chains.

### 4. Splitting the two big files

Each split is two commits, so `git log --follow`, `git blame -C -C` and `git diff --color-moved` stay useful:
first the edits in place (the restructuring that lets code live in several files), then a pure move (only an
include, the namespaces and a one-line file comment are new).

* **gate.cpp.** Edit commit: the step sets become `Gate` member functions (`steps_s1`, `steps_l4`, `steps_u4b`,
  `steps_l2`, `steps_followup`, `steps_s1_windows`; the bodies unchanged, `add` became a member), `Gate` and the
  input / pixel helpers move to gate_core.hpp (namespace `isolver::gate_core`, out of the anonymous namespace).
  Move commit: each member function and its registration to gate_s1.cpp (shell, L1 chrome; 615 lines),
  gate_l4.cpp (169), gate_u4b.cpp (286), gate_l2.cpp (506), gate_followup.cpp (178), gate_s1_windows.cpp (S1 after
  U7: context menu, Settings, About, Shortcuts, Numbers, Save As, Open, the path dialog, window state, undo, the
  close guard, gs.spot/2 and legacy files; 524).
* **preflop_backend.cpp.** Edit commit: `PreflopBackend` (declarations, one-line accessors, data members) and the
  helpers its members share move to the internal header src/mccfr_engine/preflop_backend_impl.hpp (namespace
  `gs::mccfr_engine::preflop_impl`); every other member is defined out of line, body unchanged but dedented, grouped
  by destination. Move commit: preflop_backend_query.cpp (walks, line / node / navigate / chance, values, UA1 / UA4
  equity; 746 lines), preflop_backend_locks.cpp (MC18; 82), preflop_backend_bridge.cpp (MC11 projection and
  abstract policy, MC12a LBR; 409), preflop_backend_files.cpp (save, checkpoint, load, load_pfref, the summary, the
  open / pfref / open-bytes / abstraction entry points; 414), preflop_estimate.cpp (`estimate()`; 160).
  preflop_backend.cpp keeps route, build, solve, values, provenance, the registry facts and the factories (694
  lines before the merge with main, which removed the forwarding wrapper).

### Verification

* GUI gate on the Mac (`iSolver --engine hu_postflop_stub --gate`, `--auto-quit 2700` because the shared Mac ran
  at a load of 15-19 and the default 900 s ran out once): the same 321 PASS / FAIL step names in the same order
  before (fix/ua6-macos-gate, 15857095) and after, and the same 269 INFO lines. After: 321 PASS, 0 failures.
  Before: 320 PASS and `u5-library` FAIL, a check of the unchanged reference binary that passed in its first run
  (which stopped at the 900 s limit after 317 PASS, 0 FAIL, in the same order); U5's code is untouched here.
* CTest (macOS, GUI build, `-j6`): 120 of 120 passed (19 skipped by design: the three-way and full equity tables,
  the full abstraction build, the schema validator without the `jsonschema` package).

### Open

* Merged with main after `health/flaky-wrapper`: its `PreflopBackend::route` is declared in the class in
  preflop_backend_impl.hpp and defined in preflop_backend.cpp (body unchanged); the `MccfrBackend` wrapper is gone.
* Branches in flight that still call `add_<pkg>_steps` from gate.cpp or append to the old lists (the PLO packages,
  plo_ui.md §9) get a conflict once, on the old shared lines; the resolution is to drop the gate.cpp / CMake edit
  and add the registration line to the package's gate file.
* Older design notes (ui_u5.md, ua3.md, mc18.md, ...) that say "called from gate.cpp" or "registered in
  cmake/GpusolverGui.cmake" record what those packages did and are left as they are.
