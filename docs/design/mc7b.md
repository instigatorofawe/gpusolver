# MC7b: saved preflop and blueprint solutions in the GUI

Package MC7b of the preflop roadmap (preflop_scope.md §8; scheduled by the user 2026-12-08, built 2026-12-09).
Three parts: the open bug, gate steps that reopen saved files, and a postflop option in the setup tab.

## 1. The bug: a saved preflop solution opened as a heads-up window

File ▸ Open of a preflop `.isol` showed no solution. `AppModel::open` created the window with an empty spot and
let `SolutionLoader` read the header on a helper thread; the UI fixes the window's kind (preflop or heads-up
tabs, `Workspace::preflop()`, apps/isolver/document.cpp) as soon as `open` returns, before that thread could
answer, so the window was a heads-up one with nothing to show.

Fix: `AppModel::open` reads the header first (`gs::api::probe_solution`, milliseconds: the JSON header only) and
hands it to `Workspace::open_solution(file, probe)`, which passes it to `SolutionLoader::start(file, probe)`. With
a probe given, the loader skips its probing thread: `probe()` and `spot_json()` answer at once and the open (or
the memory confirmation, or the failure) follows exactly as after a probe (`SolutionLoader::after_probe`). Other
callers (the parked-solution reload) keep the asynchronous probe.

Test: `app_model_opens_a_saved_preflop_solution` (tests/app/test_app_app_model.cpp) solves HU push/fold with the
real `pushfold_exact` engine on the test equity tables, saves it, reopens it through `AppModel::open` and checks,
before any tick, a browse window that is preflop with two seats and not probing; then the open, the root's two
seats and one step down the tree; and that a file whose header cannot be read opens on its failure panel at
once. Without the fix the test fails at the preflop check (verified).

## 2. Gate steps

`add_mc7b_steps` (apps/isolver/gate_mc7.cpp), after MC7's steps. `mc7b-make` writes two files in-process with the
real engines on a helper thread (one iteration each, the test equity tables): a 6-max preflop solution
(`schemas/examples/v2/6max_100bb.ispot`, flops paid at equity) and an MC10 heads-up blueprint
(`hu_100bb_blueprint.ispot` over synthetic 8/8/8 buckets, so no `gs.abs/1` file is needed). Each is opened through
File ▸ Open's path (`App::open_path`):

| Step | Checks |
|---|---|
| `mc7b-open-6max` | at once: the preflop setup tab, a preflop browse window, six seats |
| `mc7b-6max-root` | opened: the root, UTG to act, six seat chips, a strategy grid (screenshot) |
| `mc7b-6max-spots` | Spots ▾ lists the saved solution's spots (197) |
| `mc7b-6max-node` | R250: HJ to act |
| `mc7b-open-blueprint` | at once: a preflop window, two seats |
| `mc7b-blueprint-root` | a heads-up preflop root with a strategy |
| `mc7b-blueprint-flop` | C/X/DQsJh2h: a flop node with the blueprint's postflop strategy (screenshot) |

The box ran the whole gate under Xvfb (as CI's Linux job does): 0 failures.

## 3. "Play postflop" in the preflop setup

The setup tab's presets compiled to spots without `tree.postflop`, so flops were paid at equity and an MC10
blueprint could only be started from a hand-written `.ispot` or the CLI.

* `PreflopSetup::postflop` (tree.postflop present) and `custom_postflop_json` (a menu other than the default,
  kept verbatim). `default_postflop_json()` is the blueprint's menu (as `6max_100bb_blueprint.ispot`): heads-up
  pots of every type, flop 33 / 75 %, turn and river 50 / 100 %, raises 3x, three bets a street with the last
  all-in, all-in at 67 % of the starting stack.
* `with_blueprint_options` adds the MC9 default abstraction (`kDefaultAbstraction`, B = 1,000 a street, with its
  cache file name as `file_hint`) and the bucket counts to the engine options; off removes them.
* Presets `6max_100bb_blueprint` and `hu_100bb_blueprint` ("…, with postflop, …"; File ▸ New from Template lists
  them too); their documents stop after an hour by default (plain preflop: ten minutes).
* The setup tab: a **Play postflop (card buckets)** checkbox (probe slot 391) under Allow open limps; one undo
  step ("Play Postflop" / "Pay Flops at Equity") changes the spot and the engine options together; disabled for
  push/fold, and switching to push/fold drops the postflop. The cap line says which applies.
* Test: `app_preflop_postflop_option` (presets, read-back, a custom menu kept through a rake edit, push/fold
  dropping it, the flag with Undo, a blueprint preset over a plain document).

A blueprint needs the default abstraction file in the cache (`gsabs build --preset default`); without it the
build fails with the engine's "abstraction file not found" message. Generating it from the app, and the
missing-abstraction state while browsing, are UA1's.
