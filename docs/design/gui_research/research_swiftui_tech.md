# SwiftUI + C++ on macOS for the gpusolver GUI: state of the art (Dec 2026)

Scope: technical groundwork for a native macOS GUI that calls gpusolver directly. It must follow PioSolver's UX
and grow into the suite in PLAN §10. Other reports cover UX and product design. This one covers interop,
build, app architecture, rendering and pitfalls. Every claim marked **verified** was run on this machine
with a throwaway prototype in a scratch folder (not kept in the repo).
Nothing in the repo was modified.

**Toolchain on this machine (checked):**
- Xcode 27.0 (27A266a), Apple Swift 6.4 (swiftlang-6.4.0.34.1, SwiftPM reports "6.4.0-dev"), macOS SDK 27.0,
  CMake 4.5.1, Ninja 1.13.2.
- The host runs **macOS 26.7.3** on an M4 Pro (8P+4E, 48 GiB).
- **Consequence:** the deployment target must be **macOS 26.0**. The SDK contains macOS 27-only APIs, for
  example the new WWDC26 document protocols `ReadableDocument` / `WritableDocument` (verified:
  `@available(macOS 27.0)` in the SwiftUI swiftinterface). Those APIs build, but they would not run here.
- xcodebuild prints CoreDevice / CoreSimulator plug-in errors on this host (Xcode 27 is newer than the OS).
  They are harmless for macOS-only builds: `BUILD SUCCEEDED`.

---

## 0. Recommendations in one page

