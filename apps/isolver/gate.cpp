#include "gate.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "gate_core.hpp"

namespace isolver::gate_core {

slint::SharedString key_text(std::string_view name) {
  struct M {
    std::string_view name;
    std::u8string_view code;
  };
  static const M kMap[] = {
      {"UpArrow", kc::UpArrow},     {"DownArrow", kc::DownArrow}, {"LeftArrow", kc::LeftArrow},
      {"RightArrow", kc::RightArrow}, {"Backspace", kc::Backspace}, {"Escape", kc::Escape},
      {"Space", kc::Space},         {"Return", kc::Return},       {"Tab", kc::Tab},
      {"F11", kc::F11},             {"Delete", kc::Delete},
  };
  for (const auto& m : kMap)
    if (m.name == name) return u8(m.code);
  static const std::pair<std::string_view, const char*> kChars[] = {
      {"Comma", ","}, {"Period", "."}, {"Slash", "/"}, {"OpenBracket", "["}, {"CloseBracket", "]"},
      {"Plus", "+"},  {"HyphenMinus", "-"}, {"Equal", "="}, {"Semicolon", ";"}};
  for (const auto& [n, c] : kChars)
    if (n == name) return slint::SharedString(c);
  if (name.size() == 6 && name.starts_with("Digit")) return slint::SharedString(name.substr(5));
  if (name.size() == 1) {
    const char c = char(std::tolower(static_cast<unsigned char>(name[0])));
    return slint::SharedString(std::string_view(&c, 1));
  }
  return slint::SharedString(name);
}

void press(slint::Window& w, const slint::SharedString& k) {
  w.dispatch_key_press_event(k);
  w.dispatch_key_release_event(k);
}

void chord(slint::Window& w, const gs::app::Shortcut& s) {
  std::vector<slint::SharedString> mods;
  if (s.primary) mods.push_back(u8(kc::Control));
  if (s.control) mods.push_back(u8(kc::Meta));
  if (s.alt) mods.push_back(u8(kc::Alt));
  if (s.shift) mods.push_back(u8(kc::Shift));
  for (const auto& m : mods) w.dispatch_key_press_event(m);
  press(w, key_text(s.key));
  for (auto it = mods.rbegin(); it != mods.rend(); ++it) w.dispatch_key_release_event(*it);
}

void click(slint::Window& w, float x, float y, slint::PointerEventButton b) {
  const slint::LogicalPosition p(slint::Point<float>{x, y});
  w.dispatch_pointer_move_event(p);
  w.dispatch_pointer_press_event(p, b);
  w.dispatch_pointer_release_event(p, b);
}

std::optional<Pixels> grab(const slint::Window& w) {
  const auto buf = w.take_snapshot();
  if (!buf) return std::nullopt;
  Pixels p;
  p.width = int(buf->width());
  p.height = int(buf->height());
  const auto* b = reinterpret_cast<const uint8_t*>(buf->begin());
  p.rgba.assign(b, b + size_t(p.width) * size_t(p.height) * 4);
  return p;
}
int differing(const Pixels& a, const Pixels& b, int x0, int y0, int x1, int y1) {
  if (a.width != b.width || a.height != b.height) return -1;
  int n = 0;
  for (int y = std::max(0, y0); y < std::min(a.height, y1); ++y)
    for (int x = std::max(0, x0); x < std::min(a.width, x1); ++x) {
      const size_t i = (size_t(y) * size_t(a.width) + size_t(x)) * 4;
      n += std::abs(a.rgba[i] - b.rgba[i]) + std::abs(a.rgba[i + 1] - b.rgba[i + 1]) +
               std::abs(a.rgba[i + 2] - b.rgba[i + 2]) >
           24;
    }
  return n;
}

PxBox differing_box(const Pixels& a, const Pixels& b, int y_min) {
  PxBox r{a.width, a.height, 0, 0};
  if (a.width != b.width || a.height != b.height) return {};
  for (int y = std::max(0, y_min); y < a.height; ++y)
    for (int x = 0; x < a.width; ++x) {
      const size_t i = (size_t(y) * size_t(a.width) + size_t(x)) * 4;
      if (std::abs(a.rgba[i] - b.rgba[i]) + std::abs(a.rgba[i + 1] - b.rgba[i + 1]) +
              std::abs(a.rgba[i + 2] - b.rgba[i + 2]) >
          24) {
        r.x0 = std::min(r.x0, x);
        r.y0 = std::min(r.y0, y);
        r.x1 = std::max(r.x1, x + 1);
        r.y1 = std::max(r.y1, y + 1);
      }
    }
  return r.x1 > r.x0 ? r : PxBox{};
}

GateHooks Gate::hooks() {
  GateHooks h;
  h.app = &app;
  h.doc = A;
  h.docs = docs;
  h.add = [this](std::string n, std::function<bool()> f, int t) { add(std::move(n), std::move(f), t); };
  h.record = [this](const std::string& f, bool p, const std::string& d) { record(f, p, d); };
  h.info = [this](const std::string& f, const std::string& d) { info(f, d); };
  h.shot = [this](const slint::Window& w, const std::string& n) { return shot(w, n); };
  h.saw = [this](const std::string& e) { return saw(e); };
  h.saw_prefix = [this](const std::string& e) { return saw_prefix(e); };
  h.clear_events = [this] { events.clear(); };
  h.waited = [this] { return waited; };
  h.chord = [](slint::Window& w, const gs::app::Shortcut& s) { chord(w, s); };
  h.answer_dialog = [this](fs::path p) {
    if (scripted) scripted->answers.push_back(std::move(p));
  };
  auto snaps = std::make_shared<std::map<int, Pixels>>();
  h.grab = [snaps](const slint::Window& w, int slot) {
    if (auto p = grab(w)) (*snaps)[slot] = std::move(*p);
  };
  h.differ = [snaps](const slint::Window& w, int a, int b, float x0, float y0, float x1, float y1) {
    if (!snaps->contains(a) || !snaps->contains(b)) return -1;
    const float sc = w.scale_factor();
    return differing(snaps->at(a), snaps->at(b), int(x0 * sc), int(y0 * sc), int(x1 * sc), int(y1 * sc));
  };
  h.dir = dir;
  h.events = &events;
  h.gate = this;
  return h;
}

void Gate::build_steps() {
  const GateHooks h = hooks();
  for (const GateStepSet& s : gate_step_sets()) s.add(h);
}

}  // namespace isolver::gate_core

