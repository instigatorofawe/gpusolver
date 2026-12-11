// Small per-platform hooks of the shell (platform_mac.mm, platform_other.cpp; Windows later).
#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace slint {
class Window;
}

namespace isolver {

// Files the OS asks the app to open: on macOS the Apple Event "open documents" (Finder double-click,
// a drop on the Dock icon, `open -a iSolver file.ispot`; gui.md §2.12 "Drag and drop"). Call before the
// event loop starts; `on_open` runs on the event-loop thread. No-op elsewhere (paths come on the command
// line).
void install_open_files_handler(std::function<void(std::vector<std::filesystem::path>)> on_open);

// isolver:// deep links delivered by the OS (macOS: kInternetEventClass / kAEGetURL; gui.md D36, U5).
// No-op elsewhere (URLs arrive as command-line arguments).
void install_open_url_handler(std::function<void(std::string)> on_url);

// The OS asks the app to quit outside its own menus: on macOS the kAEQuitApplication Apple Event (the
// Dock's Quit, logout / restart / shutdown, `osascript -e 'quit app'`). Without this handler AppKit answers
// with [NSApp terminate:], which winit lets end the process at once, skipping the close guard (D25) and the
// window-state save. `on_quit` runs on the event-loop thread (nullptr: uninstall, AppKit's default again).
// No-op elsewhere.
void install_quit_handler(std::function<void()> on_quit);

// The gate: dispatches a kAEQuitApplication Apple Event to this process's handler (macOS; 1 when
// dispatched, 0 when AppKit refused it, -1 elsewhere).
int dispatch_quit_apple_event();

// Runs `f` on the event loop once the OS has handed over the documents of the launch (macOS: after
// NSApplicationDidFinishLaunching, which follows the launch's "open documents" event); elsewhere on the
// event loop's first turn. The shell opens an untitled spot there when nothing else was opened.
void when_launched(std::function<void()> f);

// Settings ▸ Files ▸ Reveal: show a folder in Finder / the file manager.
void reveal_in_file_manager(const std::filesystem::path& p);

// Bring the app to the front (macOS: activate; the gate's native-menu audit needs the key window).
void activate_app();

// UA7: a background task ended (an abstraction build): macOS bounces the Dock icon once when the app is not active
// (NSApp requestUserAttention: NSInformationalRequest); a no-op elsewhere.
void request_attention();

// Native menu audit (macOS): a synthetic key-down with the given Slint key name and modifiers sent to
// NSApp.mainMenu's performKeyEquivalent:, the path AppKit takes for a real key press before any view sees
// it. Returns 1 when a native menu item took it, 0 when none did, -1 when unsupported (other platforms,
// unknown key name).
int native_menu_key_equivalent(std::string_view key, bool primary, bool shift, bool alt, bool control);

// The native menu item with this title (searched depth-first) as "key=<keyEquivalent> mask=<hex> enabled=<0|1>",
// or "" (macOS only; the gate's diagnostics).
std::string native_menu_item_info(std::string_view title);

// Activates the native menu item with this title as a click would ([NSMenu performActionForItemAtIndex:]):
// 1 when found and enabled, 0 when disabled, -1 when not found / unsupported (macOS only).
int native_menu_activate(std::string_view title);

// Titles of the native menu bar's top-level menus (macOS; empty elsewhere), for the gate's report.
std::vector<std::string> native_menu_titles();

// Native window activation hooks (macOS: NSWindowDidBecomeKey / NSWindowDidBecomeMain; elsewhere: no-op / -1).
// Returns an opaque token (> 0) for unregister_window_activated(), or 0 if the native handle is not ready yet.
uint64_t register_window_activated(const slint::Window& w, std::function<void()> on_activated);
void unregister_window_activated(uint64_t token);
// Returns 1 when `w` is currently the active/key window, 0 when not, -1 when unsupported/unavailable.
int window_is_active(const slint::Window& w);

}  // namespace isolver
