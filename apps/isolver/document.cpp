#include "document.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <nlohmann/json.hpp>

#include "adapters.hpp"
#include "app.hpp"
#include "app/commands.hpp"
#include "app/format.hpp"
#include "app/line_view.hpp"
#include "app/pk_line.hpp"
#include "browser_nav.hpp"     // S2 U4a
#include "solution_files.hpp"  // S2 U4a
#include "gpusolver/api/poker.hpp"
#include "tree_tab.hpp"  // S2 U3

namespace isolver {

namespace fs = std::filesystem;
using gs::api::JobState;
using gs::app::Answer;
using gs::app::NumberFormat;
using gs::app::Outcome;
using gs::app::Tab;
using gs::app::ViewMode;
using Clock = std::chrono::steady_clock;

namespace {

slint::SharedString ss(const std::string& s) { return slint::SharedString(std::string_view(s)); }

std::shared_ptr<slint::VectorModel<InfoRow>> info_rows(const std::vector<std::pair<std::string, std::string>>& rows) {
  auto m = std::make_shared<slint::VectorModel<InfoRow>>();
  for (const auto& [k, v] : rows) m->push_back(InfoRow{ss(k), ss(v)});
  return m;
}

std::string fmt(double v, int decimals) { return NumberFormat::fixed(v, decimals); }

// Tooltips carry the shortcut (gui.md §2.12: "every toolbar button's tooltip shows its shortcut").
std::string tip(std::string_view id, const std::string& text) {
  if (const auto c = find_shell_command(id); c && !c->shortcut.empty())
    return text + "  (" + gs::app::shortcut_text(c->shortcut, gs::app::current_platform()) + ")";
  return text;
}

bool is_value_mode(ViewMode m) {
  return m == ViewMode::kEv || m == ViewMode::kEquity || m == ViewMode::kEqr || m == ViewMode::kRange;
}

SparkData spark_data(const gs::app::SparklinePath& p) {
  SparkData d{};
  d.commands = ss(p.commands);
  d.view_width = float(p.view_width);
  d.last_x = float(p.last_x);
  d.last_y = float(p.last_y);
  d.target_y = float(p.target_y);
  d.description = ss(p.description);
  return d;
}

// Commands that may ask a question or a file name: one question per window at a time (the Workspace keeps
// one pending action).
bool may_ask(std::string_view id) {
  return id.starts_with("file.") || id == "tree.build" || id == "solver.reset" || id == "edit.undo" ||
         id == "edit.redo" || id == "tree.paste_config" || id.starts_with("tree.template:");
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------

Document::Document(App& app, gs::app::Workspace& ws, int serial)
    : app_(app), ws_(&ws), serial_(serial), window_(DocumentWindow::create()) {
  autostart_ = app_.options().autostart && !ws.browse_mode();
  log_ = std::make_shared<slint::VectorModel<slint::SharedString>>();
  ws.browser().on_changed = [this] { apply_browser(); };
  bind_window();
  tree_ = std::make_unique<TreeTabController>(app_, ws, *window_, TreeTabController::Host{
      [this](const std::string& m) { set_status(m); }, [this](const std::string& e) { emit(e); },
      [this](const std::string& l) { append_log(l); }, [this](std::string_view id) { command(id); },
      [this] {
        if (!ws_ || closing_) return;
        refresh_job_view();
        apply_spot_summary();
        update_title();
      },
      [this] { refresh_menus(); }});
  nav_ = std::make_unique<NavController>(*this);              // S2 U4a
  files_ = std::make_unique<SolutionFilesController>(*this);  // S2 U4a
  if (app_.options().measure_s > 0) {
    std::string err;
    if (!probe_.attach(window_->window(), &err))
      std::fprintf(stderr, "isolver-gui: frame probe: %s\n", err.c_str());
  }
  apply_spot_summary();
  apply_view();
  update_title();
  refresh_job_view();
  apply_browser();
}

Document::~Document() {
  *alive_ = false;
  poll_timer_.stop();
  measure_timer_.stop();
  offscreen_timer_.stop();
  if (ws_) ws_->browser().on_changed = nullptr;  // never: App::document_closed detaches first
  // The window goes from the event loop's queue, not here. A closed Document is destroyed in a single-shot
  // timer (App::document_closed), and Slint 1.19's TimerList::activate_expired still calls a timer that
  // expired in the same pass after an earlier callback removed it: the log pane's scroll timer then ran
  // on a freed component (a crash seen in the Linux gate after a window closed right after a log line).
  slint::invoke_from_event_loop([w = window_] {});
}

void Document::emit(const std::string& e) {
  if (on_event) on_event(e);
  app_.event(e);
}

fs::path Document::file() const {
  if (!ws_) return {};
  return ws_->browse_mode() ? ws_->solution_file() : ws_->document().file();
}

std::string Document::display_name() const {
  if (!ws_) return "";
  return ws_->browse_mode() ? ws_->solution_file().filename().string() : ws_->document().display_name();
}

bool Document::solving() const {
  if (!ws_) return false;
  const auto s = ws_->job().state();
  return s == JobState::kRunning || s == JobState::kStopping || s == JobState::kBuilding;
}

std::string Document::node_id() const {
  if (!ws_ || !ws_->browser().snapshot()) return "";
  return ws_->browser().node_id(app_.settings().data.node_id);
}

// ---- Window bindings --------------------------------------------------------------------------------------

void Document::bind_window() {
  auto& w = *window_;
  menus_.attach(w);
  w.set_grid_cells(grid_.cells);
  w.set_grid_bands(grid_.bands);
  w.set_grid_descriptions(grid_.descriptions);
  w.set_grid_selected(grid_.selected);
  w.set_actions(summary_.actions);
  w.set_mix_bands(summary_.mix);
  w.set_chip_selected(summary_.selected);
  w.set_chip_states(summary_.chip_states);
  w.set_chip_descriptions(summary_.descriptions);
  w.set_heat_stops(heat_.stops);
  w.set_combo_rows(combo_.rows);
  w.set_combo_columns(combo_.columns);
  w.set_combo_statuses(combo_.statuses);
  w.set_combo_descriptions(combo_.descriptions);
  w.set_combo_matrix(combo_.matrix);
  w.set_combo_matrix_rows(combo_.matrix_rows);
  w.set_combo_matrix_columns(combo_.matrix_columns);
  w.set_line_boxes(line_.boxes);
  w.set_log_lines(log_);
  w.set_tip_tab_tree(ss(tip("view.tab.tree", "Spot setup and the solve")));
  w.set_tip_tab_browser(ss(tip("view.tab.browser", "Browse the strategies of the tree")));
  w.set_tip_build(ss(tip("tree.build", "Build the tree and allocate the solver")));
  w.set_tip_go(ss(tip("solver.go", "Start or resume solving")));
  w.set_tip_stop(ss(tip("solver.stop", "Stop at the next iteration boundary")));

  w.on_command([this](slint::SharedString id) { command(std::string_view(id)); });
  w.on_node_entered([this](slint::SharedString text) {
    emit("node-entered:" + std::string(text));
    if (!ws_) return;
    if (!ws_->browser().go_to_input(std::string(text))) set_status("Node: " + ws_->browser().error().message);
  });
  // Grid interaction (gui_s1_components.md §4.2 item 1): GridInteraction is the state; the grid reports.
  w.on_cell_hovered([this](int c) {
    if (!ws_ || !app_.settings().data.refresh_on_hover) return;
    if (interaction_.hover(c)) apply_combo();
  });
  w.on_cell_clicked([this](int c) {
    emit("cell-clicked:" + std::to_string(c));
    interaction_.click(c, false);
    apply_grid();
    apply_combo();
  });
  w.on_cell_toggled([this](int c) {
    emit("cell-toggled:" + std::to_string(c));
    interaction_.click(c, true);
    apply_grid();
    apply_combo();
  });
  w.on_cell_activated([this](int c) {
    emit("cell-activated:" + std::to_string(c));
    interaction_.activate(c);
    apply_grid();
    apply_combo();
  });
  w.on_focus_moved([this](int c) {
    interaction_.focused = c;
    apply_combo();
  });
  w.on_freeze_changed([this](bool f) {
    emit(std::string("freeze:") + (f ? "on" : "off"));
    interaction_.frozen = f;
    window_->set_combo_frozen(f);
  });
  // Action filter (item 2).
  w.on_action_clicked([this](int a, bool add) {
    emit("action-clicked:" + std::to_string(a) + (add ? "+" : ""));
    filter_ = gs::app::toggled(filter_, a, add);
    apply_grid();
  });
  w.on_filter_cleared([this] {
    emit("filter-cleared");
    filter_.clear();
    apply_grid();
  });
  // Line view (item 4).
  w.on_line_action_clicked([this](int box, int action) {
    emit("line-action:" + std::to_string(box) + ":" + std::to_string(action));
    if (ws_ && box >= 0) ws_->browser().rebranch(size_t(box), action);
  });
  w.on_line_box_clicked([this](int box) {
    emit("line-box:" + std::to_string(box));
    if (!ws_) return;
    const auto boxes = ws_->browser().line_boxes();
    if (box >= 0 && size_t(box) < boxes.size() && !boxes[size_t(box)].current)
      ws_->browser().go_to(boxes[size_t(box)].path);
  });
  w.on_line_chance_clicked([this](int box) {
    emit("line-chance:" + std::to_string(box));
    if (nav_) nav_->chance_clicked(box);  // S2 U4a: the card picker
  });
  // Combo detail (item 3).
  w.on_combo_sort_requested([this](int col) {
    emit("combo-sort:" + std::to_string(col));
    if (const auto c = gs::app::sort_on_click(combo_table_, col, combo_.sort_column, combo_.descending)) {
      combo_sort_ = c->sort;
      combo_descending_ = c->descending;
      apply_combo();
    }
  });
  w.on_combo_copy_requested([this] {
    if (!combo_table_.rows.empty()) copy_text(gs::app::combo_table_tsv(combo_table_), "combo table");
  });
  w.on_take_action([this](int display) {
    emit("take-action:" + std::to_string(display));
    if (nav_ && nav_->take_digit(display)) return;  // S2 U4a: a card digit at a chance node
    if (ws_) handle(ws_->take_action_key(display + 1));  // honours Settings ▸ Shortcuts (number keys)
  });
  w.on_text_focus_changed([this](bool focused) {
    text_focused_ = focused;
    if (ws_) ws_->set_text_input_active(focused);  // U1-4: bare keys belong to the field
    refresh_menus();
  });
  w.on_copy_log([this] {
    std::string all;
    for (size_t i = 0; i < log_->row_count(); ++i) all += std::string(*log_->row_data(i)) + "\n";
    copy_text(all, "log");
  });
  w.on_copy_last_log([this] {
    if (log_->row_count()) copy_text(std::string(*log_->row_data(log_->row_count() - 1)), "last log line");
  });
  w.on_clear_log([this] {
    emit("clear-log");
    log_->clear();
  });
  w.window().on_close_requested([this] {
    if (closing_) return slint::CloseRequestResponse::HideWindow;
    request_close();
    return slint::CloseRequestResponse::KeepWindowShown;
  });
}

void Document::show(const std::optional<gs::app::WindowFrame>& frame) {
  auto& win = window_->window();
  const bool sized = frame && frame->valid();
  if (sized) win.set_size(slint::LogicalSize({float(frame->width), float(frame->height)}));
  window_->show();
  // The position after show(): before the native window exists winit takes it as the content origin, after
  // as the frame origin, which position() reports (a restore before show() drifts by the title bar).
  if (sized) {
    // Once the size applies: placed while still at the preferred size, AppKit would pull a low window up.
    std::weak_ptr<bool> alive = alive_;
    const slint::LogicalPosition pos({float(frame->x), float(frame->y)});
    slint::Timer::single_shot(std::chrono::milliseconds(0), [this, alive, pos] {
      if (!alive.expired() && !closing_) window_->window().set_position(pos);
    });
  }
  if (frame && frame->maximized) win.set_maximized(true);
  apply_view();
  poll_timer_.start(slint::TimerMode::Repeated, std::chrono::milliseconds(100), [this] { tick(); });
  if (autostart_) command("tree.build");
}

gs::app::WindowFrame Document::current_frame() const {
  gs::app::WindowFrame f;
  const auto& win = window_->window();
  const float scale = win.scale_factor() > 0 ? win.scale_factor() : 1.0f;
  const auto pos = win.position();
  const auto size = win.size();
  f.x = int32_t(std::lround(pos.x / scale));
  f.y = int32_t(std::lround(pos.y / scale));
  f.width = int32_t(std::lround(size.width / scale));
  f.height = int32_t(std::lround(size.height / scale));
  f.maximized = win.is_maximized();
  f.full_screen = fullscreen_;
  return f;
}

void Document::apply_settings() {
  if (!ws_) return;
  const auto& st = app_.settings();
  window_->set_tip_copy_node(
      ss("Copy the node id (" +
         std::string(st.data.node_id == gs::app::NodeIdForm::kPio ? "Pio form" : "canonical") + ")"));
  shown_path_.clear();  // re-show the node id in the new form
  applied_ = nullptr;
  apply_browser();
  refresh_menus();
  if (tree_) tree_->apply_settings();
}

// ---- Commands --------------------------------------------------------------------------------------------

MenuState Document::menu_state(std::string_view id) const {
  MenuState m;
  if (!ws_ || closing_) {
    m.enabled = false;
    return m;
  }
  const gs::app::Workspace& w = *ws_;
  const bool src = w.browser().source() != nullptr;
  const gs::app::Command* c = gs::app::find_command(id);
  if (c) {
    // Window commands: the Workspace answers. The app's and the shell's core items default to enabled.
    m.enabled = gs::app::is_window_command(id) ? w.can(id) : true;
    if (c->checkable) m.checked = w.is_on(id);
  }
  if (id == "edit.undo") {
    m.title = w.document().undo_stack().undo_title();
  } else if (id == "edit.redo") {
    m.title = w.document().undo_stack().redo_title();
  } else if (id == "file.save_solution") {
    m.enabled = w.can(id) && !w.job().saving() && !w.awaiting_save();
  } else if (id == "file.revert") {
    m.enabled = !w.browse_mode() && !w.document().untitled() && w.document().edited();
  } else if (id == "file.edit_as_new" || id == "nav.go_to_node" || id == "nav.clear" ||
             id == "browser.escape" || id == "nav.choose_card") {
    m.enabled = w.can(id);
  } else if (id == "view.folded_hands") {
    m.checked = w.is_on(id);
  } else if (id == "edit.copy") {
    m.enabled = !text_focused_;
    m.title = w.tab() == Tab::kBrowser && src ? "Copy Node ID" : "Copy";
  } else if (id == "edit.paste") {
    m.enabled = !text_focused_ && w.tab() == Tab::kBrowser && src;
    m.title = w.tab() == Tab::kBrowser ? "Paste Node ID" : "Paste";
  } else if (id == "edit.cut" || id == "edit.select_all") {
    m.enabled = false;  // text fields handle these keys themselves (the shortcut is dropped while focused)
  } else if (id == "tree.copy_config") {
    m.enabled = !text_focused_ && w.can(id);
  } else if (id == "tree.paste_config") {
    m.enabled = !text_focused_ && w.can(id) && !solving();
  } else if (id == "view.fullscreen") {
    m.title = fullscreen_ ? "Exit Full Screen" : "Enter Full Screen";
  } else if (id == "file.recent.clear") {
    m.enabled = !app_.model().recent().items().empty();
  }
  if (tree_) tree_->menu_state(id, m);  // S2 U3: the range editor sheet's own Undo / Redo while it is open
  return m;
}

void Document::refresh_menus() {
  menus_.refresh([this](std::string_view id) { return menu_state(id); }, text_focused_);
}

void Document::set_dynamic_menus(const std::vector<DynamicItem>& templates,
                                 const std::vector<DynamicItem>& recent,
                                 const std::vector<DynamicItem>& ranges,
                                 const std::vector<DynamicItem>& windows) {
  menus_.set_dynamic("sub:templates", templates);
  std::vector<DynamicItem> tree_templates;
  for (size_t i = 0; i < templates.size(); ++i) {
    DynamicItem d = templates[i];
    d.id = "tree.template:" + std::to_string(i);
    d.title = "Use Tree of " + templates[i].title;
    d.enabled = !browse_mode();
    tree_templates.push_back(std::move(d));
  }
  menus_.set_dynamic("sub:tree_templates", tree_templates);
  menus_.set_dynamic("sub:recent", recent);
  menus_.set_dynamic("sub:load_range", ranges);
  std::vector<DynamicItem> win = windows;
  for (auto& d : win) d.checked = d.id == "window.doc:" + std::to_string(serial_);
  menus_.set_dynamic("window:list", win);
}

void Document::command(std::string_view id) {
  emit("command:" + std::string(id));
  if (app_.dry_run || !ws_ || closing_) return;
  app_.note_activated(*this);
  if (App::is_app_command(id)) {
    app_.app_command(id, this);
    return;
  }
  if (const auto c = find_shell_command(id)) {
    if (c->later() || !c->owner.empty()) {
      set_status(std::string(c->title) +
                 (c->later() ? ": coming in " + c->since : ": arrives with " + c->owner));
      return;
    }
    if (!menu_state(id).enabled) return;  // a disabled item (e.g. a key while it is disabled)
  }
  if (asking_ && may_ask(id) && id != "file.close") {  // a close waits for the question (request_close)
    set_status("Answer the open question first");
    return;
  }
  if (tree_ && tree_->command(id)) {  // S2 U3: Tab 1 takes its commands first
    if (ws_ && !closing_) {
      refresh_job_view();
      update_title();
      tree_->refresh();
    }
    return;
  }
  if (id == "tree.build" || id == "solver.reset") went_ = false;
  if (id == "solver.go") went_ = true;
  if (!shell_command(id)) {
    const Outcome o = ws_->perform(id);
    if (o.kind == Outcome::Kind::kUnhandled) set_status(std::string(id) + ": not available");
    handle(o);
  }
  if (!ws_ || closing_) return;
  apply_view();
  refresh_job_view();
  apply_spot_summary();
  update_title();
  if (tree_) tree_->refresh();
}

bool Document::shell_command(std::string_view id) {
  gs::app::Workspace& w = *ws_;
  if (id == "file.close") {
    request_close();
  } else if (id == "file.revert") {
    revert();
  } else if (id == "file.edit_as_new") {
    app_.edit_as_new(*this);
  } else if (id.starts_with("file.range:")) {
    load_range(size_t(std::atoi(std::string(id.substr(11)).c_str())));
  } else if (id == "view.folded_hands") {
    auto s = app_.settings();
    s.data.show_folded_hands = !s.data.show_folded_hands;  // a setting (v0.1: the state; the overlay is U4b)
    app_.set_settings(s);
  } else if (id == "view.fullscreen") {
    fullscreen_ = !fullscreen_;
    window_->window().set_fullscreen(fullscreen_);
  } else if (id == "window.minimize") {
    window_->window().set_minimized(true);
  } else if (id == "window.zoom") {
    window_->window().set_maximized(!window_->window().is_maximized());
  } else if (id == "nav.go_to_node") {
    w.set_tab(Tab::kBrowser);
    apply_view();
    window_->invoke_focus_node_field();
  } else if ((id == "nav.clear" || id == "browser.escape") && nav_ && nav_->escape()) {
    // S2 U4a: Escape closes an open card picker first
  } else if (id == "nav.clear" || id == "browser.escape") {
    // gui.md §2.12 Esc: unpin / focus cell / selection first, then the action filter.
    if (!interaction_.clear()) filter_.clear();
    apply_grid();
    apply_combo();
  } else if (id == "browser.copy_node_id") {
    copy_text(node_id(), "node id");
  } else if (id == "edit.copy") {
    if (w.tab() == Tab::kBrowser && has_source())
      copy_text(node_id(), "node id");
    else
      copy_text(w.document().doc().to_json(), "spot");
  } else if (id == "edit.paste") {
    std::string t(window_->invoke_paste_from_clipboard());
    while (!t.empty() && (t.back() == '\n' || t.back() == ' ')) t.pop_back();
    if (!t.empty()) {
      window_->set_node_path(ss(t));
      window_->invoke_node_entered(ss(t));
    }
  } else if (id == "edit.cut" || id == "edit.select_all") {
    // text fields only
  } else if (id == "tree.copy_config") {
    const auto r = gs::api::export_pio_config(w.document().doc().spot_json);
    if (!r.status.ok())
      set_status("Copy Config: " + r.status.message);
    else
      copy_text(r.text, "tree configuration (" + std::to_string(r.diagnostics.size()) + " notes)");
  } else if (id == "tree.paste_config") {
    paste_config();
  } else if (id.starts_with("tree.template:")) {
    apply_tree_template(size_t(std::atoi(std::string(id.substr(14)).c_str())));
  } else if (id == "nav.choose_card") {  // ---- S2 U4a
    if (nav_) nav_->choose_card();
    apply_view();
  } else if (id == "file.save_solution" && files_ && files_->show_save_sheet()) {
    // the sheet's Save… performs it (SolutionFilesController::accept)
  } else if (id == "help.help") {
    set_status("iSolver Help: docs/design/gui.md in the source tree (the help book comes later)");
  } else {
    return false;
  }
  return true;
}

// ---- The Workspace's outcomes: prompts, save dialogs, closing --------------------------------------------

void Document::handle(const Outcome& o) {
  if (!ws_ || closing_) return;
  switch (o.kind) {
    case Outcome::Kind::kPrompt:
      show_prompt(o.prompt);
      break;
    case Outcome::Kind::kNeedsPath:
      ask_path(o.save_kind, o.proposed);
      break;
    case Outcome::Kind::kClose:
      close_confirmed();
      return;
    case Outcome::Kind::kDone:
    case Outcome::Kind::kDisabled:
    case Outcome::Kind::kUnhandled:
      break;
  }
  sync_status();
  settle_close();
}

void Document::show_prompt(const gs::app::Prompt& p) {
  ConfirmSpec spec;
  spec.message = p.title;
  spec.detail = p.message;
  spec.accept = spec.destructive = spec.cancel = "";
  Answer accept = Answer::kCancel;
  for (const Answer b : p.buttons) {
    if (b == Answer::kCancel) {
      spec.cancel = "Cancel";
    } else if (b == Answer::kDiscard) {
      spec.destructive = p.discard_title.empty() ? "Discard" : p.discard_title;
    } else {
      spec.accept = std::string(gs::app::answer_title(b));
      accept = b;
    }
  }
  if (spec.cancel.empty()) spec.cancel = "Cancel";  // closing the dialog answers Cancel
  asking_ = true;
  window_->show();  // the window the question is about comes forward (Quit walks the windows)
  std::weak_ptr<bool> alive = alive_;
  app_.confirm(spec, [this, alive, accept](DialogChoice c) {
    if (alive.expired()) return;
    asking_ = false;
    if (!ws_ || closing_) return;
    const Answer a = c == DialogChoice::kAccept        ? accept
                     : c == DialogChoice::kDestructive ? Answer::kDiscard
                                                       : Answer::kCancel;
    emit("prompt-answer:" + std::string(gs::app::answer_title(a)));
    handle(ws_->answer(a));
    if (!ws_ || closing_) return;
    apply_view();
    refresh_job_view();
    update_title();
  });
}

void Document::ask_path(gs::app::SaveKind kind, const fs::path& proposed) {
  const bool solution = kind == gs::app::SaveKind::kSolution;
  DialogRequest r;
  r.kind = DialogKind::kSave;
  r.title = solution ? "Save Solution" : "Save Spot";
  r.directory = proposed.has_parent_path() ? proposed.parent_path()
                                           : app_.library_folder(solution ? gs::app::LibraryFolder::kSolutions
                                                                          : gs::app::LibraryFolder::kTrees);
  r.file_name = proposed.filename().string();
  if (solution)
    r.filters = {{"iSolver solution", {"isol"}}};
  else
    r.filters = {{"iSolver spot", {"ispot"}}};
  r.parent = &window_->window();
  asking_ = true;
  std::weak_ptr<bool> alive = alive_;
  app_.dialogs().run(r, [this, alive, filters = r.filters](std::optional<fs::path> p) {
    if (alive.expired()) return;
    asking_ = false;
    if (!ws_ || closing_) return;
    if (!p) {
      ws_->cancel_pending();
      emit("save-cancelled");
      sync_status();
      settle_close();
    } else {
      const fs::path file = with_default_extension(*p, filters);
      emit("save-to:" + file.string());
      handle(ws_->save_to(file));
    }
    if (!ws_ || closing_) return;
    apply_view();
    refresh_job_view();
    update_title();
  });
}

void Document::request_close(std::function<void(bool)> done) {
  if (closing_ || !ws_) {
    if (done) done(true);
    return;
  }
  const bool in_progress = bool(close_done_);
  auto prev = std::move(close_done_);
  close_done_ = [prev = std::move(prev), done = std::move(done)](bool closed) {
    if (prev) prev(closed);
    if (done) done(closed);
  };
  // A close in progress (its question, its save): this request joins it; asking again would replace the
  // Workspace's pending answer.
  if (in_progress) return;
  if (asking_) {
    // Another question of this window is open (a save dialog, the rebuild question): the close guard runs
    // once it is answered (settle_close).
    close_deferred_ = true;
    return;
  }
  handle(ws_->request_close());
}

void Document::settle_close() {
  if (!close_done_ || closing_ || asking_ || !ws_) return;
  if (ws_->awaiting_save() || ws_->has_pending()) return;  // a save continues the close in tick()
  if (close_deferred_) {  // the question that was open when the close came is answered: close now
    close_deferred_ = false;
    handle(ws_->request_close());
    return;
  }
  auto done = std::move(close_done_);
  close_done_ = nullptr;
  emit("close-cancelled");
  done(false);
}

void Document::close_confirmed() {
  if (closing_) return;
  closing_ = true;
  emit("closed");
  poll_timer_.stop();
  measure_timer_.stop();
  offscreen_timer_.stop();
  auto done = std::move(close_done_);
  close_done_ = nullptr;
  close_deferred_ = false;
  gs::app::Workspace* w = ws_;
  ws_ = nullptr;
  if (w) w->browser().on_changed = nullptr;
  if (tree_) tree_->detach();
  frame_at_close_ = current_frame();
  window_->hide();
  app_.document_closed(*this, w);  // the AppModel drops the Workspace; this object goes after the event
  if (done) done(true);
}

void Document::close_now() {
  if (closing_ || !ws_) return;
  ws_->cancel_pending();
  Outcome o = ws_->request_close();
  if (o.kind == Outcome::Kind::kPrompt) o = ws_->answer(Answer::kDiscard);
  close_confirmed();
}

// ---- Polling ---------------------------------------------------------------------------------------------

void Document::tick() {
  if (!ws_ || closing_) return;
  const auto t = ws_->tick();
  if (t.job.new_log_lines) {
    const auto& log = ws_->job().log();
    const size_t n = std::min(t.job.new_log_lines, log.size());
    for (size_t i = log.size() - n; i < log.size(); ++i) append_log(log[i]);
  }
  if (t.job.rebuilt) {
    applied_ = nullptr;  // set_source drops the snapshot; a new one may reuse its address
    window_->set_has_source(true);
  }
  if (t.loader_changed) {
    if (files_) files_->apply_browse();  // S2 U4a
    const auto phase = ws_->loader().phase();
    window_->set_has_source(ws_->browser().source() != nullptr);
    if (phase == gs::app::SolutionLoader::Phase::kFailed)
      window_->set_browser_placeholder(ss(ws_->status_message()));
    else if (phase == gs::app::SolutionLoader::Phase::kOpen)
      set_status("Opened " + ws_->solution_file().filename().string() +
                 " (read-only; Edit Spot as New to change it)");
    applied_ = nullptr;
  }
  if (t.next) {
    handle(*t.next);
  } else if (t.prompt && !asking_) {
    show_prompt(*t.prompt);
  }
  if (!ws_ || closing_) return;
  if (t.job.state_changed || t.job.progressed || t.job.new_log_lines || t.job.saved || t.job.save_failed ||
      t.loader_changed || t.job.rebuilt)
    refresh_job_view();
  if (t.job.saved || t.job.save_failed || t.loader_changed || t.autosaved) {
    apply_spot_summary();
    update_title();
  }
  const auto state = ws_->job().state();
  if (autostart_ && !went_ && state == JobState::kReady) command("solver.go");
  if (!ws_ || closing_) return;
  if (state == JobState::kRunning && !running_seen_) {
    running_seen_ = true;
    running_since_ = Clock::now();
  }
  if (tree_) tree_->tick();  // S2 U3: the estimate's debounce, the state strip
  sync_status();
  settle_close();
  if (app_.options().measure_s > 0) measure_tick();
}

void Document::sync_status() {
  if (!ws_) return;
  const std::string& s = ws_->status_message();
  if (s == shown_status_) return;
  shown_status_ = s;
  if (s.empty())
    window_->set_status_message("");
  else
    set_status(s);
}

void Document::append_log(const std::string& line) {
  log_->push_back(ss(line));
  constexpr size_t kMax = 500;  // the pane shows the tail; Copy Log copies these (the job keeps 5000)
  if (log_->row_count() > kMax) log_->erase(0);
  window_->set_log_scroll_tick(++log_tick_);
}

void Document::set_status(const std::string& message) {
  window_->set_status_message(ss(message));
  append_log("[iSolver] " + message);
  emit("status:" + message);
}

void Document::copy_text(const std::string& text, const std::string& what) {
  window_->invoke_copy_to_clipboard(ss(text));
  emit("copied:" + text.substr(0, 200));
  set_status("Copied the " + what);
}

void Document::update_title() {
  if (!ws_) return;
  const std::string t = ws_->window_title();
  if (std::string(window_->get_window_title()) == t) return;
  window_->set_window_title(ss(t));
  app_.refresh_dynamic_menus();  // the Window menu lists the titles
}

// ---- Views -----------------------------------------------------------------------------------------------

void Document::apply_view() {
  if (!ws_) return;
  auto& w = *window_;
  const gs::app::Workspace& ws = *ws_;
  const auto& v = ws.browser().view();
  const auto& p = ws.panels();
  w.set_tab(ws.tab() == Tab::kBrowser ? 1 : 0);
  w.set_view_mode(int(v.mode));
  w.set_browse_mode(ws.browse_mode());
  w.set_show_log(p.log);
  w.set_show_node_panel(p.node);
  w.set_show_combo_detail(p.combo);
  w.set_show_dock(p.dock);
  w.set_zoom(1.0f + 0.1f * float(ws.zoom()));  // -3 .. +3 steps of 10 %
  w.set_perf_index(ws.is_on("solver.perf.background") ? 1 : ws.is_on("solver.perf.max") ? 2 : 0);
  w.set_perf_enabled(!ws.browse_mode());
  const bool heat = is_value_mode(v.mode);
  if (heat != w.get_show_heat()) {
    w.set_show_heat(heat);
    applied_ = nullptr;
  }
  refresh_menus();
}

void Document::refresh_job_view() {
  if (!ws_) return;
  auto& w = *window_;
  const gs::app::Workspace& ws = *ws_;
  const gs::app::JobModel& job = ws.job();
  w.set_can_build(ws.can("tree.build"));
  w.set_can_go(ws.can("solver.go"));
  w.set_can_stop(ws.can("solver.stop"));
  w.set_can_edit_as_new(ws.browse_mode() && ws.can("file.edit_as_new"));
  w.set_stale(job.stale());
  if (ws.browse_mode()) {
    using P = gs::app::SolutionLoader::Phase;
    const P ph = ws.loader().phase();
    const bool opening = ph == P::kProbing || ph == P::kOpening;
    w.set_state_text(opening                       ? "Opening"
                     : ph == P::kOpen              ? "Solution (read-only)"
                     : ph == P::kNeedsConfirmation ? "Waiting"
                                                   : "Not loaded");
    w.set_readout_text(ph == P::kOpen ? ss("browse mode") : ss(ws.loader().status_text()));
    w.set_busy(opening);
    refresh_menus();
    return;
  }
  const auto state = job.state();
  const auto& pr = job.progress();
  std::string state_text(gs::app::state_name(state));
  if (!state_text.empty()) state_text[0] = char(std::toupper(static_cast<unsigned char>(state_text[0])));
  if (state == JobState::kFailed && !pr.error.message.empty()) state_text += ": " + pr.error.message;
  if (job.saving()) state_text += " (saving)";
  w.set_state_text(ss(state_text));
  w.set_readout_text(ss(job.status_line()));
  w.set_busy(state == JobState::kBuilding || state == JobState::kStopping || job.saving());

  // The exploitability trace (gs::app::sparkline_path; log scale, the target as a line).
  const gs::api::Targets targets = ws.go_targets();
  std::vector<double> xs, ys;
  for (const auto& [x, y] : job.trace()) {
    xs.push_back(x);
    ys.push_back(y);
  }
  const double target = targets.target_metric;
  const double* tp = target > 0 ? &target : nullptr;
  w.set_spark(spark_data(gs::app::sparkline_path(xs, ys, true, tp, std::max(0.1f, w.get_spark_aspect()))));
  w.set_calc_spark(
      spark_data(gs::app::sparkline_path(xs, ys, true, tp, std::max(0.1f, w.get_calc_spark_aspect()))));

  // The stats block (gui.md §2.3), formatted by the app core.
  const auto s = job.stats();
  std::vector<std::pair<std::string, std::string>> rows;
  rows.emplace_back("State", state_text);
  if (!s.iteration.empty()) rows.emplace_back("Iteration", s.iteration);
  if (!s.exploitability.empty())
    rows.emplace_back(
        "Exploitability",
        s.exploitability + (s.exploitability_chips.empty() ? "" : "  (" + s.exploitability_chips + ")"));
  rows.emplace_back(
      "Target",
      fmt(target, 2) + "% pot" +
          (targets.max_iterations ? ", max " + std::to_string(targets.max_iterations) + " it" : ""));
  if (!s.elapsed.empty()) rows.emplace_back("Elapsed", s.elapsed);
  if (!s.it_per_s.empty()) rows.emplace_back("Speed", s.it_per_s);
  if (!s.eta.empty()) rows.emplace_back("ETA", s.eta);
  if (!s.memory.empty()) rows.emplace_back("Memory", s.memory);
  std::string backend = s.backend;
  if (!s.threads.empty()) backend += (backend.empty() ? "" : ", ") + s.threads;
  if (!s.profile.empty()) backend += (backend.empty() ? "" : ", ") + s.profile;
  if (!backend.empty()) rows.emplace_back("Backend", backend);
  if (!s.values_at.empty()) rows.emplace_back("Values", s.values_at);
  if (!s.stop_reason.empty()) rows.emplace_back("Stopped", s.stop_reason);
  w.set_stats_rows(info_rows(rows));
  refresh_menus();
}

// The Tree tab's read-only spot summary (the editor is S2's U3).
void Document::apply_spot_summary() {
  if (!ws_) return;
  const auto& doc = ws_->document().doc();
  const std::string key = doc.spot_json + "\n" + doc.name;
  if (key == summary_for_) return;
  summary_for_ = key;
  auto& w = *window_;
  const nlohmann::json s = [&] {
    auto j = nlohmann::json::parse(doc.spot_json, nullptr, false);
    return j.is_object() ? j : nlohmann::json::object();
  }();
  w.set_spot_name(ss(doc.title()));
  const auto start = s.value("start", nlohmann::json::object());
  w.set_board_text(ss(start.value("board", std::string())));
  std::vector<std::pair<std::string, std::string>> rows;
  rows.emplace_back("Street", start.value("street", std::string("flop")));
  if (start.contains("pot") && start["pot"].is_number()) rows.emplace_back("Pot", fmt(start["pot"].get<double>(), 1));
  const auto game = s.value("game", nlohmann::json::object());
  if (game.contains("bb") && game["bb"].is_number()) rows.emplace_back("Big blind", fmt(game["bb"].get<double>(), 1));
  std::string ranges;
  const auto r = s.value("ranges", nlohmann::json::object());
  for (const auto& p : s.value("players", nlohmann::json::array())) {
    const std::string id = p.value("id", std::string("?"));
    std::string v = p.value("role", std::string());
    if (p.contains("stack") && p["stack"].is_number())
      v += (v.empty() ? "" : ", ") + std::string("stack ") + fmt(p["stack"].get<double>(), 1);
    rows.emplace_back(id, v);
    if (r.contains(id) && r[id].is_string()) ranges += id + ": " + r[id].get<std::string>() + "\n";
  }
  if (!ranges.empty()) ranges.pop_back();
  w.set_spot_rows(info_rows(rows));
  w.set_ranges_text(ss(ranges));
  std::string sizes;
  const auto tree = s.value("tree", nlohmann::json::object());
  if (const auto sz = tree.find("sizes"); sz != tree.end() && sz->is_object()) {
    for (const char* street : {"flop", "turn", "river"}) {
      const auto it = sz->find(street);
      if (it == sz->end() || !it->is_array()) continue;
      sizes += std::string(street) + ":";
      for (const auto& e : *it) {
        sizes += "  " + e.value("seat", std::string("?")) + " bet " + e.value("bet", std::string("-"));
        if (const std::string rr = e.value("raise", std::string()); !rr.empty()) sizes += " raise " + rr;
      }
      sizes += "\n";
    }
  }
  if (!sizes.empty()) sizes.pop_back();
  w.set_sizes_text(ss(sizes.empty() ? "(tree from the spot's own description)" : sizes));
}

void Document::apply_browser() {
  if (!ws_) return;
  const auto t0 = Clock::now();
  auto& w = *window_;
  const gs::app::BrowserModel& b = ws_->browser();
  w.set_grid_dimmed(nav_ && nav_->apply());  // S2 U4a: the progress-bar-and-dim rule (> 150 ms)
  const gs::api::Status& err = b.error();
  w.set_error_text(err.ok() ? slint::SharedString() : ss(err.message));
  const gs::app::BrowserSnapshot* s = b.snapshot();
  refresh_menus();
  if (!s || s == applied_) return;  // on_changed also fires for loading / error changes
  applied_ = s;
  ++grid_updates_;
  const auto& h = s->node().header;
  const auto form = app_.settings().data.node_id;
  w.set_grid_title(ss(s->grid.title + "   @ it " + std::to_string(s->node().iteration)));
  line_.apply(b.line_boxes(), app_.settings().appearance.four_colour_deck);
  const std::string id = b.node_id(form);
  if (h.path != shown_path_) {  // only on navigation, so a 10 Hz refresh never overwrites typing
    shown_path_ = h.path;
    w.set_node_path(ss(id));
  }
  w.set_node_id_text(ss(id));
  // Node panel (gui.md §2.5 "NODE"), formatted by the app core.
  const gs::app::NodePanel np = b.node_panel(form);
  std::string info = "Board " + np.board + "    Pot " + np.pot + "\n";
  if (!np.stacks.empty()) info += "Stacks " + np.stacks + "\n";
  for (const auto& seat : np.seats) {
    // The core's fields carry their labels ("372.0 combos", "EV 27.33", "Eq 49.5%", "EQR 98%").
    info += seat.name + (seat.acting ? " *" : "") + "   " + seat.combos;
    for (const std::string* v : {&seat.ev, &seat.equity, &seat.eqr})
      if (!v->empty()) info += "   " + *v;
    info += "\n";
  }
  info += np.to_act + (np.values_note.empty() ? "" : "    " + np.values_note) + "    query " +
          fmt(s->latency_ms, 1) + " ms";
  w.set_node_info(ss(info));
  w.set_action_rows(action_rows(s->grid));
  apply_grid();
  apply_combo();
  const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
  probe_.note_update(ms);
  probe_.note_latency(s->latency_ms);
  if (!first_grid_) {
    first_grid_ = true;
    if (on_first_grid) on_first_grid();
  }
}

// The strategy grid, the action summary and the heat legend with the action filter and the selection
// (gui_s1_components.md §4.2 items 1-2).
void Document::apply_grid() {
  if (!ws_) return;
  auto& w = *window_;
  const gs::app::BrowserModel& b = ws_->browser();
  const gs::app::BrowserSnapshot* s = b.snapshot();
  static const gs::app::GridModel kEmpty;
  const gs::app::GridModel& g = s ? s->grid : kEmpty;
  // The filter names engine actions of one node: navigating elsewhere drops it.
  const std::string path = s ? s->node().header.path : std::string();
  if (path != filter_path_) {
    filter_.clear();
    filter_path_ = path;
  }
  const gs::app::FilterView fv = gs::app::filter_view(g, filter_);
  grid_.apply(g, fv);
  grid_.set_selection(interaction_.selection);
  summary_.apply(g, fv, filter_);
  w.set_pinned_cell(interaction_.pinned);
  if (w.get_grid_focus_cell() != interaction_.focused) w.set_grid_focus_cell(interaction_.focused);
  if (s && is_value_mode(b.view().mode)) {
    const gs::app::GridOptions o = b.grid_options();
    heat_.apply(gs::app::heat_legend(gs::app::value_scale(s->node(), o), o.mode, o.format,
                                     double(s->node().header.pot)));
    w.set_heat_low(ss(heat_.low));
    w.set_heat_mid(ss(heat_.mid));
    w.set_heat_high(ss(heat_.high));
    w.set_heat_description(ss(heat_.description));
  }
}

// The combo detail of GridInteraction::detail_class() (item 3).
void Document::apply_combo() {
  if (!ws_) return;
  auto& w = *window_;
  const gs::app::BrowserModel& b = ws_->browser();
  const gs::app::BrowserSnapshot* s = b.snapshot();
  gs::app::ComboTableOptions o;
  o.sort = combo_sort_;
  o.descending = combo_descending_;
  o.band_order = b.appearance().band_order;
  o.palette = b.appearance().palette;
  o.format = b.number_format();
  static const gs::api::NodeView kNoNode;
  const int seat = s ? (s->grid.seat >= 0 ? s->grid.seat : s->node().header.actor) : 0;
  combo_table_ = gs::app::combo_table(s ? s->node() : kNoNode, seat, s ? interaction_.detail_class() : -1, o);
  combo_.apply(combo_table_, combo_sort_, combo_descending_);
  w.set_combo_title(ss(combo_.title));
  w.set_combo_caption(ss(combo_.caption));
  w.set_combo_empty_text(
      ss(combo_.empty_text.empty() ? "Hover or click a hand in the grid" : combo_.empty_text));
  w.set_combo_class_row(combo_.class_row);
  w.set_combo_sort_column(combo_.sort_column);
  w.set_combo_sort_descending(combo_.descending);
}

// ---- Shell items ------------------------------------------------------------------------------------------

void Document::paste_config() {
  const std::string text(window_->invoke_paste_from_clipboard());
  if (text.empty()) {
    set_status("Paste Config: the clipboard is empty");
    return;
  }
  const auto r = gs::api::import_pio_config(text, ws_->document().doc().spot_json, false);
  for (const auto& d : r.diagnostics) append_log("[Paste Config] " + d.message);
  if (!r.status.ok()) {
    set_status("Paste Config: " + r.status.message);
    return;
  }
  if (ws_->edit_spot("Paste Config", r.spot_json))
    set_status("Pasted the tree configuration (" + std::to_string(r.diagnostics.size()) + " notes)");
  else
    set_status("Paste Config: the tree configuration is already the spot's");
}

void Document::apply_tree_template(size_t index) {
  const auto& t = app_.templates();
  if (browse_mode() || index >= t.size()) return;
  gs::api::Status st;
  const auto tpl = gs::app::load_spot_document(t[index].path, &st);
  if (!tpl) {
    set_status("Tree template: " + st.message);
    return;
  }
  auto cur = nlohmann::json::parse(ws_->document().doc().spot_json, nullptr, false);
  const auto src = nlohmann::json::parse(tpl->spot_json, nullptr, false);
  if (!cur.is_object() || !src.is_object() || !src.contains("tree")) {
    set_status("Tree template: " + t[index].title + " has no tree");
    return;
  }
  cur["tree"] = src["tree"];
  if (ws_->edit_spot("Use Tree Template", cur.dump()))
    set_status("Tree of “" + t[index].title + "” applied");
  else
    set_status("Tree of “" + t[index].title + "” is already the spot's");
}

void Document::load_range(size_t index) {
  const auto& r = app_.ranges();
  if (index >= r.size()) return;
  std::string err;
  const auto text = gs::app::load_range_file(r[index].file, &err);
  if (!text) {
    set_status("Load Range: " + err);
    return;
  }
  // v0.1: the range goes to the clipboard; the range editor that takes it directly is S2's U3.
  copy_text(*text, "range “" + r[index].title + "” (paste it into the range editor)");
}

void Document::revert() {
  const fs::path f = ws_->document().file();
  gs::api::Status st;
  auto d = gs::app::load_spot_document(f, &st);
  if (!d) {
    set_status("Revert: " + st.message);
    return;
  }
  ws_->document().reset(std::move(*d), f);
  set_status("Reverted to the saved " + f.filename().string());
}

// ---- Measurement (--measure; the S0 frame probe) --------------------------------------------------------

void Document::start_autostart() {
  autostart_ = true;
  if (ws_ && ws_->job().state() == JobState::kEmpty && ws_->can("tree.build")) command("tree.build");
}

void Document::measure_tick() {
  if (measuring_done_ || !ws_) return;
  const auto& o = app_.options();
  const bool running = ws_->job().state() == JobState::kRunning;
  if (!probe_.running()) {
    if (running && first_grid_ && running_seen_ &&
        Clock::now() - running_since_ > std::chrono::duration<double>(o.measure_delay_s)) {
      window_->set_frame_probe(true);
      probe_.start();
      std::fprintf(stderr, "isolver-gui: measuring frames for %.1f s at iteration %u\n", o.measure_s,
                   ws_->job().progress().iteration);
      measure_timer_.start(slint::TimerMode::SingleShot, std::chrono::milliseconds(int64_t(o.measure_s * 1000)),
                           [this] { finish_measurement(); });
      std::weak_ptr<bool> alive = alive_;
      slint::Timer::single_shot(std::chrono::milliseconds(300), [this, alive] {
        if (alive.expired() || closing_ || measuring_done_ || probe_.frames() >= 3) return;
        std::fprintf(stderr, "isolver-gui: no on-screen frames (window not composited); rendering offscreen\n");
        offscreen_timer_.start(slint::TimerMode::Repeated, std::chrono::milliseconds(16), [this] {
          const auto t0 = Clock::now();
          (void)window_->window().take_snapshot();
          probe_.note_offscreen(std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
        });
      });
    }
    return;
  }
  if (!running) finish_measurement();
}

void Document::finish_measurement() {
  if (measuring_done_ || !ws_) return;
  measuring_done_ = true;
  offscreen_timer_.stop();
  probe_.stop();
  window_->set_frame_probe(false);
  const auto st = probe_.stats();
  std::string text = FrameProbe::format(st);
  const auto& job = ws_->job();
  char extra[400];
  std::snprintf(
      extra, sizeof extra,
      "  solve: %s, backend %s, %d threads, iteration %u, %.1f ms/iteration, %d grid updates in total\n",
      std::string(gs::app::state_name(job.state())).c_str(), job.progress().backend.c_str(),
      job.progress().threads, job.progress().iteration, job.progress().ms_per_iteration, grid_updates_);
  text += extra;
  std::fputs(text.c_str(), stdout);
  std::fflush(stdout);
  const auto& o = app_.options();
  if (!o.report.empty()) std::ofstream(o.report, std::ios::app) << text;
  if (!o.snapshot.empty()) {
    std::string err;
    if (snapshot_window(window_->window(), o.snapshot, &err))
      std::fprintf(stderr, "isolver-gui: snapshot %s\n", o.snapshot.c_str());
    else
      std::fprintf(stderr, "isolver-gui: snapshot failed: %s\n", err.c_str());
  }
  app_.quit_now(0);
}

}  // namespace isolver
