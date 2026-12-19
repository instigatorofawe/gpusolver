#include "document.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <nlohmann/json.hpp>
#include <thread>

#include "adapters.hpp"
#include "app.hpp"
#include "app/commands.hpp"
#include "app/features.hpp"
#include "app/deep_link.hpp"
#include "app/format.hpp"
#include "app/line_view.hpp"
#include "app/live_seats.hpp"
#include "app/pk_line.hpp"
#include "app/views.hpp"
#include "browser_nav.hpp"     // S2 U4a
#include "compare_nodes_controller.hpp"  // U11
#include "node_lock_controller.hpp"  // U11
#include "png.hpp"             // U15: Grid Image export
#include "solution_files.hpp"  // S2 U4a
#include "shell_catalog.hpp"   // UA4: heads-up-only titles
#include "app/live_fields.hpp"  // UA6: live formats
#include "live_layout.hpp"      // UA6: live templates and probes
#include "status_text.hpp"     // L1: the status bar
#include "gpusolver/api/poker.hpp"
#include "app/preflop.hpp"
#include "platform.hpp"
#include "preflop_tab.hpp"             // MC7
#include "abstraction_controller.hpp"  // UA7
#include "rake_editor_controller.hpp"  // UA5
#include "threeway_tab.hpp"            // UA4
#include "runouts_controller.hpp"      // U10
#include "tree_editor_controller.hpp"  // U9
#include "preflop_tree_editor_controller.hpp"  // MC21b
#include "tree_tab.hpp"                // S2 U3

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

std::vector<InfoRow> info_rows_vec(const std::vector<std::pair<std::string, std::string>>& rows) {
  std::vector<InfoRow> out;
  out.reserve(rows.size());
  for (const auto& [k, v] : rows) out.push_back(InfoRow{ss(k), ss(v)});
  return out;
}

