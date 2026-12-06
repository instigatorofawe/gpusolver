# Upstream bug report draft: `TimerList::activate_expired` invokes timers removed by an earlier callback in the same pass (use-after-free)

*(Draft text for filing against `slint-ui/slint`. Not filed.)*

---

## Summary

In Slint `v1.19.1`, `TimerList::activate_expired` marks every due timer in the pass with `being_activated = true` up front, then iterates through them invoking each callback without checking whether an earlier callback in the same pass called `remove_timer` (dropped a `Timer` or a component containing a `.slint` `Timer`). Because `remove_timer` sees `being_activated == true`, it only sets `t.removed = true` and leaves `t.callback` intact; the loop then invokes that callback on the already-destroyed component / C++ object, causing a use-after-free (`SIGSEGV`).

## Environment / Versions

* **Slint:** `v1.19.1` (commit `5d235f5fbf237c74d18c1c6af4dd1821fe46acd0`), C++ API (`api/cpp`, static library via Corrosion)
* **Rust:** `rustc 1.95.0` / `1.96.0`
* **Observed crash:** Linux arm64 (Ubuntu 24.04 container, Clang 18, winit + Xvfb/Mesa) — `SIGSEGV` inside `slint_callback_call` invoked from a `.slint` `Timer` lambda (`LogPane_root_1::update_timers`) after the window component owning that `LogPane` had been destroyed by a `Timer::single_shot(0ms, ...)` callback in the same `activate_expired` pass. The code path in `internal/core/timers.rs` is platform-independent (affects all platforms and both Rust and C++ APIs).

## Root Cause (`internal/core/timers.rs`)

In `internal/core/timers.rs` (Slint `v1.19.1`, `5d235f5fbf237c74d18c1c6af4dd1821fe46acd0`):

1. **Lines 390–393 (`TimerList::activate_expired`):** Every timer whose deadline `<= now` has `timer.being_activated = true` set before *any* callback in the batch runs:
   ```rust
   for expired_timer in expired_timers {
       let timer = &mut timers.timers[expired_timer.id];
       assert!(!timer.being_activated);
       timer.being_activated = true;
       ...
   }
   ```
2. **Lines 512–520 (`TimerList::remove_timer`):** When an earlier callback in the batch drops a `Timer` (or destroys a component whose generated code owns a `.slint` `Timer`), `Timer::drop` calls `remove_timer(slot)`:
   ```rust
   fn remove_timer(&mut self, id: usize) -> CallbackVariant {
       self.deactivate_timer(id);
       let t = &mut self.timers[id];
       if t.being_activated {
           t.removed = true;
           CallbackVariant::Empty
       } else {
           self.timers.remove(id).callback
       }
   }
   ```
   Because `t.being_activated` is already `true` for every timer in the batch (not only the single timer currently executing), `remove_timer` defers deletion by setting `t.removed = true` and leaves `t.callback` in place.
3. **Lines 413–451 (`TimerList::activate_expired`):** The dispatch loop moves out and invokes `timers.timers[active_timer.id].callback` **before** checking `t.removed` (which is only checked *after* the callback returns, at line 446):
   ```rust
   for active_timer in expired_timers.into_iter() {
       let mut callback = {
           let mut timers = timers.borrow_mut();
           core::mem::replace(
               &mut timers.timers[active_timer.id].callback,
               CallbackVariant::Empty,
           )
       };

       match callback {
           CallbackVariant::Empty => (),
           CallbackVariant::MultiFire(ref mut cb) => cb(),
           CallbackVariant::SingleShot(cb) => {
               cb();
               timers.borrow_mut().timers.remove(active_timer.id);
               continue;
           }
       };
       ...
       let t = &mut timers.timers[active_timer.id];
       if t.removed {
           timers.timers.remove(active_timer.id);
       } else { ... }
   }
   ```
   Consequently, if callback A destroys an object or component owning timer B while both A and B are in `expired_timers`, timer B's callback still executes after timer B's owner has been freed.

