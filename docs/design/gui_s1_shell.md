# GUI wave S1, package s1/shell: the application shell (2026-12-06)

S1 shell ports the Swift AppShell (b845c16 `apps/mac/Packages/SuiteKit/Sources/AppShell`: Scenes,
Documents, SpotWindow, Workspace, CommandCatalog, ISolverCommands, Settings, CheatSheet, the tab
scaffolds, WindowCloseGuard and the Feature placeholders) to Slint + C++ in `apps/isolver`. This file is
the package's design note and results. Contracts stay in [gui_contracts.md](gui_contracts.md); the S0
results are in [gui_s0.md](gui_s0.md).

> **Corrections after the S1 integration** (gui_s1_integration.md; this file describes s1/shell as merged
> first). The shell now runs on the app core's `AppModel` / `Workspace`: §1's `document.*` wraps a
> `gs::app::Workspace`, `shell_store` keeps only the template-folder lookup (`SpotDocument`, `RecentFiles`,
> `WindowStateStore` and the atomic writes are the app core's), and `core_shim.hpp` is deleted. Window state
> (§2) is AppModel's `state.json` (a frame per window kind, view and panels per document), not
> `windows.json`. Save Solution works through `JobModel::save_solution` (§9 issue 1 and §12 row 3: done).
> The catalog merge of §9 issue 2 is done (`shell_catalog_matches_core`); `isolver_shell_tests` has 7 tests
> now (catalog, cheat sheet, templates). The accepted deviations (last window quits the app, ⇧⌘S, ⌃⌘F /
> F11, no in-window drop) are recorded in gui.md R3.4.

**Status.**

* **Builds.** macOS arm64 (`build/gui`, Apple clang 21) and Linux arm64 (Docker `gpusolver-gui:24.04`,
  clang 18).
* **Gate.** 0 failures on both platforms: 40 PASS lines on macOS and 37 on Linux, plus INFO lines
  (§5). The macOS gate adds the native NSMenu audit, the app-window menu bar and the quit Apple Event;
  Linux adds the context-menu check.
* **Smoke.** `--smoke` passes on both platforms.
* **Tests.** `gpusolver_app_tests` stays green, and the new `isolver_shell_tests` passes (11 tests).
* **Review fixes.** The second round (§12) fixed seven review findings, each with a gate step or a test.
* **Not done.**
  * The keyboard was not pressed at the HID level (§6.5). The user should check the list in §7 by hand.
  * Save Solution needs `JobModel::save_solution` in the app core, which s1/core adds (§9, issue 1). On a
    merge of s1/shell and s1/core the gate's save step passes.
  * In-window file drops are not possible with Slint's winit backend (§6.3).

## 1. What was built

| Area | Files | Notes |
|---|---|---|
| Document model (R3.3) | `document.{hpp,cpp}` | One `Document` per window. It holds a spot (`.ispot` / gs.spot/1 `.json`, edit mode) or a solution (`.isol`, browse mode, D24), plus its `JobModel` and `BrowserModel`. It replaces S0's `SpotController` |
| App | `app.{hpp,cpp}` | The documents, the app windows, the recent files, the templates and the window-state store. Also the confirmation queue and Quit, which asks every document in turn |
| Main window | `ui/document_window.slint`, `ui/tree_tab.slint`, `ui/browser_tab.slint`, `ui/log_pane.slint`, `ui/sparkline.slint` | Toolbar: the two tabs, Build / Go / Stop, the readout, a mini sparkline and the performance profile. Also a stale-tree bar, both tabs, the log pane and a status bar. Replaces `ui/spot_window.slint` |
| Menu bar (§2.12) | `shell_catalog.{hpp,cpp}`, `menus.{hpp,cpp}` | The core catalog merged with the shell's items: 103 items in 10 menus plus the app menu |
| App windows | `ui/settings_window.slint`, `ui/about_window.slint`, `ui/numbers_window.slint`, `ui/shortcuts_window.slint` (Pio column added), `ui/confirm_dialog.slint`, `ui/app_menu.slint`, `ui/platform/{macos,other}/app_window_base.slint` | Settings, About (with `AboutSlint`), What the Numbers Mean, Keyboard Shortcuts, and the three-button question. All of them, and the in-app path dialog, inherit `AppWindowBase`: on macOS it carries the app windows' own menu bar (§3) |
| File dialogs | `file_dialog.{hpp,cpp}`, `file_dialog_mac.mm`, `file_dialog_linux.cpp` (Unix), `file_dialog_none.cpp` (Windows until P5), `ui/path_dialog.slint` | One asynchronous interface (§4) |
| Platform hooks | `platform.hpp`, `platform_mac.mm`, `platform_other.cpp` | The Apple Events "open documents" and "quit", the launch hand-off, Reveal in Finder / xdg-open, and the native-menu audit |
| Persistence | `shell_store.{hpp,cpp}` | `SpotDocument` (gs.spotdoc/1), templates, `RecentFiles`, `WindowStateStore`, atomic writes |
| Core adapter | `core_shim.hpp` | `start_save_solution()` / `finished_save()`: s1/core's asynchronous `JobModel::save_solution` and its `Update::saved` / `save_failed`, detected at compile time; without them kUnsupported (§9, issue 1) |
| Gate / smoke | `gate.{hpp,cpp}`, `main.cpp` | §5 |
| Tests | `apps/isolver/tests/test_shell.cpp` → `isolver_shell_tests` | Pure C++ (no Slint); covers the catalog layout, duplicate shortcuts, the text-field keys, the cheat sheet, documents, recents, window state and templates |
| Build | the isolver_gui section of `cmake/GpusolverGui.cmake` | Adds the `isolver_shell` static library, the per-platform sources (Apple, other Unix, Windows), the `@shell-platform` Slint library path (`ui/platform/macos` or `ui/platform/other`), the templates in the bundle (`Contents/Resources/Templates`) or next to `isolver-gui` (`templates/`), and `isolver_shell_tests` |
| Bundle | `apps/isolver/Info.plist.in` | `CFBundleDocumentTypes` and `UTExportedTypeDeclarations` for `.ispot` (Editor) and `.isol` (Viewer) |

**Not built: S2 content.** These stay placeholders:

* The tree tab shows a read-only summary of the spot: name, board, pot, stacks, ranges and sizes. Its
  calculation column is real: Build / Go / Stop, the stats rows and the large sparkline.
* The browser tab keeps S0's contents and adds a dock with Log, plus disabled Range Explorer and Runouts
  buttons for v0.2.

U3's editor, U4a's line view and card picker, and U4b's views replace these.

## 2. The document window

* **One window per document (R3.3).**
  * File ▸ New gives an untitled spot copied from the first template.
  * File ▸ New from Template ▸ opens a template (the submenu lists the bundled examples).
  * File ▸ Open… opens a file. A file that is already open brings its window forward.
  * Window ▸ lists the open windows, with a check mark on the current one.
* **Spots open on tab 1; solutions open on tab 2 in browse mode.**
  * Browse mode loads the solution on a helper thread: `probe_solution`, then a memory preflight, then
    `solution_open`.
  * The tree tab then shows the spot of the solution, read-only, with "Edit Spot as New…".
* **Tabs (D2).** ⌘1 / ⌘2 on macOS, Ctrl+1 / Ctrl+2 elsewhere. The toolbar tab buttons and View ▸ do the
  same.
  * The toolbar's tab buttons, the browser's view-mode buttons and the dock's Log button are not
    `checkable`: a checkable std-widgets `Button` sets `checked` itself on click, which removes the
    `checked: tab == N` binding. Their highlight is bound to the state only (`accessible-checkable` is
    kept for screen readers). The performance combo binds `current-index <=> perf-index`.
* **Go / Stop (D3, D34).** Build, Go and Stop call `JobModel` directly. Their enabled state is
  `JobModel::can()`.
  * The 10 Hz poll feeds the readout, the stats rows, both sparklines (exploitability, log scale, with the
    target line) and the log.
  * After an edit to the spot, the stale-tree bar appears and Go stays disabled until the next Build.
  * Solver ▸ Performance ▸ and the toolbar profile box call `set_performance` while a solve is running.
  * Solver ▸ Backend ▸ marks the tree stale.
* **Log / console pane.** The job's log lines and the shell's own messages, newest at the bottom.
  * Its right-click menu has Copy Log, Copy Last Line and Clear.
  * Solver ▸ Show Log hides it. On the browser tab it hides itself while the dock shows the same log.
  * It uses fixed-height rows in a `ScrollView`, so that "scroll to the newest line" works. A `ListView`
    measures its rows lazily and clamped the scroll to the one row it had measured.
* **Status bar.** Shows the job state, the last message and the node id in the form Settings picks.
* **Clipboard.** Slint's C++ API has none, so a hidden `TextInput` does `copy()` / `paste()`. Edit ▸ Copy
  copies the node id on the browser tab and the spot document on the tree tab. Edit ▸ Paste goes to the
  node id. Tree ▸ Copy Config / Paste Config use `export_pio_config` / `import_pio_config`.
* **Undo.** Paste Config and Tree ▸ Templates ▸ ("Use Tree of …", which replaces the bet-size tree) are
  undoable edits on `gs::app::UndoStack`.
  * The Edit menu titles follow the stack: "Undo Paste Config".
  * The title gains " — Edited".
* **Zoom and full screen.** View ▸ Zoom In / Out scales the window's default font size (0.8×–1.5×). Enter
  Full Screen is ⌃⌘F on macOS and F11 elsewhere.

**Close guard (D25).**

* **Unsaved or running solve.** Closing asks "Do you want to save the solution of …?". The answers are
  Save Solution… (Stop and Save… while running), Cancel, and Don't Save (Stop and Close while running).
  The Save button is hidden while the core cannot save (§9, issue 1).
  * "Running" means Running or Stopping, as Swift's `isSolving`. A build in progress is not asked about.
  * Go after a save marks the solve unsaved again.
* **Save Solution.** The dialog, then Stop (when running), then `JobModel::save_solution` once the job is
  Stopped / Finished. The app core runs `Job::save` on its own helper thread, which holds its own job
  reference; the outcome arrives in a later `poll()` (`Update::saved` / `save_failed`), and `tick()`
  records the file in the spot's `solutions`. No shell thread touches `JobModel`, and closing the window
  during a save is safe.
* **Unsaved spot edits.** A second question follows: Save… / Cancel / Don't Save.
* **Build over an unsaved solve.** Asks Save Solution… / Cancel / Discard and Rebuild.
* **Quit.** Asks each document in turn, and Cancel stops the quit. While a question is open, Quit only
  brings it forward.
  * On macOS, Quit reaches the guard from every app window (§3) and from the OS: the kAEQuitApplication
    Apple Event (Dock ▸ Quit, logout, `osascript -e 'quit app "iSolver"'`) calls `App::request_quit`
    instead of AppKit's `[NSApp terminate:]`.
* **File ▸ Save on a bare gs.spot/1 `.json`.** The `.json` is read-only, as in the Swift app
  (`writableContentTypes [.ispot]`): Save goes through the save dialog with `<stem>.ispot`, so the
  `.json` keeps its schema for other tools.

**The app quits when its last document window closes, on macOS too.** This is a deviation from the Mac
convention: with no window there is no menu bar, so nothing could open one again.

**Window state.** Each document's state is recorded on close and on quit, keyed by its absolute path, in
`windows.json`. An untitled window has a shared key, and new untitled windows cascade. The state is:

* the logical size and position;
* whether the window is maximized;
* the tab;
* the `ViewState` (mode, grid seat, units);
* the node path, restored once the source has loaded;
* whether the log pane shows.

**Two details of applying the position.**

* It is applied after `show()` and the size change. Before the native window exists, winit takes the
  position as the content origin, not the frame origin.
* It is applied after the size because AppKit pulls a window still at its preferred size up from the
  bottom of the screen.

With both fixes the gate measures the restored size and position exactly (1010×690 at 70,90).

`--no-restore` turns the store off. `--config-dir DIR` moves the settings, the recent files and the window
state out of the user's config directory. The gate and smoke runs always use their own directory.

## 3. Menus and shortcuts (§2.12)

**One merged catalog.**

* `shell_catalog.cpp` takes the core's `gs::app::commands()` first. A core id always keeps the core's title
  and shortcut.
* It then adds the §2.12 items the core lacks:
  * the v0.2 / v0.3 items, which are disabled and carry the version in their title;
  * the radio submenus: Grid Player, Units, Frequencies, Cell Fill, Panels, Layout, Performance, Backend;
  * Save Spot As, Revert, Cut and Select All;
  * the window items;
  * the Analysis and Favorites menus.
* `menu_layout()` places every item in a section or submenu. `document_window.slint` has the same static
  shape, and `MenuAdapter` fills the models.
* **Items are disabled, never hidden.** Disabled items are:
  * v0.2 / v0.3 items;
  * v0.1 items owned by a later package (U3: New from Template's chooser, Load / Save Range; U4a: card
    navigation, Choose Card);
  * commands that do not apply now.
* Tests and the gate check three things:
  * no two commands share a shortcut, including the macOS system items ⌘H and ⌥⌘H;
  * every core command is placed;
  * no later item is enabled.
* **Dynamic submenus:**
  * Open Recent (10 items, existing files only, Clear Menu);
  * New from Template;
  * Tree ▸ Templates;
  * Window ▸, the window list.

**Where the menu lives.** On macOS it is the native NSMenu (Slint's muda backend). The window's menu
becomes the app menu while that window is active. About, Settings… (⌘,) and Quit (⌘Q) carry menu roles and
move to the app menu. On Linux the menu bar is drawn by Slint inside each window, and About, Settings and
Quit sit in Help, Edit and File.

**The app windows' menu bar (macOS).** A window without a `MenuBar` gets Slint's default bar, which holds
only an app menu whose Quit is muda's predefined item (`[NSApp terminate:]`, which skips the close guard
and the window-state save) and whose About is Apple's panel without the Slint attribution. So Settings,
About, Keyboard Shortcuts, What the Numbers Mean, the confirmation and the in-app path dialog inherit
`AppWindowBase` (`ui/platform/macos/app_window_base.slint`), with its own bar:

* the app menu: About iSolver, Settings… (⌘,), Quit iSolver (⌘Q), as role items;
* File: New Spot (⌘N), Open… (⌘O), Open Recent ▸, Close Window (⌘W);
* Window: Minimize (⌘M) and the document windows;
* Help: Keyboard Shortcuts (⌘/), What the Numbers Mean.

The models live in the `AppMenu` global (`ui/app_menu.slint`; an inherited component's properties are not
part of the generated C++ API), filled by `App::attach_app_menus`. Close Window closes that window (Cancel
for the two dialogs); the rest goes to `App::app_command`. CMake picks the file through the
`@shell-platform` library path; `ui/platform/other/app_window_base.slint` is a plain `Window`, so the Linux
dialogs carry no menu bar.

**Text fields keep their editing keys.** Slint handles menu-bar shortcuts before the focused widget, and
AppKit's NSMenu key equivalents come first anyway. So while a text field has focus
(`TextInputInterface.text-input-focused`), the shell removes these shortcuts from the menu models, and the
field gets the key:

* ⌘C, ⌘V, ⌘X, ⌘A, ⌘Z and ⇧⌘Z;
* ⌘ with the arrows, and ⇧⌘ with the arrows.

They come back when the field loses focus.

**Bare keys (U1-4).** 1–9, ⌫, Esc and Space are `KeyBinding`s in the browser's `FocusScope`. The menu
titles and the cheat sheet show them, but they are not menu shortcuts. Settings ▸ Shortcuts ▸ "Number keys
take actions" turns 1–9 off.

**Keyboard Shortcuts window (⌘/).** Every command that has a key, plus the system items. Columns: Menu,
Command, Shortcut and Pio (Pio's key where it differs, gui.md §2.14). It has a filter and sorts by column.

## 4. File dialogs

There is one interface, `FileDialogs::run(request, done)`. It is asynchronous on every platform and calls
`done` exactly once on the event loop.

| Platform | Implementation | Notes |
|---|---|---|
| macOS | NSOpenPanel / NSSavePanel (`file_dialog_mac.mm`) | Shown as a sheet on the document window (no nested event loop), with filters from `UTType` by extension. The `.mm` files build without ARC because Slint's `Window::appkit_view()` casts `void*` to `NSView*`, which ARC rejects. They create no retain cycles |
| Linux | zenity, else kdialog (`file_dialog_linux.cpp`) | Run with `popen` on a helper thread, with no display access from it |
| Linux fallback, any platform | in-app path dialog (`ui/path_dialog.slint`) | A folder listing with Up, a name / path field, a filter line and an overwrite question |
| Linux, xdg-desktop-portal | **not implemented** (§9, issue 3) | |
| Windows | IFileDialog later (P5) | |

`--file-dialog auto|native|inapp|zenity|kdialog` picks the implementation, and so does the environment
variable `ISOLVER_FILE_DIALOG`. The gate uses a scripted implementation and the in-app dialog.

**Settings ▸ Files.** Choose… picks the library root with the folder dialog. Reveal opens it in Finder or
with xdg-open.

**Where the dialogs start.**

* Save Spot / Save Spot As start in the library's Trees folder.
* Save Solution starts in its Solutions folder.
* Open starts in Trees.

## 5. Gate and smoke

**Running the gate.** The command is:

```
isolver-gui --engine hu_postflop_stub --gate DIR [--report FILE]
```

* CI already runs this exact command, unchanged from S0.
* It copies the example spots to `DIR/docs`.
* It uses `DIR/config` as its config directory and `DIR/library` as the library root, so it never touches
  the user's files.
* It solves the first spot with the stub engine. Then it runs one step every 150 ms through Slint's public
  event-dispatch API, prints `GATE <check> PASS|FAIL|INFO`, writes screenshots to DIR, and quits through
  the close guard.
* It exits 1 on any failure.
* It takes about 12 s.

**Running the smoke.** `isolver-gui --smoke [--snapshot PNG]`:

* opens an untitled spot;
* builds and goes;
* exits 0 once the first grid is on screen, or 1 if none appears within 90 s.

It uses a temporary config directory.

| Check | macOS 26 (arm64) | Linux arm64 (Docker, Xvfb) | What it does |
|---|---|---|---|
| document-window, go-stop-jobmodel | PASS | PASS | One window per document. Build → Ready → Go (menu command path) → finished |
| tree-tab, log-pane | PASS | PASS | Spot summary, stats rows, sparkline. The log follows the newest line |
| tab-shortcut-2 / -1 | PASS | PASS | ⌘2 / ⌘1 key events through the window → View ▸ tab items |
| menu-items, menu-catalog | PASS | PASS | 103 items, 54 enabled. No later-package item enabled, no duplicate key, every core command placed |
| menu-shortcuts | PASS (59/59) | PASS (59/59) | Every menu shortcut sent as a key event in dry-run mode. Enabled items fire their command; disabled items do not |
| native-menu-keys | PASS (59/59) | — | Native NSMenu audit (§6.5) |
| native-menu-click | PASS (50/50) | — | Every enabled native item with a unique title, activated as a click does (`performActionForItemAtIndex:`), runs its own command |
| text-field-keys, text-input-node, text-focus-restored | PASS | PASS | Node field focused → the editing shortcuts are dropped. ⌘C reaches the field. Typing + Return → node-entered. Focus back → the shortcuts return |
| key-binding | PASS | PASS | 2 → take-action(1). ⌫ → Up. Esc → Clear. Space → Cycle Units |
| cell-click, cell-unpin | PASS | PASS | Pointer click on AJs pins it and fills the combo detail. Esc unpins |
| clipboard | PASS | PASS | Copy Node ID → clipboard → read back. The user's clipboard text is put back afterwards |
| tooltip | PASS | PASS | Hover over Go → the tooltip shows its shortcut (pixel diff below the button, `s1_tooltip.png`) |
| context-menu | INFO (§6.1) | PASS | Right click on the log pane → menu → Copy Log → callback |
| settings | PASS | PASS | Settings window. A change is applied and lands in `settings.json` in the config directory |
| about, numbers-window | PASS | PASS | About with AboutSlint. What the Numbers Mean |
| multi-window, table-view, text-input, table-sort | PASS | PASS | The S0 checks on the Keyboard Shortcuts window (now with 4 columns) |
| save-as | PASS | PASS | Save Spot As → (scripted) dialog → `.ispot` added → atomic write → new title → Open Recent |
| open-dialog, open-existing | PASS | PASS | File ▸ Open → a second window. Opening an open file brings it forward |
| path-dialog | PASS | PASS | The in-app dialog: typed path + Open → a third window |
| window-state | PASS | PASS | Close and reopen restores size, position, tab and log pane |
| undo | PASS | PASS | Tree ▸ Templates edit → " — Edited" → "Undo Use Tree Template" → undone → Redo offered |
| close-guard-spot, close-guard-discard | PASS | PASS | Dirty spot: Cancel keeps the window, Don't Save closes it |
| close-guard-solve | PASS | PASS | Unsaved solve (D25): asks; Cancel keeps the window |
| tab-buttons | PASS | PASS | Pointer clicks on the inactive, then the active tab button, then ⌘2 / Ctrl+2: the highlight follows the tab |
| perf-combo | PASS | PASS | A pick in the toolbar combo runs Solver ▸ Performance; a later menu change moves the combo |
| app-window-menu | PASS | INFO | Settings key: the menu bar is App, File, Window, Help; ⌘Q, ⌘W and ⌘/ reach the app window's own items (dry run) |
| quit-apple-event | PASS | — | A kAEQuitApplication event dispatched to the app reaches `App::request_quit` |
| json-save | PASS | PASS | File ▸ Save on a gs.spot/1 `.json`: save dialog with `bare_spot.ispot`; the `.json` keeps its schema |
| save-solution | INFO (no core API) | INFO | With s1/core merged: PASS (§12) |
| summary | 0 failures | 0 failures | |

## 6. The S1 inputs from S0

1. **ContextMenuArea.**
   * Linux: passes in the gate (right click → Copy Log).
   * macOS: Slint opens it as a native NSMenu popup, and that popup runs AppKit's modal tracking loop, which
     the gate cannot drive from inside. It was built and works when used by hand: right-click the log pane
     (§7).
2. **Tooltips.** Pass on both platforms. Every toolbar button's tooltip includes its shortcut. Slint 1.19
   needs `@markdown("\{…}")` for a computed tooltip text.
3. **Drag and drop.**
   * **In-window file drops are not possible.** Slint 1.19.1's winit backend does not deliver external
     file drops (`DropArea` receives only in-app `DragArea` data); only the Qt backend wires them.
   * **On macOS, documents arrive through the Apple Event kAEOpenDocuments** (`platform_mac.mm`), with
     `CFBundleDocumentTypes` in Info.plist. This covers dropping on the Dock icon, Finder's Open With /
     double-click, and `open -a iSolver.app file.ispot`.
     * Verified with `open -n -a build/gui/iSolver.app S4_QsJh2h.ispot --args --auto-quit 4`: the document
       opened, went into Open Recent, and no extra untitled window appeared.
     * The untitled spot is opened only after `NSApplicationDidFinishLaunching`, which follows the
       launch's open event.
   * **On Linux,** files come on the command line. A `.desktop` file with `MimeType` is open issue 6.
4. **Window-state restore.** Passes on both platforms (§2).
5. **Real-keyboard pass over the native macOS menu shortcuts.** Real keys could not be pressed: the session
   has no HID-level input I may use, and posting CGEvents to the system would type into whatever app is in
   front. Two checks stand in for it, both in the macOS gate:
   * **Key equivalents.** Each catalog shortcut is built as a Quartz key-down event
     (`CGEventCreateKeyboardEvent` with the ANSI key code and the modifier flags, so AppKit derives the
     characters from the current keyboard layout exactly as for a real press). The event is offered to
     `[NSApp.mainMenu performKeyEquivalent:]`, the path AppKit takes for a real key press before any view
     sees it. It is never posted to the system. The check runs in dry-run mode. Result: 59 of 59 behave
     (enabled items fire their own command, disabled items do nothing).
     * An earlier version built the `NSEvent` directly (`keyEventWithType:`). AppKit then ignored Shift
       when matching: ⇧⌘S ran Save Spot and ⌘R ran Refresh Values (⇧⌘R).
     * With Quartz-built events and with the click check, every item maps to its own command. So that was
       an artefact of the synthetic event, not of the menu.
   * **Clicks.** The click path (`performActionForItemAtIndex:`): 50 of 50.

   The manual checklist is in §7.

## 7. Manual checks for the user (macOS, real keyboard)

Start the app with `open -a build/gui/iSolver.app`, or double-click
`schemas/examples/S3_QsJh2h.ispot` after the app has been launched once. Then check:

1. **⌘B, ⌘R, ⌘. with the menu bar watched.** ⌘B builds, ⌘R starts the solve, and ⌘. stops it. The Solver
   menu title flashes on each.
2. **⇧⌘R versus ⌘R.** ⇧⌘R (Refresh Values, browser tab) must not start the solve, and ⌘R must not refresh.
   Do the same for ⇧⌘S versus ⌘S, ⇧⌘C versus ⌘C, and ⇧⌘V versus ⌘V.
3. **⌘1 / ⌘2 switch tabs.** ⌥⌘1 to ⌥⌘6 switch views on the browser tab; ⌥⌘5 (EQR, v0.2) does nothing.
4. **The node field (⌘L focuses it).** In the field, ⌘A, ⌘C, ⌘V, ⌘Z and ⌘← / ⌘→ edit the text. They must
   not run Edit ▸ Copy or Navigate ▸ Previous Suit.
5. **Bare keys after a click on the grid.** 1 / 2 take actions, ⌫ goes up, Esc unpins, and Space cycles
   the units.
6. **⌘+ and ⌘− zoom the window.** Press ⌘+ as ⇧⌘=. A plain ⌘= is not bound (see open issue 7).
7. **Window commands.** ⌘, opens Settings, ⌘/ opens Keyboard Shortcuts, ⌘W asks before closing a solved
   window, ⌘Q asks for each window, ⌘M minimizes, and ⌃⌘F toggles full screen.
   * With Settings (or About) in front: the menu bar shows File, Window and Help; ⌘W closes Settings and
     ⌘Q asks about a solved window instead of quitting at once.
   * Dock icon ▸ Quit with a solved window asks too.
8. **The log pane's context menu.** Right-click the log pane and choose Copy Log; the clipboard should then
   hold the log.
9. **The real panels.** File ▸ Open… (⌘O) and Save Spot As… (⇧⌘S) show NSOpenPanel / NSSavePanel as a
   sheet.
10. **Dock drop.** Drop an `.ispot` on the Dock icon; it opens in a new window.

## 8. Screenshots

macOS, in `/private/tmp/claude-501/s/590796259784/scratchpad/s1/shell/mac/gate/`:

* `s1_tree_tab.png`
* `s1_browser_tab.png`
* `s1_browser_pinned.png`
* `s1_tooltip.png`
* `s1_settings.png`
* `s1_settings_solver.png`
* `s1_about.png`
* `s1_shortcuts.png`
* `s1_path_dialog.png`
* `s1_close_guard.png`
* `s1_close_guard_solve.png`

The window snapshots do not include the native menu bar (neither the document windows' nor the app
windows' bar of §3).

The smoke snapshot is `/private/tmp/claude-501/s/590796259784/scratchpad/s1/shell/mac/smoke.png`.

Linux, in `/private/tmp/claude-501/s/590796259784/scratchpad/s1/shell/linux/out/gate/`: the same files,
plus `s1_context_menu.png` (taken on the tree tab, where the bottom log pane shows). The smoke snapshot is
`/private/tmp/claude-501/s/590796259784/scratchpad/s1/shell/linux/out/smoke.png`. The Slint-drawn menu
bar is in the document-window snapshots; Settings and About carry none.

The second round re-took all of them. In Docker the gate directory is container-local (`/tmp/gate`) and
the PNGs are copied out afterwards: `prepare_gate`'s `std::filesystem::copy_file` into a macOS bind mount
fails with "Permission denied" (it copies the file mode), which is a property of the mount, not of the
gate.

## 9. Open issues

1. **Save Solution needs s1/core's `JobModel::save_solution`.** `gs::api::Job::save` is reachable only
   through the private `JobModel::job_`, and S1 must not edit `src/app`.
   * `core_shim.hpp` detects s1/core's asynchronous API at compile time: `Status save_solution(path,
     SaveMode)`, `Update::saved` / `save_failed` and `last_save()`. Until it is there, File ▸ Save Solution…
     is disabled and the close guard offers no Save button.
   * **The integrator should not add a blocking `JobModel::save`.** s1/core's API is the one to use; with
     it merged, `core_shim.hpp` can be folded into `document.cpp` (two calls) and deleted.
   * Checked on a merge of s1/shell and s1/core (`git merge-tree`, built in a scratch directory):
     `kCanSaveSolution` is true and the gate's save-solution step passes (§12).
2. **The shell's catalog entries duplicate what s1/core may add.** When s1/core adds an id to
   `gs::app::commands()` that `shell_catalog.cpp` also has, the core entry wins automatically. The
   integrator then removes the shell's dead extra entry. `isolver_shell_tests` and the gate catch
   duplicate shortcuts and unplaced core commands.
   * On the s1/shell + s1/core merge the gate reports exactly that work: menu-catalog fails with the core
     ids `file.open_recent`, `view.units.pct`, `view.cell.range_height` and `view.panel.combo` unplaced
     (the shell has them as `sub:recent`, `view.units.pot`, `view.cell.fill_height` and
     `view.panel.combo_detail`), and native-menu-click finds the "Load Range" submenu before the core's
     `file.load_range` item of the same title. Both need a catalog merge in `shell_catalog.cpp`.
3. **The Linux xdg-desktop-portal file chooser is not implemented.** Linux uses zenity / kdialog, then the
   in-app dialog. Flatpak / Snap builds need the portal, through D-Bus (`org.freedesktop.portal.FileChooser`
   via sd-bus or GDBus).
4. **CI change (not made; `.github/workflows/ci.yml` is not this package's file).**
   * The gui job should also build and run `isolver_shell_tests`: `--target isolver_shell_tests`, and
     `ctest -R "gpusolver_app|isolver_shell"`.
   * It could add `isolver-gui --smoke` to the Linux Xvfb step.
   * The existing gate command works unchanged.
5. **S0 declarations retired (a breaking change, reported).** These are superseded by `Document` / `App`,
   are internal to `apps/isolver`, and have no users outside it:
   * `ui/spot_window.slint` (`SpotWindow`);
   * `controller.{hpp,cpp}` (`SpotController`, `RunOptions`, `load_spot`);
   * the S0 `run_gate(SpotController&, …)`.

   `snapshot_window` moved to `app.hpp` with the same signature. The other changes only add:
   * `adapters.hpp` is unchanged;
   * `MenuEntry` (`ui/types.slint`) gained `checkable` / `checked`;
   * `InfoRow` and `PathEntry` are new.
6. **Linux desktop integration.** There is no `.desktop` file or MIME registration yet, so the file
   manager cannot open `.ispot` / `.isol` with iSolver. This belongs with packaging (P5).
7. **⌘= as a second Zoom In key.** Mac apps usually accept both ⌘= and ⌘+. The core catalog has only Plus,
   so a second shortcut would need catalog support for alternate keys.
8. **The app quits with its last window, on macOS too** (§2). A hidden "no document" state with a menu
   bar would need a windowless menu, which Slint does not have.
9. **View ▸ Show Folded Hands only stores the state.** The grid's folded-hands overlay is U4b.
10. **Checked radio items.** `MenuItem.checked` is bound two-way to the model row (`checked <=> e.checked`),
    because activating a checkable item toggles it inside Slint. The C++ side rewrites the row on every
    state change, so the check marks follow the document state. Nothing in the gate showed a problem.

## 10. Errors found in the design documents (not edited here)

* **gui.md §2.12, File row.** It keeps the SwiftUI `DocumentGroup` items: Duplicate ⇧⌘S, Save As… ⌥⇧⌘S,
  Rename, and "no custom Save Spot As". Slint has no `DocumentGroup`. The shell has Save Spot As… on ⇧⌘S
  and Revert to Saved, with no Duplicate or Rename. The row should be updated for the Slint shell (this
  is the §2.12 ⇧⌘S clash, review item 6, reversed).
* **gui.md R3 introduction (line 33).** It says Slint 1.17+ has "drag and drop". In 1.19.1 that covers
  in-app drag and drop only; files dropped from outside are delivered by the Qt backend alone (§6.3).
* **gui.md §2.12 "Drag and drop".** The Dock-icon drop works through the Apple Event. "Range text dropped
  on a range field" belongs to U3 and depends on the same Slint limitation for text from other apps.
* **gui.md U1-4.** It describes the Swift `BrowserKeys` NSEvent monitor and DocumentGroup bindings. In the
  Slint shell, bare keys are `FocusScope` `KeyBinding`s and the menu drops the text-editing shortcuts
  while a field has focus (§3).

## 11. How to run

```
cmake --preset macos -B build/gui -G Ninja -DGPUSOLVER_BUILD_GUI=ON
cmake --build build/gui --target isolver_gui isolver_shell_tests gpusolver_app_tests
ctest --test-dir build/gui -R "gpusolver_app|isolver_shell"
build/gui/iSolver.app/Contents/MacOS/iSolver --engine hu_postflop_stub --gate /tmp/gate --report /tmp/gate.txt
build/gui/iSolver.app/Contents/MacOS/iSolver --engine hu_postflop_stub --smoke
```

On Linux, the binary is `build/gui/isolver-gui`. Run it under `xvfb-run -a -s '-screen 0 1600x1000x24'`
when there is no display.

## 12. Review fixes (second round)

Each finding of the package review was verified, then fixed:

| # | Finding | Verified | Fix | Check |
|---|---|---|---|---|
| 1 | macOS: ⌘Q with an app window key quit at once (Slint's default menu bar, `[NSApp terminate:]`), skipping the close guard and the window-state save; the document menus vanished; the Dock's Quit did the same | Yes, by reading winit / muda (`activation_changed`, `setup_default_menu_bar`; winit has no `applicationShouldTerminate:`) and the reviewer's harness | `AppWindowBase` with the app windows' own menu bar (§3); a kAEQuitApplication handler in `platform_mac.mm` calls `App::request_quit`; Quit while a question is open brings it forward | Gate `app-window-menu`, `quit-apple-event`. By hand: `osascript -e 'tell application id "dev.gpusolver.isolver" to quit'` quit at once with no work, and with a running solve the guard kept the app open until its `--auto-quit` |
| 2 | Toolbar tab buttons, view-mode buttons and the performance combo stopped following the state after a click | Yes: std-widgets `Button` assigns `checked` when `checkable`; `ComboBox` assigns `current-index` | Buttons not `checkable` (state-bound highlight, `accessible-checkable: true`); `current-index <=> perf-index` (in-out) | Gate `tab-buttons`, `perf-combo`; with the old bindings both fail |
| 3 | Save Solution (once enabled) ran `JobModel::save` on a detached shell thread with `this`, raced the UI thread's `poll()`, and its wait timer captured itself | Yes (dead on main: `kCanSaveSolution` false) | The app core's asynchronous `JobModel::save_solution` (s1/core) through `core_shim.hpp`; the outcome is read in `tick()`; the stop-then-save wait is `tick()` too; no thread, no timer | Compiled against s1/core's headers; on the s1/shell + s1/core merge the gate's `save-solution` step passes (1305-byte `.isol`, recorded in the spot, the solve counts as saved) |
| 4 | File ▸ Save rewrote a bare gs.spot/1 `.json` as gs.spotdoc/1 | Yes | Save writes back only to an `.ispot`; otherwise the save dialog with `<stem>.ispot` | Gate `json-save` |
| 5 | The close guard asked about a "running solve" while the tree was only building | Yes (`solving()` included kBuilding) | `solve_running()` (Running / Stopping) for the guard and its text; `solving()` stays for the menu rules | Code review; the gate's close-guard steps still pass |
| 6 | CMake sent Windows to the POSIX-only `file_dialog_linux.cpp` | Yes | `elseif(UNIX)`; Windows gets `file_dialog_none.cpp` (in-app dialog until P5) | macOS and Linux builds; Windows not built here |
| 7 | `WindowStateStore::put` evicted the alphabetically first entry, possibly the one just stored | Yes | Least recently used eviction (a `used` counter, persisted), never the new key or "untitled" | `isolver_shell_tests`: `shell_window_state_store_evicts_least_recently_used` |

Also changed while there: Go after a save marks the solve unsaved again (more iterations make the saved
file stale), and Save Solution is disabled while a save runs.
