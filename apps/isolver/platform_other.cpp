// Linux (and, until P5 adds its own file, every non-Apple platform) hooks (platform.hpp).
#include <cstdlib>
#include <string>
#include <thread>

#include "app.h"
#include "platform.hpp"

namespace isolver {

void install_open_files_handler(std::function<void(std::vector<std::filesystem::path>)>) {}

void install_open_url_handler(std::function<void(std::string)>) {}

void install_quit_handler(std::function<void()>) {}

int dispatch_quit_apple_event() { return -1; }

void when_launched(std::function<void()> f) { slint::invoke_from_event_loop(std::move(f)); }

void reveal_in_file_manager(const std::filesystem::path& p) {
#if defined(__linux__) || defined(__FreeBSD__)
  // xdg-open on a helper thread (it may take a moment to start the file manager).
  std::string arg = "'";
  for (char c : p.string()) arg += c == '\'' ? std::string("'\\''") : std::string(1, c);
  arg += "'";
  std::thread([cmd = "xdg-open " + arg + " >/dev/null 2>&1"] { (void)std::system(cmd.c_str()); }).detach();
#else
  (void)p;
#endif
}

void activate_app() {}

void request_attention() {}  // UA7

int native_menu_key_equivalent(std::string_view, bool, bool, bool, bool) { return -1; }

std::string native_menu_item_info(std::string_view) { return ""; }

int native_menu_activate(std::string_view) { return -1; }

std::vector<std::string> native_menu_titles() { return {}; }

uint64_t register_window_activated(const slint::Window&, std::function<void()>) { return 0; }

void unregister_window_activated(uint64_t) {}

int window_is_active(const slint::Window&) { return -1; }

}  // namespace isolver
