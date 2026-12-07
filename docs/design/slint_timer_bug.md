# Slint timer bug: upstream report draft (shelved)

**Status: shelved (user, 2026-12-07).** Not filed. The user may file it manually after further
investigation. Revised to Slint's bug-report template (issue #8408 guide, `.github/ISSUE_TEMPLATE/1-bug-report.yaml`);
no existing issue or PR covers it (searched 2026-12-07; related: #6187, #6505, PR #6549, PR #13508).

- Reproduction (verified on Ubuntu 24.04 x86_64, rustc 1.96.0; 10/10 runs each): `slint_timer_bug/`
  (`Cargo.toml`, `src/main.rs`, `fix.diff`). B fires on Slint 1.19.1 and master `117e5c9`; never with `fix.diff`.
  Needs rustc ≥ 1.96 (a 1.19.1 dependency, `parlance` via fontique, requires it). Not built by our CMake.
- Open points for further investigation: the `stop()` variant (B still fires when A stops it instead of
  dropping it; `fix.diff` does not cover it); whether the original crash used FemtoVG or the software
  renderer fallback; the Product Impact sentence is a placeholder.
- iSolver's workarounds (`apps/isolver/app.cpp` `App::document_closed`, `apps/isolver/document.cpp`
  `Document::~Document`) defer destruction to `slint::invoke_from_event_loop`; keep them until a fixed Slint ships.

---

**Title:** Timer dropped by an earlier timer callback in the same pass still fires (use-after-free in C++)

<!-- Paste each section below into the matching field of the "Bug Report" form. -->

### Bug Description

When several timers expire in the same `update_timers_and_animations()` pass, and the callback of an earlier one drops a later one (directly, or by dropping the component that owns it), the dropped timer's callback still runs in that pass.

**Expected:** a timer that has been dropped never fires again.
**Actual:** it fires once more, after its owner is gone. In Rust this runs a closure whose owner no longer exists. In C++ it is a use-after-free: the code generated for a `Timer` element captures the raw component pointer (`self->timer.start(..., [self] { ... })` in `update_timers`), so the callback runs on a freed component.

**Steps to reproduce:** run the program below. Timer A (single-shot) drops the owner of timer B. Timer B has the same interval and is started just after A. After both deadlines pass, a single `update_timers_and_animations()` call runs A, then B. The result is deterministic.

**How we hit it (C++):** a window was destroyed from a `slint::Timer::single_shot(0ms, ...)` callback. In the same pass, a `Timer { interval: 30ms; ... }` inside that window had also expired. The result was an intermittent SIGSEGV on window close. Under gdb:

```
SIGSEGV in slint_callback_call   (target address already freed)
  <- timer lambda generated in LogPane_root_1::update_timers
  <- i_slint_core::timers::TimerList::activate_expired
```

**Root cause** (`internal/core/timers.rs`; the file is identical in v1.19.1 and master 117e5c9, so the line numbers apply to both):

- L390–393: `activate_expired` sets `being_activated = true` on every expired timer of the pass before it runs any callback.
- L512–520: `remove_timer` (called from `Timer::drop`) sees `being_activated` and only sets `removed = true`. It leaves the callback in place.
- L413–423 take the callback out and L425–433 invoke it. `removed` is only checked afterwards, at L446.

**Suggested fix:** skip timers that were removed earlier in the pass. With the patch below applied to master, the repro passes. The callback is dropped after the borrow is released, because dropping it can drop other timers.

```diff
--- a/internal/core/timers.rs
+++ b/internal/core/timers.rs
@@ -416,10 +416,18 @@ pub(crate) fn activate_expired(timers: &RefCell<Self>, now: Instant) -> bool {
 
                 // have to release the borrow on `timers` before invoking the callback,
                 // so here we temporarily move the callback out of its permanent place
-                core::mem::replace(
+                let callback = core::mem::replace(
                     &mut timers.timers[active_timer.id].callback,
                     CallbackVariant::Empty,
-                )
+                );
+                // An earlier callback of this pass dropped this timer: skip it.
+                if timers.timers[active_timer.id].removed {
+                    timers.timers.remove(active_timer.id);
+                    drop(timers); // dropping the callback may drop other timers
+                    drop(callback);
+                    continue;
+                }
+                callback
             };
 
             match callback {
```

