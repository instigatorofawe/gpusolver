#include "gate_tree.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <optional>
#include <nlohmann/json.hpp>

#include "app.hpp"
#include "app/cards.hpp"
#include "app/file_io.hpp"
#include "app/format.hpp"
#include "app/library.hpp"
#include "app/pk_combo.hpp"
#include "app/spot_setup.hpp"
#include "gpusolver/api/poker.hpp"
#include "document.hpp"
#include "gate_steps.hpp"
#include "shell_catalog.hpp"
#include "tree_tab.hpp"

namespace isolver {

namespace fs = std::filesystem;
namespace kc = slint::platform::key_codes;
using gs::app::NumberFormat;
using nlohmann::json;

namespace {

// Probe keys: below 1000 an index of TreeTab.probe (the overlays, ui/tree_tab.slint); F(i) the setup field i's
// text box (TreeState.field-probes), C(slot) a control (TreeState.control-probes, tree_tab.hpp tree_slot).
// probe(k) / probe(k + 1) are a point's x / y (a control's or field's centre).
constexpr int F(int field) { return 1000 + 2 * field; }
constexpr int C(int slot) { return 3000 + 2 * slot; }
namespace ts = tree_slot;
enum Probe : int {
  // the overlays
  kSheetGrid = 0, kSheetInvert = 4, kSheetUndo = 6, kSheetOk = 8, kPickerBox = 16, kPickerOk = 20,
  kLoadList = 24, kSaveName = 29, kSaveButton = 31,
  // L4: the range editor frame (RangeSheet.probe 16–34, appended).
  kSheetRanges = 33, kSheetSaveCurrent = 36, kSheetFromClip = 38, kSheetAll = 40, kSheetMenuSelect = 42,
  kSheetTiles = 44, kSheetWeightPlus = 46, kSheetMenuView = 48, kSheetMenuItem = 50, kSheetMenuRowH = 52,
  kSheetMenuCopy = 53,
  // setup fields (src/app/spot_setup.cpp setup_fields())
  kOopField = F(0), kIpField = F(1), kBoardField = F(2), kPotField = F(3), kTurnOopBet = F(13),
  kAccuracy = F(35), kMaxIter = F(36), kCapFlop = F(38), kMaxSeconds = F(42),
  // controls
  kBuild = C(ts::kBuild), kEstimate = C(ts::kEstimate), kGo = C(ts::kGo), kStop = C(ts::kStop), kCalc = C(ts::kCalc),
  kPick = C(ts::kBoardSelect), kSwap = C(ts::kSwap), kPaste = C(ts::kPaste), kCopyJson = C(ts::kCopyJson),
  kTreeOnly = C(ts::kTreeOnly), kSizesHelp = C(ts::kSizesHelp), kCopyUp = C(ts::kCopyUp), kCap = C(ts::kCap),
  kCapLimit = C(ts::kCapLimit), kForceOopBet = C(ts::kForceOopBet), kForceOopCheck = C(ts::kForceOopCheck),
  kSaveConfig = C(ts::kSaveConfig), kMaxSecondsBox = C(ts::kMaxSeconds), kEstimateOk = C(ts::kEstimateOk),
  kConfigName = C(ts::kConfigName), kConfigSave = C(ts::kConfigSave), kHelpClose = C(ts::kHelpClose),
  kOopEdit = C(ts::kSeat0), kOopLoad = C(ts::kSeat0 + 1), kOopSave = C(ts::kSeat0 + 2), kIpEdit = C(ts::kSeat0 + 4),
  kIpFlopAllin = C(ts::kBox0), kIpFlopDont3 = C(ts::kBox0 + 1),  // IP's row comes first
};

slint::SharedString u8(std::u8string_view s) { return slint::SharedString(s); }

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
  std::string k(s.key);
  if (k.size() == 1) k[0] = char(std::tolower(static_cast<unsigned char>(k[0])));
  press(w, slint::SharedString(k));
  for (auto it = mods.rbegin(); it != mods.rend(); ++it) w.dispatch_key_release_event(*it);
}

void click(slint::Window& w, float x, float y) {
  const slint::LogicalPosition p(slint::Point<float>{x, y});
  w.dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{x - 3, y - 3}));  // enter, then aim
  w.dispatch_pointer_move_event(p);
  w.dispatch_pointer_press_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_release_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_exit_event();  // no hover left behind: a tooltip popup would catch the next click there
}

void right_click(slint::Window& w, float x, float y) {
  const slint::LogicalPosition p(slint::Point<float>{x, y});
  w.dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{x - 3, y - 3}));
  w.dispatch_pointer_move_event(p);
  w.dispatch_pointer_press_event(p, slint::PointerEventButton::Right);
  w.dispatch_pointer_release_event(p, slint::PointerEventButton::Right);
  w.dispatch_pointer_exit_event();
}

void shift_click(slint::Window& w, float x, float y) {
  w.dispatch_key_press_event(u8(kc::Shift));
  click(w, x, y);
  w.dispatch_key_release_event(u8(kc::Shift));
}

void drag(slint::Window& w, float x0, float y0, float x1, float y1) {
  const slint::LogicalPosition a(slint::Point<float>{x0, y0}), b(slint::Point<float>{x1, y1});
  w.dispatch_pointer_move_event(a);
  w.dispatch_pointer_press_event(a, slint::PointerEventButton::Left);
  for (int i = 1; i <= 4; ++i)
    w.dispatch_pointer_move_event(slint::LogicalPosition(
        slint::Point<float>{x0 + (x1 - x0) * float(i) / 4, y0 + (y1 - y0) * float(i) / 4}));
  w.dispatch_pointer_release_event(b, slint::PointerEventButton::Left);
  w.dispatch_pointer_exit_event();
}

void type(slint::Window& w, const std::string& text) {
  for (char c : text) press(w, slint::SharedString(std::string(1, c)));
}

bool api_same_range(const std::string& a, const std::string& b) {
  return gs::api::parse_range(a).weights == gs::api::parse_range(b).weights;
}

struct State {
  Document* T = nullptr;
  fs::path file;
  std::string detail;
  bool ok = false;
  bool was_dark = false;  // the theme before the L3 screenshots (restored after the last pair)
  bool l4_was_dark = false;  // the theme before the L4 range editor and overlay screenshots
  float l4_brush = 0;
  float l4_menu_x = -1;  // the open View ▾ menu's x, before a click on Copy / Paste ▾ switches menus
  std::string l4_copied;
  std::string u6_ip_before;
  std::string saved_range;
  bool gone_reported = false;
  bool range_invalid_refused = false;
  bool range_invalid_stayed_blocked = true;
  bool view_switch_sent = false;
  std::optional<gs::app::Settings> view_settings;  // U7: the graph / explorer equity boxes, restored after
  bool view_busy_ok = false;
  bool view_equity_applied = false;
  bool view_applied_with_answer = false;  // shown from the answer's own notification, not a later tick
  bool in_browser_notify = false;
  std::function<void()> browser_on_changed;  // the document's BrowserModel::on_changed, wrapped by the check
  double view_apply_ms = -1;
  std::chrono::steady_clock::time_point view_released{};
};

}  // namespace