namespace isolver {

namespace fs = std::filesystem;
using gate_core::Gate;
using gate_core::kTickMs;

namespace {

std::vector<GateStepSet>& registered_sets() {
  static std::vector<GateStepSet> sets;
  return sets;
}

}  // namespace

GateStepRegistration::GateStepRegistration(int order, const char* name, GateStepsFn add) {
  registered_sets().push_back({order, name, add});
}

std::vector<GateStepSet> gate_step_sets() {
  std::vector<GateStepSet> sets = registered_sets();
  std::sort(sets.begin(), sets.end(), [](const GateStepSet& a, const GateStepSet& b) { return a.order < b.order; });
  for (size_t i = 1; i < sets.size(); ++i)
    if (sets[i].order == sets[i - 1].order) {
      std::fprintf(stderr, "isolver-gui: gate: the step sets '%s' and '%s' have the same key %d (gate_steps.hpp)\n",
                   sets[i - 1].name, sets[i].name, sets[i].order);
      std::abort();
    }
  return sets;
}

fs::path prepare_gate(const std::string& dir) {
  const fs::path d(dir);
  std::error_code ec;
  fs::remove_all(d / "config", ec);
  fs::remove_all(d / "docs", ec);
  fs::remove_all(d / "library", ec);
  fs::create_directories(d / "docs");
  fs::create_directories(d / "config");
  const fs::path ex = fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples";
  // Read + write, not fs::copy_file: that copies the source's mode, which a read-only checkout or a
  // container's host mount (Docker on macOS) refuses.
  for (const char* f : {"S3_QsJh2h.ispot", "S3_QsJh2d.ispot", "S4_QsJh2h.ispot"}) {
    const auto text = gs::app::read_file(ex / f);
    if (!text || !gs::app::write_file_atomic(d / "docs" / f, *text))
      throw std::runtime_error("gate: cannot copy " + (ex / f).string());
  }
  return d / "docs" / "S3_QsJh2h.ispot";
}

std::shared_ptr<int> run_gate(App& app, const std::string& dir) {
  auto g = std::make_shared<Gate>(app, dir);
  auto result = std::make_shared<int>(-1);
  app.on_event = [g](const std::string& e) { g->events.push_back(e); };
  // No automatic parking: the default budget (60% of available memory) parks the gate's windows on a small
  // machine (a 7 GB CI VM holds two 1.8 GB stub arenas). u5-parking lowers the budget for its own steps.
  app.model().registry().set_budget_bytes(0);
  // The library is inside the gate directory (LaunchOptions::library_root, main.cpp): dialogs start there and
  // nothing is created in the user's folders.
  app.start();
  if (app.documents().empty()) {
    std::fprintf(stderr, "isolver-gui: gate: the first document did not open\n");
    return result;
  }
  g->A = app.documents().front();
  g->build_steps();
  g->A->on_first_grid = [g, result] {
    g->timer.start(slint::TimerMode::Repeated, std::chrono::milliseconds(kTickMs), [g, result] {
      if (g->tick()) return;
      g->timer.stop();
      char buf[100];
      std::snprintf(buf, sizeof buf, "%d failure(s)", g->failures);
      g->info("summary", buf);
      if (!g->app.options().report.empty()) {
        std::ofstream out(g->app.options().report, std::ios::app);
        for (const auto& l : g->lines) out << l << "\n";
      }
      *result = g->failures;
      // Quit through the guard: the unsaved solve asks once more; answer Don't Save.
      g->app.request_quit();
      slint::Timer::single_shot(std::chrono::milliseconds(kTickMs * 2), [g] {
        g->app.answer_confirm(DialogChoice::kDestructive);
        slint::Timer::single_shot(std::chrono::milliseconds(kTickMs * 2), [g] {
          if (!g->app.quitting() || !g->app.documents().empty()) g->app.quit_now(0);
          g->app.on_event = nullptr;
        });
      });
    });
  };
  g->A->start_autostart();
  return result;
}

}  // namespace isolver
