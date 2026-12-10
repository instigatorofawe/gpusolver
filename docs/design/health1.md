# Code-health sprint 1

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
  preflop_backend.cpp keeps build, solve, values, provenance, the registry facts and the job backend (694).

### Verification

* GUI gate on the Mac (`iSolver --engine hu_postflop_stub --gate`, `--auto-quit 2700` because the shared Mac ran
  at a load of 15-19 and the default 900 s ran out once): the same 321 PASS / FAIL step names in the same order
  before (fix/ua6-macos-gate, 15857095) and after, and the same 269 INFO lines. After: 321 PASS, 0 failures.
  Before: 320 PASS and `u5-library` FAIL, a check of the unchanged reference binary that passed in its first run
  (which stopped at the 900 s limit after 317 PASS, 0 FAIL, in the same order); U5's code is untouched here.
* CTest (macOS, GUI build, `-j6`): 120 of 120 passed (19 skipped by design: the three-way and full equity tables,
  the full abstraction build, the schema validator without the `jsonschema` package).

### Open

* `health/flaky-wrapper` (same sprint) edits preflop_backend.cpp: it adds `PreflopBackend::route` inside the class
  and removes the `MccfrBackend` wrapper. Whichever branch merges second resolves by hand: `route` goes into the
  class in preflop_backend_impl.hpp (declaration or inline body); the `MccfrBackend` removal applies to
  preflop_backend.cpp, where the wrapper still is.
* Branches in flight that still call `add_<pkg>_steps` from gate.cpp or append to the old lists (the PLO packages,
  plo_ui.md §9) get a conflict once, on the old shared lines; the resolution is to drop the gate.cpp / CMake edit
  and add the registration line to the package's gate file.
* Older design notes (ui_u5.md, ua3.md, mc18.md, ...) that say "called from gate.cpp" or "registered in
  cmake/GpusolverGui.cmake" record what those packages did and are left as they are.