// Tooltips carry the shortcut (gui.md §2.12: "every button's tooltip shows its shortcut").
std::string tip(std::string_view id, const std::string& text) {
  if (const auto c = find_shell_command(id); c && !c->shortcut.empty())
    return text + "  (" + gs::app::shortcut_text(c->shortcut, gs::app::current_platform()) + ")";
  return text;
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

// UA4 (gui_contracts.md §4.21): why a heads-up-only view is off at the shown node, "" when it is not a 3-way pot's
// node or `id` is no such view. The status line shows it when the view is invoked while off (its key, a button).
std::string heads_up_only_why(const gs::app::Workspace& w, std::string_view id) {
  const char* name = id == "analysis.runouts"       ? "Runouts"
                     : id == "view.runout_strip"     ? "The runout strip"
                     : id == "analysis.node_locking" ? "Node Locking"
                                                     : nullptr;
  const auto* snap = name && w.browser().source() ? w.browser().snapshot() : nullptr;
  return snap ? gs::app::heads_up_only_reason(snap->node(), name) : std::string();
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------

Document::Document(App& app, gs::app::Workspace& ws, int serial)
    : app_(app),
      ws_(&ws),
      serial_(serial),
      window_(DocumentWindow::create()),
      views_(window_, BrowserViews::Host{
                          [this](std::string_view id) { command(id); },
                          [this](const std::string& e) { emit(e); },
                          [this](const std::string& text, const std::string& what) { copy_text(text, what); },
                          [this](const std::string& m) { set_status(m); },
                          [this]() -> const gs::app::Settings& { return app_.settings(); },
                          [this](const gs::app::Settings& st) { app_.set_settings(st); },
                          [this]() -> gs::app::BrowserSplits {
                            return gs::app::load_browser_splits(app_.model().ui_state());
                          },
                          [this](const gs::app::BrowserSplits& s, bool flush) {
                            gs::app::save_browser_splits(app_.model().ui_state(), s);
                            if (flush) app_.save_ui_state();
                          },
                          [this](std::vector<int> preselect) { open_node_locking(std::move(preselect)); },
                      }) {
  autostart_ = app_.options().autostart && !ws.browse_mode();
  log_ = std::make_shared<slint::VectorModel<slint::SharedString>>();
  stats_rows_ = std::make_shared<slint::VectorModel<InfoRow>>();
  last_queries_sent_ = ws.browser().queries_sent();
  ws.browser().on_changed = [this] { apply_browser(); };
  bind_window();
  // MC7: a preflop document (decided at open: its spot's shape) gets the preflop tab and the spot selector in
  // place of the HU tree tab; both own the window's TreeState, so only one exists.
  window_->set_preflop(ws.preflop());
  if (ws.preflop()) {
    pf_ = std::make_unique<PreflopTabController>(app_, ws, *window_, PreflopTabController::Host{
        [this](const std::string& m) { set_status(m); }, [this](const std::string& e) { emit(e); },
        [this](std::string_view id) { command(id); },
        [this] {
          if (!ws_ || closing_) return;
          refresh_job_view();
          apply_spot_summary();
          update_title();
        }});
    const auto tabs = document_tabs();
    for (size_t i = 0; i < tabs.size() && i < tabs_->row_count(); ++i)
      if (tabs[i].tab == Tab::kTree) {
        TabEntry e = *tabs_->row_data(i);
        e.title = ss("Preflop Setup and Calculations");
        tabs_->set_row_data(i, e);
      }
  } else if (ws.three_way()) {
    // UA4: a 3-way postflop document gets the 3-way setup tab (it owns TreeState as the preflop tab does).
    window_->set_three_way(true);
    tw_ = std::make_unique<ThreeWayTabController>(app_, ws, *window_, ThreeWayTabController::Host{
        [this](const std::string& m) { set_status(m); }, [this](const std::string& e) { emit(e); },
        [this] {
          if (!ws_ || closing_) return;
          refresh_job_view();
          apply_spot_summary();
          update_title();
        }});
    const auto tabs = document_tabs();
    for (size_t i = 0; i < tabs.size() && i < tabs_->row_count(); ++i)
      if (tabs[i].tab == Tab::kTree) {
        TabEntry e = *tabs_->row_data(i);
        e.title = ss("3-way Postflop Setup and Calculations");
        tabs_->set_row_data(i, e);
      }
  } else
  tree_ = std::make_unique<TreeTabController>(app_, ws, *window_, TreeTabController::Host{
      [this](const std::string& m) { set_status(m); }, [this](const std::string& e) { emit(e); },
      [this](const std::string& l) { append_log(l); }, [this](std::string_view id) { command(id); },
      [this] {
        if (!ws_ || closing_) return;
        refresh_job_view();
        apply_spot_summary();
        update_title();
      },
      [this] { refresh_menus(); }, [this] { drop_hover(); }});
  nav_ = std::make_unique<NavController>(*this);              // S2 U4a
  files_ = std::make_unique<SolutionFilesController>(*this);  // S2 U4a
  bind_game_chooser();                                        // UA3
  // UA5: the rake editor sheet (preflop: Rake ▸ Custom...) and the heads-up tree tab's "from structure" row.
  rake_ = std::make_unique<RakeEditorController>(app_.model().rake_library(), *window_, RakeEditorController::Host{
      [this](const std::string& m) { set_status(m); }, [this](const std::string& e) { emit(e); },
      [this]() -> gs::app::PreflopTabModel* { return pf_ && ws_ && !closing_ ? &pf_->model() : nullptr; },
      [this]() -> gs::app::TreeTabModel* { return tree_ && ws_ && !closing_ ? &tree_->model() : nullptr; },
      [this] {
        if (!ws_ || closing_) return;
        if (tree_) tree_->refresh();
        if (pf_) pf_->refresh();
        refresh_job_view();
        apply_spot_summary();
        update_title();
        refresh_menus();
      },
      [this] {
        if (pf_ && ws_ && !closing_) pf_->push_rake();
      },
      [this] { drop_hover(); },
      [this] {
        if (!ws_ || closing_) return;
        if (pf_) pf_->push_rake();
        window_->invoke_focus_tree_tab();
      }});
  // UA7: the card-abstraction sheet, the Postflop section's Build / Find…, the app's background builds' waits.
  abs_ = std::make_unique<AbstractionController>(app_, *window_, AbstractionController::Host{
      [this](const std::string& m) { set_status(m); }, [this](const std::string& e) { emit(e); },
      [this]() -> gs::app::Workspace* { return ws_ && !closing_ ? ws_ : nullptr; },
      [this]() -> gs::app::PreflopTabModel* { return pf_ && ws_ && !closing_ ? &pf_->model() : nullptr; },
      [this] {
        if (!ws_ || closing_) return;
        if (pf_) {
          pf_->refresh();
          pf_->push_abstraction();
        }
        refresh_job_view();
        apply_spot_summary();
        update_title();
        refresh_menus();
      },
      [this] {  // Solve when built: Go when the tree is built, else Build then Go when Ready
        if (!ws_ || closing_) return;
        if (ws_->can("solver.go")) {
          command("solver.go");
        } else if (ws_->can("tree.build")) {
          autostart_ = true;
          went_ = false;
          command("tree.build");
        }
      },
      [this](const fs::path& f) { use_abstraction_file(f); },
      [this](std::function<void(std::optional<fs::path>)> done) {
        DialogRequest r;
        r.kind = DialogKind::kOpen;
        r.title = "Import Card Abstraction";
        r.filters = {{"Card abstraction", {"gsabs"}}};
        r.parent = &window_->window();
        std::weak_ptr<bool> alive = alive_;
        app_.dialogs().run(r, [alive, done](std::optional<fs::path> p) {
          if (!alive.expired()) done(p);
        });
      },
      [this] { drop_hover(); },
      [this] {
        if (!ws_ || closing_) return;
        if (pf_) pf_->refresh();
        window_->invoke_focus_tree_tab();
      }});
  tree_editor_ = std::make_unique<TreeEditorController>(
      app_, ws,
      [this] {
        if (!ws_ || closing_) return;
        if (tree_) tree_->refresh();
        refresh_job_view();
        apply_spot_summary();
        update_title();
      },
      [this](const std::string& m) { set_status(m); }, [this](const std::string& e) { emit(e); });
  if (ws.preflop())  // MC21b: Tree ▸ Tree Editor… in a preflop document
    pf_editor_ = std::make_unique<PreflopTreeEditorController>(app_, ws, PreflopTreeEditorController::Host{
        [this] {
          if (!ws_ || closing_) return;
          if (pf_) pf_->refresh();
          refresh_job_view();
          apply_spot_summary();
          update_title();
          refresh_menus();
        },
        [this](const std::string& m) { set_status(m); }, [this](const std::string& e) { emit(e); }});
  runouts_ = std::make_unique<RunoutsController>(app_, *this, ws);  // U10
  node_lock_ = std::make_unique<NodeLockController>(app_, ws, NodeLockController::Host{
      [this](const std::string& m) { set_status(m); },
      [this](const std::string& e) { emit(e); },
      [this] {
        if (!ws_ || closing_) return;
        applied_ = nullptr;
        apply_browser_now();
        refresh_menus();
        refresh_job_view();
        sync_status();
      },
      [this](const std::string& pending_json) {
        if (!ws_ || closing_) return;
        handle(ws_->rebuild_without_isomorphism(pending_json));
        refresh_job_view();
        if (tree_) tree_->refresh();
        update_title();
      },
      [this](const gs::api::NodeView& before, const gs::api::NodeView& after) {
        if (!ws_ || closing_ || !compare_nodes_) return;
        emit("compare-preview:" + before.header.path);
        compare_nodes_->open_pair(before, after, "Original", "Adjusted", false);
      },
  });
  compare_nodes_ = std::make_unique<CompareNodesController>(app_, ws, CompareNodesController::Host{
      [this](const std::string& m) { set_status(m); },
      [this](const std::string& e) { emit(e); },
  });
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

void Document::drop_hover() {
  slint::ComponentWeakHandle<DocumentWindow> weak(window_);
  slint::invoke_from_event_loop([weak] {
    if (auto w = weak.lock()) (*w)->window().dispatch_pointer_exit_event();
  });
}

Document::~Document() {
  *alive_ = false;
  if (focus_token_ != 0) {
    unregister_window_activated(focus_token_);
    focus_token_ = 0;
  }
  poll_timer_.stop();
  measure_timer_.stop();
  offscreen_timer_.stop();
  if (ws_) ws_->browser().on_changed = nullptr;  // never: App::document_closed detaches first
  // The window goes from the event loop's queue, not here. A closed Document is destroyed in a single-shot
  // timer (App::document_closed), and Slint 1.19's TimerList::activate_expired still calls a timer that
  // expired in the same pass after an earlier callback removed it: the log pane's scroll timer then ran
  // on a freed component (a crash seen in the Linux gate after a window closed right after a log line).
  // Until then, nothing may call into this Document: a changed handler (text-focused) or a late event would.
  // The controllers and BrowserViews unbind their globals in their destructors.
  window_->on_text_focus_changed([](bool) {});
  window_->on_window_resized([](float, float) {});
  window_->on_command([](slint::SharedString) {});
  window_->on_take_action([](int) {});
  window_->on_node_entered([](slint::SharedString) {});
  window_->on_line_action_clicked([](int, int) {});
  window_->on_line_chance_clicked([](int) {});
  window_->on_line_box_clicked([](int) {});
  {
    auto& g = window_->global<GameChooserState>();  // UA3
    g.on_row_clicked([](int) {});
    g.on_row_double_clicked([](int) {});
    g.on_moved([](int) {});
    g.on_accepted([] {});
    g.on_cancelled([] {});
    g.on_geometry([](int, float, float, float, float) {});
  }
  window_->on_copy_log([] {});
  window_->on_copy_last_log([] {});
  window_->on_clear_log([] {});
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
  views_.bind(ws_);  // S2 U4b: grid, summary, combo detail, NODE / VIEW, dock (ViewsBridge)
  w.set_line_boxes(line_.boxes);
  w.set_log_lines(log_);
  w.set_stats_rows(stats_rows_);
  init_live_layout(w.global<LiveLayout>());  // UA6
  // L1: the tab strip (document_tabs(), Browser first) and the Linux Settings ▸ Theme submenu.
  tabs_ = std::make_shared<slint::VectorModel<TabEntry>>();
  for (const auto& t : document_tabs()) {
    TabEntry e{};
    e.id = ss(std::string(t.command));
    e.title = ss(std::string(t.title));
    e.tip = ss(tip(t.command, std::string(t.tip)));
    e.enabled = true;
    tabs_->push_back(e);
  }
  w.set_tabs(tabs_);
  w.on_tab_geometry([this](int i, float x, float y, float width, float height) {
    if (i < 0) return;
    if (size_t(i) >= tab_geometry_.size()) tab_geometry_.resize(size_t(i) + 1);
    tab_geometry_[size_t(i)] = {x, y, width, height};
  });
  link_buttons_ = std::make_shared<slint::VectorModel<MenuEntry>>();  // UA2
  w.set_link_buttons(link_buttons_);
  w.on_link_geometry([this](int i, float x, float y, float width, float height) {
    if (i < 0) return;
    if (size_t(i) >= link_geometry_.size()) link_geometry_.resize(size_t(i) + 1);
    link_geometry_[size_t(i)] = {x, y, width, height};
  });
  theme_menu_ = std::make_shared<slint::VectorModel<MenuEntry>>();
  w.set_sub_theme(theme_menu_);
  apply_theme_menu();
  w.set_tip_build(ss(tip("tree.build", "Build the tree and allocate the solver")));
  w.set_tip_go(ss(tip("solver.go", "Start or resume solving")));
  w.set_tip_stop(ss(tip("solver.stop", "Stop at the next iteration boundary")));

  w.on_command([this](slint::SharedString id) { command(std::string_view(id)); });
  w.on_node_entered([this](slint::SharedString text) {
    const std::string s(text);
    emit("node-entered:" + s);
    if (gs::app::is_deep_link(s)) {
      app_.open_url(s);
      return;
    }
    if (!ws_) return;
    if (!ws_->browser().go_to_input(s)) set_status("Node: " + ws_->browser().error().message);
  });
  // The grid, the action filter and the combo detail: BrowserViews::bind (S2 U4b).
  // Line view (item 4).
  w.on_line_action_clicked([this](int box, int action) {
    emit("line-action:" + std::to_string(box) + ":" + std::to_string(action));
    if (ws_ && box >= 0) ws_->browser().rebranch(size_t(box), action);
  });
  w.on_line_box_clicked([this](int box) {
    emit("line-box:" + std::to_string(box));
    if (!ws_) return;
    const auto boxes = ws_->browser().line_boxes(&ws_->locks_doc());
    if (box >= 0 && size_t(box) < boxes.size() && !boxes[size_t(box)].current)
      ws_->browser().go_to(boxes[size_t(box)].path);
  });
  w.on_line_chance_clicked([this](int box) {
    emit("line-chance:" + std::to_string(box));
    if (nav_) nav_->chance_clicked(box);  // S2 U4a: the card picker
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
  w.on_window_resized([this](float width, float height) { sync_window_layout(width, height); });
  w.on_copy_log([this] {
    flush_pending_logs();
    std::string all;
    for (size_t i = 0; i < log_->row_count(); ++i) all += std::string(*log_->row_data(i)) + "\n";
    copy_text(all, "log");
  });
  w.on_copy_last_log([this] {
    flush_pending_logs();
    if (log_->row_count()) copy_text(std::string(*log_->row_data(log_->row_count() - 1)), "last log line");
  });
  w.on_clear_log([this] {
    emit("clear-log");
    pending_logs_.clear();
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
  std::weak_ptr<bool> focus_alive = alive_;
  focus_token_ = register_window_activated(win, [this, focus_alive] {
    if (!focus_alive.expired() && ws_ && !closing_) app_.note_activated(*this);
  });
  was_window_active_ = window_is_active(win) == 1;
  if (sized)
    sync_window_layout(float(frame->width), float(frame->height), true);
  else
    sync_window_layout(-1.0f, -1.0f, true);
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

// Linux Settings ▸ Theme: Light / Dark as radio items (macOS: Settings ▸ Appearance ▸ Theme only).
void Document::apply_theme_menu() {
  const bool dark = app_.settings().appearance.ui_theme() == gs::app::UiTheme::kDark;
  const std::vector<MenuEntry> theme = {make_entry("app.theme.light", "Light", true, true, !dark),
                                        make_entry("app.theme.dark", "Dark", true, true, dark)};
  if (theme_menu_->row_count() != theme.size()) {
    theme_menu_->set_vector(theme);
    return;
  }
  for (size_t i = 0; i < theme.size(); ++i)
    if (!(theme_menu_->row_data(i) == theme[i])) theme_menu_->set_row_data(i, theme[i]);
}

void Document::apply_settings() {
  if (!ws_) return;
  apply_theme_menu();
  sync_window_layout(-1.0f, -1.0f, true);
  shown_path_.clear();  // re-show the node id in the new form
  applied_ = nullptr;
  apply_browser_now();
  refresh_menus();
  if (tree_) tree_->apply_settings();
  if (tree_editor_) tree_editor_->apply_settings();
  if (pf_editor_) pf_editor_->apply_settings();
  if (runouts_) runouts_->apply_settings();
  apply_theme();
}

void Document::apply_theme() {
  if (node_lock_) node_lock_->apply_settings();
  if (compare_nodes_) compare_nodes_->apply_settings();
}

void Document::sync_window_layout(float width, float height, bool force) {
  if (!ws_ || closing_) return;
  if (width > 0.0f && height > 0.0f) {
    last_win_w_ = width;
    last_win_h_ = height;
  } else {
    const auto& win = window_->window();
    const float scale = win.scale_factor() > 0 ? win.scale_factor() : 1.0f;
    const auto sz = win.size();
    if (sz.width > 0 && sz.height > 0) {
      last_win_w_ = float(sz.width) / scale;
      last_win_h_ = float(sz.height) / scale;
    }
  }
  const gs::app::ActiveBrowserLayout next =
      gs::app::resolve_browser_layout(app_.settings().appearance.browser_layout, last_win_w_, last_win_h_);
  const bool changed = ws_->active_layout() != next;
  if (!layout_synced_ || changed || force) {
    layout_synced_ = true;
    ws_->set_active_layout(next);
    views_.apply_layout(next);
    if (changed) {
      emit(std::string("layout:") + (next == gs::app::ActiveBrowserLayout::kSmall ? "small" : "large"));
      refresh_menus();
    }
  }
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
  // UA4 (gui_contracts.md §4.21): a heads-up-only view says why it is off at a node in a 3-way pot, in its title.
  auto hu_only = [&](const gs::api::NodeView& n) {
    const std::string suf = gs::app::heads_up_only_suffix(n);
    if (suf.empty()) return;
    if (const auto sc = find_shell_command(id)) m.title = sc->menu_title() + suf;  // the shell's items (Analysis)
  };
  if (id == "edit.undo") {
    m.title = w.document().undo_stack().undo_title();
  } else if (id == "edit.redo") {
    m.title = w.document().undo_stack().redo_title();
  } else if (id == "file.save_solution") {
    m.enabled = w.can(id) && !w.saving_solution();
  } else if (id == "fav.add_node") {
    m.enabled = !w.solution_id().empty() && src;
  } else if (id == "fav.add_spot") {
    m.enabled = !w.solution_id().empty();
  } else if (id == "fav.manage" || id == "window.library") {
    m.enabled = true;
  } else if (id == "file.revert") {
    m.enabled = !w.browse_mode() && !w.document().untitled() && w.document().edited();
  } else if (id == "file.edit_as_new" || id == "nav.go_to_node" || id == "nav.clear" ||
             id == "browser.escape" || id == "nav.choose_card" || id == "nav.random_flop" || id == "nav.last_flop" ||
             id == "file.find_abstraction") {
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
  } else if (id == "tree.editor") {
    // MC21b: routed by document kind; a preflop document's editor also opens (read-only) in browse mode.
    m.enabled = pf_editor_ ? true : !w.browse_mode() && w.supports_tree_editing();
  } else if (id == "view.fullscreen") {
    m.title = fullscreen_ ? "Exit Full Screen" : "Enter Full Screen";
  } else if (id == "file.recent.clear") {
    m.enabled = !app_.model().recent().items().empty();
  } else if (id == "analysis.range_explorer") {
    m.enabled = src;
  } else if (id == "analysis.runouts") {
    m.enabled = w.supports_runouts();
    if (const auto* snap = w.browser().snapshot(); src && snap)  // UA4: why it is off in a 3-way pot
      hu_only(snap->node());
  } else if (id == "view.line_freq_overlay") {
    m.enabled = src;
    m.checked = w.browser().view().line_freq_overlay;
  } else if (id == "view.runout_strip") {
    m.enabled = w.supports_runouts();
    if (const auto* snap = w.browser().snapshot(); src && snap) hu_only(snap->node());
    m.checked = w.browser().view().runout_strip;
  } else if (id == "view.layout.auto" || id == "view.layout.large" || id == "view.layout.small") {
    m.enabled = true;
    const auto mode = app_.settings().appearance.browser_layout;
    m.checked = (id == "view.layout.auto" && mode == gs::app::BrowserLayoutMode::kAuto) ||
                (id == "view.layout.large" && mode == gs::app::BrowserLayoutMode::kLarge) ||
                (id == "view.layout.small" && mode == gs::app::BrowserLayoutMode::kSmall);
  } else if (id == "view.hand_layout.classes" || id == "view.hand_layout.top_two" ||
             id == "view.hand_layout.made_draw" || id == "view.hand_layout.key_cards") {
    const bool omaha = src && (w.browser().is_omaha() || w.omaha());
    // Made x draw and Key cards (PL7e): postflop nodes only.
    m.enabled = omaha && (id != "view.hand_layout.made_draw" || views_.plo_made_draw_enabled()) &&
                (id != "view.hand_layout.key_cards" || views_.plo_key_cards_enabled());
    const auto cur = views_.plo_hand_layout();
    m.checked = omaha && ((id == "view.hand_layout.classes" && cur == gs::app::PloHandLayout::kClasses) ||
                          (id == "view.hand_layout.top_two" && cur == gs::app::PloHandLayout::kTopTwo) ||
                          (id == "view.hand_layout.made_draw" && cur == gs::app::PloHandLayout::kMadeDraw) ||
                          (id == "view.hand_layout.key_cards" && cur == gs::app::PloHandLayout::kKeyCards));
  } else if (id == "analysis.node_locking") {
    // UA1 / MC18 (gui_contracts.md §4.15): in a preflop document the node's flags decide (a live nlhe_mccfr job's
    // preflop decisions lock by hand class; an opened file shows the locks it holds read-only); heads-up documents
    // keep the capability gate (an opened HU file still shows its locks read-only).
    const auto* snap = w.browser().snapshot();
    m.enabled = src && snap && w.node_lock_access(snap->node()).enabled;
    if (src && snap) hu_only(snap->node());  // UA4
  } else if (id == "analysis.compare_nodes") {
    m.enabled = w.has_compare() && !w.omaha() && !w.browser().is_omaha();
  } else if (id == "analysis.solve_exact") {  // UA2: at a 2-way or 3-way postflop node of a blueprint
    const auto* snap = w.browser().snapshot();
    m.enabled = src && w.preflop() && snap && gs::app::exact_solve_applies(snap->node());
    const auto a = app_.model().availability(w);
    if (a && a->hit) m.title = "Open Exact Solution";
  } else if (id == "analysis.from_blueprint") {
    m.enabled = src && w.exact_link().has_value();
  } else if (id == "analysis.compare_blueprint") {
    // PL7e-3: PLO exact solves too (the compare table of the hand view's groups).
    m.enabled = src && gs::app::plo_compare_blueprint_applies(w.exact_link().has_value(),
                                                              w.omaha() || w.browser().is_omaha(),
                                                              w.browser().supports_hand_tables());
  } else if (id == "analysis.solve_further") {
    const gs::app::ExactLink* l = ws_->exact_link_state();
    m.enabled = l && l->offer_solve_further && !solving();
  } else if (id == "file.export.csv") {
    m.enabled = src && w.browser().snapshot() != nullptr;
  } else if (id == "file.export.image") {
    m.enabled = src && w.browser().snapshot() != nullptr && w.tab() == Tab::kBrowser;
  } else if (id == "edit.copy_range" || id == "edit.copy_node_table") {
    m.enabled = !text_focused_ && src && w.browser().snapshot() != nullptr;
  } else if (id == "edit.clear_filter") {
    m.enabled = !text_focused_ && views_.has_hand_filter();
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
                                 const std::vector<DynamicItem>& favorites,
                                 const std::vector<DynamicItem>& windows) {
  menus_.set_dynamic("sub:templates", templates);
  std::vector<DynamicItem> tree_templates;
  for (size_t i = 0; i < templates.size(); ++i) {
    if (!templates[i].id.starts_with("file.template:")) continue;  // MC7: preflop presets have no HU tree
    DynamicItem d = templates[i];
    d.id = "tree.template:" + std::to_string(i);
    d.title = "Use Tree of " + templates[i].title;
    d.enabled = !browse_mode();
    tree_templates.push_back(std::move(d));
  }
  menus_.set_dynamic("sub:tree_templates", tree_templates);
  menus_.set_dynamic("sub:recent", recent);
  menus_.set_dynamic("sub:load_range", ranges);
  menus_.set_dynamic("fav:list", favorites);
  std::vector<DynamicItem> win = windows;
  for (auto& d : win) d.checked = d.id == "window.doc:" + std::to_string(serial_);
  menus_.set_dynamic("window:list", win);
}

void Document::command(std::string_view id) {
  emit("command:" + std::string(id));
  if (app_.dry_run || !ws_ || closing_) return;
  app_.note_activated(*this);
  sync_window_layout();  // keep active layout in sync with programmatic resizes before view.panel.* runs
  // Hidden until built: inert, no version status message (app commands too: ⌥⌘L with the Library off).
  const auto c = find_shell_command(id);
  if (c && !c->available()) return;
  if (id.starts_with("fav.open:") && !gs::app::feature_available(gs::app::Feature::kFavorites)) return;
  if (App::is_app_command(id)) {
    app_.app_command(id, this);
    return;
  }
  if (c && !menu_state(id).enabled) {  // a disabled item (e.g. a key while it is disabled)
    if (const std::string why = heads_up_only_why(*ws_, id); !why.empty()) {
      set_status(why);  // UA4
    } else if (id == "analysis.runouts" || id == "view.runout_strip") {
      if (const std::string reason = ws_->runouts_disabled_reason(); !reason.empty()) set_status(reason);
    } else if (id == "analysis.compare_nodes" && (ws_->omaha() || ws_->browser().is_omaha())) {
      set_status(gs::app::kPloCompareNodesReason);  // PL7e-3
    } else if (id == "analysis.node_locking") {
      if (const auto* snap = ws_->browser().snapshot()) {
        if (const auto acc = ws_->node_lock_access(snap->node()); !acc.reason.empty()) set_status(acc.reason);
      }
    }
    return;
  }
  if (asking_ && may_ask(id) && id != "file.close") {  // a close waits for the question (request_close)
    set_status("Answer the open question first");
    return;
  }
  if (tw_ && tw_->command(id)) {  // UA4: the 3-way tab's blocked Build
    if (ws_ && !closing_) tw_->refresh();
    return;
  }
  if (pf_ && pf_->command(id)) {  // MC7: the preflop tab's blocked Build
    if (ws_ && !closing_) pf_->refresh();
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
  if (id == "tree.build" || id == "solver.reset") {
    went_ = false;
    pending_go_after_stop_ = false;
  }
  if (id == "solver.stop") pending_go_after_stop_ = false;
  if (!shell_command(id)) {
    if (id == "solver.go") went_ = true;
    if (id == "nav.refresh") views_.plo_unfreeze_sort();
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
  if (pf_) pf_->refresh();
  if (tw_) tw_->refresh();  // UA4
}

bool Document::shell_command(std::string_view id) {
  gs::app::Workspace& w = *ws_;
  if (id == "file.close") {
    request_close();
  } else if (id == "file.revert") {
    revert();
  } else if (id == "file.edit_as_new") {
    app_.edit_as_new(*this);
  } else if (id == "file.find_abstraction") {  // UA1 (unified_app.md §3.4)
    find_abstraction_file();
  } else if (id.starts_with("nav.flop_card:")) {  // UA1: a flop card of the board strip ("nav.flop_card:<box>:<slot>")
    const std::string rest(id.substr(14));
    const size_t colon = rest.find(':');
    if (nav_ && colon != std::string::npos)
      nav_->flop_card_clicked(std::atoi(rest.substr(0, colon).c_str()), std::atoi(rest.substr(colon + 1).c_str()));
    apply_view();
  } else if (id == "view.folded_hands") {
    auto s = app_.settings();
    s.data.show_folded_hands = !s.data.show_folded_hands;  // a setting (v0.1: the state; the overlay is U4b)
    app_.set_settings(s);
  } else if (id == "view.layout.auto" || id == "view.layout.large" || id == "view.layout.small") {
    auto s = app_.settings();
    s.appearance.browser_layout = id == "view.layout.large"   ? gs::app::BrowserLayoutMode::kLarge
                                  : id == "view.layout.small" ? gs::app::BrowserLayoutMode::kSmall
                                                              : gs::app::BrowserLayoutMode::kAuto;
    app_.set_settings(s);
    sync_window_layout();
    refresh_menus();
  } else if (id == "view.cell.range_height" || id == "view.cell.full" || id == "view.cell.opacity") {
    auto s = app_.settings();
    s.appearance.cell_fill = id == "view.cell.range_height" ? gs::app::CellFill::kRangeHeight
                             : id == "view.cell.opacity"    ? gs::app::CellFill::kOpacity
                                                            : gs::app::CellFill::kFull;
    s.appearance.fill_by_weight = s.appearance.cell_fill != gs::app::CellFill::kFull;
    app_.set_settings(s);
  } else if (id == "view.freq.combo" || id == "view.freq.real") {
    // Like Cell Fill: View ▸ Frequencies is the Settings ▸ Data presentation choice (every window, remembered).
    auto s = app_.settings();
    s.data.frequency_mode = id == "view.freq.real" ? gs::app::FrequencyMode::kReal : gs::app::FrequencyMode::kCombo;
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
  } else if (id == "analysis.range_explorer") {
    // U7: the Range Explorer tab of the Browser (⇧⌘X).
    w.set_tab(Tab::kBrowser);
    apply_view();
    views_.command(id);
  } else if (id == "analysis.runouts") {
    // U10: Runouts (Hotness) window (⇧⌘H).
    if (runouts_ && w.supports_runouts())
      runouts_->show();
    else if (const std::string reason = w.runouts_disabled_reason(); !reason.empty())
      set_status(reason);
  } else if (id == "view.hand_layout.classes" || id == "view.hand_layout.top_two" ||
             id == "view.hand_layout.made_draw" || id == "view.hand_layout.key_cards") {
    w.set_tab(Tab::kBrowser);
    apply_view();
    views_.command(id);
    refresh_menus();
  } else if (id == "view.line_freq_overlay") {
    // U10: Line Frequency Overlay on line-view chips and columns.
    auto v = w.browser().view();
    v.line_freq_overlay = !v.line_freq_overlay;
    w.browser().set_view(v);
    apply_view();
  } else if (id == "view.runout_strip") {
    // U10: optional always-visible compact Runout Strip in the Browser.
    auto v = w.browser().view();
    v.runout_strip = !v.runout_strip;
    w.browser().set_view(v);
    apply_view();
    if (runouts_) runouts_->sync_from_browser(false);
  } else if (id == "analysis.node_locking") {
    open_node_locking();
  } else if (id == "analysis.compare_nodes") {
    open_compare_nodes();
  } else if (id == "analysis.solve_exact" || id == "analysis.from_blueprint" || id == "analysis.solve_further") {
    app_.exact_command(id, *this);  // UA2: these open or show other windows
  } else if (id == "analysis.compare_blueprint") {
    compare_with_blueprint();
  } else if (id == "edit.clear_filter") {
    views_.command("filter.clear");
  } else if (id == "file.export.csv") {
    export_node_csv();
  } else if (id == "file.export.image") {
    export_grid_image();
  } else if (id == "edit.copy_range") {
    views_.command("browser.copy_seat_range");
  } else if (id == "edit.copy_node_table") {
    const std::string tsv = views_.node_table_tsv();
    if (tsv.empty())
      set_status("Copy Node Table: no node is shown");
    else
      copy_text(tsv, "node table");
  } else if (views_.command(id)) {
    // U7: the explorer's, graph's and suit rows' own ids (explorer.*, graph.*, filter.*, browser.copy_box_range:*)
  } else if ((id == "nav.clear" || id == "browser.escape") && nav_ && nav_->escape()) {
    // S2 U4a: Escape closes an open card picker first
  } else if (id == "nav.clear" || id == "browser.escape") {
    // gui.md §2.12 Esc: unpin / focus cell / selection first, then the action filter.
    views_.escape();
  } else if (id == "browser.copy_node_id") {
    copy_text(node_id(), "node id");
  } else if (id == "browser.copy_node_id:pio" || id == "browser.copy_node_id:canonical") {
    // L2: the node id's context menu copies either form, whatever Settings ▸ Data presentation shows.
    if (ws_->browser().snapshot()) {
      const bool pio = id.ends_with(":pio");
      copy_text(ws_->browser().node_id(pio ? gs::app::NodeIdForm::kPio : gs::app::NodeIdForm::kCanonical),
                pio ? "node id (r:0 form)" : "node id (canonical)");
    }
  } else if (id == "browser.copy_node_link") {
    // The file hint names the solution the id belongs to: the opened .isol, else the job's last save.
    const auto& saved = w.job().last_save();
    const fs::path sol = w.browse_mode()               ? w.solution_file()
                         : saved && saved->status.ok() ? fs::path(saved->file)
                                                       : fs::path();
    const std::string link = gs::app::node_link(ws_->solution_id(), sol.filename().string(),
                                                ws_->browser().node_id(gs::app::NodeIdForm::kCanonical));
    if (link.empty())
      set_status("Save the solution first: a link names a saved solution");
    else
      copy_text(link, "link to the node");
  } else if (id == "browser.option:refresh_on_click") {
    // L2 options: "Update the tiles on click only" is the refresh-on-hover setting, inverted.
    auto s = app_.settings();
    s.data.refresh_on_hover = !s.data.refresh_on_hover;
    app_.set_settings(s);
  } else if (id == "browser.option:weight:0") {
    auto s = app_.settings();
    s.appearance.cell_fill = s.appearance.cell_fill == gs::app::CellFill::kSquareSize
                                 ? gs::app::CellFill::kRangeHeight
                                 : gs::app::CellFill::kSquareSize;
    s.appearance.fill_by_weight = true;
    app_.set_settings(s);
  } else if (id == "browser.option:weight:1") {
    auto s = app_.settings();
    s.appearance.normalize_weights = !s.appearance.normalize_weights;
    app_.set_settings(s);
  } else if (id == "browser.option:weight:2") {
    auto s = app_.settings();
    s.appearance.cell_fill = s.appearance.cell_fill == gs::app::CellFill::kBarWidth
                                 ? gs::app::CellFill::kRangeHeight
                                 : gs::app::CellFill::kBarWidth;
    s.appearance.fill_by_weight = true;
    app_.set_settings(s);
  } else if (id.starts_with("browser.option:")) {
    // Hidden options are inert until their feature switch flips on.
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
  } else if (id == "tree.editor" && pf_editor_) {  // MC21b
    pf_editor_->show();
  } else if (id.starts_with("tree.editor_at:") && pf_editor_) {  // MC21b: a field's mark
    pf_editor_->show(std::string(id.substr(15)));
  } else if (id == "tree.edit_spot" && pf_editor_) {  // MC21b: the browser node's Edit this spot…
    pf_editor_->show(w.browser().path().empty() ? std::string("-") : w.browser().path());
  } else if (id == "tree.editor") {
    if (tree_editor_ && !w.browse_mode() && w.supports_tree_editing()) tree_editor_->show();
  } else if (id.starts_with("tree.template:")) {
    apply_tree_template(size_t(std::atoi(std::string(id.substr(14)).c_str())));
  } else if (id == "nav.choose_card") {  // ---- S2 U4a
    if (nav_) nav_->choose_card();
    apply_view();
  } else if (id == "file.save_solution" && files_ && files_->show_save_sheet()) {
    // the sheet's Save… performs it (SolutionFilesController::accept)
  } else if (id == "fav.add_node") {
    app_.add_node_favorite(*this);
  } else if (id == "fav.add_spot") {
    app_.add_spot_favorite(*this);
  } else if (id == "solver.go") {
    if (gs::app::Workspace* other = app_.model().registry().running_other_than(ws_)) {
      ConfirmSpec c;
      c.title = "Another Solve Is Running";
      c.message = "“" + other->document().display_name() + "” is currently solving.";
      c.detail = "Only one window solves at a time. Stop the other solve and start this one?";
      c.accept = "Stop Other and Go";
      c.destructive = "";
      c.cancel = "Cancel";
      std::weak_ptr<bool> alive = alive_;
      app_.confirm(c, [this, alive, other](DialogChoice ch) {
        if (alive.expired() || !ws_ || closing_ || ch != DialogChoice::kAccept) return;
        if (app_.model().registry().running_other_than(ws_) == other) {
          other->job().stop();
          pending_go_after_stop_ = true;
          set_status("Waiting for “" + other->document().display_name() + "” to stop...");
          return;
        }
        // Other solve already stopped while the dialog was open: start immediately.
        if (!app_.model().registry().running_other_than(ws_)) {
          went_ = true;
          handle(ws_->perform("solver.go"));
          refresh_job_view();
        }
      });
      return true;
    }
    return false;
  } else if (id == "help.help") {
    set_status("iSolver Help: docs/design/gui.md in the source tree");
  } else if (id == "solver.abstractions") {  // UA7: Solve ▸ Card Abstractions…
    if (abs_) abs_->command("abstraction.library");
  } else if (id.starts_with("abstraction.")) {  // UA7: the Postflop section, the picker's Custom..., the Browser
    if (!abs_ || !abs_->command(id)) return false;
  } else if (id == "rake.editor" || id == "rake.editor.library") {  // UA5: the preflop tab's Rake ▸ Custom...
    if (rake_)
      rake_->open(id == "rake.editor" && pf_ ? gs::app::RakeEditorModel::Purpose::kPreflop
                                             : gs::app::RakeEditorModel::Purpose::kLibrary);
  } else {
    return false;
  }
  return true;
}

// U7: File ▸ Export ▸ Node as CSV… (⇧⌘E): the shown node, a save dialog, the file.
void Document::export_node_csv() {
  const std::string csv = views_.node_csv();
  if (csv.empty()) {
    set_status("Node as CSV: no node is shown");
    return;
  }
  DialogRequest r;
  r.kind = DialogKind::kSave;
  r.title = "Export Node as CSV";
  r.directory = app_.library_folder(gs::app::LibraryFolder::kSolutions);
  std::string name = ws_->browser().node_id(gs::app::NodeIdForm::kCanonical);
  for (char& c : name)
    if (c == '/' || c == ':' || c == '\\') c = '_';
  r.file_name = (name.empty() || name == "-" ? std::string("root") : name) + ".csv";
  r.filters = {{"CSV", {"csv"}}};
  r.parent = &window_->window();
  std::weak_ptr<bool> alive = alive_;
  app_.dialogs().run(r, [this, alive, csv, filters = r.filters](std::optional<fs::path> p) {
    if (alive.expired() || !ws_ || closing_) return;
    if (!p) {
      emit("csv-cancelled");
      return;
    }
    const fs::path file = with_default_extension(*p, filters);
    std::ofstream out(file, std::ios::binary);
    out << csv;
    out.close();
    emit("csv-to:" + file.string());
    set_status(out ? "Exported the node to " + file.filename().string() : "Could not write " + file.string());
  });
}

// U15: File ▸ Export ▸ Grid Image…: snapshot the window before opening the Save dialog, crop to the grid column
// (heading + StrategyGrid + HeatLegend), and write an RGBA8 PNG.
void Document::export_grid_image() {
  if (!ws_ || !ws_->browser().snapshot()) {
    set_status("Grid Image: no node is shown");
    return;
  }
  const auto buf = window_->window().take_snapshot();
  if (!buf || buf->width() == 0 || buf->height() == 0) {
    set_status("Grid Image: could not capture window snapshot");
    return;
  }
  const int fw = int(buf->width()), fh = int(buf->height());
  const float scale = std::max(1.0f, window_->window().scale_factor());
  const auto rect = window_->global<ViewsBridge>().get_geometry().grid_col;
  int x0 = 0, y0 = 0, x1 = fw, y1 = fh;
  if (rect.width > 1.0f && rect.height > 1.0f) {
    x0 = std::clamp(int(std::floor(rect.x * scale)), 0, fw - 1);
    y0 = std::clamp(int(std::floor(rect.y * scale)), 0, fh - 1);
    x1 = std::clamp(int(std::ceil((rect.x + rect.width) * scale)), x0 + 1, fw);
    y1 = std::clamp(int(std::ceil((rect.y + rect.height) * scale)), y0 + 1, fh);
  }
  const uint32_t cw = uint32_t(x1 - x0), ch = uint32_t(y1 - y0);
  auto rgba = std::make_shared<std::vector<uint8_t>>(size_t(cw) * size_t(ch) * 4);
  const auto* src = reinterpret_cast<const uint8_t*>(buf->begin());
  for (uint32_t row = 0; row < ch; ++row) {
    const size_t src_off = (size_t(y0 + int(row)) * size_t(fw) + size_t(x0)) * 4;
    const size_t dst_off = size_t(row) * size_t(cw) * 4;
    std::copy_n(src + src_off, size_t(cw) * 4, rgba->data() + dst_off);
  }

  DialogRequest r;
  r.kind = DialogKind::kSave;
  r.title = "Export Grid Image";
  r.directory = app_.library_folder(gs::app::LibraryFolder::kSolutions);
  std::string name = ws_->browser().node_id(gs::app::NodeIdForm::kCanonical);
  for (char& c : name)
    if (c == '/' || c == ':' || c == '\\') c = '_';
  r.file_name = (name.empty() || name == "-" ? std::string("root") : name) + "_grid.png";
  r.filters = {{"PNG Image", {"png"}}};
  r.parent = &window_->window();
  std::weak_ptr<bool> alive = alive_;
  app_.dialogs().run(r, [this, alive, rgba, cw, ch, filters = r.filters](std::optional<fs::path> p) {
    if (alive.expired() || !ws_ || closing_) return;
    if (!p) {
      emit("grid-image-cancelled");
      return;
    }
    const fs::path file = with_default_extension(*p, filters);
    std::string err;
    const bool ok = write_png_rgba(file.string(), rgba->data(), cw, ch, &err);
    emit("grid-image-to:" + file.string());
    set_status(ok ? "Exported grid image to " + file.filename().string()
                  : "Could not write " + file.string() + (err.empty() ? "" : ": " + err));
  });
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
    const bool was_browse = ws_->browse_mode();
    handle(ws_->answer(a));
    if (!ws_ || closing_) return;
    if (was_browse && !ws_->browse_mode()) {  // Continue Solving after its memory question
      if (files_) files_->apply_browse();
      window_->set_has_source(ws_->browser().source() != nullptr);
      views_.apply_state();
      apply_spot_summary();
    }
    apply_view();
    refresh_job_view();
    update_title();
  });
}

// UA1 (unified_app.md §3.4): File ▸ Find Abstraction File… for a browsed blueprint whose gs.abs/1 file was not
// found: the chosen file reopens the solution with it (gs::api::OpenOptions), back at the shown node.
void Document::find_abstraction_file() {
  if (!ws_ || !ws_->can("file.find_abstraction")) return;
  DialogRequest r;
  r.kind = DialogKind::kOpen;
  r.title = "Find Abstraction File";
  r.directory = ws_->solution_file().has_parent_path() ? ws_->solution_file().parent_path() : fs::path();
  r.filters = {{"Card abstraction", {"gsabs"}}};
  r.parent = &window_->window();
  std::weak_ptr<bool> alive = alive_;
  app_.dialogs().run(r, [this, alive](std::optional<fs::path> p) {
    if (alive.expired() || !p) return;
    use_abstraction_file(*p);
  });
}

void Document::use_abstraction_file(const fs::path& file) {
  if (!ws_ || closing_) return;
  emit("find-abstraction:" + file.filename().string());
  const gs::api::Status st = ws_->reopen_with_abstraction(file);
  set_status(st.ok() ? "Opening with the abstraction " + file.filename().string() + "…"
                     : "Find Abstraction File: " + st.message);
  refresh_job_view();
  apply_view();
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
  if (!asking_ && close_quits_with_build()) return;
  if (asking_) {
    // Another question of this window is open (a save dialog, the rebuild question): the close guard runs
    // once it is answered (settle_close).
    close_deferred_ = true;
    return;
  }
  handle(ws_->request_close());
}

bool Document::close_quits_with_build() {
  // UA7: the last window's close quits the app and so cancels a running abstraction build: the app's Quit question
  // asks instead (Quit closes this window through the quit; Keep Building keeps it).
  if (!app_.close_asks_quit(*this)) return false;
  auto done = std::move(close_done_);
  close_done_ = nullptr;
  close_deferred_ = false;
  if (done) done(false);
  return true;
}

void Document::settle_close() {
  if (!close_done_ || closing_ || asking_ || !ws_) return;
  if (ws_->awaiting_save() || ws_->has_pending()) return;  // a save continues the close in tick()
  if (close_deferred_) {  // the question that was open when the close came is answered: close now
    close_deferred_ = false;
    if (close_quits_with_build()) return;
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
  pending_go_after_stop_ = false;
  if (focus_token_ != 0) {
    unregister_window_activated(focus_token_);
    focus_token_ = 0;
  }
  emit("closed");
  poll_timer_.stop();
  measure_timer_.stop();
  offscreen_timer_.stop();
  auto done = std::move(close_done_);
  close_done_ = nullptr;
  close_deferred_ = false;
  gs::app::Workspace* w = ws_;
  ws_ = nullptr;
  views_.detach();
  if (w) w->browser().on_changed = nullptr;
  if (tree_) tree_->detach();
  if (tree_editor_) tree_editor_->detach();
  if (pf_editor_) pf_editor_->detach();
  if (runouts_) runouts_->detach();
  if (node_lock_) node_lock_->detach();
  if (compare_nodes_) compare_nodes_->detach();
  if (pf_) pf_->detach();
  if (rake_) rake_->detach();
  if (abs_) abs_->detach();  // UA7: a running build goes on (the app's)
  if (tw_) tw_->detach();  // UA4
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

// ---- UA3: File ▸ New's game chooser ------------------------------------------------------------------------

void Document::bind_game_chooser() {
  auto& g = window_->global<GameChooserState>();
  std::weak_ptr<bool> alive = alive_;
  auto live = [this, alive] { return !alive.expired() && ws_ && !closing_ && chooser_; };
  g.on_row_clicked([this, live](int i) {
    if (!live() || !chooser_->select(i)) return;
    emit("game-chooser:select:" + std::string(gs::app::game_key(chooser_->selected_kind())));
    push_game_chooser();
  });
  g.on_row_double_clicked([this, live](int i) {
    if (!live() || !chooser_->select(i)) return;
    accept_game_chooser();
  });
  g.on_moved([this, live](int delta) {
    if (!live()) return;
    chooser_->move(delta);
    emit("game-chooser:select:" + std::string(gs::app::game_key(chooser_->selected_kind())));
    push_game_chooser();
  });
  g.on_accepted([this, live] {
    if (live()) accept_game_chooser();
  });
  g.on_cancelled([this, live] {
    if (!live()) return;
    emit("game-chooser:cancel");
    close_game_chooser();
  });
  g.on_geometry([this, alive](int i, float x, float y, float width, float height) {
    if (alive.expired()) return;
    const TabGeometry r{x, y, width, height};
    if (i == -1) {
      chooser_open_geometry_ = r;
    } else if (i == -2) {
      chooser_cancel_geometry_ = r;
    } else if (i >= 0) {
      if (size_t(i) >= chooser_rows_geometry_.size()) chooser_rows_geometry_.resize(size_t(i) + 1);
      chooser_rows_geometry_[size_t(i)] = r;
    }
  });
}

void Document::push_game_chooser() {
  auto& g = window_->global<GameChooserState>();
  if (!chooser_) {
    g.set_open(false);
    return;
  }
  std::vector<GameRow> rows;
  for (const auto& e : chooser_->rows())
    rows.push_back(GameRow{ss(std::string(e.title)), ss(std::string(e.detail)), ss(std::string(e.opens))});
  auto cur = g.get_rows();
  bool same = cur && cur->row_count() == rows.size();
  for (size_t i = 0; same && i < rows.size(); ++i) same = *cur->row_data(i) == rows[i];
  if (!same) g.set_rows(std::make_shared<slint::VectorModel<GameRow>>(rows));
  g.set_title(ss(chooser_->title()));
  g.set_message(ss(chooser_->message()));
  g.set_selected(chooser_->selected());
  g.set_open(true);
}

void Document::show_game_chooser(gs::app::GameKind preselect, bool launch_window) {
  if (!ws_ || closing_) return;
  const bool was_open = chooser_.has_value();
  chooser_.emplace(preselect);
  launch_window_ = launch_window;
  push_game_chooser();
  if (!was_open) drop_hover();  // no tooltip of the control under the pointer over the sheet
  window_->invoke_focus_game_chooser();
  emit(std::string("game-chooser:open:") + std::string(gs::app::game_key(chooser_->selected_kind())) +
       (launch_window ? ":launch" : ""));
}

void Document::close_game_chooser() {
  if (!chooser_) return;
  chooser_.reset();
  push_game_chooser();
  if (closing_) return;
  if (ws_ && ws_->tab() == Tab::kBrowser)
    window_->invoke_focus_browser();
  else
    window_->invoke_focus_tree_tab();
}

void Document::accept_game_chooser() {
  if (!chooser_) return;
  const gs::app::GameKind kind = chooser_->selected_kind();
  const bool launch = launch_window_;
  emit("game-chooser:accept:" + std::string(gs::app::game_key(kind)));
  close_game_chooser();
  app_.game_chosen(*this, kind, launch);  // may close this window (a pristine launch window gives way)
}

std::optional<Document::TabGeometry> Document::game_chooser_geometry(int index) const {
  if (!chooser_) return std::nullopt;
  if (index == -1) return chooser_open_geometry_;
  if (index == -2) return chooser_cancel_geometry_;
  if (index < 0 || size_t(index) >= chooser_rows_geometry_.size() || size_t(index) >= chooser_->rows().size())
    return std::nullopt;
  const TabGeometry& r = chooser_rows_geometry_[size_t(index)];
  if (r.width <= 0 || r.height <= 0) return std::nullopt;
  return r;
}

bool Document::pristine() const {
  if (!ws_ || closing_ || ws_->browse_mode() || dirty() || !ws_->document().file().empty()) return false;
  return ws_->job().state() == JobState::kEmpty && !ws_->browser().source();
}

gs::app::GameKind Document::game_kind() const {
  if (!ws_) return gs::app::GameKind::kHeadsUpPostflop;
  return gs::app::game_kind_of_spot(ws_->active_spot_json());
}

// ---- Polling ---------------------------------------------------------------------------------------------

void Document::tick() {
  if (!ws_ || closing_) return;
  // B3: lazily attach native activation observer if the native window wasn't ready during show(), and
  // poll rising edge of window_is_active() as a fallback.
  if (focus_token_ == 0) {
    std::weak_ptr<bool> focus_alive = alive_;
    focus_token_ = register_window_activated(window_->window(), [this, focus_alive] {
      if (!focus_alive.expired() && ws_ && !closing_) app_.note_activated(*this);
    });
  }
  const int active_now = window_is_active(window_->window());
  if (active_now >= 0) {
    const bool active = active_now == 1;
    if (active && !was_window_active_) app_.note_activated(*this);
    was_window_active_ = active;
  }
  if (!ws_ || closing_) return;
  // m3: start deferred Go only after the other window has fully left Running/Stopping.
  if (pending_go_after_stop_ && !app_.model().registry().running_other_than(ws_)) {
    pending_go_after_stop_ = false;
    if (ws_->can("solver.go")) {
      went_ = true;
      handle(ws_->perform("solver.go"));
      refresh_job_view();
    }
  }
  if (!ws_ || closing_) return;
  sync_window_layout();
  const auto now = Clock::now();
  in_live_tick_ = true;
  const auto t = ws_->tick(now);
  in_live_tick_ = false;
  const auto state = ws_->job().state();
  if (t.job.new_log_lines) {
    const auto& log = ws_->job().log();
    const size_t n = std::min(t.job.new_log_lines, log.size());
    for (size_t i = log.size() - n; i < log.size(); ++i) pending_logs_.push_back(log[i]);
  }
  if (t.job.rebuilt) {
    if (node_lock_ && node_lock_->is_open()) node_lock_->close();
    applied_ = nullptr;  // set_source drops the snapshot; a new one may reuse its address
    window_->set_has_source(true);
    views_.apply_state();
    apply_spot_summary();
    update_title();
    if (tree_) tree_->refresh();
    app_.enforce_registry_budget(this);
  }
  if (t.park_changed) {
    refresh_parked_view();
  }
  if (t.loader_changed) {
    if (node_lock_ && node_lock_->is_open()) node_lock_->close();
    if (files_) files_->apply_browse();  // S2 U4a
    const auto phase = ws_->loader().phase();
    window_->set_has_source(ws_->browser().source() != nullptr);
    views_.apply_state();
    if (phase == gs::app::SolutionLoader::Phase::kFailed) {
      window_->set_browser_placeholder(ss(ws_->status_message()));
    } else if (phase == gs::app::SolutionLoader::Phase::kOpen && ws_->browse_mode()) {
      set_status("Opened " + ws_->solution_file().filename().string() +
                 (ws_->can_continue_solution() ? " (read-only; Full — Continue Solving or Edit Spot as New)"
                                               : " (read-only; Edit Spot as New to change it)"));
    }
    if (phase == gs::app::SolutionLoader::Phase::kOpen) app_.enforce_registry_budget(this);
    applied_ = nullptr;
  }
  if (t.loader_saved && files_) {
    // M3: overwriting an opened Full .isol as Standard drops resumability; refresh BrowseBanner immediately.
    files_->apply_browse();
  }
  if (t.locks_changed) {
    applied_ = nullptr;
    apply_browser_now();
    refresh_menus();
  }
  if (t.next) {
    handle(*t.next);
  } else if (t.prompt && !asking_) {
    show_prompt(*t.prompt);
  } else if (ws_->reapply_offer() && !asking_) {
    show_reapply_offer();
  }
  if (!ws_ || closing_) return;
  const bool job_menus_changed = t.job.state_changed || t.job.saved || t.job.save_failed || t.loader_changed ||
                                 t.loader_saved || t.loader_save_failed || t.job.rebuilt;
  const bool job_ui_changed = job_menus_changed || t.job.progressed || t.job.new_log_lines;
  // Coalesce passive UI progress updates (readout, stats, sparkline, log lines, live grid) into this
  // 100 ms poll tick (≤ 10 Hz, gui.md D5) so all visible updates land in one redraw. State transitions,
  // saves, stops, finishes and all user-issued commands apply immediately.
  if (job_ui_changed || pending_live_browser_ || !pending_logs_.empty()) {
    flush_pending_logs();
    if (job_ui_changed) refresh_job_view(job_menus_changed);
    if (t.job.state_changed && runouts_) runouts_->sync_from_browser(false);
    if (pending_live_browser_) {
      pending_live_browser_ = false;
      apply_browser_now();
    }
  }
  if (t.job.saved || t.job.save_failed || t.loader_changed || t.loader_saved || t.loader_save_failed || t.autosaved) {
    apply_spot_summary();
    update_title();
  }
  if (autostart_ && !went_ && !asking_ && !ws_->reapply_offer() && state == JobState::kReady)
    command("solver.go");
  if (!ws_ || closing_) return;
  if (state == JobState::kRunning && !running_seen_) {
    running_seen_ = true;
    running_since_ = now;
  }
  if (tree_) tree_->tick();  // S2 U3: the estimate's debounce, the state strip
  if (pf_) pf_->tick();      // MC7
  if (rake_) rake_->tick();  // UA5: the library from another window, the tree tab's row
  if (abs_) abs_->tick();    // UA7: the build strip, the library, builds that ended
  if (tw_) tw_->tick();      // UA4
  sync_link_bar();           // UA2
  sync_status();
  settle_close();
  if (app_.options().measure_s > 0) measure_tick();
}

// ---- UA2: the blueprint / exact-solve link bar (unified_app.md §3.5) -------------------------------------

void Document::sync_link_bar() {
  if (!ws_ || closing_) return;
  gs::app::AppModel& m = app_.model();
  gs::app::Workspace& w = *ws_;
  std::weak_ptr<bool> alive = alive_;
  // A blueprint at a 2-way or 3-way postflop node: is there an exact solve of its flop? (once per flop; off-thread)
  if (w.preflop() && w.browser().source() && !w.browser().loading())
    if (const auto* snap = w.browser().snapshot(); snap && gs::app::exact_solve_applies(snap->node()))
      m.exact_availability(w, [this, alive](const gs::app::AppModel::ExactAvailability&) {
        if (!alive.expired() && ws_ && !closing_) refresh_menus();
      });
  // An exact solve: the root values side by side, again whenever the solve's values move.
  if (m.exact_root_due(w))
    m.refresh_exact_root(w, [this, alive] {
      if (!alive.expired()) sync_link_bar();
    });
  gs::app::LinkBar b = m.link_bar(w);
  auto same_ids = [](const gs::app::LinkBar& x, const gs::app::LinkBar& y) {
    return x.buttons.size() == y.buttons.size() &&
           std::equal(x.buttons.begin(), x.buttons.end(), y.buttons.begin(),
                      [](const auto& a, const auto& c) { return a.id == c.id && a.title == c.title; });
  };
  if (b.visible == link_bar_.visible && b.text == link_bar_.text && b.detail == link_bar_.detail &&
      b.tip == link_bar_.tip && same_ids(b, link_bar_))
    return;
  const bool buttons_changed = !same_ids(b, link_bar_);
  link_bar_ = std::move(b);
  auto& win = *window_;
  win.set_link_visible(link_bar_.visible);
  win.set_link_text(ss(link_bar_.text));
  win.set_link_detail(ss(link_bar_.detail));
  win.set_link_tip(ss(link_bar_.tip));
  if (!buttons_changed) return;
  link_geometry_.clear();
  while (link_buttons_->row_count() > link_bar_.buttons.size()) link_buttons_->erase(link_buttons_->row_count() - 1);
  for (size_t i = 0; i < link_bar_.buttons.size(); ++i) {
    MenuEntry e;
    e.id = ss(link_bar_.buttons[i].id);
    e.title = ss(link_bar_.buttons[i].title);
    e.enabled = true;
    if (i < link_buttons_->row_count())
      link_buttons_->set_row_data(i, e);
    else
      link_buttons_->push_back(e);
  }
  refresh_menus();
}

std::optional<Document::TabGeometry> Document::link_button_geometry(std::string_view id) const {
  if (!link_bar_.visible) return std::nullopt;
  for (size_t i = 0; i < link_bar_.buttons.size() && i < link_geometry_.size(); ++i)
    if (link_bar_.buttons[i].id == id && link_geometry_[i].width > 0) return link_geometry_[i];
  return std::nullopt;
}

// Compare with Blueprint…: the blueprint's node (Before) against this exact solve's (After), in the blueprint's suits.
void Document::compare_with_blueprint() {
  if (!ws_ || closing_ || !compare_nodes_) return;
  std::weak_ptr<bool> alive = alive_;
  auto done = [this, alive](const gs::app::AppModel::CrossCompare& c) {
    if (alive.expired() || !ws_ || closing_ || !compare_nodes_) return;
    if (!c.status.ok()) {
      set_status("Compare with Blueprint: " + (c.status.message.empty() ? std::string("failed") : c.status.message));
      return;
    }
    emit("compare-blueprint:" + c.before.header.path + "|" + c.after.header.path);
    if (c.plo)
      compare_nodes_->open_plo(c);  // PL7e-3: the compare table of the hand view's groups
    else
      compare_nodes_->open_pair(c.before, c.after, c.before_label, c.after_label, false);
  };
  if (ws_->omaha() || ws_->browser().is_omaha())
    app_.model().compare_with_blueprint(*ws_, views_.plo_compare_query(), std::move(done));
  else
    app_.model().compare_with_blueprint(*ws_, std::move(done));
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

void Document::flush_pending_logs() {
  if (pending_logs_.empty()) return;
  constexpr size_t kMax = 500;
  for (const auto& line : pending_logs_) {
    log_->push_back(ss(line));
    if (log_->row_count() > kMax) log_->erase(0);
  }
  pending_logs_.clear();
  window_->set_log_scroll_tick(++log_tick_);
}

void Document::set_status(const std::string& message) {
  flush_pending_logs();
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
  w.set_tab(ws.tab() == Tab::kBrowser ? 1 : 0);
  const auto tabs = document_tabs();
  for (size_t i = 0; i < tabs.size() && i < tabs_->row_count(); ++i) {
    TabEntry e = *tabs_->row_data(i);
    if (e.active != (tabs[i].tab == ws.tab())) {
      e.active = tabs[i].tab == ws.tab();
      tabs_->set_row_data(i, e);
    }
  }
  w.set_browse_mode(ws.browse_mode());
  w.set_zoom(1.0f + 0.1f * float(ws.zoom()));  // -3 .. +3 steps of 10 %
  w.set_profile_text(ws.browse_mode()                   ? ""
                     : ws.is_on("solver.perf.background") ? "Background"
                     : ws.is_on("solver.perf.max")        ? "Max"
                                                           : "Balanced");
  w.set_perf_enabled(!ws.browse_mode());
  const bool tab_changed = v.tab != shown_view_.tab;
  const bool view_changed = !(v == shown_view_);
  shown_view_ = v;
  const bool heat = gs::app::shows_heat_map(v.mode);
  if (heat != shown_heat_) {  // a value view's heat map needs the snapshot re-applied
    shown_heat_ = heat;
    applied_ = nullptr;
  }
  if (tab_changed && nav_) nav_->apply();  // hide/restore BrowserNav.busy when leaving/entering Browser
  if (ws.tab() == Tab::kTree && tree_job_dirty_) refresh_job_view(false);
  if (ws.tab() == Tab::kBrowser && (pending_live_browser_ || view_changed)) {
    pending_live_browser_ = false;
    apply_browser_now();
  }
  views_.apply_state();  // S2 U4b: the VIEW column, panels, Refresh
  if (pf_) pf_->apply_browser();  // MC7: the seat chips follow the grid's seat
  refresh_menus();
}

void Document::refresh_job_view(bool update_menus) {
  if (!ws_) return;
  auto& w = *window_;
  const gs::app::Workspace& ws = *ws_;
  const gs::app::JobModel& job = ws.job();
  w.set_can_build(ws.can("tree.build") && (!tree_ || tree_->model().can_build()) &&
                  (!pf_ || pf_->model().can_build()) && (!tw_ || tw_->model().can_build()));
  w.set_can_go(ws.can("solver.go") && (!tree_ || tree_->model().can_go()));
  w.set_can_stop(ws.can("solver.stop"));
  w.set_can_edit_as_new(ws.browse_mode() && ws.can("file.edit_as_new"));
  w.set_stale(job.stale());
  w.set_readout_split(false);  // UA6: the fields only while a job runs, stops or has finished (below)
  if (ws.parked()) {
    w.set_connection_text(ss("Parked (focus to reload)"));
    w.set_readout_text(ss("Parked to save memory"));
    w.set_busy(false);
    if (update_menus) refresh_menus();
    return;
  }
  if (ws.parking()) {
    w.set_connection_text(ss("Parking to save memory…"));
    w.set_readout_text(ss("Parking…"));
    w.set_busy(true);
    if (update_menus) refresh_menus();
    return;
  }
  if (ws.browse_mode()) {
    using P = gs::app::SolutionLoader::Phase;
    const P ph = ws.loader().phase();
    const bool opening = ph == P::kProbing || ph == P::kOpening;
    w.set_connection_text(ss("Viewing " + ws.solution_file().filename().string() + " (read-only)"));
    w.set_readout_text(opening                       ? ss("Opening: " + ws.loader().status_text())
                       : ph == P::kOpen              ? ss("Solution (read-only)")
                       : ph == P::kNeedsConfirmation ? ss("Waiting: " + ws.loader().status_text())
                                                     : ss(ws.loader().status_text()));
    w.set_busy(opening);
    if (update_menus) refresh_menus();
    return;
  }
  const auto state = job.state();
  const auto& pr = job.progress();
  // MC7: the engine's primary metric (exploitability for the HU engine, average positive regret for MCCFR).
  // UA6: field by field in boxes as wide as their templates (gs::app::live), so the bar never moves.
  {
    gs::app::live::ReadoutInput in;
    in.state = state;
    in.status_line = job.status_line();
    in.iteration = pr.iteration;
    in.elapsed_s = pr.elapsed_s;
    in.phase = pr.phase;
    in.saving = job.saving();
    if (const auto pct = job.metric("exploitability_pct")) {
      in.has_metric = true;
      in.metric_display = {"exploitability_pct", "Exploitability", "% pot", true, true};
      in.metric_value = *pct;
    } else {
      in.metric_display = job.primary_metric();  // UA4: a 3-way document overrides the engine's metric
      if (const auto v = job.metric(in.metric_display.id)) in.has_metric = true, in.metric_value = *v;
    }
    const gs::app::live::Readout r = gs::app::live::readout(in);
    push_live_templates(w.global<LiveLayout>(), job.engine_id());
    w.set_readout_text(ss(r.text));
    w.set_readout_split(r.split);
    if (r.split) {
      const std::vector<slint::SharedString> f = {ss(r.iteration), ss(r.metric), ss(r.elapsed), ss(r.state)};
      auto cur = w.get_readout_fields();
      bool same = cur && cur->row_count() == f.size();
      for (size_t i = 0; same && i < f.size(); ++i) same = cur->row_data(i) == f[i];
      if (!same) w.set_readout_fields(std::make_shared<slint::VectorModel<slint::SharedString>>(f));
    }
  }
  w.set_connection_text(ss(connection()));
  w.set_busy(state == JobState::kBuilding || state == JobState::kStopping || job.saving());
  if (node_lock_) node_lock_->sync_solving(solving());

  // The exploitability trace (gs::app::sparkline_path; log scale, the target as a line).
  // Recompute only when the trace, target, or aspect actually changed.
  const gs::api::Targets targets = ws.go_targets();
  const auto& trace = job.trace();
  const double target = targets.target_metric;
  const double* tp = target > 0 ? &target : nullptr;
  const bool on_tree = ws.tab() == Tab::kTree;
  auto make_key = [&](float aspect) {
    SparkKey k;
    k.n = trace.size();
    if (!trace.empty()) {
      k.last_x = trace.back().first;
      k.last_y = trace.back().second;
    }
    k.target = target;
    k.aspect = aspect;
    k.valid = true;
    return k;
  };
  const float tb_aspect = std::max(0.1f, w.get_spark_aspect());  // the status bar's sparkline
  const SparkKey tb_key = make_key(tb_aspect);
  const float calc_aspect = on_tree ? std::max(0.1f, w.get_calc_spark_aspect()) : -1.0f;
  const SparkKey calc_key = on_tree ? make_key(calc_aspect) : SparkKey{};
  const bool need_tb = !(tb_key == status_spark_key_);
  const bool need_calc = on_tree && !(calc_key == calc_spark_key_);
  if (need_tb || need_calc) {
    std::vector<double> xs, ys;
    xs.reserve(trace.size());
    ys.reserve(trace.size());
    for (const auto& [x, y] : trace) {
      xs.push_back(x);
      ys.push_back(y);
    }
    if (need_tb) {
      status_spark_key_ = tb_key;
      w.set_spark(spark_data(gs::app::sparkline_path(xs, ys, true, tp, tb_aspect)));
    }
    if (need_calc) {
      calc_spark_key_ = calc_key;
      w.set_calc_spark(spark_data(gs::app::sparkline_path(xs, ys, true, tp, calc_aspect)));
    }
  }

  // The stats block (gui.md §2.3) lives on Tab 1: update in-place only while Tab 1 is visible.
  if (!on_tree) {
    tree_job_dirty_ = true;
    if (update_menus) refresh_menus();
    return;
  }
  tree_job_dirty_ = false;
  // UA6: the same rows for the whole solve ("–" until reported), one line each (gs::app::live).
  pk::sync(*stats_rows_, info_rows_vec(gs::app::live::run_detail_rows(job, targets)));
  if (update_menus) refresh_menus();
}

// The status bar's left part (L1): the job's backend and threads once built, else what Build would use, with
// the Tree tab estimate's device description ("hybrid (CPU + Apple M4 Pro)").
std::string Document::connection() const {
  if (!ws_) return "";
  ConnectionInput in;
  const auto& pr = ws_->job().progress();
  in.job_backend = pr.backend;
  in.job_threads = pr.threads;
  const gs::api::EngineOptions opts = ws_->build_options();
  // 0 is the profile's default: every core for the HU engine (hu_backend.cpp). The job's own count replaces it
  // once built.
  in.planned_threads = opts.threads > 0 ? opts.threads : int(std::thread::hardware_concurrency());
  const auto j = nlohmann::json::parse(opts.engine_json.empty() ? "{}" : opts.engine_json, nullptr, false);
  if (j.is_object() && j.contains("backend") && j["backend"].is_string()) in.planned_backend = j["backend"].get<std::string>();
  if ((pf_ || tw_) && in.planned_backend.empty()) in.planned_backend = "cpu";  // MC7, UA4: MCCFR trains on the CPU
  if (tree_)
    for (const auto& r : tree_->model().estimate().rows)
      if (r.label == "backend") in.estimate_backend = r.value;
  return connection_text(in);
}

std::optional<Document::TabGeometry> Document::tab_geometry(Tab t) const {
  const auto tabs = document_tabs();
  for (size_t i = 0; i < tabs.size() && i < tab_geometry_.size(); ++i)
    if (tabs[i].tab == t && tab_geometry_[i].width > 0) return tab_geometry_[i];
  return std::nullopt;
}

// The spot's board for the window's `board-text` (the tree-building tab itself is L3's editor, fed by
// TreeTabController; the S1 read-only summary it replaced is gone).
void Document::apply_spot_summary() {
  if (!ws_) return;
  const auto& doc = ws_->document().doc();
  const std::string key = doc.spot_json + "\n" + doc.name;
  if (key == summary_for_) return;
  summary_for_ = key;
  const auto s = nlohmann::json::parse(doc.spot_json, nullptr, false);
  const auto start = s.is_object() ? s.value("start", nlohmann::json::object()) : nlohmann::json::object();
  window_->set_board_text(ss(start.value("board", std::string())));
  if (tree_editor_) tree_editor_->sync_from_document_if_clean();
  if (pf_editor_) pf_editor_->sync_from_document_if_clean();
}

void Document::apply_browser() {
  if (!ws_) return;
  const gs::app::BrowserModel& b = ws_->browser();
  const uint64_t q = b.queries_sent();
  if (q != last_queries_sent_) {
    last_queries_sent_ = q;
    passive_live_query_ = in_live_tick_ && ws_->job().state() == JobState::kRunning && first_grid_;
  }
  const gs::app::BrowserSnapshot* s = b.snapshot();
  // Coalesce passive background live-refresh updates while solving into Document::tick() so progress text,
  // log lines and the grid redraw together at most once per tick (≤ 10 Hz) instead of triggering an extra
  // async redraw between ticks. Only plain live ticks started by Workspace::tick() are deferred; answers to
  // user-issued commands (navigation, view/grid/units/freq changes, explicit refresh), errors, chance picker,
  // initial grid or stopped state apply immediately with zero added latency (S3c).
  const bool background_live =
      passive_live_query_ && ws_->job().state() == JobState::kRunning && first_grid_ && b.error().ok() &&
      !b.chance_pick() && b.path() == shown_path_ && (!s || s->node().header.path == shown_path_) &&
      b.view() == shown_view_;
  if (background_live) {
    if (s && s != applied_) pending_live_browser_ = true;
    return;
  }
  pending_live_browser_ = false;
  apply_browser_now();
}

void Document::apply_browser_now() {
  if (!ws_) return;
  const auto t0 = Clock::now();
  auto& w = *window_;
  const gs::app::BrowserModel& b = ws_->browser();
  if (!b.loading()) passive_live_query_ = false;
  if (nav_) nav_->apply();  // S2 U4a: BrowserNav.busy / dim, the progress-bar-and-dim rule (> 150 ms)
  const gs::api::Status& err = b.error();
  w.set_error_text(err.ok() ? slint::SharedString() : ss(err.message));
  const gs::app::BrowserSnapshot* s = b.snapshot();
  const bool same_node_refresh =
      s && s != applied_ && first_grid_ && s->node().header.path == shown_path_ && b.path() == shown_path_;
  if (!same_node_refresh) {
    views_.apply_state();
    refresh_menus();
  }
  if (!s) {
    applied_ = nullptr;
    if (runouts_) runouts_->sync_from_browser(false);
    return;
  }
  if (s == applied_) return;  // on_changed also fires for loading / error changes
  applied_ = s;
  ++grid_updates_;
  const auto& h = s->node().header;
  const auto form = app_.settings().data.node_id;
  line_.apply(b.line_boxes(&ws_->locks_doc()), app_.settings().appearance.four_colour_deck);
  window_->global<BrowserNav>().set_line_widest_label(ss(line_.widest_label));
  ws_->capture_compare_after_if_matching(s->node());
  const std::string id = b.node_id(form);
  if (h.path != shown_path_) {  // only on navigation, so a 10 Hz refresh never overwrites typing
    shown_path_ = h.path;
    w.set_node_path(ss(id));
  }
  // The grid, NODE / VIEW, summary and combo detail: BrowserViews (S2 U4b).
  views_.apply_snapshot();
  if (runouts_) runouts_->sync_from_browser(false);
  if (pf_) pf_->apply_browser();  // MC7: the spot selector's seat chips
  const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
  probe_.note_update(ms);
  probe_.note_latency(s->latency_ms);
  if (on_snapshot_applied) on_snapshot_applied(*s);
  if (!first_grid_) {
    first_grid_ = true;
    if (on_first_grid) on_first_grid();
  }
}

// S2 U4b: the views live in BrowserViews.
void Document::apply_grid() { views_.apply_grid(); }
void Document::apply_combo() { views_.apply_combo(); }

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

void Document::continue_solving() {
  if (!ws_) return;
  emit("continue-solving");
  handle(ws_->continue_solution());
  if (!ws_ || closing_) return;
  if (files_) files_->apply_browse();
  window_->set_has_source(ws_->browser().source() != nullptr);
  views_.apply_state();
  apply_view();
  apply_spot_summary();
  refresh_job_view();
  update_title();
  sync_status();
}

void Document::refresh_parked_view() {
  if (!ws_ || closing_) return;
  if (files_) files_->apply_browse();
  window_->set_has_source(ws_->browser().source() != nullptr);
  views_.apply_state();
  refresh_job_view();
  sync_status();
}

void Document::open_node_locking(std::vector<int> preselect) {
  if (!ws_ || closing_ || !node_lock_) return;
  std::vector<uint8_t> filter_mask;
  const auto* snap = ws_->browser().snapshot();
  if (snap && ws_->browser().hand_filter() && ws_->browser().hand_filter()->active()) {
    filter_mask = ws_->browser().hand_filter()->mask(snap->node(), snap->node().header.actor);
  }
  node_lock_->open(preselect, filter_mask);
}

void Document::open_compare_nodes() {
  if (!ws_ || closing_ || !compare_nodes_) return;
  compare_nodes_->open_workspace_compare();
}

void Document::show_reapply_offer() {
  if (!ws_ || closing_ || !ws_->reapply_offer()) return;
  const auto& offer = *ws_->reapply_offer();
  ConfirmSpec spec;
  spec.message = "Re-apply node locks?";
  std::string detail = "The tree was rebuilt, which cleared the previous locks.";
  if (offer.valid_locks > 0) {
    detail += " " + std::to_string(offer.valid_locks) + " lock" +
              (offer.valid_locks == 1 ? " still matches" : "s still match") + " the rebuilt tree.";
  }
  if (!offer.vanished_paths.empty()) {
    detail += "\n\nSkipped (not compatible with rebuilt tree): ";
    for (size_t i = 0; i < offer.vanished_paths.size(); ++i) {
      if (i > 0) detail += ", ";
      detail += offer.vanished_paths[i];
    }
  }
  if (!offer.conflict_paths.empty()) {
    detail += "\n\nSuit-isomorphism conflicts (will apply to whole class): ";
    for (size_t i = 0; i < offer.conflict_paths.size(); ++i) {
      if (i > 0) detail += ", ";
      detail += offer.conflict_paths[i];
    }
  }
  spec.detail = detail;
  const bool can_reapply = offer.valid_locks > 0;
  if (can_reapply) {
    spec.accept = "Re-apply Locks";
    spec.destructive = "Discard Locks";
    spec.cancel = "";
  } else {
    spec.accept = "OK";
    spec.destructive = "";
    spec.cancel = "";
  }
  asking_ = true;
  window_->show();
  std::weak_ptr<bool> alive = alive_;
  app_.confirm(spec, [this, alive, can_reapply](DialogChoice c) {
    if (alive.expired()) return;
    asking_ = false;
    if (!ws_ || closing_) return;
    if (can_reapply && c == DialogChoice::kAccept) {
      emit("reapply-locks:accept");
      const auto r = ws_->accept_reapply_locks();
      if (!r.status.ok()) set_status("Re-apply locks: " + r.status.message);
    } else {
      emit("reapply-locks:discard");
      ws_->discard_reapply_locks();
    }
    applied_ = nullptr;
    apply_browser_now();
    refresh_menus();
    sync_status();
  });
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
