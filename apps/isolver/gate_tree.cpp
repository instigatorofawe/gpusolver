#include "gate_tree.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <nlohmann/json.hpp>

#include "app.hpp"
#include "app/cards.hpp"
#include "app/file_io.hpp"
#include "app/library.hpp"
#include "app/spot_setup.hpp"
#include "gpusolver/api/poker.hpp"
#include "document.hpp"
#include "shell_catalog.hpp"
#include "tree_tab.hpp"

namespace isolver {

namespace fs = std::filesystem;
namespace kc = slint::platform::key_codes;
using nlohmann::json;

namespace {

// TreeTab.probe indices (ui/tree_tab.slint).
enum Probe : int {
  kOopField = 0, kIpField = 2, kBoardField = 4, kPotField = 6, kFlopOopBet = 8, kBuild = 10, kGo = 12,
  kStop = 14, kOopEdit = 16, kOopLoad = 18, kOopSave = 20, kPick = 22, kUseTemplate = 24, kCopyJson = 26,
  kPaste = 28, kSwap = 30, kSheetGrid = 32, kSheetInvert = 36, kSheetUndo = 38, kSheetOk = 40,
  kPickerBox = 44, kPickerOk = 48, kLoadList = 50, kSaveName = 52, kSaveButton = 54, kMaxIter = 56,
  kAccuracy = 58, kIpEdit = 60, kOopPreview = 62, kEditor = 66,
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
  std::string saved_range;
  bool gone_reported = false;
  bool range_invalid_refused = false;
  bool range_invalid_stayed_blocked = true;
  bool view_switch_sent = false;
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
    const auto m = st->T->window()->get_tree_probe();
    const auto v = m ? m->row_data(size_t(i)) : std::nullopt;
    return v ? *v : -1.0f;
  };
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
  // Tab 1's spot editor scrolls: whether the text field centred at probe `i` lies inside its visible area, and
  // a wheel turn over the editor that brings it there. With a font of taller lines (Noto Sans, a desktop
  // Linux's default) the bet-size rows of a 1280 x 840 window sit below the editor's visible area.
  auto in_editor = [=](int i) {
    const float y = probe(i + 1), top = probe(kEditor + 1), bottom = top + probe(kEditor + 3);
    return y - 14 >= top && y + 14 <= bottom;
  };
  auto reveal = [=](int i) {
    if (in_editor(i)) return;
    const float y = probe(i + 1), top = probe(kEditor + 1), bottom = top + probe(kEditor + 3);
    const float dy = y + 22 > bottom ? bottom - (y + 22) : top - (y - 22);  // the content moves by dy
    const slint::LogicalPosition p(slint::Point<float>{probe(kEditor) + probe(kEditor + 2) / 2, (top + bottom) / 2});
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
    if (st->T->workspace()->panels().log) st->T->command("solver.show_log");  // room for the editor
    return true;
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
  add("u3-tab", [=] {
    if (!alive()) return true;
    if (waited() < 2) return false;
    const auto m = st->T->window()->get_tree_probe();
    int visible = 0;
    for (int i : {kOopField, kIpField, kBoardField, kPotField, kFlopOopBet, kBuild, kGo, kStop, kOopEdit, kPick,
                  kUseTemplate, kMaxIter, kAccuracy})
      visible += on_screen(i);
    record("u3-tab", st->T->tab() == gs::app::Tab::kTree && m && m->row_count() >= 66 && visible == 13 &&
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
      const std::string doc_range = spot()["ranges"].value("BB", std::string());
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
    const std::string doc_range = spot()["ranges"].value("BB", std::string());
    const std::string caption(tree().get_oop_grid().caption);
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
    const std::string after = spot()["ranges"].value("BB", std::string());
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
               td && slot->card == *td && spot()["ranges"].value("BB", std::string()) == "AA,KQs",
           "typed 'td 9d 4c' + Return -> board '" + s["start"].value("board", std::string()) +
               "' (normalized in the field once it lost focus), board slots redrawn; Redo restored 'AA,KQs'");
    at(kPick);
    return true;
  });
  add("u3-board-picker", [=] {
    if (!alive()) return true;
    if (!tree().get_picker_open()) {
      if (waited() < 3) return false;
      record("u3-board-picker", false, "Pick… did not open the picker");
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
           "Pick… -> 4 x 13 picker: clicked T♦ 9♦ 4♣ off and A♥ K♥ 7♠ 2♣ on -> '" + st->detail +
               "' -> OK -> board " + s["start"].value("board", std::string()) + " (street " +
               s["start"].value("street", std::string()) + ")");
    reveal(kFlopOopBet);
    return true;
  });
  add("u3-sizes-type", [=] {
    if (!alive()) return true;
    if (!in_editor(kFlopOopBet)) {
      if (waited() < 5) return false;  // the wheel's scroll
      record("u3-sizes", false, "the flop OOP bet field (y " + std::to_string(int(probe(kFlopOopBet + 1))) +
                                    ") is outside the spot editor's visible area after a wheel turn");
    }
    type_into(kFlopOopBet, "33, 75", false);
    return true;
  });
  add("u3-sizes", [=] {
    if (!alive()) return true;
    const auto s = spot();
    const std::string oop = s["tree"]["sizes"]["flop"][0].value("bet", std::string());
    const std::string ip = s["tree"]["sizes"]["flop"][1].value("bet", std::string());
    const auto good = field(9);
    type(win(), ", zz");
    const auto bad = field(9);
    std::string tip = std::string(good.tip).substr(0, 40);
    std::replace(tip.begin(), tip.end(), '\n', ' ');  // one line per record
    record("u3-sizes",
           oop == "33, 75" && ip == "33, 75" && std::string(good.tip).find("Engine form") != std::string::npos &&
               bad.state == 3 && !std::string(bad.message).empty() &&
               spot()["tree"]["sizes"]["flop"][0].value("bet", std::string()) == "33, 75",
           "flop OOP bet '33, 75' -> OOP '" + oop + "', IP '" + ip + "' (Same sizes), tooltip '" + tip +
               "…'; then ', zz' -> field '" + std::string(bad.text) +
               "', red: '" + std::string(bad.message) + "', the document keeps '" +
               spot()["tree"]["sizes"]["flop"][0].value("bet", std::string()) + "'");
    for (int i = 0; i < 4; ++i) press(win(), u8(kc::Backspace));
    press(win(), u8(kc::Return));
    unfocus();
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
    const std::string doc = spot()["ranges"].value("BB", std::string());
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
    const std::string r = spot()["ranges"].value("BB", std::string());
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
    record("u3-save-range", text && *text == spot()["ranges"].value("BB", std::string()) && !tree().get_save_open(),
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
    click(win(), probe(kLoadList) + 40, probe(kLoadList + 1) + float(row) * 22 + 11);
    return true;
  });
  add("u3-load-range-check", [=] {
    if (!alive()) return true;
    const std::string r = spot()["ranges"].value("BB", std::string());
    record("u3-load-range", r == "22+" && !tree().get_load_open() && std::string(field(0).text) == "22+",
           "Load ▾ -> Ranges folder list (subfolder 'gate') -> 'u3 pairs' -> OOP range '" + r + "' (one undo step)");
    // Templates: the built-in 3-bet pot keeps the board.
    st->T->window()->global<TreeState>().set_template_index(2);  // as the combo box's popup does
    at(kUseTemplate);
    return true;
  });
  add("u3-template", [=] {
    if (!alive()) return true;
    const auto s = spot();
    const bool applied = s["players"][0].value("id", std::string()) == "SB" &&
                         s["start"].value("board", std::string()) == "AhKh7s2c" && std::string(field(0).text).starts_with("QQ+");
    chord(win(), find_shell_command("edit.undo")->shortcut);
    const bool undone = spot()["players"][0].value("id", std::string()) == "BB";
    record("u3-template", applied && undone,
           "Template '3-bet pot SB vs BTN 100bb' + Use -> seats SB/BTN, pot " + s["start"]["pot"].dump() +
               ", board kept (" + s["start"].value("board", std::string()) + "); ⌘Z takes it back");
    at(kCopyJson);
    return true;
  });
  add("u3-config", [=] {
    if (!alive()) return true;
    const std::string copied(st->T->window()->invoke_paste_from_clipboard());
    const auto j = json::parse(copied, nullptr, false);
    st->ok = j.is_object() && j.value("schema", std::string()) == "gs.spot/1";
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
           "Copy JSON -> clipboard gs.spot/1; pot typed 60; Paste -> the copied setup again (pot " + pot + ")");
    return true;
  });
  add("u3-swap", [=] {
    if (!alive()) return true;
    st->detail = spot()["ranges"].value("BB", std::string());
    at(kSwap);
    return true;
  });
  add("u3-swap-back", [=] {
    if (!alive()) return true;
    if (waited() < 4) return false;  // a second click at once would be a double click
    const std::string bb = spot()["ranges"].value("BB", std::string());
    st->ok = st->detail == "22+" && bb.starts_with("22+,A2s+");  // OOP now holds IP's range
    st->detail = bb;
    at(kSwap);
    return true;
  });
  add("u3-swap-check", [=] {
    if (!alive()) return true;
    const std::string bb = spot()["ranges"].value("BB", std::string());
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
    type_into(kMaxIter, "1000000", true);
    type_into(kAccuracy, "0", true);
    unfocus();
    return true;
  }, 40);
  add("u3-calc-fields", [=] {
    if (!alive()) return true;
    const auto t = st->T->workspace()->go_targets();
    record("u3-calc-fields", t.max_iterations == 1000000 && t.target_metric == 0 && std::string(field(35).summary) == "no accuracy stop",
           "Max iterations 1000000 and Accuracy 0 typed -> the next Go's targets (" + std::to_string(t.max_iterations) +
               " it, " + std::to_string(t.target_metric) + "% pot)");
    events->clear();
    at(kBuild);
    return true;
  });
  add("u3-build", [=] {
    if (!alive()) return true;
    if (st->T->job().state() != gs::api::JobState::kReady) return false;
    record("u3-build", saw("command:tree.build") && tree().get_job_phase() == 2 && st->T->window()->get_can_go(),
           "Build Tree clicked -> Building -> Ready (state strip '" + std::string(tree().get_job_phase_text()) + "')");
    at(kGo);
    return true;
  }, 80);
  add("u3-go", [=] {
    if (!alive()) return true;
    if (st->T->job().state() != gs::api::JobState::kRunning || st->T->job().progress().iteration == 0) return false;
    record("u3-go", saw("command:solver.go") && tree().get_job_phase() == 3 && st->T->window()->get_can_stop(),
           "Go clicked -> Running (iteration " + std::to_string(st->T->job().progress().iteration) + ")");
    shot(win(), "u3_running.png");
    st->T->command("view.tab.browser");
    return true;
  }, 80);
  // Regression check (S3c M2): a user view-mode switch while solving must show the busy bar when held > 150 ms
  // (without dimming the same node) and apply as soon as its answer lands (in the BrowserModel notification
  // that delivers it), not deferred to a later tick like a passive live refresh.
  add("u3-running-view-busy", [=] {
    if (!alive()) return true;
    if (!st->view_switch_sent) {
      if (st->T->tab() != gs::app::Tab::kBrowser || st->T->grid_updates() == 0 || st->T->browser().loading())
        return false;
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
    type_into(kPotField, "60", true);
    unfocus();
    return true;
  }, 80);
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

}  // namespace isolver