1. **Keep CMake primary for the engine. Add a thin, `noexcept`, pimpl C++ facade library (`gpusolver_bridge`)
   whose header includes only `<std>` headers. Swift imports only that header.**
   - The engine headers do partly import, but not well:
     - **verified:** `gs::Solver` and `gs::CpuSolver` silently do not import ("must have a copy/move
       constructor… does this type have reference semantics?");
     - `gs::Range::parse` throws, and **a C++ exception reaching Swift aborts the process** (verified, SIGABRT).
2. **Session object = `SWIFT_SHARED_REFERENCE` class** with an intrusive atomic refcount.
   - Plain value structs (`NodeView`, `Progress`, `TreeEstimate`, …) hold `std::vector` / `std::string`
     fields.
   - Errors are returned as a `Status {code, message}` value, never thrown.
   - Swift wraps it all in one module (`SolverKit`). It is the only Swift module with C++ interop
     enabled; everything above it is pure Swift.
3. **Threading model:**
   - the engine's own worker thread (gui_scope §4) runs batches;
   - progress is pushed through a `std::function` that Swift fills with a closure capturing an
     `AsyncStream.Continuation` (verified), or polled from an atomic snapshot (verified);
   - the UI is a `@MainActor @Observable` model;
   - never block the main actor or the Swift cooperative pool on an `iterate()` call.
4. **Solver pool at `utility` QoS (not user-interactive) whenever the GUI is up.** Measured on screen:
   - 12 spinning user-interactive threads dropped a view-based grid from 60 to 47 fps (p95 frame interval
     31 ms);
   - the same 12 threads at utility QoS had no measurable effect (p99 16.8 ms, identical to idle);
   - threading.md §3.6 found utility costs the solver no throughput.
5. **Draw the 13×13 grid, card picker and heat maps with SwiftUI `Canvas`** plus manual hit testing
   (`onContinuousHover` / gestures → cell index):
   - measured, full redraw at 1690×1690 px: Canvas 3.1 ms; views-per-segment 29.6 ms;
   - on screen, both hold 60 fps when idle, but views degrade under load;
   - Metal (`MTKView`) is not needed for these. Keep it in reserve for very large visualizations (tree maps,
     1,755-flop aggregate heat maps).
6. **Build flow (verified, three ways):**
   - **Recommended:** CMake builds the engine and the facade, then a CMake custom target packages them into
     a single static `GpusolverBridge.xcframework`, with a module map that autolinks the frameworks.
     A local Swift package (`SolverKit`, UI feature modules) consumes it as a `binaryTarget`. An Xcode app
     project (thin: App struct, Info.plist, document types, entitlements, assets) depends on that package.
   - **Fallback / CI:** CMake builds the `.app` directly with Swift enabled (Ninja; also works with
     `-G Xcode`), verified with a SwiftUI app bundle.
7. **Documents = spots, not multi-GB solutions.**
   - Use `DocumentGroup` + `ReferenceFileDocument` (macOS 26) for small spot files (setup plus metadata),
     with undo.
   - Store solutions in an app-managed cache / solution store keyed by the spot hash. This is the seed of
     the suite's shared solution database.
   - Revisit the incremental `ReadableDocument` / `WritableDocument` API once the minimum OS is 27.
8. **No App Sandbox, no hardened runtime, ad-hoc or Apple-Development signing.** It is a personal app. Use a
   *stable* signing identity (free personal team "Apple Development"), so that TCC grants (Documents/Desktop
   access) survive rebuilds.
9. **Memory:**
   - show `estimate_memory()` before allocating;
   - check available memory with `host_statistics64` (not `os_proc_available_memory`, which is iOS-only:
     verified in `<os/proc.h>`);
   - listen to `DispatchSource.makeMemoryPressureSource`;
   - allow one live solver arena per process at a time (an app-wide `SolverRegistry`).

---

## 1. Swift ↔ C++ interoperability

### 1.1 What imports well (verified with Swift 6.4, `-cxx-interoperability-mode=default`, `-Xcc -std=c++20`)

Prototype: `proto/interop/engine/include/engine/engine.hpp`, `proto/interop/cli/main.swift`,
`proto/interop/cli/probe.swift`.

| C++ | In Swift | Notes |
|---|---|---|
| `struct` / copyable class with public fields | Swift struct (value semantics) | fields are properties, methods are methods; `const` methods are non-mutating |
| `enum class X : int32_t` | Swift enum with raw values | `eng.ErrorCode(rawValue: 1)`; unscoped enums become structs with static members ([status][s-status]) |
| `std::string` | `std.string`; `String(cxxString)` / `std.string(swiftString)` | conversion copies; fine for labels and messages |
| `std::vector<T>` | `std.vector<…>`, a `RandomAccessCollection` | **name a specialization** in C++ (`using FloatVec = std::vector<float>;`). Writing `std.vector<Float>` in Swift fails: "Un-specialized class templates are not currently supported" (verified) |
| `std::optional<T>` | `std.optional<T>`, `.value` is a Swift `Optional` | `s.query("-").value` → `NodeView?` (verified) |
| `std::span<const T>` | imported as a collection (unsafe view). In Swift 6.2+ safe interop, it becomes Swift **`Span<T>`** when annotated | see §1.4 |
| function templates | callable with concrete argument types | `s.twice(Int32(3))` worked (verified) |
| class templates | only via a named specialization (typedef/using) | non-type template parameters, variadic templates and direct class-template use are unsupported ([status][s-status]) |
| `T&&` parameters | **now imported** with a `consuming:` label | verified: `take_vector(consuming: v)`. The status page still lists rvalue references as unsupported, so it lags the compiler |
| non-copyable (deleted copy, has move) | `~Copyable` Swift type | `SWIFT_NONCOPYABLE` forces it ([docs][s-interop]) |
| `std::function<void(P)>` | constructible from a Swift closure: `.init({ p in … })` | verified, including calls from a C++ worker thread |
| C function pointer + `void*` context | `@convention(c)` closure literal (no captures) + `Unmanaged` context | verified |
| `std::unique_ptr` / `std::shared_ptr` specializations | supported on macOS | ([status][s-status]) |
| class with `SWIFT_SHARED_REFERENCE(retain, release)` | Swift class-like reference type, ARC calls your retain/release | **retain/release must be found at global scope**: namespaced `eng::session_retain` failed with "cannot find retain function" (verified); global `eng_session_retain` works |
| virtual methods | callable **only on reference types** (`SWIFT_SHARED_REFERENCE` / `IMMORTAL` / `UNSAFE`). "Virtual methods of C++ value types cannot be called from Swift" ([docs][s-interop]) | our `gs::Solver` (abstract, copy deleted, no annotation) **does not import at all** (verified) |
| exceptions | **not supported**: an exception reaching Swift terminates the process | verified: "C++ exception handling detected but the Swift runtime was compiled with exceptions disabled", exit 134 ([status][s-status]) |

Other annotations available in this toolchain's `<swift/bridging>` (verified by grep):
- `SWIFT_RETURNS_RETAINED` / `SWIFT_RETURNS_UNRETAINED`
- `SWIFT_UNCHECKED_SENDABLE`
- `SWIFT_NAME`, `SWIFT_COMPUTED_PROPERTY`, `SWIFT_MUTATING`
- `SWIFT_NONCOPYABLE_WITH_DESTROY`
- `SWIFT_NONESCAPABLE` / `SWIFT_ESCAPABLE[_IF]`
- `SWIFT_RETURNS_INDEPENDENT_VALUE`, `SWIFT_SELF_CONTAINED`
- `SWIFT_REFCOUNTED_PTR`, `SWIFT_CONFORMS_TO_PROTOCOL`

### 1.2 Recommended shape of the facade

```cpp
// gpusolver_bridge/include/GpusolverBridge/bridge.hpp: only <std> headers; pimpl; every function noexcept.
namespace gsb {
using FloatVec = std::vector<float>;            // named specializations for Swift
using StringVec = std::vector<std::string>;
enum class ErrorCode : int32_t { ok, invalidArgument, outOfMemory, cancelled, internal };
struct Status { ErrorCode code = ErrorCode::ok; std::string message; bool ok() const { return code == ErrorCode::ok; } };
struct SpotSpec { /* board text, range texts, pot, stack, size strings, thresholds, backend, threads, qos */ };
struct TreeEstimate { /* nodes per street/kind, bytes fp32/fp16, Status */ };
struct Progress { uint32_t iteration; double exploitability_pct; double elapsed_s; double iters_per_s; uint64_t memory_bytes; int32_t state; };
struct NodeView { /* actor, pot, stacks, action tokens + labels, strategy (A x H), ev/equity/reach x2, 169-class aggregates, Status */ };
class Session;           // SWIFT_SHARED_REFERENCE(gsb_session_retain, gsb_session_release)
}
void gsb_session_retain(gsb::Session*);
void gsb_session_release(gsb::Session*);
```

Rules that came out of the prototype:

- **Everything `noexcept`.** Each entry point wraps its body in `try { … } catch (const RangeParseError&) …
  catch (const std::bad_alloc&) … catch (...)` and returns `Status`, or a struct that carries one.
  - In Swift, `SolverKit` turns a `Status` into a typed error: `throws(SolverError)` (verified).
  - Engine headers that throw (`Range::parse`, `TreeConfig::validate`, the `HybridSolver` constructor
    when the arena exceeds `maxBufferLength`) must never be reachable from Swift directly.
- **One reference type, many value types.**
  - `Session` is the only reference type. Commands are methods on it. Results are plain value structs,
    which import as Swift structs and copy cheaply at UI sizes.
  - Keep `gs::Solver` behind the pimpl. It is polymorphic and non-copyable; importing it would need
    `SWIFT_SHARED_REFERENCE` on an engine class and would couple Swift to engine internals.
- **Header hygiene.**
  - The facade header must not include Eigen, OMPEval, Metal or `gpusolver/*` headers.
  - This keeps the Swift Clang importer fast (it parses the header on every Swift module build). It also
    keeps the importer independent of `-mcpu=native`, `GPUSOLVER_HAS_*` defines and ObjC++.
  - (The engine's own public headers are already std-only: checked, no Eigen/OMP includes.)
- **Lifetime of the session vs. its worker thread.**
  - Swift may drop the last reference on any thread.
  - Put the worker and the solver inside a `std::shared_ptr<Impl>` that the worker co-owns. The facade's
    destructor then only signals stop; it never joins a thread from that thread.
  - (The prototype retained the session in the worker and detached, which is enough for a prototype.)
- **Thread-safety annotation.** If the facade is internally synchronized (all calls enqueue to the worker or
  read atomics), mark it `SWIFT_UNCHECKED_SENDABLE`. It can then be passed between actors under Swift 6
  strict concurrency.
- **Engine-neutral naming for the suite (PLAN §10).**
  - Name the facade around *jobs and queries*, not HU specifics: `Session::estimate/build/start/pause/stop`,
    `progress()`, `query_node(path, cards)`, `query_chance(path)`, `export_*`.
  - A future MCCFR engine can implement the same facade.
  - In Swift, define `protocol SolverEngine` with an `EngineCapabilities` struct (players, streets, node
    locking, exact or sampled). `SolverKit.HUPostflopEngine` is its first conformer, and a `MockEngine`
    serves previews and UI work package B (gui_scope §5).

### 1.3 Callbacks from C++ worker threads

All three styles were verified:

| Style | How | Pros / cons |
|---|---|---|
| **Polling** | `Progress progress() const noexcept` reads an atomically published snapshot (gui_scope §4). Swift polls it from a `TimelineView` or a `Task` loop at 5–10 Hz | simplest; no cross-thread closures; coalescing is natural. **Default for progress.** |
| **`std::function` ← Swift closure** | `session.set_progress_function(.init({ p in cont.yield(Snapshot(p)) }))`, with `AsyncStream.makeStream(bufferingPolicy: .bufferingNewest(1))` | push-based; integrates with `for await`. It compiled cleanly in the **Swift 6 language mode** (verified), but **the compiler cannot check that the closure is safe to call from a foreign thread**: capture only Sendable things (a `Continuation` is Sendable) |
| **C function pointer + `void* ctx`** | `@convention(c)` literal; `Unmanaged.passRetained(box).toOpaque()` as ctx; release it after unregistering | most explicit; also works from plain C; more boilerplate |

For **queries while solving** (served between batches, gui_scope §4), expose either:
- an asynchronous `submit_query(path, completion)`, which Swift wraps with `withCheckedContinuation`; or
- a synchronous `query()` that may block for up to one batch (100–200 ms). Call it only from a Swift actor
  that is **not** on the cooperative pool (see §3.2), never from the main actor.

When the solver is paused or finished, queries return in well under a millisecond and can be called directly.

### 1.4 Large float arrays

Measured (`proto/copybench`, release build, M4 Pro):

| Operation | 10,608 floats (one node: 8 actions × 1,326) | 16M floats (64 MB) |
|---|---|---|
| C++ returns `std::vector<float>` by value | 0.018 ms | 13 ms (allocation + fill) |
| `Array(cxxVector)`: generic Collection copy | (first call 1.9 ms, includes one-time conformance lookup) | **68.5 ms** |
| `Array(UnsafeBufferPointer(start: v.__dataUnsafe(), count: v.size()))` (memcpy) | 0.007 ms | 1.2 ms |
| `for x in cxxVector` | 0.025 ms | 10.4 ms |
| `for x in bufferPointer` | 0.015 ms | 8.0 ms |
| `-Onone`: `Array(cxxVector)` / `for x in cxxVector` (16M) | | 499 ms / 455 ms |

**Conclusions:**
- **Never convert a big `std.vector` with `Array(v)`; go through the data pointer.**
- Better: let C++ fill Swift-owned storage. With `Array(unsafeUninitializedCapacity:)` plus
  `copy_strategy(float* out, size_t cap)` (verified in `SolverKit`), there is one copy with no
  intermediate `std::vector`.
- Debug builds of Swift iterate C++ containers slowly. Do per-element work on buffer pointers or
  `Span`, or in C++ (for example, the 169-class aggregation belongs in C++).
- **At UI sizes, zero-copy is unnecessary.** A node view is about 10–50 KB and copies in microseconds.
  - Copying also gives consistency: the snapshot is taken between batches, so the UI never reads an arena
    that is being written.
  - Zero-copy views are for bulk paths only: export, aggregate reports, and whole-tree reads after the
    solve finishes.
- **Safe zero-copy (verified):**
  - with `-enable-experimental-feature SafeInteropWrappers` (still experimental in Swift 6.4), a member
    `std::span<const float> view() const __lifetimebound` (via `<lifetimebound.h>`) is imported as
    `Span<Float>` with `@lifetime(self)`;
  - a parameter `std::span<const float> s __noescape` accepts `swiftArray.span`;
  - the compiler rejects an escaping use ("lifetime-dependent value escapes its scope"), so use it inside
    functions, not at top level;
  - `std.vector` also exposes `.span` (verified).
  - Without the flag, `SWIFT_RETURNS_INDEPENDENT_VALUE` on a `std::span` / pointer return gives an
    unsafe, unchecked view. This is acceptable inside `SolverKit` only.
  - ([safe interop docs][s-safe], [WWDC25 "Safely mix C, C++, and Swift"][wwdc25-311])
- Swift `[Float]` → C++: `xs.withUnsafeBufferPointer { s.sum($0.baseAddress, $0.count) }` (no copy,
  verified). With safe interop, `std::span __noescape` parameters take a `Span` directly.
- Unified memory: if a Metal-drawn visualization ever needs engine data, wrap engine-owned memory with
  `newBufferWithBytesNoCopy` (page-aligned), as M6 does for the arena (m6.md). It is not needed for the
  planned views.

### 1.5 Alternatives considered

- **Objective-C++ wrapper (`@interface GSSession : NSObject`):**
  - the pre-2023 standard, still the most robust: exceptions become `NSError`, and the ObjC runtime handles
    threading and ARC;
  - about twice the boilerplate: every struct needs an ObjC class or C struct twin;
  - keep it as the fallback if a direct-interop bug blocks us. A swap would stay inside `SolverKit`.
- **Plain C API (`extern "C"`, opaque handles):**
  - maximally stable ABI and usable from any language (a future UPI-style command server, Python);
  - more marshalling code;
  - Swift 6.3's new `@c` attribute goes the other way (Swift exposed to C) ([Swift 6.3 release][swift63]),
    which is not what we need.
- **Recommendation:** direct C++ interop over a small noexcept facade. Everything verified above works
  today, and the facade is the natural seam for a later C API if the UPI/CLI wants one.

---

## 2. Build integration

### 2.1 What was verified

| Route | Result |
|---|---|
| `swiftc … -cxx-interoperability-mode=default -Xcc -std=c++20 -I <modulemap dir> -L … -lengine` | works (CLI) |
| **Module map `link "engine"` / `link framework "…"`** declarations | autolinking works: the CLI linked without `-lengine` (verified) |
| CMake static lib → `xcodebuild -create-xcframework -library libengine.a -headers <hdr+modulemap>` → SwiftPM `.binaryTarget` → library target with `.interoperabilityMode(.Cxx)` → executable | works with `swift build -c release` **and** with `xcodebuild -scheme GUIApp` (verified; `proto/spm/Package.swift`) |
| CMake `project(… LANGUAGES CXX Swift)` + `add_executable(SolverApp MACOSX_BUNDLE App.swift)` + `-cxx-interoperability-mode=default;-Xcc;-std=c++20;-parse-as-library` (Ninja) | works: a real SwiftUI `.app`, linker-signed ad-hoc, Info.plist generated (`proto/cmake_app/CMakeLists.txt`) |
| Same CMake project with `-G Xcode` | works for this simple case (an Info.plist bundle-id warning). Forum reports say the Xcode generator's Swift support lags Ninja's ([CMake discourse][cmake-disc], [Swift forums][swift-cmake-forum]) |

Gotchas hit:
- `@main` in a CMake-built Swift executable needs `-parse-as-library`. Without it: "'main' attribute cannot
  be used in a module that contains top-level code" (verified; also in [Swift forums][swift-cmake-forum]).
- In SwiftPM, every target that imports a C++-interop target must enable interop too ([build setup][s-build]).
  So isolate C++ in `SolverKit`, and make `SolverKit`'s public API pure Swift types, so feature modules do
  not need the flag. Note: if `SolverKit`'s public signatures mention C++ types, dependents must enable
  interop. Wrap them.
- A Swift closure wrapped in `std::function` and called on a C++ thread is unchecked by Swift 6 strict
  concurrency (see §1.3).
- Default-MainActor isolation (SE-0466; SwiftPM `.defaultIsolation(MainActor.self)`, verified it builds)
  silently makes helper classes MainActor-isolated. A worker-side class then warns "main actor-isolated
  property … can not be referenced from a Sendable closure" (verified). Mark such types `nonisolated`.

### 2.2 Recommended layout and flow (CMake stays primary)

```
CMakeLists.txt                     engine (unchanged) + option GPUSOLVER_BUILD_BRIDGE (default ON on macOS)
bridge/                            gpusolver_bridge: facade (noexcept, pimpl) over gpusolver_core/metal
  include/GpusolverBridge/bridge.hpp, module.modulemap
cmake/GpusolverXCFramework.cmake   custom target: libtool -static (bridge+core+metal+metallib+ompeval)
                                   -> libGpusolverBridge.a; xcodebuild -create-xcframework -> build/GpusolverBridge.xcframework
apps/mac/
  Packages/SuiteKit/Package.swift  local Swift package (Swift 6 mode, macOS 26):
    SolverKit       (only module with C++ interop; binaryTarget GpusolverBridge)
    PokerUI         (Canvas grid, card picker, colours/legend, range text field) - pure Swift
    SpotSetup, SolveMonitor, ResultsBrowser  (feature modules, pure Swift, depend on a SolverEngine protocol)
    SolutionStore   (later: suite database access; SQLite)
    StudyBrowser    (later: GTO-Wizard-style browser over SolutionStore)
  GpuSolver.xcodeproj              thin app target: @main App, scenes, Info.plist (UTTypes), entitlements, assets
  scripts/build-engine.sh          cmake --build build --target gpusolver_xcframework (Release, always)
```

Notes:
- **Build flow:**
  - Developers run the engine build (or an Xcode "Run Script" pre-build phase that calls the script, with
    the xcframework as its output file so Xcode skips it when up to date).
  - Xcode/SwiftPM then builds Swift only.
  - The engine is always built in **Release** (solver speed), even for Debug app builds. libc++ ABI is the
    same; only hardening defines may differ, and they do not change the ABI.
- **Why an xcframework over `-L`/`unsafeFlags`:**
  - it carries headers + module map + library as one unit;
  - SwiftPM supports it natively;
  - Xcode tracks it;
  - it keeps absolute build paths out of `Package.swift`.
- **One merged archive:** link order and framework autolinking (`link framework "Metal"`, `"Accelerate"`,
  `"MetalPerformanceShaders"`, `"Foundation"` in the module map) then happen in one place.
- **Embedded metallib:** the `.incbin` metallib in `gpusolver_metallib` is ordinary data in a static
  library. Include it in the merged archive; nothing changes at runtime. The app needs no bundle resources
  for shaders.
- **Why not CMake-only for the app:**
  - CMake's Swift support works (verified), so it stays as the CI / no-Xcode fallback target
    (`GPUSOLVER_BUILD_MAC_APP`);
  - but Xcode is where SwiftUI previews, the Info.plist and document-type editors, asset catalogs,
    entitlements, signing and Instruments templates live.
- **Previews:** keep `PokerUI` and the feature modules independent of `SolverKit` (they depend on the
  `SolverEngine` protocol + `MockEngine`). SwiftUI previews then never build the C++ importer path.

---

## 3. SwiftUI app architecture (macOS 26 deployment target)

### 3.1 State: Observation

- **`@Observable` models, isolated to `@MainActor`:**
  - `SpotModel` (setup, undoable);
  - `SolveModel` (state machine idle → estimating → building → solving → paused → done, plus progress);
  - `BrowserModel` (current path, selected cards, current `NodeView`, selected cell/combo, view mode).
- Views read only what they display. Observation tracks per-property access, so a progress tick does not
  re-render the strategy grid. Make progress its own small observable object or property.
- **`Observations { model.x }`** (SE-0475, `@available(anyAppleOS 26.0)` in this SDK, verified) gives an
  `AsyncSequence` over observable changes. Example: re-query the engine when `BrowserModel.path` changes,
  with debounce and cancellation of the previous query
  ([SE-0475 acceptance][se0475], [Observations docs][observations]).
- Progress delivery: engine → `AsyncStream(bufferingPolicy: .bufferingNewest(1))` → a `Task` on the
  MainActor assigns `model.progress`. Throttle to ≤ 10 Hz in C++ (or poll at 10 Hz). The sparkline stores
  every exploitability check.
- **Swift 6.2+ "approachable concurrency":**
  - app/UI targets use default MainActor isolation ([SE-0466][se0466]);
  - nonisolated async functions run on the caller's actor (`nonisolated(nonsending)`, [SE-0461][se0461]);
  - use `@concurrent` to move CPU work, such as range parsing of large texts, off the main actor;
  - mark worker-side helper classes `nonisolated` (§2.1).

### 3.2 Long-running solver and concurrency

- **Do not run `iterate()` on Swift's cooperative pool:**
  - not inside an `actor`, and not in `Task.detached` either;
  - the pool has one thread per core and expects non-blocking work. Blocking it for seconds starves every
    other async task ([WWDC21 "Swift concurrency: Behind the scenes"][wwdc21-10254]);
  - the engine already owns threads: the session worker plus the `gs::ThreadPool`.
- **Swift side:**
  - a `SolverService` actor that only issues non-blocking facade calls (enqueue a command, read the
    snapshot, submit a query);
  - or, if a call can block (a synchronous query during a solve), run it on a dedicated serial
    `DispatchQueue` at `.userInitiated` behind `withCheckedContinuation`.
- **Cancellation:**
  - `Task` cancellation in `SolveModel` maps to `session.stop()`;
  - the worker checks a stop flag between batches (gui_scope §4), so stop latency is at most one batch.
- **Multiple windows:**
  - each document window has its own models;
  - an app-wide `SolverRegistry` (a MainActor singleton) enforces "one solving arena at a time" (§5.2) and
    lets the Solve menu target the key window;
  - route menu commands with `.focusedSceneValue(\.solveModel, model)` and `@FocusedValue` in `Commands`.

### 3.3 Scenes, windows, menus (PioSolver-style single main window, suite-ready)

- **`DocumentGroup(newDocument: SpotDocument())`:**
  - one window per spot, as PioSolver has one solve per window/tab;
  - macOS tabs come free (Window ▸ Merge All Windows), which approximates Pio's multi-tree workflow;
  - `ReferenceFileDocument` (class; `snapshot` + `fileWrapper`) supports undo for setup and range edits.
  - The document holds the `SpotSpec` (engine-neutral JSON: positions, stacks, pot, board, ranges, bet
    tree / rule layer, engine options) plus a solution reference (spot hash + engine version). It never
    holds the multi-GB arena.
  - `FileDocument` / `ReferenceFileDocument` produce the entire file content on every save, so a large
    solution must not live inside the document.
  - The WWDC26 `ReadableDocument` / `WritableDocument` / `Document` protocols add asynchronous, incremental
    disk I/O with `Subprogress` reporting ([WWDC26 SwiftUI guide][wwdc26-swiftui]). They are
    **macOS 27-only** (verified); revisit when the minimum OS moves to 27.
- **`Window("Solver Queue", id: "queue")`:** a single-instance window for batch jobs, later the suite's job
  runner. **`UtilityWindow`** (macOS-only, in the SDK) suits floating palettes, for example a range-editor
  palette or the card picker.
- **`Settings { … }`:** solver defaults (backend, threads, QoS "max performance" toggle, memory cap),
  colours (the action palette), and file locations (solution store).
- **Commands:**
  - `CommandMenu("Solve")`: Build Tree ⌘B, Run ⌘R, Pause ⌥⌘P, Stop ⌘., Show Memory Estimate;
  - `CommandMenu("Navigate")`: Back ⌘[, Root ⌘↑, next/previous action, deal card;
  - `CommandGroup(replacing: .pasteboard)` for range copy/paste in Pio text format;
  - inside the grid, `.onKeyPress` handles arrow-key cell navigation.
- **Layout:**
  - `NavigationSplitView` (sidebar: spot setup / tree lines; detail: browser) **plus `.inspector`** for
    combo detail / node values (macOS 14+, verified present);
  - or `HSplitView` / `VSplitView` (macOS-only) when Pio-like fixed panes are wanted without sidebar
    semantics;
  - toolbar: tree-line breadcrumb + view-mode picker (Strategy / EV / Equity / EQR) + player toggle.
- **`Table`** (macOS 12+): the combo list (up to 1,326 rows) with sortable columns: combo, weight,
  per-action frequency, EV, equity. It is backed by a value array built from `NodeView`. Multi-selection
  is synchronized with the grid selection.
- **Suite expansion:** add scenes for the study browser (`WindowGroup(id: "study")`) and the database
  manager without touching the HU solve window. Feature modules depend on the `SolverEngine` /
  `SolutionStore` protocols, not on `SolverKit` directly.

---

## 4. High-density custom visuals

### 4.1 Measurements (`proto/spm/Sources/GridBench`, `…/FrameBench`)

The test grid: 13×13 cells, 6 action segments each (a stacked horizontal bar), per-cell opacity = reach,
a hand label and a border. Offscreen rendering, release build, `ImageRenderer` at scale 2 (1690×1690 px),
full rebuild of the view each frame:

| Variant | ms / frame |
|---|---|
| `Canvas`, `context.draw(Text)` per cell | **3.1** |
| `Canvas` with pre-resolved `symbols:` (169 Text symbols) | 7.8 (slower: the symbols are resolved on every render) |
| Views: `Grid` → `GeometryReader` → `HStack` of `Rectangle`s + `Text` (about 1.5k views) | **29.6** |

On screen: a 650×650 pt window with new data every frame via `TimelineView(.animation)`. The display reports
100 Hz max; the timeline ticked at 60 Hz. Each case ran 3 s. The load was 12 busy threads streaming over 4 MB
each:

| Variant | Load | fps | Frame interval p50 / p95 / p99 / max (ms) |
|---|---|---|---|
| Canvas | none | 60.0 | 16.66 / 16.71 / 16.76 / 16.83 |
| Canvas | 12 threads, **user-interactive** | 59.9 | 16.67 / 20.03 / 21.11 / 21.38 |
| Canvas | 12 threads, **utility** | 60.0 | 16.67 / 16.70 / 16.75 / 16.78 |
| Views | none | 60.0 | 16.67 / 16.75 / 16.80 / 16.84 |
| Views | 12 threads, **user-interactive** | **46.9** | 21.08 / 31.13 / 36.23 / 38.36 |
| Views | 12 threads, **utility** | 60.0 | 16.66 / 16.74 / 16.79 / 16.82 |

**Conclusions:**
1. Use `Canvas` for the strategy grid, EV/equity heat maps, range previews and the 52-card picker.
   - It is about 10× cheaper per full update, and robust under load.
   - This matches Apple's guidance: Canvas suits dynamic, data-driven drawing that is not mainly text or
     interactive controls ([Canvas docs][canvas]). Developer reports agree that large SwiftUI view grids
     get CPU-bound ([forum 746375][forum-grid]).
2. `drawingGroup()` is not needed. Reports of it causing frame drops on macOS 14 ([forum 738668][forum-dg])
   are a reason not to add it by default.
3. A Metal `MTKView` (`NSViewRepresentable`) is not justified for 13×13 or 1,326-combo views. Reserve it for:
   - very large aggregate views (1,755 flops × actions in the suite's report views);
   - a zoomable tree map.
4. Text-heavy, interactive lists (the combo table, action buttons, breadcrumbs) stay as real views
   (`Table`, `Button`). They need accessibility, selection and focus.

### 4.2 Interaction on a Canvas

- **Hit testing:** a single `onContinuousHover(coordinateSpace: .local)` (macOS 13+, verified present) maps
  the point to `(row, col) = (Int(y / cellH), Int(x / cellW))`. Store `hoveredCell` in view state. Only the
  highlight overlay and the inspector depend on it, so hovering does not rebuild the grid data.
- **Click, drag and paint** (range editor, v0.2): a `DragGesture(minimumDistance: 0)` with the same mapping.
  Paint every cell crossed between successive locations, with weight from a slider or modifier keys:
  ⌥ = erase, ⇧ = add.
- **Tooltips:**
  - `.help()` is per-view and static, so it is useless inside a Canvas;
  - draw a custom tooltip overlay (a small `RoundedRectangle` + text positioned by the hover point), or
    show details in the inspector, which is Pio's habit: details in a side panel, not in tooltips;
  - use `.popover` anchored to a computed rect for click-to-pin details.
- **Accessibility:** a Canvas has no per-element accessibility ([Canvas docs][canvas]). Add
  `.accessibilityChildren { ForEach(cells) { Rectangle().accessibilityLabel("AKs: bet 62%, check 38%") } }`
  or one summary label.
- **Card picker:** a 4×13 Canvas (suits as rows). Dead and isomorphic cards are drawn dimmed, with hit
  testing as above. Keyboard entry ("Ah7c2d") goes into a text field next to it, as Pio offers both.

---

## 5. Pitfalls

### 5.1 UI responsiveness while the CPU pool and GPU are saturated

- **QoS is decisive** (measured, §4.1 table). This agrees with threading.md §3.6: 12 user-interactive
  workers starve other user-interactive threads, including the main thread, the render server path and
  Metal's completion threads.
- **GUI rule:**
  - pool workers and the session master run at **utility**;
  - the M6 GPU feeder keeps its time-constraint policy;
  - the main thread stays user-interactive.
  - Optionally expose "Max performance (may stutter UI)", which switches to user-interactive.
- Higher-QoS work is preferentially placed on P-cores; utility can still use P-cores when they are free
  ([Apple: Tuning your code's performance for Apple silicon][apple-tuning],
  [Apple news: P/E cores][apple-pe], [Eclectic Light on QoS][eclectic-qos]). threading.md §3.6 measured no
  throughput loss at utility.
- Thread count: keep 12 by default. If frame times still suffer during GPU-heavy phases, try cores − 1.
  Measure with the gui_scope §4 item-5 experiment: frame times while solving S4 on `hybrid`.
- **GPU:**
  - long compute command buffers can delay WindowServer composition, because the GPU is shared;
  - keep individual kernels and command buffers short (milliseconds, not seconds);
  - re-measure UI frame times during the M6 river batches; Instruments' "Metal System Trace" shows
    contention.
- **Main thread hygiene:**
  - no synchronous engine calls from the main actor except trivially cheap ones (snapshot reads);
  - range parsing and tree estimation can take tens of milliseconds on large inputs, so run them
    `@concurrent` / off the main actor.

### 5.2 Memory with 10–20 GiB arenas (48 GiB machine)

- **Before allocating:**
  - show `estimate_memory()` (fp32 and fp16) next to "available";
  - compute "available" with `host_statistics64(HOST_VM_INFO64)` as free + inactive + purgeable +
    speculative pages, × page size;
  - `os_proc_available_memory()` is **unavailable on macOS** (verified: `API_UNAVAILABLE(macos)` in
    `<os/proc.h>`);
  - warn above about 70% of available, and refuse above `MTLDevice.maxBufferLength` for `hybrid` (28.08 GiB
    here; m6.md).
- **While running:**
  - `DispatchSource.makeMemoryPressureSource(eventMask: [.warning, .critical])`: on `.critical`, pause the
    solve and tell the user ([docs][mem-pressure]);
  - test with `sudo memory_pressure -l warn` / `-l critical`.
  - macOS has no jetsam for normal apps: it compresses and swaps. A swapping solve slows by orders of
    magnitude, so pausing is better than thrashing.
- **One arena per process:**
  - two document windows must not both hold 15 GiB;
  - the `SolverRegistry` enforces one *solving* session;
  - finished solutions are compressed into a 16-bit or 8-bit snapshot (PLAN §10) for browsing, then the
    arena is freed;
  - closing a window must free the arena immediately: break retain cycles between `SolveModel` and
    closures that capture it.
- **First touch / mapping:**
  - M6 measured 1.65 s for Metal to map an 11.7 GiB no-copy arena on first submission;
  - show "Allocating…" as a distinct state in the progress UI;
  - pre-map during build if the engine adds it (m6.md).
- **Debug sessions:** Xcode's memory graph and Malloc Stack Logging add large overheads on 10+ GiB
  processes. Disable them in the GUI scheme, and profile memory with the Release scheme in Instruments.

### 5.3 App Sandbox, entitlements and signing (personal app)

- **App Sandbox: off.**
  - It is required only for the Mac App Store; direct and personal distribution does not need it
    ([Apple DTS answers][dts-signing]).
  - With it off, the app can read and write the solution store anywhere and use the GPU without
    entitlements, and it avoids sandbox-only failures (for example, a reported Mach-port denial under
    Developer ID [forum 808940][forum-sandbox]).
  - If ever enabled: `com.apple.security.files.user-selected.read-write` + security-scoped bookmarks for
    the solution store. Metal and large memory need no entitlement.
- **Hardened runtime:** off, since it is only needed for notarization / Developer ID. If enabled with
  ad-hoc signing, library validation blocks non-platform libraries ([dts-adhoc][dts-adhoc]). Our libraries
  are static, so it would still work.
- **Signing:**
  - The Apple Silicon linker ad-hoc signs every binary (verified: `flags=0x20002(adhoc,linker-signed)` on
    the CMake-built app).
  - Xcode's "Sign to Run Locally" is enough to run it.
  - **But** an ad-hoc signature changes every build, so TCC privacy grants (Documents / Desktop /
    Downloads folder access for a non-sandboxed app) can be re-prompted after rebuilds.
  - Use the free personal team's **Apple Development** certificate for a stable designated requirement.
  - Only Developer ID + notarization is needed to share it with others
    ([Apple Developer ID][devid], [Mozilla's notes on local macOS signing][moz-sign]).
- For the CMake-built app: `codesign --force --sign - SolverApp.app` (or `--sign "Apple Development: …"`)
  after bundling. Set `MACOSX_BUNDLE_GUI_IDENTIFIER` (and `XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER` for
  `-G Xcode`, to silence the mismatch warning seen in the prototype).

### 5.4 Smaller gotchas collected

- `std.vector<Float>` cannot be named in Swift; add `using` aliases in the facade.
- Retain/release functions for `SWIFT_SHARED_REFERENCE` must be visible at global scope (verified).
- Top-level `Span` use in `main.swift` fails the lifetime check; use spans inside functions.
- `Array(cxxContainer)` is 50–60× slower than a memcpy at 64 MB (verified, §1.4).
- Typed throws do not propagate through untyped `catch` inside a `Task { }`: the caught `error` is
  `any Error` (verified). Catch with `catch let e as SolverError` or format with `String(describing:)`.
- Enabling C++ interop on a Swift target is viral for dependents ([build setup][s-build]). Keep it to
  `SolverKit`.
- Swift 6.4 is newer than some swift.org pages (rvalue references now import). Verify against the local
  compiler before designing around a documented limitation.
- Xcode 27 on macOS 26: build and run macOS targets fine; ignore the CoreDevice / CoreSimulator plug-in
  errors from xcodebuild.

---

## 6. Prototype index (throwaway, scratchpad only)

The prototypes were built in a scratch folder and are not kept; paths below are relative to it:

- `interop/engine/`: the C++ facade prototype (CMake/Ninja static library). It has a
  `SWIFT_SHARED_REFERENCE` session, `Status` errors, `std::optional<NodeView>`, span/pointer views, a
  `std::function` callback, a C-pointer callback, a throwing call, a template and an rvalue-reference method.
- `interop/cli/main.swift`, `probe.swift`: Swift exercising each construct (results in §1.1).
- `safe/`: `std::span` ↔ Swift `Span` with `SafeInteropWrappers`, `__lifetimebound` and `__noescape`.
- `realhdr/`: importing the real `gpusolver` headers. `TreeConfig`, `NodeRef`, `Range` and
  `parse_bet_sizes` import; `Solver` and `CpuSolver` do not.
- `copybench/`: `std::vector` → Swift copy costs (§1.4).
- `autolink/`: module-map `link` declarations.
- `xcf/`, `spm/`:
  - an XCFramework from the CMake library;
  - a SwiftPM package with `SolverKit` (`SolveService` actor + `@MainActor @Observable SolveModel` +
    `AsyncStream` progress + typed errors), `GUIApp`, `GridBench` and `FrameBench`;
  - builds with `swift build` and `xcodebuild`.
- `cmake_app/`: a SwiftUI `.app` built by CMake (Ninja and Xcode generators), linking the CMake engine library.

---

## Sources

[s-interop]: https://www.swift.org/documentation/cxx-interop/
[s-status]: https://www.swift.org/documentation/cxx-interop/status
[s-build]: https://www.swift.org/documentation/cxx-interop/project-build-setup/
[s-safe]: https://www.swift.org/documentation/cxx-interop/safe-interop/
[wwdc25-311]: https://developer.apple.com/videos/play/wwdc2025/311/
[swift63]: https://swift.org/blog/swift-6.3-released/
[cmake-examples]: https://github.com/apple/swift-cmake-examples
[cmake-disc]: https://discourse.cmake.org/t/swift-c-interop/13296
[swift-cmake-forum]: https://forums.swift.org/t/how-to-create-a-c-swift-executable-with-cmake/75310
[se0475]: https://forums.swift.org/t/accepted-se-0475-transactional-observation-of-values/80389
[observations]: https://developer.apple.com/documentation/observation/observations
[se0466]: https://forums.swift.org/t/se-0466-control-default-actor-isolation-inference/78321
[se0461]: https://forums.swift.org/t/accepted-with-modifications-se-0461-run-nonisolated-async-functions-on-the-caller-s-actor-by-default/79117
[wwdc21-10254]: https://developer.apple.com/videos/play/wwdc2021/10254/
[wwdc26-swiftui]: https://developer.apple.com/wwdc26/guides/swiftui/
[canvas]: https://developer.apple.com/documentation/swiftui/canvas
[forum-grid]: https://developer.apple.com/forums/thread/746375
[forum-dg]: https://developer.apple.com/forums/thread/738668
[apple-tuning]: https://developer.apple.com/documentation/apple-silicon/tuning-your-code-s-performance-for-apple-silicon
[apple-pe]: https://developer.apple.com/news/?id=vk3m204o
[eclectic-qos]: https://eclecticlight.co/2025/05/09/what-is-quality-of-service-and-how-does-it-matter/
[mem-pressure]: https://developer.apple.com/documentation/dispatch/dispatchsource/makememorypressuresource(eventmask:queue:)
[dts-signing]: https://developer.apple.com/forums/thread/727581?page=2
[dts-adhoc]: https://developer.apple.com/forums/thread/782645
[forum-sandbox]: https://developer.apple.com/forums/thread/808940
[devid]: https://developer.apple.com/developer-id
[moz-sign]: https://firefox-source-docs.mozilla.org/contributing/signing/signing_macos_build.html

- Swift.org, Mixing Swift and C++: https://www.swift.org/documentation/cxx-interop/
- Swift.org, C++ interop status: https://www.swift.org/documentation/cxx-interop/status
- Swift.org, project build setup: https://www.swift.org/documentation/cxx-interop/project-build-setup/
- Swift.org, safe interop: https://www.swift.org/documentation/cxx-interop/safe-interop/
- WWDC25 session 311, "Safely mix C, C++, and Swift": https://developer.apple.com/videos/play/wwdc2025/311/
- Swift 6.3 release: https://swift.org/blog/swift-6.3-released/
- apple/swift-cmake-examples: https://github.com/apple/swift-cmake-examples
- CMake Discourse, Swift/C++ interop: https://discourse.cmake.org/t/swift-c-interop/13296
- Swift Forums, C++/Swift executable with CMake: https://forums.swift.org/t/how-to-create-a-c-swift-executable-with-cmake/75310
- SE-0475 acceptance: https://forums.swift.org/t/accepted-se-0475-transactional-observation-of-values/80389
- Apple, Observations: https://developer.apple.com/documentation/observation/observations
- SE-0466 review: https://forums.swift.org/t/se-0466-control-default-actor-isolation-inference/78321
- SE-0461 acceptance: https://forums.swift.org/t/accepted-with-modifications-se-0461-run-nonisolated-async-functions-on-the-caller-s-actor-by-default/79117
- WWDC21 session 10254, "Swift concurrency: Behind the scenes": https://developer.apple.com/videos/play/wwdc2021/10254/
- WWDC26, What's new in SwiftUI guide: https://developer.apple.com/wwdc26/guides/swiftui/
- Apple, Canvas: https://developer.apple.com/documentation/swiftui/canvas
- Apple Developer Forums 746375 (grid performance): https://developer.apple.com/forums/thread/746375
- Apple Developer Forums 738668 (drawingGroup on macOS 14): https://developer.apple.com/forums/thread/738668
- Apple, Tuning your code's performance for Apple silicon: https://developer.apple.com/documentation/apple-silicon/tuning-your-code-s-performance-for-apple-silicon
- Apple news, P and E cores: https://developer.apple.com/news/?id=vk3m204o
- Eclectic Light, QoS: https://eclecticlight.co/2025/05/09/what-is-quality-of-service-and-how-does-it-matter/
- Apple, makeMemoryPressureSource: https://developer.apple.com/documentation/dispatch/dispatchsource/makememorypressuresource(eventmask:queue:)
- Apple Developer Forums 727581 (hardened runtime / signing types): https://developer.apple.com/forums/thread/727581?page=2
- Apple Developer Forums 782645 (ad-hoc + hardened runtime): https://developer.apple.com/forums/thread/782645
- Apple Developer Forums 808940 (sandbox + Developer ID): https://developer.apple.com/forums/thread/808940
- Apple, Developer ID: https://developer.apple.com/developer-id
- Mozilla, Signing local macOS builds: https://firefox-source-docs.mozilla.org/contributing/signing/signing_macos_build.html
- Local evidence: the SwiftUI / Observation swiftinterfaces in MacOSX27.0.sdk, `<swift/bridging>`, and `<os/proc.h>`
  in Xcode 27.0. Project docs: docs/PLAN.md §0, §4.3a, §9, §10; docs/design/gui_scope.md,
  threading.md §3.6, m6.md.