This is a remaining case of #6187 (the panic in the same situation). #6549 fixed that panic by adding the `removed` flag, but the flag is not checked before the callback runs.

A related case, not covered by this fix: if the earlier callback calls `timer_b.stop()` instead of dropping it, B also still fires in that pass. We checked this with the same program on master.

### Reproducible Code (if applicable)

<!-- Paste the code below without the surrounding fences (the field already renders it as code). -->

```rust
// Cargo.toml:
//   [dependencies]
//   slint = { version = "=1.19.1", default-features = false, features = ["std", "compat-1-2"] }
//   # master: slint = { git = "https://github.com/slint-ui/slint", default-features = false, features = ["std", "compat-1-2"] }
use slint::platform::{Platform, WindowAdapter};
use slint::{PlatformError, Timer, TimerMode};
use std::{cell::{Cell, RefCell}, rc::Rc, time::Duration};

// Headless platform: only timers are needed, no window.
struct Headless;
impl Platform for Headless {
    fn create_window_adapter(&self) -> Result<Rc<dyn WindowAdapter>, PlatformError> {
        Err(PlatformError::NoPlatform)
    }
}

// Stands in for a component that owns a Timer (like a `Timer` element in a .slint file).
struct Owner {
    timer_b: Timer,
}

fn main() {
    slint::platform::set_platform(Box::new(Headless)).unwrap();
    let interval = Duration::from_millis(10);
    let slot: Rc<RefCell<Option<Rc<Owner>>>> = Rc::new(RefCell::new(None));

    // Timer A: drops the owner of timer B, and with it timer B.
    let s = slot.clone();
    Timer::single_shot(interval, move || {
        s.borrow_mut().take();
        println!("A: dropped B's owner");
    });

    // Timer B: same interval, started just after A, so both expire in the same pass.
    let b_runs = Rc::new(Cell::new(0));
    let owner = Rc::new(Owner { timer_b: Timer::default() });
    let (runs, weak_owner) = (b_runs.clone(), Rc::downgrade(&owner));
    owner.timer_b.start(TimerMode::Repeated, interval, move || {
        runs.set(runs.get() + 1);
        println!("B: callback ran, owner alive: {}", weak_owner.upgrade().is_some());
    });
    *slot.borrow_mut() = Some(owner);

    std::thread::sleep(interval * 5); // both deadlines pass
    slint::platform::update_timers_and_animations(); // one pass: A, then B

    println!("expected: B ran 0 times; actual: B ran {} times", b_runs.get());
    std::process::exit(if b_runs.get() == 0 { 0 } else { 1 });
}

// Output with Slint 1.19.1 and with master 117e5c9905d0 (same on 10 out of 10 runs; exit code 1):
//   A: dropped B's owner
//   B: callback ran, owner alive: false
//   expected: B ran 0 times; actual: B ran 1 times
//
// Output with master + the fix above (10 out of 10 runs; exit code 0):
//   A: dropped B's owner
//   expected: B ran 0 times; actual: B ran 0 times
```

### Environment Details

- Slint Version: 1.19.1, and master at 117e5c9905d0e909f5560027a45a82e2b17baeda. As far as we know this is not a regression: the code path has been there since #6549.
- Platform/OS:
  - Crash (C++ app): Linux arm64, Ubuntu 24.04 container, X11 via Xvfb (no desktop environment).
  - Repro (Rust): Ubuntu 24.04 x86_64, rustc 1.96.0.
  - The affected code is platform-independent.
- Programming Language: C++ for the crash, Rust for the repro.
- Backend/Renderer:
  - Crash: winit backend with Slint's default renderer, FemtoVG, on Mesa's software OpenGL.
  - Repro: a custom headless `Platform` with no window and no renderer.

### Product Impact

_[Placeholder: one sentence on what we're building with Slint.]_ The bug caused an intermittent crash when a document window closed. We now work around it by deferring the destruction to `slint::invoke_from_event_loop`, so it is not a blocker for us.
