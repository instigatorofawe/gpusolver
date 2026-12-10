#include "gate_nav.hpp"

#include <memory>

#include "app.hpp"
#include "app/cards.hpp"
#include "document.hpp"
#include "shell_catalog.hpp"

namespace isolver {

namespace fs = std::filesystem;
namespace kc = slint::platform::key_codes;
using gs::app::LineBox;

namespace {

void key(slint::Window& w, std::u8string_view code) {
  const slint::SharedString k(code);
  w.dispatch_key_press_event(k);
  w.dispatch_key_release_event(k);
}

// Plain text, one key event per character (as typing does).
void type(slint::Window& w, std::string_view text) {
  for (const char c : text) {
    const slint::SharedString k(std::string_view(&c, 1));
    w.dispatch_key_press_event(k);
    w.dispatch_key_release_event(k);
  }
}

void click(slint::Window& w, float x, float y) {
  const slint::LogicalPosition p(slint::Point<float>{x, y});
  w.dispatch_pointer_move_event(p);
  w.dispatch_pointer_press_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_release_event(p, slint::PointerEventButton::Left);
}

int card(const char* s) { return *gs::app::parse_card(s); }

struct State {
  GateHooks h;
  Document* D = nullptr;  // the browse-mode window of the saved .isol
  Document* E = nullptr;  // Edit Spot as New from it
  std::string before, detail;
  uint64_t sent = 0;
  size_t docs_before = 0;
  int updates = 0;
  bool ok = false;
  bool was_dark = false;  // L4: the window's theme before a light / dark screenshot pair
};

}  // namespace

void accept_save_sheet(Document& d) { d.window()->global<BrowserNav>().invoke_save_accepted(); }

void add_u4a_steps(const GateHooks& hooks) {
  auto st = std::make_shared<State>();
  st->h = hooks;
  GateHooks& h = st->h;
  Document* A = h.doc;
  auto add = [&h](std::string n, std::function<bool()> f, int max_ticks = 60) {
    h.add(std::move(n), std::move(f), max_ticks);
  };
  auto win = [](Document* d) -> slint::Window& { return d->window()->window(); };
  auto shortcut = [](std::string_view id) { return find_shell_command(id)->shortcut; };
  auto settled = [A] { return !A->browser().loading(); };
  // Types a node id into the node field and presses Return (Pio form: lowercase, as typed).
  auto go_typed = [A, win](const std::string& id) {
    A->window()->set_node_path("");
    A->window()->invoke_focus_node_field();
    type(win(A), id);
    key(win(A), kc::Return);
  };

  add("u4a-setup", [A, st, go_typed] {
    A->command("view.tab.browser");
    A->command("nav.root");
    st->h.clear_events();
    go_typed("r:0:c:b18:c:8d");  // X/B18/C/D8d: the turn after check, bet 18, call
    return true;
  }, 60);
  add("u4a-vertical", [A, st, win, shortcut, settled] {
    if (!settled()) return false;
    const bool at_turn = A->browser().path() == "X/B18/C/D8d" && st->h.saw("node-entered:r:0:c:b18:c:8d");
    st->detail = "node field 'r:0:c:b18:c:8d' + Return -> " + A->browser().path();
    A->window()->invoke_focus_browser();
    st->h.clear_events();
    st->ok = at_turn;
    st->h.chord(win(A), shortcut("nav.rank_next"));  // ⌘↑: 8d -> 9d
    return true;
  });
  add("u4a-vertical-suit", [A, st, win, shortcut, settled] {
    if (!settled()) return false;
    st->ok = st->ok && A->browser().path() == "X/B18/C/D9d" && st->h.saw("command:nav.rank_next") &&
             A->browser().snapshot()->node().header.path == "X/B18/C/D9d";
    st->detail += "; ⌘↑ -> " + A->browser().path();
    st->h.chord(win(A), shortcut("nav.suit_next"));  // ⌘→: 9d -> 9h
    return true;
  });
  add("u4a-vertical-check", [A, st, win, shortcut, settled] {
    if (!settled()) return false;
    const std::string after = A->browser().path();
    st->detail += "; ⌘→ -> " + after;
    st->h.record("vertical-browsing",
                 st->ok && after == "X/B18/C/D9h" && st->h.saw("command:nav.suit_next") &&
                     A->window()->get_line_boxes()->row_count() == 5,
                 st->detail + " (menu shortcuts Navigate ▸ Next Rank / Next Suit through the window's key path)");
    st->h.shot(win(A), "u4a_vertical_browsing.png");
    // A burst of ⌘↓: each press moves one rank on the requested path; cached/prefetched neighbours (D8)
    // serve immediately without an engine query, and any misses use latest-wins cancellation.
    st->sent = A->browser().queries_sent();
    for (int i = 0; i < 4; ++i) st->h.chord(win(A), shortcut("nav.rank_prev"));
    return true;
  });
  add("u4a-burst", [A, st, settled, go_typed] {
    if (!settled()) return false;
    const uint64_t n = A->browser().queries_sent() - st->sent;
    st->h.record("vertical-burst",
                 A->browser().path() == "X/B18/C/D5h" && A->browser().snapshot()->node().header.path == "X/B18/C/D5h" &&
                     n <= 4,
                 "4 x ⌘↓ in one tick from 9h -> " + A->browser().path() + " (" + std::to_string(n) +
                     " queries sent, cached/latest wins; the grid shows " + A->browser().snapshot()->node().header.path +
                     ")");
    go_typed("r:0:c:c:8d:c:c:3c");  // the river: X/X/D8d/X/X/D3c
    return true;
  });
  add("u4a-outer", [A, st, win, shortcut, settled] {
    if (!settled()) return false;
    st->before = A->browser().path();
    A->window()->invoke_focus_browser();
    st->h.clear_events();
    st->h.chord(win(A), shortcut("nav.outer_rank_next"));  // ⇧⌘↑: the turn 8d -> 9d, the river stays 3c
    return true;
  });
  add("u4a-outer-check", [A, st, settled, go_typed] {
    if (!settled()) return false;
    st->h.record("vertical-outer",
                 st->before == "X/X/D8d/X/X/D3c" && A->browser().path() == "X/X/D9d/X/X/D3c" &&
                     st->h.saw("command:nav.outer_rank_next") && A->browser().error().ok(),
                 "on the river " + st->before + ": ⇧⌘↑ changes the outer (turn) card -> " + A->browser().path());
    go_typed("r:0:c:b18:c:8d");
    return true;
  });
  // The card picker: a pointer click on the line view's turn box.
  add("u4a-picker-open", [A, st, win, settled] {
    if (!settled()) return false;
    A->window()->invoke_focus_browser();
    const auto boxes = A->browser().line_boxes();
    int box = -1;
    for (size_t i = 0; i < boxes.size(); ++i)
      if (boxes[i].kind == LineBox::Kind::kChance) box = int(i);
    if (box < 0) {
      st->h.record("card-picker", false, "no chance box on " + A->browser().path());
      return true;
    }
    auto& w = *A->window();
    st->h.clear_events();
    // L2: chip columns; the card chip is the column's first chip.
    click(win(A), w.get_line_x() + float(box) * w.get_line_pitch() + w.get_line_card_width() / 2,
          w.get_line_y() + w.get_line_chip_top() + w.get_line_card_height() / 2);
    return true;
  });
  add("u4a-picker-loaded", [A, st, win] {
    const auto* p = A->browser().chance_pick();
    if (!p || p->loading || st->h.waited() < 2) return false;
    auto& g = A->window()->global<BrowserNav>();
    int dead = 0, iso = 0, current = -1;
    const auto cards = g.get_pick_cards();
    for (size_t i = 0; i < cards->row_count(); ++i) {
      const auto c = *cards->row_data(i);
      dead += c.state == 2;
      iso += c.state == 1;
      if (c.state == 3) current = c.card;
    }
    st->ok = st->h.saw("line-chance:3") && g.get_pick_open() && cards->row_count() == 52 && dead == 3 && iso > 0 &&
             current == card("8d");
    st->detail = "click on the turn box -> CardPicker '" + std::string(g.get_pick_title()) + "': 52 cards, " +
                 std::to_string(dead) + " dead (board), " + std::to_string(iso) + " isomorphic (~), current " +
                 gs::app::card_name(current);
    st->h.shot(win(A), "u4a_card_picker.png");
    // Click K♣ in the picker.
    auto& w = *A->window();
    const float px = w.get_nav_picker_x(), py = w.get_nav_picker_y(), pw = w.get_nav_picker_width(),
                ph = w.get_nav_picker_height();
    const float cw = (pw - 12 - 18 - 36) / 13, rh = (ph - 22 - 16 - 22 - 9) / 4;
    const int k = card("Kc");
    const int col = 12 - gs::app::card_rank(k), row = 3 - gs::app::card_suit(k);
    click(win(A), px + 6 + 18 + float(col) * (cw + 3) + cw / 2, py + 22 + 16 + float(row) * (rh + 3) + rh / 2);
    return true;
  });
  add("u4a-picker-pick", [A, st, win, settled] {
    if (!settled()) return false;
    st->h.record("card-picker",
                 st->ok && st->h.saw("nav-pick:Kc") && A->browser().path() == "X/B18/C/DKc" &&
                     !A->window()->global<BrowserNav>().get_pick_open(),
                 st->detail + "; click on K♣ -> " + A->browser().path() + " (the picker closes)");
    // Typing a card at a chance node: Backspace up to the chance node, then "7" "h".
    st->h.clear_events();
    A->window()->invoke_focus_browser();
    key(win(A), kc::Backspace);
    return true;
  });
  add("u4a-type-card", [A, st, win, settled] {
    if (!settled() || A->browser().path() != "X/B18/C") return false;
    if (!A->window()->global<BrowserNav>().get_typing_active()) return false;
    st->before = A->browser().path();
    type(win(A), "7h");
    return true;
  });
  add("u4a-type-card-check", [A, st, win, shortcut, settled] {
    if (!settled()) return false;
    st->h.record("typed-card",
                 st->h.saw("command:nav.up") && st->before == "X/B18/C" && st->h.saw("nav-typed:7h") &&
                     A->browser().path() == "X/B18/C/D7h",
                 "Backspace -> nav.up to the chance node " + st->before + "; typed '7' 'h' -> " + A->browser().path());
    // ⌘K opens the picker for the turn; Escape closes it.
    st->h.clear_events();
    st->h.chord(win(A), shortcut("nav.choose_card"));
    return true;
  });
  add("u4a-choose-card", [A, st, win] {
    const auto* p = A->browser().chance_pick();
    if (!p || p->loading) return false;
    st->ok = st->h.saw("command:nav.choose_card") && p->chance_path == "X/B18/C";
    st->detail = std::string("⌘K ") + (st->h.saw("command:nav.choose_card") ? "fired" : "did not fire") +
                 " -> picker for " + p->chance_path;
    key(win(A), kc::Escape);
    return true;
  });
  add("u4a-choose-card-check", [A, st, win, shortcut] {
    if (st->h.waited() < 1) return false;
    st->h.record("choose-card",
                 st->ok && !A->browser().chance_pick() && !A->window()->global<BrowserNav>().get_pick_open(),
                 st->detail + "; Escape " + (A->browser().chance_pick() ? "did not close it" : "closes it"));
    // History: Back (⌘[; the ‹ button went with L2) shows the entry's kept snapshot at once.
    st->before = A->browser().path();
    st->h.clear_events();
    A->window()->invoke_focus_browser();
    st->h.chord(win(A), shortcut("nav.back"));
    const auto* s = A->browser().snapshot();
    st->ok = s && s->node().header.path == A->browser().path() && A->browser().path() != st->before;
    st->detail = "Back (⌘[) from " + st->before + " -> " + A->browser().path() +
                 (st->ok ? ", its kept snapshot shown before the answer" : ", no snapshot shown at once");
    return true;
  });
  add("u4a-history", [A, st, win, shortcut, settled] {
    if (!settled()) return false;
    st->ok = st->ok && st->h.saw("command:nav.back");
    A->window()->invoke_focus_browser();
    st->h.chord(win(A), shortcut("nav.forward"));  // ⌘]
    return true;
  });
  add("u4a-history-check", [A, st, win, settled] {
    if (!settled()) return false;
    st->h.record("history",
                 st->ok && st->h.saw("command:nav.forward") && A->browser().path() == st->before,
                 st->detail + "; ⌘] -> " + A->browser().path() + "; history " +
                     std::string(A->window()->global<BrowserNav>().get_history_text()));
    // The progress-bar-and-dim rule: a held engine (the query waits until the check has run) for one ⌘↑.
    A->browser().set_test_hold_queries(true);
    st->updates = A->grid_updates();
    st->h.chord(win(A), find_shell_command("nav.rank_next")->shortcut);
    return true;
  });
  add("u4a-busy", [A, st, win] {
    // The query is held, so there is no upper bound: wait at least two ticks (past the 150 ms threshold)
    // and until the bar shows (a late timer only delays the check; a bar that never shows times out).
    // The dim is read from BrowserNav.dim (U4a's global, which the browser content binds), the shown grid
    // from the model: the views' own properties belong to the browser content (U4b).
    auto& w = *A->window();
    if (st->h.waited() < 2 || !w.get_nav_progress_visible()) return false;
    const auto& g = A->window()->global<BrowserNav>();
    const auto* s = A->browser().snapshot();
    const std::string shown = s ? s->node().header.path : std::string("(none)");
    st->ok = A->browser().loading() && g.get_dim() && shown != A->browser().path() && A->grid_updates() == st->updates;
    st->detail = std::string("held query, past 150 ms: progress bar ") +
                 (w.get_nav_progress_visible() ? "shown" : "hidden") + ", grid " +
                 (g.get_dim() ? "dimmed" : "not dimmed") + " and still the previous node's (" + shown + ", asked " +
                 A->browser().path() + ")";
    st->h.shot(win(A), "u4a_busy_dim.png");
    A->browser().set_test_hold_queries(false);  // the answer may land now
    return true;
  });
  add("u4a-busy-check", [A, st, win] {
    A->browser().set_test_hold_queries(false);  // also when u4a-busy timed out
    if (A->browser().loading()) return false;
    auto& w = *A->window();
    const auto& g = A->window()->global<BrowserNav>();
    st->h.record("busy-rule",
                 st->ok && !w.get_nav_progress_visible() && !g.get_dim() && A->grid_updates() > st->updates,
                 st->detail + "; once answered: bar hidden, grid undimmed, new grid (" + A->browser().path() + ")");
    st->h.clear_events();
    st->h.chord(win(A), find_shell_command("nav.root")->shortcut);  // ⌥⌘↑
    return true;
  }, 40);
  add("u4a-root", [A, st, win] {
    if (A->browser().loading()) return false;
    st->h.record("root-key", st->h.saw("command:nav.root") && A->browser().path() == "-",
                 "⌥⌘↑ (Navigate ▸ Root) -> " + A->browser().path());
    // A sheet over a control's tooltip: rest the pointer on the status bar's Go button until its tooltip
    // shows (snapshot 0 before, with the pointer on the status bar's empty middle; 1 with the tooltip), then
    // open the Save Solution sheet with the keyboard.
    auto& w = *A->window();
    win(A).dispatch_pointer_move_event(
        slint::LogicalPosition(slint::Point<float>{w.get_go_x() / 2, w.get_go_y() + w.get_go_height() / 2}));
    return true;
  });
  add("u4a-tooltip-before", [A, st, win] {
    if (st->h.waited() < 2) return false;
    st->h.grab(win(A), 0);
    auto& w = *A->window();
    win(A).dispatch_pointer_move_event(slint::LogicalPosition(
        slint::Point<float>{w.get_go_x() + w.get_go_width() / 2, w.get_go_y() + w.get_go_height() / 2}));
    return true;
  });
  add("u4a-tooltip-up", [A, st, win] {
    if (st->h.waited() < 10) return false;  // the tooltip's delay
    st->h.grab(win(A), 1);
    // File ▸ Save Solution… (⌥⌘S): the sheet, Escape cancels.
    st->h.clear_events();
    st->h.chord(win(A), find_shell_command("file.save_solution")->shortcut);
    return true;
  });
  add("u4a-save-sheet", [A, st, win] {
    if (st->h.waited() < 1) return false;
    auto& g = A->window()->global<BrowserNav>();
    st->ok = st->h.saw("save-sheet:open") && g.get_save_open() && g.get_save_modes()->row_count() == 2 &&
             g.get_save_rows()->row_count() >= 2 &&
             std::string(g.get_save_note()).find("v0.") == std::string::npos;
    st->detail = "⌥⌘S -> sheet '" + std::string(g.get_save_message()) + "' (" +
                 std::to_string(g.get_save_rows()->row_count()) + " rows; Standard & Full shown, unbuilt smaller modes hidden)";
    st->h.shot(win(A), "u4a_save_sheet.png");
    // L4 / UIHIDE / U5: built modes shown (Standard, Full); no product name or version text.
    const auto modes = g.get_save_modes();
    std::string names;
    for (size_t i = 0; i < modes->row_count(); ++i) names += (i ? " | " : "") + std::string(modes->row_data(i)->label);
    st->h.record("l4-save-modes",
                 modes->row_count() == 2 && std::string(modes->row_data(0)->label) == "Standard" &&
                     std::string(modes->row_data(1)->label) == "Full" &&
                     names.find("Pio") == std::string::npos && names.find("v0.") == std::string::npos,
                 "Save Solution sheet modes: " + names + " (unbuilt smaller modes hidden)");
    auto& theme = A->window()->global<ThemeState>();
    st->was_dark = theme.get_id() == ThemeId::Dark;
    theme.set_id(st->was_dark ? ThemeId::Light : ThemeId::Dark);
    return true;
  });
  add("l4-save-sheet-themes", [A, st, win] {
    if (st->h.waited() < 2) return false;  // the std widgets' colour animations settle
    st->h.shot(win(A), st->was_dark ? "l4_save_sheet_light.png" : "l4_save_sheet_dark.png");
    A->window()->global<ThemeState>().set_id(st->was_dark ? ThemeId::Dark : ThemeId::Light);
    key(win(A), kc::Escape);
    return true;
  });
  add("u4a-save-sheet-cancel", [A, st, win] {
    if (st->h.waited() < 3) return false;  // the sheet gone and the theme back, redrawn
    auto& g = A->window()->global<BrowserNav>();
    st->ok = st->ok && st->h.saw("save-sheet:cancel") && !g.get_save_open();
    st->detail += "; Escape cancels";
    {
      // The Go button's tooltip opens above or beside it at the window's bottom edge (the gate's tooltip
      // step). The sheet dropped the hover: with the sheet gone (and the pointer not moved since), the window
      // there is as before the tooltip (snapshot 2 vs 0); a kept hover would still show the tooltip.
      auto& w = *A->window();
      st->h.grab(win(A), 2);
      const float x0 = w.get_go_x() - 320, x1 = w.get_go_x() + 320, top = w.get_go_y(),
                  bottom = w.get_go_y() + w.get_go_height();
      auto around = [&](int a, int b) {
        return st->h.differ(win(A), a, b, x0, top - 80, x1, top - 1) +
               st->h.differ(win(A), a, b, x0, bottom + 1, x1, bottom + 80);
      };
      const int shown = around(0, 1), left = around(0, 2);
      st->h.record("sheet-drops-tooltip", shown > 30 && left >= 0 && left <= 30,
                   "pointer resting on Go: its tooltip up (" + std::to_string(shown) +
                       " pixels changed around the button), ⌥⌘S -> the Save Solution sheet, Escape -> " +
                       std::to_string(left) + " pixels differ from before the tooltip (the hover was dropped)");
    }
    A->command("file.save_solution");
    return true;
  });
  add("u4a-save-sheet-click", [A, st, win] {
    if (st->h.waited() < 1) return false;
    auto& w = *A->window();
    st->h.answer_dialog(st->h.docs / "u4a_nav");
    click(win(A), w.get_save_sheet_save_x(), w.get_save_sheet_save_y());
    return true;
  });
  add("u4a-save-sheet-saved", [A, st, win, shortcut] {
    const fs::path f = st->h.docs / "u4a_nav.isol";
    std::error_code ec;
    if (A->saving_solution() || !fs::exists(f, ec)) return false;
    st->h.record("save-sheet", st->ok && st->h.saw("save-sheet:save"),
                 st->detail + "; Save… (pointer click) -> save dialog -> " + f.filename().string() + " (" +
                     std::to_string(fs::file_size(f, ec)) + " bytes)");
    // File ▸ Open… (⌘O through A's key path), the scripted open dialog answering the saved .isol.
    st->docs_before = st->h.app->documents().size();
    st->h.answer_dialog(f);
    A->window()->invoke_focus_browser();
    st->h.clear_events();
    st->h.chord(win(A), shortcut("file.open"));
    return true;
  }, 200);
  // The browse-mode window of the saved .isol.
  add("u4a-browse-open", [st] {
    const fs::path f = st->h.docs / "u4a_nav.isol";
    const auto docs = st->h.app->documents();
    if (docs.size() <= st->docs_before) return false;
    Document* D = st->D = docs.back();
    if (D->file() != f) {
      st->h.record("browse-window", false, "File ▸ Open opened " + D->file().string() + ", not " + f.string());
      st->D = nullptr;
      return true;
    }
    auto* ws = D->workspace();
    if (!ws || ws->loader().busy() || !D->has_source() || D->browser().loading()) return false;
    if (st->h.waited() < 2) return false;
    auto& g = D->window()->global<BrowserNav>();
    std::string rows;
    const auto r = g.get_open_rows();
    for (size_t i = 0; i < r->row_count(); ++i)
      rows += (rows.empty() ? "" : ", ") + std::string(r->row_data(i)->label) + " " + std::string(r->row_data(i)->value);
    st->h.record("browse-window",
                 st->h.saw("command:file.open") && D->browse_mode() && g.get_browse() && r->row_count() >= 4 &&
                     !std::string(g.get_open_memory()).empty() && !ws->can("tree.build") && !ws->can("solver.go") &&
                     D->tab() == gs::app::Tab::kBrowser && D->window()->get_browse_banner_visible() &&
                     std::string(g.get_browse_banner()).find("read-only") != std::string::npos,
                 "File ▸ Open… (⌘O, scripted dialog) u4a_nav.isol -> browse-mode window: probe [" + rows + "]; '" +
                     std::string(g.get_open_memory()) + "'; banner '" + std::string(g.get_browse_banner()) +
                     "'; Build / Go disabled (read-only Tree tab)");
    st->h.shot(D->window()->window(), "u4a_browse_window.png");
    // L4: the browse banner (and the window around it) in the other theme too.
    auto& theme = D->window()->global<ThemeState>();
    st->was_dark = theme.get_id() == ThemeId::Dark;
    theme.set_id(st->was_dark ? ThemeId::Light : ThemeId::Dark);
    return true;
  }, 200);
  add("l4-browse-banner-themes", [st] {
    Document* D = st->D;
    if (!D) return true;
    if (st->h.waited() < 2) return false;
    st->h.shot(D->window()->window(), st->was_dark ? "l4_browse_window_light.png" : "l4_browse_window_dark.png");
    D->window()->global<ThemeState>().set_id(st->was_dark ? ThemeId::Dark : ThemeId::Light);
    // Vertical browsing in the loaded solution too, from a node typed into its node field.
    D->window()->set_node_path("");
    D->window()->invoke_focus_node_field();
    type(D->window()->window(), "r:0:c:b18:c:8d");
    key(D->window()->window(), kc::Return);
    return true;
  }, 200);
  add("u4a-browse-nav", [st, shortcut] {
    Document* D = st->D;
    if (!D) return true;
    if (D->browser().loading() || D->browser().path() != "X/B18/C/D8d") return false;
    D->window()->invoke_focus_browser();
    st->before = D->browser().path();
    st->h.chord(D->window()->window(), shortcut("nav.rank_next"));
    return true;
  });
  add("u4a-browse-nav-check", [st] {
    Document* D = st->D;
    if (!D) return true;
    if (D->browser().loading()) return false;
    st->h.record("browse-vertical",
                 st->before == "X/B18/C/D8d" && D->browser().path() == "X/B18/C/D9d" && D->browser().error().ok(),
                 "in the opened .isol: node field 'r:0:c:b18:c:8d' -> " + st->before + "; ⌘↑ -> " +
                     D->browser().path());
    // Edit Spot as New: a pointer click on the browse banner's button.
    st->docs_before = st->h.app->documents().size();
    st->h.clear_events();
    auto& w = *D->window();
    click(w.window(), w.get_browse_edit_x(), w.get_browse_edit_y());
    return true;
  });
  add("u4a-edit-as-new", [st] {
    if (!st->D) return true;
    const auto docs = st->h.app->documents();
    if (docs.size() <= st->docs_before || st->h.waited() < 2) return false;
    Document* E = st->E = docs.back();
    st->h.record("edit-spot-as-new",
                 st->h.saw("command:file.edit_as_new") && E != st->D && !E->browse_mode() && E->workspace() &&
                     E->workspace()->can("tree.build"),
                 "a click on the banner's Edit Spot as New -> an editable untitled spot window ('" +
                     E->display_name() + "')");
    E->close_now();
    st->D->close_now();
    return true;
  });
}

// The gate runs the step sets in key order (gate_steps.hpp).
const GateStepRegistration kGateSteps(1000, "u4a", add_u4a_steps);

}  // namespace isolver