void add_tree_tab_gate_steps(const TreeGateHost& h) {
  auto st = std::make_shared<State>();
  auto add = [&h](std::string name, std::function<bool()> f, int max_ticks = 60) {
    h.add(std::move(name), std::move(f), max_ticks);
  };
  App* app = &h.app;
  const std::string dir = h.dir;
  auto events = h.events;
  auto record = h.record;
  auto info = h.info;
  auto shot = h.shot;
  auto waited = h.waited;

  auto saw = [events](const std::string& e) {
    for (const auto& x : *events)
      if (x == e) return true;
    return false;
  };
  // Every later step needs the U3 window: its loss is recorded once (the remaining checks then return at
  // once and would otherwise vanish from the report).
  auto alive = [app, st, record] {
    if (st->T)
      for (auto* d : app->documents())
        if (d == st->T) return true;
    if (!st->gone_reported) {
      st->gone_reported = true;
      record("u3-document", false, "the U3 document is gone (closed or never opened): the later u3 checks did not run");
    }
    return false;
  };
  auto win = [st]() -> slint::Window& { return st->T->window()->window(); };
  auto probe = [st](int i) -> float {
    if (i >= 1000) {
      const bool field = i < 3000;
      const int k = i - (field ? 1000 : 3000);
      const auto r = tree_probe_rect(st->T->window()->global<TreeState>(), k / 2, field);
      if (r.x < 0) return -1.0f;
      return k % 2 == 0 ? r.cx() : r.cy();
    }
    const auto m = st->T->window()->get_tree_probe();
    const auto v = m ? m->row_data(size_t(i)) : std::nullopt;
    return v ? *v : -1.0f;
  };
  // The parameters column's visible area (it scrolls).
  auto editor = [st] { return tree_probe_rect(st->T->window()->global<TreeState>(), ts::kEditor); };
  auto at = [=](int i) { click(win(), probe(i), probe(i + 1)); };
  auto tree = [st]() -> const TreeState& { return st->T->window()->global<TreeState>(); };
  auto field = [tree](int i) {
    const auto f = tree().get_fields()->row_data(size_t(i));
    return f ? *f : TreeFieldData{};
  };
  auto spot = [st] {
    const auto j = json::parse(st->T->workspace()->document().doc().spot_json, nullptr, false);
    return j.is_object() ? j : json::object();
  };
  // Click a field, select everything (⌘A / Ctrl+A) and type `text`; `done`: Return.
  auto type_into = [=](int probe_index, const std::string& text, bool done) {
    at(probe_index);
    chord(win(), gs::app::Shortcut{"A", true});
    type(win(), text);
    if (done) press(win(), u8(kc::Return));
  };
  auto unfocus = [st] { st->T->window()->invoke_focus_tree_tab(); };
  // L3 screenshots of the tab in both themes: the light one now, the dark one in the next step (the std
  // widgets follow the theme from a change handler, after this step). The window is switched to Light before
  // the first pair (whatever theme the settings give it; Light is the default since the L2 + L4 integration)
  // and stays Light between the pairs; the theme it had before is restored after the last pair.
  auto theme = [st](bool dark) {
    st->T->window()->global<ThemeState>().set_id(dark ? ThemeId::Dark : ThemeId::Light);
  };
  auto shot_light = [=](const std::string& stem) {
    shot(win(), stem + "_light.png");
    theme(true);
  };
  auto shot_dark = [=](const std::string& stem) {
    shot(win(), stem + "_dark.png");
    theme(false);
  };
  // Tab 1's spot editor scrolls: whether the text field centred at probe `i` lies inside its visible area, and
  // a wheel turn over the editor that brings it there. With a font of taller lines (Noto Sans, a desktop
  // Linux's default) the bet-size rows of a 1280 x 840 window sit below the editor's visible area.
  auto in_editor = [=](int i) {
    const auto e = editor();
    const float y = probe(i + 1), top = e.y, bottom = top + e.h;
    return y - 14 >= top && y + 14 <= bottom;
  };
  auto reveal = [=](int i) {
    if (in_editor(i)) return;
    const auto e = editor();
    const float y = probe(i + 1), top = e.y, bottom = top + e.h;
    const float dy = y + 22 > bottom ? bottom - (y + 22) : top - (y - 22);  // the content moves by dy
    const slint::LogicalPosition p(slint::Point<float>{e.cx(), (top + bottom) / 2});
    win().dispatch_pointer_move_event(p);
    win().dispatch_pointer_scroll_event(p, 0, dy);
    win().dispatch_pointer_exit_event();
  };
  auto on_screen = [=](int i) {
    const auto size = win().size();
    const float sc = win().scale_factor();
    return probe(i) > 0 && probe(i + 1) > 0 && probe(i) < float(size.width) / sc && probe(i + 1) < float(size.height) / sc;
  };

  // ---- Open a copy of the S3 spot (its own window; closed at the end).
  add("u3-open", [=] {
    st->file = fs::path(dir) / "docs" / "u3_tree.ispot";
    const auto text = gs::app::read_file(fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "S3_QsJh2h.ispot");
    if (!text || !gs::app::write_file_atomic(st->file, *text)) {
      record("u3-open", false, "cannot copy the S3 spot");
      return true;
    }
    st->T = app->open_path(st->file);
    if (!st->T) record("u3-open", false, "the spot did not open");
    return true;
  }, 5);
  add("u3-layout", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    return true;  // (the window's bottom log pane no longer shows on this tab: nothing to make room for)
  });
  // ---- ⌘Z / Ctrl+Z in the range editor sheet while the document has nothing to undo: the Edit menu's
  // Undo is the sheet's (enabled, "Undo Invert"), and the shortcut reaches it.
  add("u3-sheet-key-open", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    st->ok = !st->T->workspace()->document().undo_stack().can_undo() && !st->T->menus().enabled("edit.undo");
    at(kOopEdit);
    return true;
  });
  add("u3-sheet-key-invert", [=] {
    if (!alive()) return true;
    if (!tree().get_sheet_open()) {
      if (waited() < 3) return false;
      record("u3-sheet-key", false, "Edit… did not open the range editor");
      return true;
    }
    if (waited() < 1) return false;  // one frame for the sheet's layout
    at(kSheetInvert);
    return true;
  });
  add("u3-sheet-key", [=] {
    if (!alive()) return true;
    auto* sheet = st->T->tree_tab()->model().sheet();
    if (!sheet) {
      record("u3-sheet-key", false, "the sheet closed");
      return true;
    }
    const bool inverted = sheet->changed() && sheet->can_undo();
    const std::string title = st->T->menus().title("edit.undo");
    const bool enabled = st->T->menus().enabled("edit.undo");
    chord(win(), find_shell_command("edit.undo")->shortcut);
    const bool undone = !sheet->changed() && sheet->can_redo() && !sheet->can_undo();
    const std::string redo_title = st->T->menus().title("edit.redo");
    chord(win(), find_shell_command("edit.redo")->shortcut);
    const bool redone = sheet->changed() && sheet->can_undo();
    const bool doc_untouched = !st->T->workspace()->document().undo_stack().can_undo() &&
                               !st->T->workspace()->document().undo_stack().can_redo();
    record("u3-sheet-key",
           st->ok && inverted && title == "Undo Invert" && enabled && undone && redo_title == "Redo Invert" && redone &&
               doc_untouched,
           "document with an empty undo stack; sheet Invert -> Edit ▸ '" + title + "' (" +
               (enabled ? "enabled" : "disabled") + "); ⌘Z/Ctrl+Z " + (undone ? "undid" : "did NOT undo") +
               " it in the sheet, Edit ▸ '" + redo_title + "', ⇧⌘Z/Ctrl+Y " + (redone ? "redid" : "did NOT redo") +
               " it; the document's stack " + (doc_untouched ? "untouched" : "CHANGED"));
    tree().invoke_action("sheet.cancel");  // as the sheet's Cancel button
    return true;
  });
  add("u3-sheet-key-closed", [=] {
    if (!alive()) return true;
    record("u3-sheet-key-closed",
           !tree().get_sheet_open() && st->T->menus().title("edit.undo") == "Undo" && !st->T->menus().enabled("edit.undo") &&
               !st->T->workspace()->document().undo_stack().can_undo(),
           "Cancel closes the sheet; Edit ▸ Undo is the document's again ('" + st->T->menus().title("edit.undo") +
               "', disabled)");
    return true;
  });
  // ---- L3: the tree options (layout.md §3.3), on the S3 flop spot; each change is taken back at once.
  // A control of the scrolling parameters column: one step brings it into view, the next clicks it.
  auto reveal_click = [=](const std::string& name, int key) {
    add(name + "-reveal", [=] {
      if (!alive()) return true;
      reveal(key);
      return true;
    });
    add(name + "-click", [=] {
      if (!alive()) return true;
      if (!in_editor(key) && waited() < 5) return false;
      at(key);
      return true;
    });
  };
  auto undo = [=] { chord(win(), find_shell_command("edit.undo")->shortcut); };
  // A box flag as the document states it (an IP flop Add allin may live in the global add_allin object, with
  // the other boxes saying where they differ: SpotSetup::set_flag).
  auto ip_flop = [=](const char* key) {
    return st->T->tree_tab()->model().flag(std::string(key) == "add_allin" ? "opt.add_allin.flop.ip" : "opt.dont_3bet.flop");
  };
  reveal_click("l3-help", kSizesHelp);
  add("l3-help", [=] {
    if (!alive()) return true;
    if (std::string(tree().get_help_text()).empty() && waited() < 3) return false;
    st->detail = std::string(tree().get_help_title());
    st->ok = std::string(tree().get_help_text()).find("pot") != std::string::npos;
    press(win(), u8(kc::Escape));
    return true;
  });
  add("l3-help-close", [=] {
    if (!alive()) return true;
    if (!std::string(tree().get_help_text()).empty() && waited() < 3) return false;
    record("l3-help", st->ok && st->detail == "Setting bet sizes" && std::string(tree().get_help_text()).empty(),
           "Setting betsizes -> the sheet '" + st->detail + "'; Escape hides it");
    return true;
  });
  reveal_click("l3-box-allin", kIpFlopAllin);
  add("l3-box-allin", [=] {
    if (!alive()) return true;
    st->ok = ip_flop("add_allin") && st->T->menus().title("edit.undo").starts_with("Undo ");
    st->detail = st->T->menus().title("edit.undo");
    return true;
  });
  reveal_click("l3-box-dont3", kIpFlopDont3);
  add("l3-box-flags", [=] {
    if (!alive()) return true;
    const bool dont3 = ip_flop("dont_3bet");
    const auto e = spot()["tree"]["sizes"]["flop"][1].dump();
    undo();
    undo();
    const bool back = !ip_flop("add_allin") && !ip_flop("dont_3bet");
    record("l3-box-flags", st->ok && dont3 && back,
           "Flop IP box: Add allin and Don't 3-bet clicked -> " + e + " ('" + st->detail +
               "'); two ⌘Z take both back");
    return true;
  });
  reveal_click("l3-cap-on", kCap);
  add("l3-cap-on", [=] {
    if (!alive()) return true;
    if (!tree().get_cap_on() && waited() < 3) return false;
    st->detail = spot()["tree"]["raise_cap"].dump();
    st->ok = st->detail == "[2,2,2]" && std::string(field(38).text) == "3";
    reveal(kCapFlop);
    return true;
  });
  add("l3-cap-type", [=] {
    if (!alive()) return true;
    if (!in_editor(kCapFlop) && waited() < 5) return false;
    type_into(kCapFlop, "4", true);
    unfocus();
    return true;
  });
  reveal_click("l3-cap-limit", kCapLimit);
  add("l3-cap-mode", [=] {
    if (!alive()) return true;
    if (!tree().get_cap_limit() && waited() < 3) return false;
    const auto t = spot()["tree"];
    st->ok = st->ok && t["raise_cap"].dump() == "[3,2,2]" && t.value("cap_mode", std::string()) == "limit";
    st->detail = "cap box on -> bets 3/3/3 = raise_cap " + st->detail + "; flop 4 typed -> " + t["raise_cap"].dump() +
                 "; LHE -> cap_mode " + t.value("cap_mode", std::string());
    shot(win(), "l3_options.png");
    at(C(ts::kCapNl));
    return true;
  });
  add("l3-cap-off", [=] {
    if (!alive()) return true;
    if (tree().get_cap_limit() && waited() < 3) return false;
    at(kCap);
    return true;
  });
  add("l3-cap", [=] {
    if (!alive()) return true;
    if (tree().get_cap_on() && waited() < 3) return false;
    const auto t = spot()["tree"];
    record("l3-cap", st->ok && t["raise_cap"].is_null() && t.value("cap_mode", std::string()) == "nl" &&
                         std::string(field(38).text) == "4" && !field(38).enabled,
           st->detail + "; NL, box off -> raise_cap " + t["raise_cap"].dump() + " (the field keeps '" +
               std::string(field(38).text) + "', greyed)");
    return true;
  });
  reveal_click("l3-force-oop-bet", kForceOopBet);
  add("l3-force-oop-bet", [=] {
    if (!alive()) return true;
    if (tree().get_force_flop() != 1 && waited() < 3) return false;
    st->detail = spot()["tree"].value("force_flop", std::string());
    at(kForceOopCheck);
    return true;
  });
  add("l3-force-flop-other", [=] {
    if (!alive()) return true;
    if (tree().get_force_flop() != 2 && waited() < 3) return false;
    st->detail += " -> " + spot()["tree"].value("force_flop", std::string());
    at(kForceOopCheck);
    return true;
  });
  add("l3-force-flop", [=] {
    if (!alive()) return true;
    if (tree().get_force_flop() != 0 && waited() < 3) return false;
    const std::string ff = spot()["tree"].value("force_flop", std::string());
    st->detail += " -> " + ff;
    record("l3-force-flop", st->detail == "oop_bet -> oop_check_ip_bet -> none",
           "Force OOP Bet, then Force OOP Check / IP Bet (the first turns off), then that one off: " + st->detail);
    return true;
  });
  // More (iSolver): big blind, rake, SPR rules and the per-seat stacks, collapsed by default.
  reveal_click("l3-more", C(ts::kMore));
  add("l3-more", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    const int oop_stack = gs::app::field_index("stack.oop");
    reveal(F(oop_stack));
    return true;
  });
  add("l3-more-check", [=] {
    if (!alive()) return true;
    const int oop_stack = gs::app::field_index("stack.oop");
    if (!in_editor(F(oop_stack)) && waited() < 5) return false;
    record("l3-more", on_screen(F(6)) && on_screen(F(oop_stack)),
           "More (iSolver) opens big blind, rake, the SPR rules and the per-seat stacks (OOP stack '" +
               std::string(field(oop_stack).text) + "')");
    shot(win(), "l3_more.png");
    reveal(C(ts::kMore));
    return true;
  });
  add("l3-more-close", [=] {
    if (!alive()) return true;
    if (!in_editor(C(ts::kMore)) && waited() < 5) return false;
    at(C(ts::kMore));
    at(kSaveConfig);
    return true;
  });
  // Save current parameters -> Library/Trees/<name>.ispot, listed in the Trees column.
  add("l3-config-save-type", [=] {
    if (!alive()) return true;
    if (!tree().get_config_save_open()) {
      if (waited() < 3) return false;
      record("l3-config-save", false, "Save current parameters did not open its sheet");
      return true;
    }
    if (waited() < 1) return false;
    type_into(kConfigName, "gate/l3 tree", false);
    at(kConfigSave);
    return true;
  });
  add("l3-config-save", [=] {
    if (!alive()) return true;
    if (tree().get_config_save_open() && waited() < 3) return false;
    const fs::path f = app->model().library_root() / "Trees" / "gate" / "l3 tree.ispot";
    bool listed = false;
    for (const auto& c : st->T->tree_tab()->configs()) listed |= c.title == "l3 tree" && c.file == f;
    record("l3-config-save", fs::exists(f) && listed && !tree().get_config_save_open(),
           "Save current parameters -> name 'gate/l3 tree' -> " +
               f.lexically_relative(app->model().library_root()).string() + (fs::exists(f) ? "" : " MISSING") +
               (listed ? ", listed under gate in the Trees column" : ", NOT listed"));
    // A file that appears outside the app (another window, the Finder) is listed once the tab is shown again.
    std::error_code ec;
    fs::copy_file(f, f.parent_path() / "l3 outside.ispot", fs::copy_options::overwrite_existing, ec);
    st->T->command("view.tab.browser");
    return true;
  });
  add("l3-trees-rescan-back", [=] {
    if (!alive()) return true;
    if (st->T->tab() != gs::app::Tab::kBrowser && waited() < 5) return false;
    if (waited() < 1) return false;  // one tick with the tab hidden
    st->T->command("view.tab.tree");
    return true;
  });
  add("l3-trees-rescan", [=] {
    if (!alive()) return true;
    bool listed = false;
    for (const auto& c : st->T->tree_tab()->configs()) listed |= c.title == "l3 outside";
    if (!listed && waited() < 5) return false;
    record("l3-trees-rescan", listed && st->T->tab() == gs::app::Tab::kTree,
           std::string("a spot file copied into Trees/gate outside the app -> ") +
               (listed ? "listed when the tab is shown again" : "NOT listed after the tab came back"));
    // Back to the top of the parameters column for the U3 steps.
    const auto e = editor();
    const slint::LogicalPosition p(slint::Point<float>{e.cx(), e.cy()});
    win().dispatch_pointer_move_event(p);
    win().dispatch_pointer_scroll_event(p, 0, 20000);
    win().dispatch_pointer_exit_event();
    return true;
  });
  add("u3-tab", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    const auto m = st->T->window()->get_tree_probe();
    int visible = 0;
    for (int i : {kOopField, kIpField, kBoardField, kPotField, kBuild, kGo, kStop, kOopEdit, kPick, kSaveConfig,
                  kCalc, kMaxIter, kAccuracy})
      visible += on_screen(i);
    record("u3-tab", st->T->tab() == gs::app::Tab::kTree && m && m->row_count() >= 33 && visible == 13 &&
                         field(0).text.size() > 10 && std::string(field(2).text) == "QsJh2h",
           "Tab 1 spot editor: " + std::to_string(visible) + "/13 probed controls on screen, OOP range '" +
               std::string(field(0).text).substr(0, 24) + "…', board '" + std::string(field(2).text) + "', " +
               std::to_string(tree().get_fields()->row_count()) + " fields");
    shot(win(), "u3_tree_tab.png");
    events->clear();
    // An invalid range token, typed into the OOP field.
    type_into(kOopField, "AA,KQx", false);
    return true;
  });
  add("u3-range-invalid", [=] {
    if (!alive()) return true;
    const auto f = field(0);
    if (!st->range_invalid_refused) {
      const std::string doc_range = spot()["seats"][0].value("range", std::string());
      const bool blocked =
          !st->T->window()->get_can_build() && std::string(tree().get_blocked_text()).find("OOP") != std::string::npos;
      events->clear();
      st->T->command("tree.build");  // the menu's Build Tree is refused with the reason
      st->ok = f.state == 3 && std::string(f.message).find("KQx") != std::string::npos && doc_range != "AA,KQx" &&
               blocked && saw("tree-build-blocked") && st->T->job().state() == gs::api::JobState::kEmpty;
      st->detail = "typed 'AA,KQx' -> red field, engine message '" + std::string(f.message) +
                   "', the document keeps its range, Build disabled and refused ('" +
                   std::string(tree().get_blocked_text()) + "')";
      st->range_invalid_refused = true;
      st->range_invalid_stayed_blocked = !st->T->window()->get_can_build();
      return false;
    }
    st->range_invalid_stayed_blocked &= !st->T->window()->get_can_build();
    if (waited() < 5) return false;
    record("u3-range-invalid", st->ok && st->range_invalid_stayed_blocked && !st->T->window()->get_can_build(),
           st->detail + "; can-build stayed false for " + std::to_string(waited()) + " ticks (now " +
               (st->T->window()->get_can_build() ? "true" : "false") + ")");
    shot(win(), "u3_range_error.png");
    // Fix it: Backspace the bad token, type a good one, Return.
    for (int i = 0; i < 3; ++i) press(win(), u8(kc::Backspace));
    type(win(), "KQs");
    press(win(), u8(kc::Return));
    return true;
  });
  add("u3-range-field", [=] {
    if (!alive()) return true;
    const auto f = field(0);
    const std::string doc_range = spot()["seats"][0].value("range", std::string());
    const std::string caption(tree().get_seats()->row_data(0)->grid.caption);
    record("u3-range-field",
           doc_range == "AA,KQs" && f.state == 0 && std::string(f.summary).find("combos") != std::string::npos &&
               caption == std::string(f.summary) && st->T->window()->get_can_build() && st->T->dirty(),
           "fixed to 'AA,KQs' + Return -> document range '" + doc_range + "', summary '" + std::string(f.summary) +
               "', preview grid caption '" + caption + "', Build enabled, window Edited");
    unfocus();
    return true;
  });
  add("u3-undo", [=] {
    if (!alive()) return true;
    const std::string title = st->T->menus().title("edit.undo");
    chord(win(), find_shell_command("edit.undo")->shortcut);
    const std::string after = spot()["seats"][0].value("range", std::string());
    record("u3-undo",
           title == "Undo Edit OOP Range" && after.starts_with("99-22") && std::string(field(0).text) == after,
           "Edit ▸ '" + title + "' through ⌘Z/Ctrl+Z: the whole typing burst is one step; the field shows the "
           "document's range again ('" + after.substr(0, 20) + "…')");
    chord(win(), find_shell_command("edit.redo")->shortcut);
    // The board, typed.
    type_into(kBoardField, "td 9d 4c", true);
    return true;
  });
  add("u3-board-field", [=] {
    if (!alive()) return true;
    unfocus();
    const auto s = spot();
    const auto slot = tree().get_board_slots()->row_data(0);
    const auto td = gs::app::parse_card("Td");
    record("u3-board-field",
           s["start"].value("board", std::string()) == "Td9d4c" && std::string(field(2).text) == "Td9d4c" && slot &&
               td && slot->card == *td && spot()["seats"][0].value("range", std::string()) == "AA,KQs",
           "typed 'td 9d 4c' + Return -> board '" + s["start"].value("board", std::string()) +
               "' (normalized in the field once it lost focus), board slots redrawn; Redo restored 'AA,KQs'");
    at(kPick);
    return true;
  });
  add("u3-board-picker", [=] {
    if (!alive()) return true;
    if (!tree().get_picker_open()) {
      if (waited() < 3) return false;
      record("u3-board-picker", false, "select… did not open the picker");
      return true;
    }
    // Card centres from the CardPicker's geometry (components/card_picker.slint).
    const float px = probe(kPickerBox), py = probe(kPickerBox + 1), pw = probe(kPickerBox + 2), ph = probe(kPickerBox + 3);
    const float cw = (pw - 12 - 18 - 36) / 13, rh = (ph - 22 - 16 - 22 - 9) / 4;
    auto card_at = [&](const char* name) {
      const int c = *gs::app::parse_card(name);
      const int pcol = 12 - c / 4, prow = 3 - c % 4;
      click(win(), px + 6 + 18 + float(pcol) * (cw + 3) + cw / 2, py + 22 + 16 + float(prow) * (rh + 3) + rh / 2);
    };
    for (const char* c : {"Td", "9d", "4c", "Ah", "Kh", "7s", "2c"}) card_at(c);  // the old flop off, a turn on
    shot(win(), "u3_board_picker.png");
    st->detail = std::string(tree().get_picker_text());
    at(kPickerOk);
    return true;
  });
  add("u3-board-picker-check", [=] {
    if (!alive()) return true;
    const auto s = spot();
    record("u3-board-picker",
           st->detail == "AhKh7s2c" && s["start"].value("board", std::string()) == "AhKh7s2c" &&
               s["start"].value("street", std::string()) == "turn" && !tree().get_picker_open(),
           "select… -> 4 x 13 picker: clicked T♦ 9♦ 4♣ off and A♥ K♥ 7♠ 2♣ on -> '" + st->detail +
               "' -> OK -> board " + s["start"].value("board", std::string()) + " (street " +
               s["start"].value("street", std::string()) + ")");
    st->detail = s["tree"]["sizes"]["turn"][1].value("bet", std::string());  // IP's, untouched by OOP's box
    reveal(kTurnOopBet);
    return true;
  });
  add("u3-sizes-type", [=] {
    if (!alive()) return true;
    if (!in_editor(kTurnOopBet)) {
      if (waited() < 5) return false;  // the wheel's scroll
      record("u3-sizes", false, "the flop OOP bet field (y " + std::to_string(int(probe(kTurnOopBet + 1))) +
                                    ") is outside the spot editor's visible area after a wheel turn");
    }
    type_into(kTurnOopBet, "33, 75", false);
    return true;
  });
  add("u3-sizes", [=] {
    if (!alive()) return true;
    const auto s = spot();
    const std::string ip_before = st->detail;
    const std::string oop = s["tree"]["sizes"]["turn"][0].value("bet", std::string());
    const std::string ip = s["tree"]["sizes"]["turn"][1].value("bet", std::string());
    const auto good = field(13);
    type(win(), ", zz");
    const auto bad = field(13);
    std::string tip = std::string(good.tip).substr(0, 40);
    std::replace(tip.begin(), tip.end(), '\n', ' ');  // one line per record
    record("u3-sizes",
           oop == "33, 75" && ip == ip_before && std::string(good.tip).find("Engine form") != std::string::npos &&
               bad.state == 3 && !std::string(bad.message).empty() &&
               spot()["tree"]["sizes"]["turn"][0].value("bet", std::string()) == "33, 75" && !field(9).enabled,
           "turn OOP bet '33, 75' -> OOP '" + oop + "', IP '" + ip + "' (its own box), tooltip '" + tip +
               "…'; then ', zz' -> field '" + std::string(bad.text) +
               "', red: '" + std::string(bad.message) + "', the document keeps '" +
               spot()["tree"]["sizes"]["turn"][0].value("bet", std::string()) + "'; the flop boxes greyed (a turn spot)");
    for (int i = 0; i < 4; ++i) press(win(), u8(kc::Backspace));
    press(win(), u8(kc::Return));
    unfocus();
    reveal(kCopyUp);
    return true;
  });
  // L3: the street boxes' copy buttons: Copy from OOP to IP, one undo step.
  add("l3-copy-sizes-click", [=] {
    if (!alive()) return true;
    if (!in_editor(kCopyUp) && waited() < 5) return false;
    at(kCopyUp);
    return true;
  });
  add("l3-copy-sizes", [=] {
    if (!alive()) return true;
    const auto s = spot();
    const std::string ip = s["tree"]["sizes"]["turn"][1].value("bet", std::string());
    const std::string ip_raise = s["tree"]["sizes"]["river"][1].value("raise", std::string());
    const std::string title = st->T->menus().title("edit.undo");
    record("l3-copy-sizes", ip == "33, 75" && title == "Undo Copy OOP Sizes to IP",
           "Copy from OOP to IP -> IP turn bet '" + ip + "', river raise '" + ip_raise + "'; Edit ▸ '" + title + "'");
    chord(win(), find_shell_command("edit.undo")->shortcut);
    at(kOopEdit);
    return true;
  });
  add("u3-sheet", [=] {
    if (!alive()) return true;
    if (!tree().get_sheet_open()) {
      if (waited() < 3) return false;
      record("u3-sheet", false, "Edit… did not open the range editor");
      return true;
    }
    if (waited() < 1) return false;  // one frame for the sheet's layout
    at(kSheetInvert);
    return true;
  });
  add("u3-sheet-invert", [=] {
    if (!alive()) return true;
    auto* sheet = st->T->tree_tab()->model().sheet();
    st->detail = sheet ? sheet->result() : "";
    at(kSheetUndo);
    return true;
  });
  add("u3-sheet-undo", [=] {
    if (!alive()) return true;
    auto* sheet = st->T->tree_tab()->model().sheet();
    const std::string undone = sheet ? sheet->result() : "";
    const std::string doc = spot()["seats"][0].value("range", std::string());
    record("u3-sheet-invert-undo", sheet && st->detail != doc && api_same_range(undone, doc) && sheet->can_redo(),
           "Edit… -> range editor sheet; Invert -> '" + st->detail.substr(0, 24) + "…'; the sheet's Undo -> '" +
               undone.substr(0, 24) + "' (its own stack, D29; the document's Undo untouched)");
    // Drag from QQ down the diagonal to 99 (classes 28 -> 70).
    const float gx = probe(kSheetGrid), gy = probe(kSheetGrid + 1), gw = probe(kSheetGrid + 2), gh = probe(kSheetGrid + 3);
    const float cw = (gw - 12) / 13, ch = (gh - 12) / 13;
    auto centre = [&](int cls) {
      return std::pair{gx + float(cls % 13) * (cw + 1) + cw / 2, gy + float(cls / 13) * (ch + 1) + ch / 2};
    };
    const auto [x0, y0] = centre(2 * 13 + 2);
    const auto [x1, y1] = centre(5 * 13 + 5);
    drag(win(), x0, y0, x1, y1);
    return true;
  });
  add("u3-sheet-paint", [=] {
    if (!alive()) return true;
    auto* sheet = st->T->tree_tab()->model().sheet();
    const std::string painted = sheet ? sheet->result() : "";
    st->detail = painted;
    record("u3-sheet-paint",
           sheet && painted.find("QQ") != std::string::npos &&
               (painted.find("99") != std::string::npos || painted.find("9s9h") != std::string::npos) &&
               sheet->undo_title() == "Undo Paint" && std::string(tree().get_sheet_text()) == painted,
           "drag QQ -> 99 on the sheet's grid (one stroke = one undo step) -> '" + painted.substr(0, 40) +
               "', the text box follows; caption '" + std::string(tree().get_sheet_grid().caption) + "'");
    shot(win(), "u3_range_sheet.png");
    at(kSheetOk);
    return true;
  });
  add("u3-sheet-ok", [=] {
    if (!alive()) return true;
    const std::string r = spot()["seats"][0].value("range", std::string());
    record("u3-sheet-ok",
           !tree().get_sheet_open() && r == st->detail && st->T->menus().title("edit.undo") == "Undo Edit OOP Range",
           "OK -> the document's OOP range is the sheet's ('" + r.substr(0, 30) + "…'), one undo step '" +
               st->T->menus().title("edit.undo") + "'");
    at(kOopSave);
    return true;
  });
  add("u3-save-range", [=] {
    if (!alive()) return true;
    if (!tree().get_save_open()) {
      if (waited() < 3) return false;
      record("u3-save-range", false, "Save… did not open");
      return true;
    }
    type_into(kSaveName, "gate/u3 oop", false);
    at(kSaveButton);
    return true;
  });
  add("u3-save-range-check", [=] {
    if (!alive()) return true;
    const fs::path f = app->model().library_root() / "Ranges" / "gate" / "u3 oop.txt";
    const auto text = gs::app::load_range_file(f);
    record("u3-save-range", text && *text == spot()["seats"][0].value("range", std::string()) && !tree().get_save_open(),
           "Save… -> name 'gate/u3 oop' -> " + f.lexically_relative(app->model().library_root()).string() +
               (text ? " (" + std::to_string(text->size()) + " characters)" : " missing"));
    at(kOopSave);  // the same name again: Save… asks before replacing the file
    return true;
  });
  add("u3-save-exists", [=] {
    if (!alive()) return true;
    if (!tree().get_save_open()) {
      if (waited() < 3) return false;
      record("u3-save-exists", false, "Save… did not open again");
      return true;
    }
    events->clear();
    type_into(kSaveName, "gate/u3 oop", false);
    at(kSaveButton);
    return true;
  });
  add("u3-save-replace", [=] {
    if (!alive()) return true;
    if (waited() < 4) return false;  // a second click at once would be a double click
    st->ok = saw("tree-save-exists") && tree().get_save_open() && tree().get_save_replace() &&
             std::string(tree().get_save_message()).find("exists") != std::string::npos;
    st->detail = std::string(tree().get_save_message());
    at(kSaveButton);  // now "Replace"
    return true;
  });
  add("u3-save-exists-check", [=] {
    if (!alive()) return true;
    record("u3-save-exists", st->ok && !tree().get_save_open() && saw("tree-save:u3 oop.txt"),
           "Save… with the name of an existing range -> kept open: '" + st->detail +
               "', the button reads Replace; a second click replaces the file");
    // A second range in the library, then Load ▾.
    gs::app::save_range_file(app->model().library_root(), "gate/u3 pairs", "22+");
    at(kOopLoad);
    return true;
  });
  add("u3-load-range", [=] {
    if (!alive()) return true;
    if (!tree().get_load_open()) {
      if (waited() < 3) return false;
      record("u3-load-range", false, "Load ▾ did not open");
      return true;
    }
    const auto nodes = tree().get_load_nodes();
    int row = -1;
    for (size_t i = 0; i < nodes->row_count(); ++i)
      if (std::string(nodes->row_data(i)->title) == "u3 pairs") row = int(i);
    if (row < 0) {
      record("u3-load-range", false, "'gate/u3 pairs' is not in the list");
      return true;
    }
    click(win(), probe(kLoadList) + 40, probe(kLoadList + 1) + float(row) * probe(kLoadList + 2) + probe(kLoadList + 2) / 2);
    return true;
  });
  add("u3-load-range-check", [=] {
    if (!alive()) return true;
    const std::string r = spot()["seats"][0].value("range", std::string());
    record("u3-load-range", r == "22+" && !tree().get_load_open() && std::string(field(0).text) == "22+",
           "Load ▾ -> Ranges folder list (subfolder 'gate') -> 'u3 pairs' -> OOP range '" + r + "' (one undo step)");
    at(kOopEdit);  // L4: the range editor frame next
    return true;
  });
  // ---- L4 (ui_layout_plan.md §3.4): the range editor frame, by pointer: Select All, the Selection menu's
  // Select None, a file of the Ranges list into the editor, the weight's +, the hovered class's combo tiles,
  // Save current range, From clipboard, Cancel; then the editor and the other overlays in both themes.
  add("l4-sheet", [=] {
    if (!alive()) return true;
    if (!tree().get_sheet_open()) {
      if (waited() < 3) return false;
      record("l4-sheet", false, "Edit… did not open the range editor");
      return true;
    }
    if (waited() < 1) return false;  // one frame for the sheet's layout
    st->l4_was_dark = st->T->window()->global<ThemeState>().get_id() == ThemeId::Dark;
    theme(false);
    bool probes = true;
    for (int i : {kSheetRanges, kSheetSaveCurrent, kSheetFromClip, kSheetAll, kSheetMenuSelect, kSheetTiles,
                  kSheetWeightPlus, kSheetMenuView})
      probes = probes && on_screen(i);
    const bool hidden_ok = tree().get_tree_editor_available() && tree().get_sheet_menus()->row_count() == 6 &&
                           tree().get_sheet_has_presets() && tree().get_sheet_has_arithmetic() &&
                           tree().get_sheet_has_suits() && tree().get_sheet_has_hand_orders() &&
                           tree().get_sheet_has_swap();
    record("uihide-tree-and-range", hidden_ok,
           "Tree tab Preview Tree / Extra lines Edit enabled (U9); Range editor shows all 6 menus and U6 controls");
    st->ok = probes && probe(kSheetMenuItem) < 0;
    st->detail = probes ? "frame controls on screen" : "a frame control is OFF screen";
    at(kSheetAll);
    return true;
  });
  add("l4-sheet-all", [=] {
    if (!alive()) return true;
    auto* sheet = st->T->tree_tab()->model().sheet();
    const bool all = sheet && sheet->undo_title() == "Undo Select All" && !sheet->result().empty();
    st->ok = st->ok && all;
    st->detail += std::string("; Select All ") + (all ? "-> every combo" : "FAILED");
    at(kSheetMenuSelect);
    return true;
  });
  add("l4-sheet-menu", [=] {
    if (!alive()) return true;
    if (probe(kSheetMenuItem) < 0) {
      if (waited() < 3) return false;
      st->ok = false;
      st->detail += "; Selection ▾ did not open";
      return true;
    }
    shot(win(), "l4_range_editor_menu_light.png");
    click(win(), probe(kSheetMenuItem), probe(kSheetMenuItem + 1) + probe(kSheetMenuRowH));  // the second item
    return true;
  });
  add("l4-sheet-menu-check", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    const bool none = sheet && sheet->result().empty() && sheet->undo_title() == "Undo Clear" && probe(kSheetMenuItem) < 0;
    st->ok = st->ok && none;
    st->detail += std::string("; Selection ▾ ▸ Select None ") + (none ? "-> empty, menu closed" : "FAILED");
    record("l4-sheet-select", st->ok, st->detail);
    // The Ranges list: 'gate/u3 oop' into the editor.
    const auto nodes = tree().get_load_nodes();
    int row = -1;
    for (size_t i = 0; i < nodes->row_count(); ++i)
      if (std::string(nodes->row_data(i)->title) == "u3 oop") row = int(i);
    st->detail = std::to_string(row);
    if (row >= 0)
      click(win(), probe(kSheetRanges) + 40, probe(kSheetRanges + 1) + float(row) * probe(kSheetRanges + 2) + probe(kSheetRanges + 2) / 2);
    return true;
  });
  add("l4-sheet-ranges", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    const auto file = gs::app::load_range_file(app->model().library_root() / "Ranges" / "gate" / "u3 oop.txt");
    const bool loaded = sheet && file && api_same_range(sheet->result(), *file) && saw("tree-sheet-range:u3 oop.txt") &&
                        std::string(tree().get_sheet_text()) == sheet->result() && sheet->undo_title() == "Undo Load Range" &&
                        spot()["seats"][0].value("range", std::string()) == "22+";
    record("l4-sheet-ranges", loaded,
           "the editor's Ranges list (row " + st->detail + ") 'u3 oop' -> into the editor ('" +
               (sheet ? sheet->result().substr(0, 24) : std::string()) + "…', the text box shows it; one undo step); the document's range unchanged until OK");
    tree().invoke_sheet_brush_changed(0.5f);  // as the 50 preset: + then has room to move
    return true;
  });
  add("l4-sheet-weight-plus", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    st->l4_brush = tree().get_sheet_brush();
    at(kSheetWeightPlus);
    return true;
  });
  add("l4-sheet-weight", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    const float b = tree().get_sheet_brush();
    const float want = std::min(1.0f, std::round((st->l4_brush + 0.05f) * 100) / 100);
    st->ok = std::abs(b - want) < 1e-4f;
    st->detail = "weight for selection + -> " + std::to_string(st->l4_brush).substr(0, 4) + " -> " + std::to_string(b).substr(0, 4);
    // Hover AA (class 0): its six combo tiles.
    const float gx = probe(kSheetGrid), gy = probe(kSheetGrid + 1), gw = probe(kSheetGrid + 2);
    const float cw = (gw - 12) / 13;
    win().dispatch_pointer_move_event(slint::LogicalPosition(slint::Point<float>{gx + cw / 2, gy + cw / 2}));
    return true;
  });
  add("l4-sheet-tiles", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;  // the hover's change handler, then the tiles' push
    // Every combo at once in the app core's grid (a pair: 3 x 2), no pager.
    const auto tiles = tree().get_sheet_tiles();
    const gs::app::TileGrid g = gs::app::tile_grid(6);
    const bool ok = tiles->row_count() == 6 && std::string(tree().get_sheet_tiles_title()) == "AA" &&
                    tree().get_sheet_tile_columns() == g.columns && tree().get_sheet_tile_rows() == g.rows;
    record("l4-sheet-weight-tiles", st->ok && ok,
           st->detail + "; hover AA -> " + std::to_string(tiles->row_count()) + " combo tiles ('" +
               std::string(tree().get_sheet_tiles_title()) + "') in " +
               std::to_string(tree().get_sheet_tile_columns()) + " x " +
               std::to_string(tree().get_sheet_tile_rows()));
    shot_light("l4_range_editor");
    return true;
  });
  // Hovers the grid cell of class `name` (the grid's rows and columns: the class matrix).
  auto hover_class = [=](const std::string& name) {
    int cls = 0;
    for (int k = 0; k < gs::app::kNumClasses; ++k)
      if (gs::app::class_table()[size_t(k)].name == name) cls = k;
    const float gx = probe(kSheetGrid), gy = probe(kSheetGrid + 1), gw = probe(kSheetGrid + 2);
    const float cell = gw / float(gs::app::kGridSize);
    win().dispatch_pointer_move_event(
        slint::LogicalPosition(slint::Point<float>{gx + (float(cls % gs::app::kGridSize) + 0.5f) * cell,
                                                   gy + (float(cls / gs::app::kGridSize) + 0.5f) * cell}));
  };
  // The tiles of `name` in the app core's grid and the Browser's tile order (tile_slot): `first` the first
  // tile's cards, `second` the second's.
  auto sheet_tiles_ok = [=](const std::string& name, const std::string& first, const std::string& second,
                            std::string* detail) {
    const auto tiles = tree().get_sheet_tiles();
    const int n = int(tiles->row_count());
    const gs::app::TileGrid g = gs::app::tile_grid(n);
    std::string order;
    for (int i = 0; i < n && i < 4; ++i)
      order += (i ? " " : "") + std::string(tiles->row_data(size_t(i))->name);
    *detail = "hover " + name + " -> " + std::to_string(n) + " tiles ('" +
              std::string(tree().get_sheet_tiles_title()) + "') in " +
              std::to_string(tree().get_sheet_tile_columns()) + " x " +
              std::to_string(tree().get_sheet_tile_rows()) + ", first " + order;
    return n >= 2 && std::string(tree().get_sheet_tiles_title()) == name &&
           tree().get_sheet_tile_columns() == g.columns && tree().get_sheet_tile_rows() == g.rows &&
           std::string(tiles->row_data(0)->name) == first && std::string(tiles->row_data(1)->name) == second;
  };
  add("l4-sheet-dark", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    shot_dark("l4_range_editor");
    hover_class("AKs");
    return true;
  });
  // A suited class (2 x 2) and an offsuit one (3 x 4, a row per suit of the ace), both themes.
  add("l4-sheet-tiles-suited", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    std::string d;
    const bool ok = sheet_tiles_ok("AKs", "AsKs", "AhKh", &d) && tree().get_sheet_tiles()->row_count() == 4;
    record("l4-sheet-tiles-suited", ok, d);
    shot_light("l4_range_editor_suited");
    return true;
  });
  add("l4-sheet-tiles-suited-dark", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    shot_dark("l4_range_editor_suited");
    hover_class("AKo");
    return true;
  });
  add("l4-sheet-tiles-offsuit", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    std::string d;
    const bool ok = sheet_tiles_ok("AKo", "AsKh", "AsKd", &d) && tree().get_sheet_tiles()->row_count() == 12;
    record("l4-sheet-tiles-offsuit", ok, d);
    shot_light("l4_range_editor_offsuit");
    return true;
  });
  add("l4-sheet-tiles-offsuit-dark", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    shot_dark("l4_range_editor_offsuit");
    win().dispatch_pointer_exit_event();
    at(kSheetSaveCurrent);
    return true;
  });
  add("l4-sheet-save", [=] {
    if (!alive()) return true;
    if (!tree().get_save_open()) {
      if (waited() < 3) return false;
      record("l4-sheet-save", false, "Save current range did not open the name sheet");
      return true;
    }
    if (waited() < 1) return false;
    type_into(kSaveName, "gate/l4 editor", false);
    at(kSaveButton);
    return true;
  });
  add("l4-sheet-save-check", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    const auto text = gs::app::load_range_file(app->model().library_root() / "Ranges" / "gate" / "l4 editor.txt");
    record("l4-sheet-save", sheet && text && api_same_range(*text, sheet->result()) && !tree().get_save_open(),
           "Save current range -> 'gate/l4 editor' holds the editor's range (" +
               (text ? std::to_string(text->size()) + " characters" : std::string("missing")) + "), the editor stays open");
    st->l4_copied = sheet ? sheet->result() : "";
    at(kSheetMenuView);  // open View ▾; one click on Copy / Paste ▾ then switches menus
    return true;
  });
  add("l4-sheet-menu-switch", [=] {
    if (!alive()) return true;
    if (probe(kSheetMenuItem) < 0) {
      if (waited() < 3) return false;
      record("l4-sheet-menu-switch", false, "View ▾ did not open");
      return true;
    }
    st->l4_menu_x = probe(kSheetMenuItem);
    at(kSheetMenuCopy);
    return true;
  });
  add("l4-sheet-copy-item", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    const bool switched = probe(kSheetMenuItem) >= 0 && std::abs(probe(kSheetMenuItem) - st->l4_menu_x) > 1;
    record("l4-sheet-menu-switch", switched,
           std::string("View ▾ open, one click on Copy / Paste ▾ -> ") +
               (switched ? "Copy / Paste ▾ open" : probe(kSheetMenuItem) < 0 ? "every menu closed" : "View ▾ still open"));
    if (switched) click(win(), probe(kSheetMenuItem), probe(kSheetMenuItem + 1));  // Copy Range, by pointer
    else tree().invoke_action("sheet.copy");                                       // keep the next steps going
    return true;
  });
  add("l4-sheet-copied", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    st->ok = probe(kSheetMenuItem) < 0;  // the choice closed the menu
    at(kSheetGrid + 12);                 // Select: None
    return true;
  });
  add("l4-sheet-clip", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    st->ok = st->ok && sheet && sheet->result().empty();
    events->clear();
    at(kSheetFromClip);
    return true;
  });
  add("l4-sheet-clip-check", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    record("l4-sheet-clipboard",
           st->ok && sheet && saw("tree-sheet-paste:ok") && api_same_range(sheet->result(), st->l4_copied) &&
               std::string(tree().get_sheet_text()) == sheet->result(),
           "Copy / Paste ▾ ▸ Copy Range (pointer), None, From clipboard -> the copied range back ('" +
               st->l4_copied.substr(0, 24) + "…')");
    // ---- U6: full range editor checks (presets, bracket clipboard import, arithmetic, suits + tiles + locks,
    // preflop hand orders + Top-X % / From-To slider, Swap with Cancel & OK).
    tree().invoke_sheet_brush_changed(1.0f);
    at(C(ts::kSheetPresets));
    return true;
  });
  add("u6-presets-pick", [=] {
    if (!alive()) return true;
    if (probe(kSheetMenuItem) < 0) {
      if (waited() < 3) return false;
      record("u6-presets", false, "More presets… dropdown did not open");
      return true;
    }
    shot(win(), "u6_range_presets_light.png");
    // Row 0 = "Add to current range", row 1 = "Pocket Pairs (22+)".
    click(win(), probe(kSheetMenuItem), probe(kSheetMenuItem + 1) + probe(kSheetMenuRowH));
    return true;
  });
  add("u6-presets-add", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    st->ok = sheet && sheet->undo_title() == "Undo Preset: Pocket Pairs (22+)" &&
             gs::app::range_combos(sheet->weights(), sheet->board()) > 60.0;
    tree().invoke_action("sheet.preset.add");
    tree().invoke_sheet_brush_changed(0.5f);
    at(C(ts::kSheetPresets));
    return true;
  });
  add("u6-presets-add-pick", [=] {
    if (!alive()) return true;
    if (probe(kSheetMenuItem) < 0) {
      if (waited() < 3) return false;
      st->ok = false;
      return true;
    }
    // Row 9 = "Suited Aces (A2s+)" (index 8 in presets() + 1 for "Add to current range").
    click(win(), probe(kSheetMenuItem), probe(kSheetMenuItem + 1) + 9.0f * probe(kSheetMenuRowH));
    return true;
  });
  add("u6-presets-check", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    const int c_aa = gs::app::combo_index(*gs::app::parse_card("As"), *gs::app::parse_card("Ad"));
    const int c_aks = gs::app::combo_index(*gs::app::parse_card("As"), *gs::app::parse_card("Ks"));
    const bool added = sheet && sheet->preset_add() && sheet->undo_title() == "Undo Add Preset: Suited Aces (A2s+)" &&
                       sheet->weights()[size_t(c_aa)] > 0.99f &&
                       std::abs(sheet->weights()[size_t(c_aks)] - 0.5f) < 1e-4f;
    record("u6-presets", st->ok && added,
           "More presets… -> Pocket Pairs (replace at 1.0), then Add mode -> Suited Aces at 0.5 (pairs kept + A2s+ added)");
    tree().invoke_action("sheet.preset.add");  // back to Replace mode
    // Clipboard importer with bracket weights: [50]AA,KK[/50],QQ,[25]AKs[/25].
    events->clear();
    st->T->window()->invoke_copy_to_clipboard("[50]AA,KK[/50],QQ,[25]AKs[/25]");
    at(kSheetFromClip);
    return true;
  });
  add("u6-clipboard-brackets", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    const int c_aa = gs::app::combo_index(*gs::app::parse_card("As"), *gs::app::parse_card("Ad"));
    const int c_qq = gs::app::combo_index(*gs::app::parse_card("Qs"), *gs::app::parse_card("Qd"));
    const int c_aks = gs::app::combo_index(*gs::app::parse_card("As"), *gs::app::parse_card("Ks"));
    st->ok = sheet && saw("tree-sheet-paste:ok") &&
             std::abs(sheet->weights()[size_t(c_aa)] - 0.5f) < 1e-4f &&
             std::abs(sheet->weights()[size_t(c_qq)] - 1.0f) < 1e-4f &&
             std::abs(sheet->weights()[size_t(c_aks)] - 0.25f) < 1e-4f;
    // m4: whitespace-only clipboard must be rejected without clearing the current range.
    st->T->window()->invoke_copy_to_clipboard("   \n\t  ");
    at(kSheetFromClip);
    return true;
  });
  add("u6-clipboard-blank-guard", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    const int c_aa = gs::app::combo_index(*gs::app::parse_card("As"), *gs::app::parse_card("Ad"));
    const bool kept = sheet && std::abs(sheet->weights()[size_t(c_aa)] - 0.5f) < 1e-4f;
    record("u6-clipboard-brackets", st->ok && kept,
           "From clipboard '[50]AA,KK[/50],QQ,[25]AKs[/25]' -> AA 0.50, QQ 1.00, AKs 0.25; whitespace paste preserved range ('" +
               (sheet ? sheet->result().substr(0, 32) : std::string()) + "')");
    // Range Arithmetic: +, -, Min, Max against clipboard (with bracket weights too).
    st->T->window()->invoke_copy_to_clipboard("[50]AA[/50],JJ");
    at(C(ts::kSheetArithAdd));
    return true;
  });
  add("u6-arith-sub", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    const int c_aa = gs::app::combo_index(*gs::app::parse_card("As"), *gs::app::parse_card("Ad"));
    const int c_jj = gs::app::combo_index(*gs::app::parse_card("Js"), *gs::app::parse_card("Jd"));
    st->ok = sheet && std::abs(sheet->weights()[size_t(c_aa)] - 1.0f) < 1e-4f &&
             std::abs(sheet->weights()[size_t(c_jj)] - 1.0f) < 1e-4f && sheet->undo_title() == "Undo Add Range";
    st->T->window()->invoke_copy_to_clipboard("QQ:0.4");
    at(C(ts::kSheetArithSub));
    return true;
  });
  add("u6-arith-min", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    const int c_qq = gs::app::combo_index(*gs::app::parse_card("Qs"), *gs::app::parse_card("Qd"));
    st->ok = st->ok && sheet && std::abs(sheet->weights()[size_t(c_qq)] - 0.6f) < 1e-4f &&
             sheet->undo_title() == "Undo Subtract Range";
    st->T->window()->invoke_copy_to_clipboard("AA:0.3,KK:0.9");
    at(C(ts::kSheetArithMin));
    return true;
  });
  add("u6-arith-max", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    const int c_aa = gs::app::combo_index(*gs::app::parse_card("As"), *gs::app::parse_card("Ad"));
    const int c_kk = gs::app::combo_index(*gs::app::parse_card("Ks"), *gs::app::parse_card("Kd"));
    st->ok = st->ok && sheet && std::abs(sheet->weights()[size_t(c_aa)] - 0.3f) < 1e-4f &&
             std::abs(sheet->weights()[size_t(c_kk)] - 0.5f) < 1e-4f && sheet->undo_title() == "Undo Min Range";
    st->T->window()->invoke_copy_to_clipboard("AA:0.8");
    at(C(ts::kSheetArithMax));
    return true;
  });
  add("u6-arith-menu-open", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    const int c_aa = gs::app::combo_index(*gs::app::parse_card("As"), *gs::app::parse_card("Ad"));
    st->ok = st->ok && sheet && std::abs(sheet->weights()[size_t(c_aa)] - 0.8f) < 1e-4f &&
             sheet->undo_title() == "Undo Max Range";
    // n2: also exercise the Range Arithmetic ▾ pull-down menu via pointer (row 2 = Maximum of Both).
    st->T->window()->invoke_copy_to_clipboard("AA:0.9");
    at(C(ts::kSheetMenuArith));
    return true;
  });
  add("u6-arith-menu-pick", [=] {
    if (!alive()) return true;
    if (probe(kSheetMenuItem) < 0) {
      if (waited() < 3) return false;
      st->ok = false;
      return true;
    }
    click(win(), probe(kSheetMenuItem), probe(kSheetMenuItem + 1) + 2.0f * probe(kSheetMenuRowH));
    return true;
  });
  add("u6-arithmetic", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    const int c_aa = gs::app::combo_index(*gs::app::parse_card("As"), *gs::app::parse_card("Ad"));
    const bool ok = st->ok && sheet && std::abs(sheet->weights()[size_t(c_aa)] - 0.9f) < 1e-4f &&
                    sheet->undo_title() == "Undo Max Range";
    record("u6-arithmetic", ok,
           "Range Arithmetic +, −, Min, Max buttons and Range Arithmetic ▾ menu against clipboard (incl. bracket weights)");
    // Suit toggles + interactive combo tiles + pin-to-paint + combo locks.
    at(kSheetGrid + 12);  // Select: None
    tree().invoke_sheet_brush_changed(1.0f);
    return true;
  });
  add("u6-suits-click", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    const auto sr = tree_probe_rect(tree(), ts::kSheetSuitsBox);
    // Row 0, suit 3 (spade): right-most toggle in top row. Shift-click solos spades on 1st card.
    shift_click(win(), sr.x + sr.w * 7.0f / 8.0f, sr.y + sr.h / 4.0f);
    return true;
  });
  add("u6-suits-paint", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    st->ok = sheet && sheet->suits_filtered() && sheet->suit_on(0, 3) && !sheet->suit_on(0, 2);
    // Paint AKo (class row 1, col 0 = index 13).
    const float gx = probe(kSheetGrid), gy = probe(kSheetGrid + 1), gw = probe(kSheetGrid + 2);
    const float cell = gw / 13.0f;
    click(win(), gx + 0.5f * cell, gy + 1.5f * cell);
    return true;
  });
  add("u6-suits-reset-and-pin", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    // Board is AhKh7s2c: AsKd is live & matches spade-first; AdKs is live & does NOT match spade-first.
    const int c_askd = gs::app::combo_index(*gs::app::parse_card("As"), *gs::app::parse_card("Kd"));
    const int c_adks = gs::app::combo_index(*gs::app::parse_card("Ad"), *gs::app::parse_card("Ks"));
    st->ok = st->ok && sheet && sheet->weights()[size_t(c_askd)] > 0.99f && sheet->weights()[size_t(c_adks)] < 0.01f;
    at(C(ts::kSheetSuitsReset));
    // Hover AKs (row 0, col 1 = class 1), then pin it in the next step.
    hover_class("AKs");
    return true;
  });
  add("u6-tiles-pin", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    st->ok = st->ok && sheet && !sheet->suits_filtered();
    at(C(ts::kSheetTilesPin));
    tree().invoke_sheet_brush_changed(0.5f);
    return true;
  });
  add("u6-tiles-edit", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    st->ok = st->ok && sheet && sheet->pinned_class() == 1 && tree().get_sheet_tiles_pinned() &&
             tree().get_sheet_tiles()->row_count() == 4;
    const auto tr = tree_probe_rect(tree(), ts::kSheetTilesBox);
    // Tile 0 of AKs (2 x 2) is AsKs (top-left quarter). Left-click paints 0.5, right-click locks it.
    click(win(), tr.x + tr.w / 4.0f, tr.y + tr.h / 4.0f);
    right_click(win(), tr.x + tr.w / 4.0f, tr.y + tr.h / 4.0f);
    return true;
  });
  add("u6-tiles-lock-clear", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    // Select: None must preserve locked AsKs at 0.5 while erasing unlocked AKo combos.
    at(kSheetGrid + 12);
    return true;
  });
  add("u6-suits-and-tiles", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    const int c_asks = gs::app::combo_index(*gs::app::parse_card("As"), *gs::app::parse_card("Ks"));
    const int c_askd = gs::app::combo_index(*gs::app::parse_card("As"), *gs::app::parse_card("Kd"));
    const bool locked_kept = sheet && sheet->locked_count() == 1 && tree().get_sheet_locked_cells()->row_count() == 1 &&
                             std::abs(sheet->weights()[size_t(c_asks)] - 0.5f) < 1e-4f &&
                             sheet->weights()[size_t(c_askd)] < 0.01f;
    record("u6-suits-and-tiles", st->ok && locked_kept,
           "Suit solo (spades on 1st card) filtered AKo painting, Reset restored all suits, Pin locked AKs tiles, "
           "tile click painted AsKs=0.50, right-click locked AsKs, Select None preserved locked combo");
    // Toggle spades OFF on 1st card before capturing screenshots so the shots show an active suit filter
    // (including the dark-theme unchecked spade contrast fix, m5) alongside pinned + locked AKs tiles.
    const auto sr = tree_probe_rect(tree(), ts::kSheetSuitsBox);
    click(win(), sr.x + sr.w * 7.0f / 8.0f, sr.y + sr.h / 4.0f);
    return true;
  });
  add("u6-suits-and-tiles-shot-light", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    shot_light("u6_range_editor_tiles");
    return true;
  });
  add("u6-suits-and-tiles-dark", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    shot_dark("u6_range_editor_tiles");
    at(C(ts::kSheetSuitsReset));
    tree().invoke_action("sheet.lock.unlock_all");
    tree().invoke_action("sheet.tiles.pin");  // unpin
    tree().invoke_sheet_brush_changed(1.0f);
    // Top-X % slider and Preflop hand orders.
    type_into(C(ts::kSheetTopToField), "20", true);
    return true;
  });
  add("u6-orders-switch", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    const double c20 = sheet ? gs::app::range_combos(sheet->weights(), 0) : 0.0;
    st->ok = sheet && c20 > 260.0 && c20 < 270.0 && tree().get_sheet_hand_orders()->row_count() >= 5;
    // Click row 2 ("Equity vs Random") in the Preflop hand orders tree.
    const auto orr = tree_probe_rect(tree(), ts::kSheetOrdersList);
    const float row_h = probe(kSheetMenuRowH);
    click(win(), orr.x + orr.w / 2.0f, orr.y + 2.0f * row_h + row_h / 2.0f);
    return true;
  });
  add("u6-from-to-enable", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    st->ok = st->ok && sheet && sheet->hand_order_id() == "equity_vs_random";
    at(C(ts::kSheetFromTo));
    return true;
  });
  add("u6-from-to-type", [=] {
    if (!alive()) return true;
    if (!tree().get_sheet_from_to()) {
      if (waited() < 3) return false;
      st->ok = false;
      return true;
    }
    if (waited() < 1) return false;
    type_into(C(ts::kSheetTopFromField), "5", true);
    unfocus();
    return true;
  });
  add("u6-hand-orders-shot", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    const int c_aa = gs::app::combo_index(*gs::app::parse_card("As"), *gs::app::parse_card("Ad"));
    const double slice = sheet ? gs::app::range_combos(sheet->weights(), 0) : 0.0;
    st->ok = st->ok && sheet && tree().get_sheet_from_to() && sheet->weights()[size_t(c_aa)] < 0.01f &&
             slice > 190.0 && slice < 210.0;
    shot_light("u6_range_editor_fromto");
    return true;
  });
  add("u6-hand-orders-shot-dark", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    shot_dark("u6_range_editor_fromto");
    // n2: exercise Preflop orders ▾ menu via pointer -> Copy Current Preflop Order (row 1).
    at(C(ts::kSheetMenuOrders));
    return true;
  });
  add("u6-order-menu-copy", [=] {
    if (!alive()) return true;
    if (probe(kSheetMenuItem) < 0) {
      if (waited() < 3) return false;
      st->ok = false;
      return true;
    }
    click(win(), probe(kSheetMenuItem), probe(kSheetMenuItem + 1) + probe(kSheetMenuRowH));
    return true;
  });
  add("u6-order-menu-save-open", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    const std::string copied_order(st->T->window()->invoke_paste_from_clipboard());
    const int commas = int(std::count(copied_order.begin(), copied_order.end(), ','));
    st->ok = st->ok && commas == 168;
    // Open Preflop orders ▾ again -> Save Current Preflop Order… (row 0).
    at(C(ts::kSheetMenuOrders));
    return true;
  });
  add("u6-order-menu-save-pick", [=] {
    if (!alive()) return true;
    if (probe(kSheetMenuItem) < 0) {
      if (waited() < 3) return false;
      st->ok = false;
      return true;
    }
    click(win(), probe(kSheetMenuItem), probe(kSheetMenuItem + 1));
    return true;
  });
  add("u6-order-save-type", [=] {
    if (!alive()) return true;
    if (!tree().get_save_open()) {
      if (waited() < 3) return false;
      st->ok = false;
      return true;
    }
    if (waited() < 1) return false;
    type_into(kSaveName, "gate/u6 order", false);
    at(kSaveButton);
    return true;
  });
  add("u6-hand-orders-check", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    const fs::path f = app->model().library_root() / "PreflopOrders" / "gate" / "u6 order.txt";
    bool listed_selected = false;
    const auto ord_rows = tree().get_sheet_hand_orders();
    for (size_t i = 0; i < ord_rows->row_count(); ++i) {
      const auto r = ord_rows->row_data(i);
      if (r && std::string(r->title) == "u6 order" && r->selected) listed_selected = true;
    }
    const bool title_ok = std::string(tree().get_sheet_order_title()) == "u6 order";
    tree().invoke_action("sheet.order.reset");
    auto* sheet = st->T->tree_tab()->model().sheet();
    const bool reset_ok = sheet && sheet->hand_order_id() == "default";
    record("u6-hand-orders-and-top-pct",
           st->ok && fs::exists(f) && listed_selected && title_ok && reset_ok && !tree().get_save_open(),
           "Top 20% -> Equity vs Random -> From-To 5%-20% (AA excluded) -> Preflop orders ▾ Copy (169 classes) -> "
           "Preflop orders ▾ Save 'gate/u6 order' (listed & selected) -> Reset to Default");
    // Swap with the other seat inside the editor, then Cancel (must leave document untouched).
    st->u6_ip_before = spot()["seats"][1].value("range", std::string());
    at(C(ts::kSheetSwap));
    return true;
  });
  add("u6-swap-cancel-click", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    auto* sheet = st->T->tree_tab()->model().sheet();
    st->ok = sheet && sheet->other_changed() && api_same_range(sheet->result(), st->u6_ip_before);
    at(kSheetGrid + 14);  // Cancel
    return true;
  });
  add("l4-sheet-cancel", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    record("l4-sheet-cancel", !tree().get_sheet_open() && spot()["seats"][0].value("range", std::string()) == "22+",
           "Cancel -> the editor closes, the document's OOP range is still '22+'");
    // Re-open OOP editor, Swap with IP, and click OK -> both seats swap atomically; Undo restores both.
    at(kOopEdit);
    return true;
  });
  add("u6-swap-ok-click", [=] {
    if (!alive()) return true;
    if (!tree().get_sheet_open()) {
      if (waited() < 3) return false;
      record("u6-swap", false, "Edit… did not reopen range editor for Swap OK check");
      return true;
    }
    if (waited() < 1) return false;
    at(C(ts::kSheetSwap));
    return true;
  });
  add("u6-swap-commit", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    at(kSheetOk);
    return true;
  });
  add("u6-swap", [=] {
    if (!alive()) return true;
    if (waited() < 1) return false;
    const std::string oop_after = spot()["seats"][0].value("range", std::string());
    const std::string ip_after = spot()["seats"][1].value("range", std::string());
    const std::string undo_t = st->T->menus().title("edit.undo");
    const bool swapped = !tree().get_sheet_open() && api_same_range(oop_after, st->u6_ip_before) &&
                         api_same_range(ip_after, "22+") && undo_t == "Undo Edit & Swap Ranges";
    chord(win(), find_shell_command("edit.undo")->shortcut);
    const bool restored = spot()["seats"][0].value("range", std::string()) == "22+" &&
                          api_same_range(spot()["seats"][1].value("range", std::string()), st->u6_ip_before);
    record("u6-swap", st->ok && swapped && restored,
           "Swap + Cancel left document untouched; Swap + OK exchanged OOP and IP in one step ('" + undo_t +
               "'); ⌘Z restored both");
    at(kPick);
    return true;
  });
  // The board picker, Load ▾ and Save… in both themes.
  auto overlay_pair = [=](const std::string& name, std::function<bool()> is_open, std::function<void()> open_next,
                          std::string close_action) {
    add("l4-" + name + "-light", [=] {
      if (!alive()) return true;
      if (!is_open()) {
        if (waited() < 3) return false;
        record("l4-overlay-themes", false, name + " did not open");
        return true;
      }
      if (waited() < 2) return false;
      shot_light("l4_" + name);
      return true;
    });
    add("l4-" + name + "-dark", [=] {
      if (!alive()) return true;
      if (waited() < 2) return false;
      shot_dark("l4_" + name);
      tree().invoke_action(slint::SharedString(close_action));
      return true;
    });
    add("l4-" + name + "-closed", [=] {
      if (!alive()) return true;
      if (is_open()) {
        if (waited() < 3) return false;
        record("l4-overlay-themes", false, name + " did not close");
      }
      open_next();
      return true;
    });
  };
  overlay_pair("board_picker", [=] { return tree().get_picker_open(); }, [=] { at(kOopLoad); }, "picker.cancel");
  overlay_pair("load_ranges", [=] { return tree().get_load_open(); }, [=] { at(kOopSave); }, "load.cancel");
  overlay_pair("save_range", [=] { return tree().get_save_open(); }, [] {}, "save.cancel");
  add("l4-overlays", [=] {
    if (!alive()) return true;
    theme(st->l4_was_dark);
    record("l4-overlay-themes", !tree().get_picker_open() && !tree().get_load_open() && !tree().get_save_open(),
           "board picker, Load ▾ and Save… in light and dark (l4_{board_picker,load_ranges,save_range}_{light,dark}.png)");
    // Templates (L3: the Trees list's Templates folder): the built-in 3-bet pot keeps the board.
    st->detail = "-1";
    const auto& rows = st->T->tree_tab()->configs();
    for (size_t i = 0; i < rows.size(); ++i)
      if (rows[i].title == "3-bet pot SB vs BTN 100bb" && rows[i].depth == 1) st->detail = std::to_string(i);
    if (st->detail != "-1") at(C(ts::kConfig0 + std::stoi(st->detail)));
    return true;
  });
  add("u3-template", [=] {
    if (!alive()) return true;
    const auto s = spot();
    const bool applied = s["seats"][0].value("id", std::string()) == "SB" &&
                         s["start"].value("board", std::string()) == "AhKh7s2c" && std::string(field(0).text).starts_with("QQ+");
    const std::string title = st->T->menus().title("edit.undo");
    chord(win(), find_shell_command("edit.undo")->shortcut);
    const bool undone = spot()["seats"][0].value("id", std::string()) == "BB";
    record("u3-template", applied && undone && title == "Undo Load Tree Configuration",
           "Trees list ▸ Templates ▸ '3-bet pot SB vs BTN 100bb' (row " + st->detail + ") -> seats SB/BTN, pot " +
               s["start"]["pot"].dump() + ", board kept (" + s["start"].value("board", std::string()) + "); Edit ▸ '" +
               title + "' takes it back");
    // The same with "load only the betting structure": ranges, seats and pot stay.
    st->ok = false;
    at(kTreeOnly);
    return true;
  });
  add("l3-tree-only-load", [=] {
    if (!alive()) return true;
    if (!tree().get_tree_only()) {
      if (waited() < 3) return false;
      record("l3-tree-only", false, "the betting-structure-only box did not turn on");
      return true;
    }
    if (st->detail != "-1") at(C(ts::kConfig0 + std::stoi(st->detail)));
    return true;
  });
  add("l3-tree-only", [=] {
    if (!alive()) return true;
    const auto s = spot();
    const std::string title = st->T->menus().title("edit.undo");
    const bool kept = s["seats"][0].value("id", std::string()) == "BB" && s["seats"][0].value("range", std::string()) == "22+" &&
                      s["start"].value("board", std::string()) == "AhKh7s2c";
    record("l3-tree-only", kept && title == "Undo Load Betting Structure",
           "betting structure only on, the same template -> seats " + s["seats"][0].value("id", std::string()) +
               ", OOP range '" + s["seats"][0].value("range", std::string()) + "' and the board kept, pot " +
               s["start"]["pot"].dump() + ", turn sizes '" + s["tree"]["sizes"]["turn"][0].value("bet", std::string()) +
               "'; Edit ▸ '" + title + "'");
    chord(win(), find_shell_command("edit.undo")->shortcut);
    at(kTreeOnly);  // off again
    return true;
  });
  add("l3-tree-only-off", [=] {
    if (!alive()) return true;
    if (tree().get_tree_only() && waited() < 3) return false;
    at(kCopyJson);
    return true;
  });
  add("u3-config", [=] {
    if (!alive()) return true;
    const std::string copied(st->T->window()->invoke_paste_from_clipboard());
    const auto j = json::parse(copied, nullptr, false);
    st->ok = j.is_object() && j.value("schema", std::string()) == "gs.spot/2";
    type_into(kPotField, "60", true);
    unfocus();
    st->detail = spot()["start"]["pot"].dump();
    at(kPaste);
    return true;
  });
  add("u3-config-check", [=] {
    if (!alive()) return true;
    const std::string pot = spot()["start"]["pot"].dump();
    record("u3-config", st->ok && st->detail == "60" && pot == "55" && saw("tree-paste:ok"),
           "Copy JSON -> clipboard gs.spot/2; pot typed 60; Paste -> the copied setup again (pot " + pot + ")");
    return true;
  });
  add("u3-swap", [=] {
    if (!alive()) return true;
    st->detail = spot()["seats"][0].value("range", std::string());
    at(kSwap);
    return true;
  });
  add("u3-swap-back", [=] {
    if (!alive()) return true;
    if (waited() < 4) return false;  // a second click at once would be a double click
    const std::string bb = spot()["seats"][0].value("range", std::string());
    st->ok = st->detail == "22+" && bb.starts_with("22+,A2s+");  // OOP now holds IP's range
    st->detail = bb;
    at(kSwap);
    return true;
  });
  add("u3-swap-check", [=] {
    if (!alive()) return true;
    const std::string bb = spot()["seats"][0].value("range", std::string());
    int clicks = 0;
    for (const auto& e : *events) clicks += e == "tree-action:swap";
    record("u3-swap", st->ok && bb == "22+", "Swap exchanges the two ranges (OOP became '" + st->detail.substr(0, 16) +
                                                 "…', IP '22+'); again swaps them back ('" + bb + "'; " + std::to_string(clicks) + " clicks)");
    return true;
  });
  add("u3-estimate", [=] {
    if (!alive()) return true;
    const int state = tree().get_est_state();
    const auto& est = st->T->tree_tab()->model().estimator();
    if (state < 2 && waited() < 30) return false;  // the worker answers within a few ticks
    if (state < 2) {
      record("u3-estimate", false, "no estimate: state " + std::to_string(state) + ", answered " +
                                       std::to_string(est.answered()) + ", waiting " + std::to_string(est.waiting()) +
                                       ", running " + std::to_string(est.running()) + ", headline '" +
                                       std::string(tree().get_est_headline()) + "'");
      return true;
    }
    std::string rows;
    const auto m = tree().get_est_rows();
    for (size_t i = 0; i < m->row_count(); ++i)
      rows += (rows.empty() ? "" : "; ") + std::string(m->row_data(i)->label) + " " + std::string(m->row_data(i)->value);
    record("u3-estimate", (state == 2 || state == 3) && m->row_count() >= 3,
           "Tree block (gs::api::estimate on a worker, 150 ms debounce): '" + std::string(tree().get_est_headline()) +
               "': " + rows);
    at(kEstimate);
    return true;
  }, 40);
  add("l3-estimate-sheet", [=] {
    if (!alive()) return true;
    if (!tree().get_estimate_open()) {
      if (waited() < 3) return false;
      record("l3-estimate-sheet", false, "Estimate tree size did not open its sheet");
      return true;
    }
    if (waited() < 1) return false;  // one frame for the sheet's layout
    shot(win(), "l3_estimate.png");
    at(kEstimateOk);
    return true;
  });
  add("l3-estimate-sheet-close", [=] {
    if (!alive()) return true;
    record("l3-estimate-sheet", !tree().get_estimate_open(),
           "Estimate tree size -> the sheet ('" + std::string(tree().get_est_headline()) + "', " +
               std::to_string(tree().get_est_rows()->row_count()) + " rows); OK closes it");
    // Stop after N seconds: the box, then the field -> the next Go's targets.max_seconds.
    at(kMaxSecondsBox);
    return true;
  });
  add("l3-max-seconds-type", [=] {
    if (!alive()) return true;
    if (!tree().get_max_seconds_on()) {
      if (waited() < 3) return false;
      record("l3-max-seconds", false, "the stop-after box did not turn on");
      return true;
    }
    type_into(kMaxSeconds, "45", true);
    unfocus();
    return true;
  });
  add("l3-max-seconds", [=] {
    if (!alive()) return true;
    const double on = st->T->workspace()->go_targets().max_seconds;
    const auto& t = st->T->workspace()->document().doc().targets;  // the document's targets block
    const bool has = t && t->max_seconds == 45;
    st->detail = "Stop after on, 45 typed -> the document's targets.max_seconds " +
                 (t ? NumberFormat::fixed(t->max_seconds, 0) : std::string("-")) + " (next Go " + NumberFormat::fixed(on, 0) + " s)";
    st->ok = on == 45 && has;
    at(kMaxSecondsBox);  // off: the next Go has no time limit
    return true;
  });
  add("l3-max-seconds-off", [=] {
    if (!alive()) return true;
    if (tree().get_max_seconds_on() && waited() < 3) return false;
    const double off = st->T->workspace()->go_targets().max_seconds;
    record("l3-max-seconds", st->ok && off == 0 && !tree().get_max_seconds_on() && field(42).enabled == false,
           st->detail + "; box off -> " + NumberFormat::fixed(off, 0) + " (none), the field greyed with '" +
               std::string(field(42).text) + "' kept");
    type_into(kMaxIter, "1000000", true);
    type_into(kAccuracy, "0", true);
    unfocus();
    return true;
  });
  add("u3-calc-fields", [=] {
    if (!alive()) return true;
    const auto t = st->T->workspace()->go_targets();
    // Accuracy 0 means no accuracy stop: its checkbox turns off once the field is committed.
    const bool acc_off = !st->T->tree_tab()->model().flag("calc.accuracy.on") && !tree().get_accuracy_on();
    record("u3-calc-fields", t.max_iterations == 1000000 && t.target_metric == 0 && acc_off,
           "Max iterations 1000000 and Accuracy 0 typed -> the next Go's targets (" + std::to_string(t.max_iterations) +
               " it, " + std::to_string(t.target_metric) + "% pot); the accuracy stop's checkbox " +
               (acc_off ? "off" : "still on"));
    st->was_dark = st->T->window()->global<ThemeState>().get_id() == ThemeId::Dark;
    theme(false);
    return true;
  });
  add("l3-shot-empty-light", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;  // the std widgets' colour animations after the theme switch settle
    shot_light("l3_tree_empty");
    return true;
  });
  add("l3-shot-empty", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    shot_dark("l3_tree_empty");
    events->clear();
    at(kBuild);
    return true;
  });
  add("u3-build", [=] {
    if (!alive()) return true;
    if (st->T->job().state() != gs::api::JobState::kReady) return false;
    record("u3-build", saw("command:tree.build") && tree().get_job_phase() == 2 && st->T->window()->get_can_go(),
           "Build Tree clicked -> Building -> Ready (state strip '" + std::string(tree().get_job_phase_text()) + "')");
    return true;
  }, 80);
  add("l3-shot-built-light", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;  // the std widgets' colour animations after the theme switch settle
    shot_light("l3_tree_built");
    return true;
  });
  add("l3-shot-built", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    shot_dark("l3_tree_built");
    at(kGo);
    return true;
  });
  add("u3-go", [=] {
    if (!alive()) return true;
    if (st->T->job().state() != gs::api::JobState::kRunning || st->T->job().progress().iteration == 0) return false;
    record("u3-go", saw("command:solver.go") && tree().get_job_phase() == 3 && st->T->window()->get_can_stop(),
           "Go clicked -> Running (iteration " + std::to_string(st->T->job().progress().iteration) + ")");
    shot(win(), "u3_running.png");
    return true;
  }, 80);
  add("l3-shot-solving", [=] {
    if (!alive()) return true;
    if (waited() < 3) return false;  // a trace point or two
    shot_light("l3_tree_solving");
    return true;
  });
  add("l3-shot-solving-dark", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    shot_dark("l3_tree_solving");
    st->T->command("view.tab.browser");
    return true;
  });
  // Regression check (S3c M2): a user view-mode switch while solving must show the busy bar when held > 150 ms
  // (without dimming the same node) and apply as soon as its answer lands (in the BrowserModel notification
  // that delivers it), not deferred to a later tick like a passive live refresh.
  add("u3-running-view-busy", [=] {
    if (!alive()) return true;
    if (!st->view_switch_sent) {
      if (st->T->tab() != gs::app::Tab::kBrowser || st->T->grid_updates() == 0 || st->T->browser().loading())
        return false;
      // U7: the graph and the explorer's buckets ask for equity while they show it; turn them off so the
      // Equity view is the switch that needs it (a new query to hold).
      if (!st->view_settings) {
        st->view_settings = app->settings();
        auto s = app->settings();
        s.data.graph.equity = false;
        s.data.explorer.show_eq = false;
        app->set_settings(s);
      }
      // A live refresh drops the field (a running solve re-queries the shown node).
      const auto* snap = st->T->browser().snapshot();
      if (st->T->browser().loading() || !snap || (snap->fields & gs::api::kEquity)) return false;
      st->T->on_snapshot_applied = [st](const gs::app::BrowserSnapshot& s) {
        if (!st->view_equity_applied && (s.fields & gs::api::kEquity) != 0) {
          st->view_equity_applied = true;
          st->view_applied_with_answer = st->in_browser_notify;
          st->view_apply_ms =
              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - st->view_released).count();
        }
      };
      st->browser_on_changed = st->T->browser().on_changed;
      st->T->browser().on_changed = [st] {
        st->in_browser_notify = true;
        if (st->browser_on_changed) st->browser_on_changed();
        st->in_browser_notify = false;
      };
      st->T->browser().set_test_hold_queries(true);
      st->T->command("view.mode.equity");
      st->view_switch_sent = true;
      return false;
    }
    auto& w = *st->T->window();
    if (!w.get_nav_progress_visible()) return false;
    const auto& g = w.global<BrowserNav>();
    st->view_busy_ok = st->T->job().state() == gs::api::JobState::kRunning && st->T->browser().loading() &&
                       w.get_nav_progress_visible() && !g.get_dim();
    st->view_released = std::chrono::steady_clock::now();
    st->T->browser().set_test_hold_queries(false);
    return true;
  }, 40);
  add("u3-running-view-switch", [=] {
    if (!alive()) return true;
    if (st->view_released == std::chrono::steady_clock::time_point{})  // the bar never showed: release now
      st->view_released = std::chrono::steady_clock::now();
    st->T->browser().set_test_hold_queries(false);
    if (!st->view_equity_applied && waited() < 15) return false;
    st->T->on_snapshot_applied = nullptr;
    if (st->browser_on_changed) st->T->browser().on_changed = std::move(st->browser_on_changed);
    auto& w = *st->T->window();
    const bool ok = st->view_busy_ok && st->view_equity_applied && st->view_applied_with_answer &&
                    !w.get_nav_progress_visible() && st->T->browser().view().mode == gs::app::ViewMode::kEquity;
    record("u3-running-view-switch", ok,
           std::string("view.mode.equity while Running: busy bar ") + (st->view_busy_ok ? "shown" : "NOT shown") +
               " while held (undimmed); answer " +
               (!st->view_equity_applied        ? "never shown"
                : st->view_applied_with_answer ? "shown as it landed"
                                               : "deferred to a later tick") +
               ", " + std::to_string(int(std::lround(st->view_apply_ms))) + " ms after release");
    st->T->command("view.mode.strategy");
    st->T->command("view.tab.tree");
    if (st->view_settings) app->set_settings(*st->view_settings);
    return true;
  }, 40);
  add("u3-running-stop-click", [=] {
    if (!alive()) return true;
    if (st->T->tab() != gs::app::Tab::kTree) return false;
    events->clear();
    at(kStop);
    return true;
  });
  add("u3-stop", [=] {
    if (!alive()) return true;
    if (st->T->job().state() != gs::api::JobState::kStopped) return false;
    record("u3-stop", saw("command:solver.stop") && tree().get_job_phase() == 5 && st->T->window()->get_can_go(),
           "Stop clicked -> Stopped at an iteration boundary; Go resumes ('" + std::string(tree().get_job_phase_text()) + "')");
    events->clear();
    st->ok = tree().get_can_calc() && std::string(tree().get_exploit_text()).find("% of the pot") != std::string::npos;
    st->detail = std::string(tree().get_exploit_text());
    at(kCalc);
    return true;
  }, 80);
  add("l3-calc-results", [=] {
    if (!alive()) return true;
    record("l3-calc-results", st->ok && saw("command:nav.refresh"),
           "Stopped: Calculate Results enabled and clicked -> nav.refresh (the values refresh); exploitability line '" +
               st->detail + "'");
    // Go again with a few more iterations allowed: the solve runs to its end ("finished" screenshots).
    st->detail = std::to_string(st->T->job().progress().iteration + 200);
    type_into(kMaxIter, st->detail, true);
    unfocus();
    at(kGo);
    return true;
  });
  add("l3-finished", [=] {
    if (!alive()) return true;
    if (st->T->job().state() != gs::api::JobState::kFinished) return false;
    record("l3-finished", tree().get_job_phase() == 5 && std::string(tree().get_exploit_text()).find("% of the pot") != std::string::npos,
           "Max iterations " + st->detail + ", Go -> Finished; the exploitability line '" +
               std::string(tree().get_exploit_text()) + "' (" + std::string(tree().get_exploit_detail()) + ")");
    shot_light("l3_tree_finished");
    return true;
  }, 160);
  add("l3-shot-finished", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    shot_dark("l3_tree_finished");
    theme(st->was_dark);
    type_into(kPotField, "60", true);
    unfocus();
    return true;
  });
  add("u3-stale", [=] {
    if (!alive()) return true;
    record("u3-stale", st->T->job().stale() && st->T->window()->get_stale() && !st->T->window()->get_can_go(),
           "pot edited after the build -> the stale bar ('Setup changed since the tree was built') and Go waits "
           "for Rebuild");
    shot(win(), "u3_stale.png");
    return true;
  });
  add("u3-close", [=] {
    if (alive()) st->T->close_now();
    return true;
  });
}

// The gate runs the step sets in key order (gate_steps.hpp): U3 after the S1 shell's steps.
const GateStepRegistration kGateSteps(900, "u3", [](const GateHooks& h) {
  add_tree_tab_gate_steps({*h.app, h.dir, h.add, h.record, h.info, h.shot, h.waited, h.events});
});

}  // namespace isolver
