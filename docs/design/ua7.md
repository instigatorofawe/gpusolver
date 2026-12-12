# UA7: configure and build postflop abstractions in the app

Package UA7 of the unified app (unified_app.md §3.10 and §4's UA7 row; preflop_scope.md's UA7 row; added by the user
2026-12-09: "we also don't have any way to configure our postflop abstractions for solving preflop"). Built on UA3
(the preflop tab's Postflop section and its abstraction state, ua3.md §1.3) and MC9's pipeline (mc9.md,
gsabs_format.md). Branch `wf/ua7`, from main `4f6b00e4`.

Status: **done, merged to main 2026-12-11** (ddef5b48); designed 2026-12-10, results in §8.

## 1. Scope

In:

1. **Abstraction library.** Every abstraction the app knows: the seven MC9 presets (built or not), every `.gsabs`
   in the abstraction cache, and the custom abstractions the app built (kept by name even after their file is
   deleted, so they can be rebuilt). Per entry: name, fingerprint, buckets per street, build parameters (preset or
   custom: Lloyd updates, seed), size on disk, date, and state (Built, Building, Not built, Damaged). Rename,
   delete, reveal in the file manager, import a `.gsabs` file.
2. **Custom abstraction.** Buckets per street (flop / turn / river), and under "Advanced" the Lloyd updates, the
   seed and the build's threads, starting from a preset. Before building, the sheet shows the build's estimated
   time, peak memory and file size, and the blueprint's store size with these buckets for the document's spot (the
   engine's `estimate`).
3. **Build in the app.** A background build (the same code as `gsabs build`, in process) with progress by phase,
   overall fraction, an ETA, Cancel, and a notification when it ends; one build at a time; builds belong to the app,
   not to a window, so they survive closing the window that started them. A preflop document that started a build
   shows Building in its Postflop section, takes the new fingerprint into its engine options when the build ends
   (custom builds: the fingerprint is only known then), and, when asked to ("Solve when built", on by default when
   the build is started from the document), starts its solve.
4. **The Postflop section's picker** lists the presets, then the library's other entries, then "Custom...", which
   opens the sheet. A Missing abstraction whose settings are known (a preset, or a library entry) gets a **Build**
   button beside its state; any Missing state offers **Find...** (import a file). A browsed blueprint whose
   abstraction is missing (UA1's flop-root row) gets "Build abstraction..." beside "Find abstraction file...": it
   opens the sheet on that fingerprint, and the solution reopens with the file when the build ends.

Not in scope (unified_app.md §3.10): new feature sets or clustering methods (MC9's pipeline is fixed; the custom
sheet varies only the bucket counts, the Lloyd updates and the seed), per-flop abstractions for standalone spots,
distributed builds, building in a child process.

## 2. Contracts and data formats

### 2.1 gs_abs: control, phases, estimate, header (include/gpusolver/abs/)

New header `control.hpp` (no dependency beyond the standard library):

```cpp
namespace gs::cardabs {
enum class BuildPhase : int32_t {
  kRiverStrength, kOchs, kRiverFeatures, kRiverInit, kRiverLloyd, kRiverAssign,
  kTurnFeatures, kFlopFeatures, kChecks, kTurnInit, kTurnLloyd, kTurnAssign,
  kFlopInit, kFlopLloyd, kFlopAssign, kWrite, kCount };
const char* build_phase_name(BuildPhase);       // "river hand strength", ..., "writing the file"
struct BuildControl {                            // all members optional (nullptr: not used)
  const std::atomic<bool>* cancel = nullptr;     // set by another thread: the build throws BuildCancelled
  std::atomic<int32_t>* phase = nullptr;         // the running BuildPhase
  std::atomic<double>* fraction = nullptr;       // of that phase, 0..1, monotone within a phase
};
class BuildCancelled : public std::runtime_error;
class ControlScope;                              // makes `control` the calling thread's for its lifetime
}
```

* `build_abstraction(cfg, pool, log, report, const BuildControl* control = nullptr)`: the new last argument. The
  control is installed for the build's thread (a thread-local pointer, `ControlScope`); the pipeline's parallel
  loops (`pfor` in features.cpp, kmeans.cpp and build.cpp) read it on the calling thread and capture it: each chunk
  returns at once when `cancel` is set, and the loop throws `BuildCancelled` on the calling thread after the pool
  has joined. Nothing is computed differently: **the tables, the fingerprint and the file bytes are unchanged**
  (the test is the bring-up golden, §5). k-means reports its own sub-phases (k-means++ c / k, Lloyd update i /
  max, final assignment by chunks) under the street phase the build sets.
* `BuildEstimate estimate_build(const BuildConfig& cfg, int threads)`: seconds per phase and in total, peak memory
  and file size, from the cost model of §3.1 (calibrated on the box's ladder builds).
* `AbstractionSummary read_summary(const std::filesystem::path&)` (abstraction.hpp): reads the preamble and the
  header only (a few KB), checks the magic, version, schema, that every section lies inside the file, and that the
  fingerprint is the sha256 of the identity; returns fingerprint, buckets and classes per street, the clustering's
  preset, seed and per-street `max_iters` / `iterations`, the provenance's `created`, and the file size. Throws
  `FormatError` like the reader. The table hashes are not recomputed (that is `gsabs verify` / `Abstraction::load`).

### 2.2 gs::api: `include/gpusolver/api/abstractions.hpp` (new; noexcept facade)

| Name | What |
|---|---|
| `AbstractionBuildSpec {buckets[3], lloyd_updates = 100, seed = 20261207, threads = 0, dir = "", test_tables = false}` | what a build varies; `threads` 0 = hardware threads; `dir` "" = the abstraction cache; `test_tables`: tests and the GUI gate only (§4.4) |
| `abstraction_spec_preset(spec)` | the preset id the spec equals (`effective_preset`), "" for a custom spec |
| `abstraction_spec_of_preset(id)` | a preset's spec |
| `AbstractionBuildEstimate {status, seconds, peak_bytes, file_bytes, phase_seconds}` / `estimate_abstraction_build(spec)` | §3.1; kInvalidArgument for buckets outside 2..65,535 or updates outside 1..1,000 |
| `AbstractionBuildControl {cancel, phase, fraction}` | atomics the caller polls and sets |
| `abstraction_build_phases()` | the phase names, BuildPhase order |
| `build_abstraction(spec, control, info_out)` | **blocking**: runs the pipeline on a pool of `threads`, writes `<dir>/<hex>.gsabs` atomically (skipped when that file is there already), returns its summary. A preset spec keeps UA3's marker (`<preset>.gsabs-building`) while it runs. kCancelled when `control.cancel` was set (no file, no marker, no temporary file left); kInternal with the reason otherwise |
| `AbstractionFileInfo {fingerprint, path, file_bytes, modified, buckets[3], preset, seed, lloyd_updates, iterations[3], created, complete, error}` | one file |
| `read_abstraction_file(path)` | `read_summary` as an info (`complete` false with `error` for a damaged file) |
| `list_abstraction_files(dir)` | every `*.gsabs` of the folder ("" = cache), sorted by name |
| `import_abstraction_file(path, dir, info_out)` | **blocking** (a second or two): reads the file with every hash check, then copies it to `<dir>/<hex>.gsabs` (temporary name, then rename); kAlreadyExists-like success when it is there; kFormat for a file that is not a valid gs.abs/1 |
| `delete_abstraction_file(fingerprint, dir)` | removes `<dir>/<hex>.gsabs` |
| `abstraction_cache_folder()` | the cache folder (`$GPUSOLVER_ABS_DIR`, else the per-user cache) |

Every function is noexcept (the facade's rule, `check_noexcept.py`); the blocking ones are called from the app's
worker thread, never from the UI thread.

### 2.3 The app's library file (src/app; the app core, not C1)

`abstractions.json` in the app's configuration folder (beside `rake_structures.json`; `AppPaths::abstraction_file`):

```json
{"schema": "isolver.abstractions/1",
 "entries": [{"fingerprint": "sha256:…", "name": "Wide river",
              "spec": {"buckets": [1000, 1000, 3000], "lloyd_updates": 100, "seed": "20261207"},
              "built": "2026-12-10T21:04:11Z", "seconds": 412.3}]}
```

* Only names and specs: the tables stay in the cache, content-addressed; a `.gsabs` file never holds a name, so a
  file's bytes and fingerprint do not depend on what it is called.
* Names are unique ignoring case. A preset's default name is its title ("Default: 1,000 buckets a street"); a
  custom one's "Custom 1,000 / 1,000 / 3,000" (the next free "(2)" ... when taken); a file in the cache with no entry
  is named from its header (its preset, or "Custom …" from its buckets).
* The library never loses a user's entry (UA5's rule): an entry that does not read is kept and written back as it
  was; a file that does not read is refused, kept, and moved aside to `abstractions.unreadable.json` by the next
  save.
* A document keeps the fingerprint (engine options `abstraction.fingerprint`, `file_hint`, `buckets`), as today, never a
  library name.

### 2.4 App core types (src/app/abstraction_library.hpp, abstraction_builds.hpp, abstraction_sheet.hpp)

* `AbstractionLibrary`: the entries (presets first, in UA3's order, then the others by name), each
  `{name, fingerprint, spec (known or not), preset index, state, file info}`; `refresh()` re-lists the cache
  folder (cached by file name, size and time, so a refresh is a directory listing plus the headers of new files),
  `rename`, `forget`, `record_built`, `find(fingerprint)`, `revision()`.
* `AbstractionBuilds` (one per app, owned by `AppModel`): one build at a time on a thread of its own; `start(spec,
  name, requester)`, `cancel()`, `snapshot()` (state, phase, phase fraction, overall fraction, elapsed, ETA, the
  result or error), `import_file(path)` (a second background task, the same one-at-a-time rule), a finished list
  that windows poll by id. The runner is injectable (tests); the default calls `gs::api::build_abstraction`.
* `AbstractionSheetModel` (one per window): the sheet's state, §4.

## 3. Algorithms

### 3.1 Estimates (`estimate_build`)

Thread-seconds per phase, divided by the build's threads (parallel efficiency 1: the box's 16-thread ladder runs got
1,413-1,593 % CPU); constants per thread of the box (Ryzen 9700X, 16 threads), fitted on its ladder builds of
2026-12-08/09 (`~/gpusolver/mc9/rep_*.json`, `*.time`):

| Phase | Model | Constant |
|---|---|---|
| River hand strength, OCHS, river features, turn features, flop features | fixed | 16, 0, 26, 38, 5.6 thread-s |
| Checks, write | fixed wall | 0.55 s, 1.0 s |
| k-means++ per street | k × min(init_sample, points) × c | river 50, turn 68, flop 48 ns |
| Lloyd per street | max_iters × S × k × c, S = the Lloyd sample (max(4,194,304, 8,192 k), all points when larger) | river 0.64, turn 1.2, flop 1.3 ns |
| Final assignment (sampled streets only) | points × k × c | 1.4 ns |

Peak memory: max(river phase 2.45 GB + river k-means bytes, turn phase 1.92 GB + turn k-means bytes) + the per-thread
centre sums (threads × k × 49 × 8 B), where k-means bytes = 27 B a sampled river point (sample copy, weight,
assignment, two bounds) or 10 B a point unsampled, and 107 B a sampled turn point or 10 B unsampled. File size: per
street, the raw table (u16 a class) times the compression ratio of a uniform build with that bucket count
(interpolated in log k between the box's files: 200 → 49.2 MB ... 20,000 → 93.5 MB in all), plus the centroids
and stats.

The model's fit (§5 gate E1): total time within ±25 % and peak memory within ±10 % of the box's measured preset builds
(b10000 and b20000 ran at about 870 % CPU beside other work: compared at 8.7 effective threads). On other machines
the estimate is the box's, scaled by threads; the ETA during a build corrects it (§3.2). The macOS RSS of the same
build is higher (3.29 GB for bring-up on the Mac against 2.54 GB on the box), so the sheet says "about".

Store size: `gs::api::estimate` on the document's spot with the engine options' `buckets` replaced (and a placeholder
fingerprint, so the postflop part is counted): `details_json.postflop.store_bytes`, and `bytes` for the whole job.

### 3.2 Progress and ETA

`overall = (Σ estimated seconds of the finished phases + fraction × estimated seconds of the current phase) / Σ all`.
The ETA blends the model and the measured pace: `eta = remaining_model × (elapsed / done_model)` once
`done_model ≥ 2 %` of the total and 10 s have passed, before that the model's remaining time. The overall fraction
never goes back (a phase that finishes early jumps forward): `snapshot()` clamps it, because pool threads report a
phase's fraction with relaxed stores and a late one can land after the next phase began. `phase` is reported as is,
so the tests of the pipeline's order read that, not the fraction (§8.5).

### 3.3 Cancel

The UI sets `control.cancel`; every parallel chunk checks it, so a chunk (at most 4,096 points × k distances, or one
river board group of 64) is the latency: at k = 20,000 about 0.1 s of one thread. The build thread throws
`BuildCancelled` out of the pipeline; the marker's destructor removes the marker; nothing has been written (the file is
written only after the tables are complete, atomically). Quit while a build runs asks first ("Quit and cancel the
abstraction build?"); so does closing the last document window, since the app quits with it (`App::close_asks_quit`,
§8.5). The app's destructor cancels and joins. A preset whose marker is fresh (`gsabs build --preset` runs into the
same folder) is not built a second time: `build_abstraction` returns kBusy and the sheet says gsabs is building it.

### 3.4 Waiting documents

A window that starts a build (or asks for the running one) remembers the build's id and what to do: write the
fingerprint into its options (custom builds, or a preset not chosen yet), start its solve ("Solve when built"), or, in
the Browser of a blueprint whose abstraction is missing, reopen the solution with the new file. Each window's poll
(the document timer, 100-250 ms) sees the finished build by id; a closed window simply never polls, and the build's
file and library entry stay. An abstraction chosen in the document while it waits (the picker, the sheet's Use)
supersedes the wait: the build's end leaves the document as it is and does not solve (§8.5).

## 4. The GUI

### 4.1 The sheet (ui/files/abstraction_sheet.slint, AbstractionSheetController)

Over the document window, as UA5's rake editor. Title "Card abstractions". Two pages, chosen by a segmented control:

* **Library**: the list (name, "1,000 / 1,000 / 1,000 buckets · 60.4 MB · 2026-12-08", state); the selected entry's
  details (fingerprint, preset or custom settings, iterations used, file); Name field + Rename; Delete (a file: asks,
  then deletes the file; a custom entry stays as Not built with its settings, and Delete again forgets it; a preset
  stays listed); Reveal; Import...; Build (Not built entries with known settings); Use (a preflop document: writes the
  entry into the engine options, one undo step "Change Card Abstraction").
* **New abstraction**: Start from (the presets); Flop, Turn, River buckets; Advanced: Lloyd updates, Seed, Threads;
  the estimate rows (Build time, Peak memory, File, Blueprint store for this spot); a note when the settings equal a
  preset ("Same as the preset Default: its file is ..."); Build, and "Use in this document when built" / "Solve when
  built" (preflop documents).
* **The build strip** at the bottom of both pages while a build runs: name, phase, a progress bar, the percentage,
  elapsed and ETA in LiveTexts (UA6's rule: templates "100%", "88 min 88 s"), Cancel. After it ends: "Built <name> in
  6 min 54 s" or the error / "Cancelled".

Escape or Close closes the sheet; a running build goes on. Opened from: the preflop tab's Abstraction ▸ Custom...
(New page), its "Manage..." link (Library page), the Postflop section's Build / Find... buttons, UA1's "Build
abstraction..." row, and the menu Solve ▸ Card Abstractions... (any window; Library page).

### 4.2 The Postflop section

* `pf.abstraction` items: the seven presets (indices 0..6 unchanged), then the library's other entries by name
  ("Wide river: 1,000 / 1,000 / 3,000"), then the document's own when it is none of them ("From the document: …",
  "Synthetic (testing): …", "None: choose one"), then "Custom...". Choosing an entry writes fingerprint, file_hint
  and buckets (one undo step, "Change Card Abstraction"); "Custom..." opens the sheet and writes nothing.
* The state line: Cached, Missing, Building (the app's own build: "Building: 34 % · river k-means · 12 min left";
  a `gsabs` build elsewhere: as UA3), Synthetic, None. Missing with known settings shows **Build** (with "about 2 min,
  2.7 GB") and **Find...**; Building shows **Cancel** only for the app's own build.

### 4.3 Notification

When a build ends: every open sheet's strip shows it; the window that started it puts it on its status line; on
macOS the Dock icon bounces once if the app is not active (`NSApp requestUserAttention:`, platform.hpp
`request_attention()`; a no-op elsewhere).

### 4.4 Gate mode

The GUI gate cannot build real tables (minutes, about 3 GB). `AbstractionBuildSpec::test_tables` builds tiny tables
(64-entry tables a street with values below min(k, 64), the requested bucket counts kept in the header, a valid gs.abs/1 file of a few KB that `read_summary`
lists but `Abstraction::load` refuses as not full size) and walks the phases in about 2 s, honouring cancel; the gate
turns it on (`AbstractionBuilds::set_test_tables`). Every other step of the path (the library, the cache folder,
the waiting document, the picker, the options) is the real one.

## 5. Gates (numeric thresholds)

| # | Gate | Threshold |
|---|---|---|
| E1 | `estimate_build` against the box's seven preset builds | total time within ±25 %, peak RSS within ±10 %, file size within ±10 % (unit test with the measured numbers) |
| E2 | Bit-for-bit: `gsabs build --preset bringup --no-provenance` after the change | fingerprint `sha256:1a81b40e…945f` and `check-golden` OK (box, one run) |
| E3 | The same through `gs::api::build_abstraction` (bring-up, 16 threads, box) | the same fingerprint; progress phases in order, overall fraction monotone, ends at 1 |
| E4 | Cancel of a real build (unit test, 4 threads, cancel at the first progress report of pass A and in river k-means++) | returns kCancelled within 3 s of the cancel; no `.gsabs`, no `.tmp-*`, no marker in the folder |
| E5 | App core (`gpusolver_app_tests app_ua7`) | all pass: library (presets, files, sidecar, names, rename, forget, damaged and unreadable files), builds (one at a time, cancel, finished by id, import), sheet model (validation, estimates, preset matching, pages), the tab's items and Build state |
| E6 | UI never blocked: an opt-in real build (`GPUSOLVER_ABS_FULL_TESTS=1`, bring-up, 4 threads) driven by `AbstractionBuilds` while a "UI" thread polls `snapshot()` every 20 ms | longest poll ≤ 50 ms; fingerprint = bring-up's |
| E7 | GUI gate `ua7-*` (Linux Xvfb on the box, macOS) | 0 failures: sheet pages, a test-tables build with progress and the strip, cancel, build to the end, the entry in the library and the picker, Use writes the options (undo title), rename, delete (file and record), import, the Postflop section's Build button and Building state, solve-when-built starting the job (stub engine), the menu entry, quit asking while a build runs |
| E8 | Full ctest on the box (linux-clang) and the Mac | no new failure |

## 6. Test plan

* `gs_abs_tests` (tests/abs/test_abs_ua7.cpp): `abs_ua7_estimate_model` (E1, plus monotonicity in k, iterations and
  threads); `abs_ua7_kmeans_progress_and_cancel` (k-means sub-phases reported in order; cancelled from its progress:
  BuildCancelled, the pool usable after); `abs_ua7_cancel_build` (E4 on the real pipeline); `abs_ua7_read_summary` (a written test
  abstraction's summary; truncated file, damaged header, a fingerprint that is not the identity's: FormatError);
  `abs_ua7_control_scope` (nesting, other threads unaffected).
* `gpusolver_tests` (tests/api/test_api_ua7.cpp): specs and presets, estimate validation, a test-tables build
  (file, summary, phases, cancel), list / import / delete, a damaged file listed with its error.
* `gpusolver_app_tests` (tests/app/test_app_ua7.cpp): E5, E6 (opt-in).
* GUI gate (apps/isolver/gate_ua7.cpp, key 2350): E7.

## 7. Risks

* **Memory in the GUI process.** A build holds 2.5-4.6 GB (box) in the app's process while it runs; the sheet shows
  the estimate and warns when it is above 70 % of the available memory (as the solve preflight). A child process
  would isolate it, but needs the `gsabs` binary shipped with the app; noted as a later option.
* **CPU contention with a solve.** Building while solving slows both; the default thread count leaves one hardware
  thread, and the sheet says when a solve runs.
* **Estimates on other machines.** Calibrated on the box; the Mac's per-thread speed differs. The ETA corrects itself
  from the measured pace.
* **Shared files.** document.cpp, preflop_tab.*, preflop_tab_model.*, app_model.*, menus / commands: small additive
  edits only (gui_contracts.md §3.5).

## 8. Results

Done on branch `wf/ua7` 2026-12-10; merged to main 2026-12-11 (ddef5b48). Every part of §1 is built: the library, custom buckets per street with
estimates, in-app background builds with progress, ETA, cancel and a notification, and the setup tab's Postflop
section (picker, Build, Find…, Cancel build, Manage…), plus the Browser's "Build abstraction…" and Solve ▸ Card
Abstractions….

### 8.1 Gates

| # | Result |
|---|---|
| E1 | `abs_ua7_estimate_model` passes against the box's seven preset builds (bring-up 23.6 s ... b20000 20,955 s; RSS, file sizes): time within ±25 %, RSS and file within ±10 %, monotone in k, Lloyd updates and threads |
| E2 | Box, after the change, one run under the measure lock (load 51 from other packages, so the 118.7 s wall time is not a timing result): `gsabs build --preset bringup --threads 16 --no-provenance` gives `sha256:1a81b40e…945f`; `check-golden tests/fixtures/abs/bringup.golden --file` OK (fingerprint, 3 table hashes, 600 entries). Peak RSS 2.43 GiB |
| E3 | Covered by E6's run (through `AbstractionBuilds` → `gs::api::build_abstraction`, 15 threads, box; rerun after the review fixes): the same fingerprint `sha256:1a81b40e…945f`; the phases as reported (not clamped) came strictly in order, `-1 0 2 3 4 5 6 7 8 9 10 11 12 13 15`: 14 of the 16 phases, since OCHS (1) is too short to see at 16 ms polls and a bring-up build samples no flop, so the flop assignment (14) does not run; the test checks the order, that 14 never shows, at least 10 phases and the last at 13 or later. The shown fraction never went back (clamped, §3.2) and ended at 1 |
| E4 | On the real pipeline through the facade: `api_ua7_real_cancel_leaves_nothing` (added in the review fixes) cancels a bring-up build during river hand strength: kCancelled 0.015 s after the cancel (box; 0.004 s on the Mac), the preset's marker present while it ran, the folder empty afterwards (no `.gsabs`, `.tmp-*` or marker). `abs_ua7_cancel_build` (gs_abs, no folder; kRiverInit / kRiverLloyd too with GPUSOLVER_ABS_FULL_TESTS) checks the latency alone: thrown 0.004-0.018 s after the cancel. The test-tables API test cancels at phase 3 in under 2 s with an empty folder |
| E5 | `gpusolver_app_tests` app_ua7_* (9 tests) and the updated app_ua3_postflop_section pass: box 319/319, Mac 319/319 |
| E6 | Box, opt-in, under the measure lock, after the review fixes (load 2-5): bring-up built in 23.7 s (model 24.7 s), 1,453 polls. Each poll times the UI thread's work while a build runs: `snapshot()`, the strip and the rows every poll, and once a second a library refresh and a river-field edit with new estimates, the 6-max spot's blueprint store row included (23 edits). Worst `snapshot()` 0.015 ms, worst whole poll 19.7 ms (threshold 50 ms). The first run (before the fixes, load 44) timed only `snapshot()`: 38.0 s, worst 0.015 ms |
| E7 | GUI gate ua7-* (picker, new, build, cancel, library, import, section-build, superseded, window-close, close): 0 failures on macOS and on Linux (Xvfb, box), whole gate, after the review fixes. ua7-build also checks that the reported phase never went back |
| E8 | Full ctest after the review fixes: box linux-clang 127/127 (263.8 s, load 0-5), Mac 128/128 (292.8 s) (the usual opt-in skips) |

### 8.2 Decisions taken by default (also in the hand-off)

* One sheet holds the library and the New page; opened from Custom..., Manage…, the menu and the Browser.
* Builds run in the app's process on a thread of their own at utility QoS (no child process); one task at a time,
  a second is refused, not queued. Default threads: hardware threads − 1.
* A build started from a preflop document's sheet writes its fingerprint into the document when it ends, and starts
  the solve ("Use in this document when built" and "Solve when built", both on by default; Solve builds the tree
  then goes).
* Delete removes the file; a custom entry stays as Not built with its settings (Build makes the same file again);
  Remove then forgets it. Presets always stay listed.
* Buckets 2 to 65,535 a street; Lloyd updates 1 to 1,000; seed any whole number.
* Estimates are calibrated on the box (16 threads, Zen 5); the ETA corrects itself from the measured pace after 10 s
  and 2 %. Beyond 20,000 buckets the sheet says the estimate is an extrapolation; a peak above 70 % of the
  available memory is flagged.
* Names and settings live in `abstractions.json` next to the settings; files stay content-addressed in the cache.
* Quit while a build runs asks ("Quit and cancel the card abstraction build?", Quit / Keep Building); closing the last
  document window asks the same, with "Closing the last window quits iSolver." in front of the detail.
* Import accepts files that are not full size (test tables); the library marks them "Test tables", and they are not
  offered in the Postflop picker or for Use (outside the gate, which builds only test tables).
* The blueprint store estimate uses `nlhe_mccfr`'s static count when the document's engine does not report one (the
  gate's stub).

### 8.3 Runs

* Box (linux-clang, GUI on): `gs_abs_tests` 21/21; `gpusolver_tests api_ua7` 2/2; `gpusolver_app_tests` 318/318;
  full ctest 127/127 (412.9 s, load 35-55 from other packages); GUI gate under Xvfb: 327 PASS, 0 failures.
* Mac (macos preset, GUI on, Ninja): `gpusolver_app_tests` 318/318, `isolver_shell_tests` 11/11; full ctest
  128/128; GUI gate (iSolver.app, `--engine hu_postflop_stub`): 0 failures. The first Mac run found the sheet's
  blueprint-store row missing under the gate's stub engine (fixed: `blueprint_store_estimate` falls back to
  `nlhe_mccfr`'s count); the second run passed.
* The gate's estimates on the box for 100 / 100 / 300 buckets, 20 Lloyd updates: about 15 s with 15 threads, 2.56 GB,
  51.1 MB; the 6-max default spot's blueprint store 206.0 MB (whole job 485.1 MB). Default preset: about 2 min 23 s,
  2.80 GB with 15 threads.

* After the review fixes (box nearly idle, load 0-5): `gs_abs_tests abs_ua7` 5/5, `gpusolver_tests api_ua7` 4/4,
  `gpusolver_app_tests` 319/319, E6 as above, GUI gate under Xvfb 329 PASS, 0 failures, full ctest 127/127. Mac:
  `api_ua7` 4/4, `abs_ua7` 5/5, `app_ua7` 9/9 (E6 included, not a timing run), GUI gate 331 PASS, 0 failures, full
  ctest 128/128. The box build (clang, Release) is free of warnings in the changed files.

### 8.4 Deviations and what remains

* The controller is `AbstractionController` (apps/isolver/abstraction_controller.*), not "AbstractionSheetController".
* §7's "the sheet says when a solve runs" is not built: the default thread count leaves one hardware thread, and a
  solve and a build share the machine without a note.
* The notification is the status line of the window that started the build (or that waits on it), the sheet's strip
  in every open sheet, and the Dock bounce on macOS; a build whose window closed is recorded in the library and
  bounces the Dock, without a status line.
* Real (full-size) builds in the GUI were not run in the gate (test tables, §4.4); E6 runs the real pipeline through
  the app core.

### 8.5 Review fixes (2026-12-10)

An independent review found one major problem, two minor ones and four nits. Each was checked against the code
first; all held.

* **Closing the last window quit and cancelled a build without asking (major).** The app quits with its last
  document window, and `App::document_closed` called `quit_now` without the build question that `request_quit`
  asks. Now `Document::request_close` (and a close that waited for another question) asks
  `App::close_asks_quit` first. When the window is the last open one (`App::last_open`) and a build runs, the close
  becomes `request_quit`, which asks "Quit and cancel the card abstraction build?" with "Closing the last window quits
  iSolver." in front of the detail. Quit closes the windows through the quit; Keep Building keeps the window. A
  finished build is recorded by whichever window polls, and the app never runs without a window, so no finished build
  goes unrecorded. The gate keeps its first window open to the end, so it cannot close the last window. Instead,
  `ua7-window-close` checks the predicate (alone: yes; beside the others: no). It also checks that a window which
  starts a build and closes beside others closes without the question, that the build goes on, and that the
  remaining window's poll records it in the library. `ua7-section-build` already covers the question itself (Keep
  Building).
* **The monotone checks and E6 could not fail (minor).** The shown fraction is clamped by design (§3.2). The tests now
  read the raw `phase` for order: E6 checks that it strictly increases, and the gate's ua7-build checks that it never
  went back. A new `app_ua7_progress_clamp` test shows that the clamp hides a phase reported out of order while
  `phase` shows it. E6 now times the UI thread's whole poll: snapshot, strip, rows, a library refresh once a second,
  and a field edit with new estimates including the store row. That poll took 19.7 ms at worst, against 50 ms.
* **E3/E4 claimed more than was measured (minor).** E3 now records the phases actually seen (14 of 16, and why).
  E4's no-leftovers claim now rests on a new real-pipeline test, `api_ua7_real_cancel_leaves_nothing` (§8.1).
* **"Use when built" overwrote a later choice (nit).** `PreflopTabModel::apply_abstraction` (the picker, the sheet's
  Use) clears the pending build. When the build ends, the controller writes the fingerprint and solves only if the
  document still waits on it; otherwise it notes `abstractions:used:superseded` and leaves the document alone. This
  is tested in `app_ua7_preflop_picker` and the gate's `ua7-superseded`.
* **A second build of a preset gsabs was building (nit).** `build_abstraction` returns kBusy for a preset whose marker
  is fresh, so another process's marker is never removed. The sheet's New page refuses with "gsabs is building it in
  another process." During the app's own preset build, the details say "Building here". This is tested in
  `api_ua7_fresh_marker_refused` (fresh marker refused, custom spec unaffected, stale marker ignored) and in
  `app_ua7_sheet`.
* **Test tables in the picker (nit).** Entries whose file is not full size are offered in the picker and for Use only
  while the app builds test tables (the gate). This is tested in `app_ua7_preflop_picker` and `app_ua7_sheet`.
* **Warnings and the doc's constants (nit).** The unused `kStreets` is removed, the six `Status` initializers in
  the tests are complete, and §3.1's peak-memory constants now match `estimate_build` (2.45 GB and 1.92 GB). The
  Browser's "Build abstraction…" reopen path is still not run by a test (it needs a browsed blueprint whose file is
  missing). It stays open.