*(Related note: if callback A calls `timer_b.stop()` on a timer B that is also in `expired_timers`, `deactivate_timer` only scans `self.active_timers`, which was already drained at line 382, so a stopped timer in the same batch also still fires unless `running` / a cancelled flag is checked before invoking.)*

## Minimal Reproduction Outline

Any test (Rust unit test against `TimerList` or C++ app with two timers) that puts two expired timers in the same `activate_expired` pass where the first drops the second triggers it deterministically:

### Rust (directly against `i-slint-core`)

```rust
use std::cell::RefCell;
use std::rc::Rc;
use std::time::Duration;

// 1. Create a component or struct owning a `slint::Timer` B (e.g. a `.slint` `Timer`
//    with `interval: 10ms` whose `triggered` accesses component state, or a Rust/C++
//    `Timer` whose callback dereferences a raw pointer owned by the struct and freed on Drop).
// 2. Start timer A as `Timer::single_shot(Duration::from_millis(10), ...)` that drops
//    the owner of timer B (e.g. `owner.borrow_mut().take()`).
// 3. Start timer B with the same deadline (or advance the clock past both deadlines before
//    calling `TimerList::maybe_activate_timers(now)` so both A and B are in `expired_timers`
//    with A ordered before B).
// 4. Run one `maybe_activate_timers(now)` pass.
//
// Expected: A drops B's owner; B's callback does NOT run.
// Actual (v1.19.1): A drops B's owner (`remove_timer` sets `removed = true`), then the loop
// still invokes B's callback (with raw component pointer -> UAF / SIGSEGV under ASan or in C++).
```

### C++ (Slint `.slint` component)

1. Define a `.slint` `Window` containing a `Timer { interval: 30ms; running: root.pending; triggered => { ... } }`.
2. Trigger `pending = true` on `win` (arming the 30 ms component timer).
3. Schedule `slint::Timer::single_shot(0ms, [&] { win.reset(); })` (or destroy `win` from a timer callback) such that both the single-shot timer and the 30 ms timer are expired in the same `activate_expired` pass (e.g. after a > 30 ms stall on the UI thread, such as file I/O or a slow frame).
4. In the single-shot callback, drop the last `slint::ComponentHandle<Win>`.
5. Immediately afterwards in the same `activate_expired` loop, the destroyed window's `.slint` `Timer` fires its generated `update_timers` lambda on the freed component -> `SIGSEGV`.

## Suggested Fix

In `TimerList::activate_expired` (`internal/core/timers.rs`, before lines 414–423):

```rust
for active_timer in expired_timers.into_iter() {
    let mut callback = {
        let mut timers = timers.borrow_mut();
        let t = &mut timers.timers[active_timer.id];
        if t.removed {
            timers.timers.remove(active_timer.id);
            continue;
        }
        core::mem::replace(&mut t.callback, CallbackVariant::Empty)
    };
    ...
```

(And if `remove_timer` is called while `t.being_activated` is true for a timer that is *not* the currently executing one, or once checked as above, dropping `t.callback` when removing the slab entry avoids holding captured state past the loop.)

## Workarounds Currently in `gpusolver` (`iSolver`)

We keep two workarounds in `apps/isolver/` until an upstream fix ships:

1. **Destroy closed `Document` objects from the event loop queue, not a timer (`apps/isolver/app.cpp`, `App::document_closed`):**
   Instead of `slint::Timer::single_shot(0ms, ...)`, `App::document_closed` posts cleanup via `slint::invoke_from_event_loop(...)` so document and timer destruction never runs inside a `TimerList::activate_expired` pass.
2. **Defer releasing `DocumentWindow`'s `ComponentHandle` to the event loop queue (`apps/isolver/document.cpp`, `Document::~Document`):**
   `~Document()` unbinds all window callbacks and moves a copy of `window_` (`slint::ComponentHandle<DocumentWindow>`) into a no-op `slint::invoke_from_event_loop([w = window_] {})` closure, guaranteeing the Slint component (including `LogPane`'s 30 ms `Timer` in `apps/isolver/ui/log_pane.slint`) outlives any timer pass that might be in progress.
