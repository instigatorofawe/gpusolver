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
