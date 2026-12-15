#include "trainer_controller.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <nlohmann/json.hpp>
#include <system_error>
#include <utility>

#include "app.hpp"
#include "document.hpp"
#include "library_controller.hpp"

namespace isolver {

namespace fs = std::filesystem;

namespace {

slint::SharedString ss(const std::string& s) { return slint::SharedString(std::string_view(s)); }

std::string trim(std::string s) {
  auto not_space = [](unsigned char c) { return !std::isspace(c); };
  s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
  s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
  return s;
}

std::string fmt_bb(double v) {
  if (!std::isfinite(v) || std::fabs(v) < 0.005) v = 0.0;
  char buf[48];
  std::snprintf(buf, sizeof buf, "%+.2f bb", v);
  return buf;
}

std::string fmt_bb_unsigned(double v) {
  if (!std::isfinite(v) || std::fabs(v) < 0.005) v = 0.0;
  char buf[48];
  std::snprintf(buf, sizeof buf, "%.2f bb", std::fabs(v));
  return buf;
}

std::string rescale_svg_path(const std::string& path, double sx, double sy) {
  if (path.empty() || !std::isfinite(sx) || !std::isfinite(sy) || sx <= 0.0 || sy <= 0.0) return path;
  if (std::fabs(sx - 1.0) < 1e-4 && std::fabs(sy - 1.0) < 1e-4) return path;
  std::string out;
  out.reserve(path.size() + 16);
  const char* p = path.c_str();
  char buf[64];
  while (*p != '\0') {
    while (*p != '\0' && std::isspace(static_cast<unsigned char>(*p))) ++p;
    if (*p == '\0') break;
    const char cmd = *p;
    if (cmd != 'M' && cmd != 'L') return path;
    ++p;
    char* end_x = nullptr;
    const double x = std::strtod(p, &end_x);
    if (end_x == p) return path;
    p = end_x;
    char* end_y = nullptr;
    const double y = std::strtod(p, &end_y);
    if (end_y == p) return path;
    p = end_y;
    std::snprintf(buf, sizeof buf, "%s%c %.2f %.2f", out.empty() ? "" : " ", cmd, x * sx, y * sy);
    out += buf;
  }
  return out;
}

std::string fmt_pct(double p) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.1f%%", p * 100.0);
  return buf;
}

std::string mode_name(gs::api::PracticeMode m) {
  switch (m) {
    case gs::api::PracticeMode::kPostflopDrill:
      return "Postflop Drill";
    case gs::api::PracticeMode::kPreflopDrill:
      return "Preflop Drill";
    case gs::api::PracticeMode::kEndToEnd:
      return "End to End";
  }
  return "Drill";
}

int mode_to_sheet_index(gs::api::PracticeMode m) {
  switch (m) {
    case gs::api::PracticeMode::kPreflopDrill:
      return 0;
    case gs::api::PracticeMode::kPostflopDrill:
      return 1;
    case gs::api::PracticeMode::kEndToEnd:
      return 2;
  }
  return 0;
}

gs::api::PracticeMode sheet_index_to_mode(int idx) {
  switch (idx) {
    case 1:
      return gs::api::PracticeMode::kPostflopDrill;
    case 2:
      return gs::api::PracticeMode::kEndToEnd;
    default:
      return gs::api::PracticeMode::kPreflopDrill;
  }
}

TrSeatData to_slint_seat(const gs::app::TrainerSeatView& s) {
  TrSeatData d{};
  d.seat = s.seat;
  d.seat_id = ss(s.seat_id);
  d.stack_text = ss(s.stack_text);
  d.bet_text = ss(s.bet_text);
  d.card1 = ss(s.card1);
  d.card2 = ss(s.card2);
  d.suit1 = s.suit1;
  d.suit2 = s.suit2;
  d.cards_visible = s.cards_visible;
  d.is_hero = s.is_hero;
  d.is_button = s.is_button;
  d.is_actor = s.is_actor;
  d.folded = s.folded;
  d.all_in = s.all_in;
  return d;
}

TrBoardCardData to_slint_board_card(const gs::app::TrainerBoardCard& c) {
  TrBoardCardData d{};
  d.text = ss(c.text);
  d.rank = ss(c.rank);
  d.suit = c.suit;
  d.present = c.present;
  return d;
}

std::shared_ptr<slint::VectorModel<TrProbData>> to_slint_probs(const std::vector<gs::app::TrainerProbEntry>& probs) {
  auto m = std::make_shared<slint::VectorModel<TrProbData>>();
  for (const auto& p : probs) {
    TrProbData d{};
    d.label = ss(p.label);
    d.pct_text = ss(fmt_pct(p.prob));
    d.ev_text = p.has_ev ? ss(fmt_bb(p.ev_bb)) : ss("");
    d.prob = float(p.prob);
    d.chosen = p.chosen;
    d.color_key = ss(p.color_key);
    m->push_back(std::move(d));
  }
  return m;
}

gs::api::StringVec expand_postflop_paths(const std::string& raw) {
  gs::api::StringVec out;
  const std::string trimmed = trim(raw);
  if (trimmed.empty()) return out;

  auto add_one = [&](const std::string& entry) {
    const std::string t = trim(entry);
    if (t.empty()) return;
    std::error_code ec;
    const fs::path p(t);
    if (fs::is_directory(p, ec)) {
      std::vector<std::string> files;
      for (const auto& it : fs::directory_iterator(p, ec)) {
        if (!it.is_regular_file(ec)) continue;
        std::string ext = it.path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return char(std::tolower(c)); });
        if (ext == ".isol") files.push_back(it.path().string());
      }
      std::sort(files.begin(), files.end());
      for (auto& f : files) out.push_back(std::move(f));
    } else {
      out.push_back(t);
    }
  };

  // If the full trimmed string already exists on disk (e.g. filename/folder containing commas), keep it intact.
  std::error_code exist_ec;
  if (fs::exists(fs::path(trimmed), exist_ec)) {
    add_one(trimmed);
    return out;
  }

  // Support single path or comma/semicolon-separated list.
  size_t pos = 0;
  while (pos < trimmed.size()) {
    const size_t sep = trimmed.find_first_of(",;", pos);
    if (sep == std::string::npos) {
      add_one(trimmed.substr(pos));
      break;
    }
    add_one(trimmed.substr(pos, sep - pos));
    pos = sep + 1;
  }
  return out;
}

std::string sanitize_filename(std::string s) {
  s = trim(std::move(s));
  for (char& c : s) {
    if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
      c = '_';
  }
  return s.empty() ? "trainer_session" : s;
}

}  // namespace

TrainerController::TrainerController(App& app) : app_(app) {
  open_store_under(app_.model().library_root());
}

TrainerController::~TrainerController() {
  if (alive_) *alive_ = false;
  stop_bot_timer();
  if (win_) {
    unbind_window(**win_);
    (*win_)->hide();
    win_.reset();
  }
  visible_ = false;
}

void TrainerController::open_store_under(const fs::path& root) {
  if (root.empty()) return;
  std::error_code ec;
  fs::create_directories(root, ec);
  const fs::path db = root / "trainer.sqlite";
  const gs::api::Status st = model_.open_store(db.string());
  if (!st.ok()) {
    status_message_ = "Trainer DB: " + st.message;
  } else if (status_message_.starts_with("Trainer DB: ")) {
    status_message_.clear();
  }
}

void TrainerController::set_library_root(const fs::path& root) {
  open_store_under(root);
  if (win_) {
    if ((*win_)->get_sessions_open()) refresh_saved_sessions();
    sync_ui();
  }
}

void TrainerController::ensure_window() {
  if (win_) return;
  win_ = TrainerWindow::create();
  std::weak_ptr<bool> alive = alive_;
  app_.attach_trainer_menus(**win_, [this, alive] {
    if (const auto f = alive.lock(); f && *f) close_window();
  });
  bind_window();
}

void TrainerController::unbind_window(TrainerWindow& w) {
  w.on_open_new_session([] {});
  w.on_new_session_start([] {});
  w.on_new_session_cancel([] {});
  w.on_browse_primary([] {});
  w.on_browse_postflop([] {});
  w.on_browse_postflop_file([] {});
  w.on_library_solution_picked([](int) {});
  w.on_open_sessions([] {});
  w.on_sessions_close([] {});
  w.on_load_session([](slint::SharedString) {});
  w.on_delete_session([](slint::SharedString) {});
  w.on_action_clicked([](int) {});
  w.on_key_pressed([](slint::SharedString) { return false; });
  w.on_next_hand([] {});
  w.on_hand_selected([](int) {});
  w.on_breakdown_tab_changed([](int) {});
  w.on_graph_resized([](float, float) {});
  w.on_toggle_replayer([] {});
  w.on_replayer_first([] {});
  w.on_replayer_prev([] {});
  w.on_replayer_next([] {});
  w.on_replayer_last([] {});
  w.on_replayer_jump([](int) {});
  w.on_replayer_close([] {});
  w.on_open_in_browser([](bool) {});
  w.on_export_jsonl([] {});
  w.on_export_hh([] {});
  w.global<AppMenu>().on_command([](slint::SharedString) {});
  w.window().on_close_requested([] { return slint::CloseRequestResponse::HideWindow; });
}

void TrainerController::bind_window() {
  if (!win_) return;
  auto& w = **win_;

  w.on_open_new_session([this] { open_new_session_sheet(); });
  w.on_new_session_start([this] { start_session_from_sheet(); });
  w.on_new_session_cancel([this] {
    if (!win_) return;
    (*win_)->set_new_session_open(false);
    (*win_)->set_new_session_error(ss(""));
    (*win_)->invoke_focus_table();
  });
  w.on_browse_primary([this] { browse_primary_file(); });
  w.on_browse_postflop([this] { browse_postflop_path(true); });
  w.on_browse_postflop_file([this] { browse_postflop_path(false); });
  w.on_library_solution_picked([this](int idx) {
    if (!win_ || idx < 0 || size_t(idx) >= library_solution_paths_.size()) return;
    (*win_)->set_new_session_primary(ss(library_solution_paths_[size_t(idx)]));
  });

  w.on_open_sessions([this] { open_sessions_sheet(); });
  w.on_sessions_close([this] {
    if (!win_) return;
    (*win_)->set_sessions_open(false);
    (*win_)->invoke_focus_table();
  });
  w.on_load_session([this](slint::SharedString id) {
    stop_bot_timer();
    const gs::api::Status st = model_.load_saved_session(std::string(id));
    if (!st.ok()) {
      set_status("Load session failed: " + st.message);
      return;
    }
    if (win_) (*win_)->set_sessions_open(false);
    set_status("Loaded saved session");
    sync_ui();
    if (win_) (*win_)->invoke_focus_table();
    app_.event("trainer:load-session");
  });
  w.on_delete_session([this](slint::SharedString id) {
    const gs::api::Status st = model_.delete_saved_session(std::string(id));
    if (!st.ok()) {
      set_status("Delete session failed: " + st.message);
      return;
    }
    set_status("Deleted saved session");
    refresh_saved_sessions();
    sync_ui();
    app_.event("trainer:delete-session");
  });

  w.on_action_clicked([this](int idx) { hero_act(idx); });
  w.on_key_pressed([this](slint::SharedString key) { return dispatch_key(std::string(key)); });
  w.on_next_hand([this] { next_hand(); });
  w.on_hand_selected([this](int hand_index) {
    if (hand_index >= 0) open_replayer(uint64_t(hand_index));
  });
  w.on_breakdown_tab_changed([this](int tab) {
    breakdown_tab_ = std::clamp(tab, 0, 3);
    if (win_) {
      (*win_)->set_breakdown_tab(breakdown_tab_);
      sync_breakdown(model_.session_view());
    }
  });
  w.on_graph_resized([this](float gw, float gh) {
    if (gw <= 20.0f || gh <= 20.0f) return;
    if (std::abs(gw - graph_w_) < 0.5f && std::abs(gh - graph_h_) < 0.5f) return;
    graph_w_ = gw;
    graph_h_ = gh;
    if (win_) sync_graph(last_graph_);
  });

  w.on_toggle_replayer([this] {
    if (model_.replayer_view().active) {
      close_replayer();
    } else {
      const auto sv = model_.session_view();
      if (!sv.hand_list.empty()) open_replayer(sv.hand_list.front().hand_index);
    }
  });
  w.on_replayer_first([this] { replayer_first(); });
  w.on_replayer_prev([this] { replayer_prev(); });
  w.on_replayer_next([this] { replayer_next(); });
  w.on_replayer_last([this] { replayer_last(); });
  w.on_replayer_jump([this](int step) { replayer_jump(step); });
  w.on_replayer_close([this] { close_replayer(); });
  w.on_open_in_browser([this](bool from_replayer) { open_in_browser(from_replayer); });

  w.on_export_jsonl([this] { export_jsonl_dialog(); });
  w.on_export_hh([this] { export_hh_dialog(); });

  w.window().on_close_requested([this] {
    close_window();
    return slint::CloseRequestResponse::HideWindow;
  });
}

void TrainerController::show() {
  ensure_window();
  if (!visible_) {
    if (app_.options().restore_state) {
      if (const auto f = app_.model().ui_state().frame("trainer"); f && f->valid()) {
        (*win_)->window().set_size(slint::LogicalSize({float(f->width), float(f->height)}));
        (*win_)->window().set_position(slint::LogicalPosition({float(f->x), float(f->y)}));
      }
    }
    visible_ = true;
  }
  apply_theme(app_.settings());
  sync_ui();
  if (!model_.replayer_view().active) schedule_bot_step();
  (*win_)->show();
  (*win_)->invoke_focus_table();
  app_.event("trainer-shown");
}

void TrainerController::hide() {
  stop_bot_timer();
  if (!win_) return;
  save_frame();
  (*win_)->hide();
  visible_ = false;
}

void TrainerController::close_window() {
  stop_bot_timer();
  visible_ = false;
  if (!win_) return;
  save_frame();
  app_.save_ui_state();
  auto handle = std::move(*win_);
  win_.reset();
  unbind_window(*handle);
  handle->hide();
  // Destroy the Slint ComponentHandle after the current event callback returns.
  slint::invoke_from_event_loop([keep = std::move(handle)] {});
  app_.event("trainer-closed");
}

void TrainerController::save_frame() {
  if (!win_ || !app_.options().restore_state) return;
  auto& rw = (*win_)->window();
  const auto sz = rw.size();
  const auto pos = rw.position();
  const float s = rw.scale_factor() > 0 ? rw.scale_factor() : 1.0f;
  gs::app::WindowFrame f{int(std::lround(pos.x / s)), int(std::lround(pos.y / s)),
                         int(std::lround(sz.width / s)), int(std::lround(sz.height / s))};
  if (f.valid()) app_.model().ui_state().set_frame("trainer", f);
}

void TrainerController::apply_theme(const gs::app::Settings& s) {
  if (!win_) return;
  app_.push_theme_to_window(**win_, s);
}

void TrainerController::stop_bot_timer() { bot_timer_.stop(); }

void TrainerController::schedule_bot_step() {
  stop_bot_timer();
  const auto tv = model_.table_view();
  if (!tv.active || tv.hand_over || tv.hero_to_act) return;

  const int32_t delay = std::max<int32_t>(0, model_.config().bot_speed_ms);
  if (delay == 0) {
    const gs::api::Status st = model_.finish_bots();
    if (!st.ok()) set_status("Bot step: " + st.message);
    sync_ui();
    return;
  }

  std::weak_ptr<bool> alive = alive_;
  bot_timer_.start(slint::TimerMode::SingleShot, std::chrono::milliseconds(delay), [this, alive] {
    const auto flag = alive.lock();
    if (!flag || !*flag) return;
    if (model_.replayer_view().active) return;
    if (!model_.tick_bot()) {
      set_status("Bot step failed");
      sync_ui();
      return;
    }
    sync_ui();
    schedule_bot_step();
  });
}

gs::api::Status TrainerController::start_session(const gs::app::TrainerSessionConfig& cfg) {
  stop_bot_timer();
  const gs::api::Status st = model_.start_session(cfg);
  if (!st.ok()) {
    set_status("Start session failed: " + st.message);
    sync_ui();
    return st;
  }
  set_status("Session started: " + (cfg.name.empty() ? "Training Session" : cfg.name));
  sync_ui();
  schedule_bot_step();
  app_.event("trainer:session-started");
  return st;
}

gs::api::Status TrainerController::start_session_with_solutions(const gs::app::TrainerSessionConfig& cfg,
                                                                gs::api::Solution* primary,
                                                                const gs::api::SolutionPtrVec& postflop) {
  stop_bot_timer();
  const gs::api::Status st = model_.start_session_with_solutions(cfg, primary, postflop);
  if (!st.ok()) {
    set_status("Start session failed: " + st.message);
    sync_ui();
    return st;
  }
  set_status("Session started: " + (cfg.name.empty() ? "Training Session" : cfg.name));
  sync_ui();
  schedule_bot_step();
  app_.event("trainer:session-started");
  return st;
}

gs::api::Status TrainerController::hero_act(int32_t action_index) {
  stop_bot_timer();
  const gs::api::Status st = model_.hero_act(action_index);
  if (!st.ok()) {
    set_status("Action failed: " + st.message);
    sync_ui();
    return st;
  }
  sync_ui();
  schedule_bot_step();
  app_.event("trainer:action:" + std::to_string(action_index));
  return st;
}

bool TrainerController::dispatch_key(const std::string& key) {
  const int32_t idx = model_.action_for_key(key);
  if (idx < 0) return false;
  return hero_act(idx).ok();
}

gs::api::Status TrainerController::next_hand() {
  stop_bot_timer();
  const gs::api::Status st = model_.next_hand();
  if (!st.ok()) {
    set_status("Next hand failed: " + st.message);
    sync_ui();
    return st;
  }
  sync_ui();
  schedule_bot_step();
  app_.event("trainer:next-hand");
  return st;
}

gs::api::Status TrainerController::open_replayer(uint64_t hand_index) {
  stop_bot_timer();
  const gs::api::Status st = model_.open_replayer(hand_index);
  if (!st.ok()) {
    set_status("Replayer failed: " + st.message);
    sync_ui();
    return st;
  }
  sync_ui();
  app_.event("trainer:replayer-open:" + std::to_string(hand_index));
  return st;
}

void TrainerController::close_replayer() {
  model_.close_replayer();
  sync_ui();
  schedule_bot_step();
  if (win_) (*win_)->invoke_focus_table();
  app_.event("trainer:replayer-close");
}

void TrainerController::replayer_first() {
  model_.replayer_first();
  sync_ui();
}

void TrainerController::replayer_prev() {
  model_.replayer_prev();
  sync_ui();
}

void TrainerController::replayer_next() {
  model_.replayer_next();
  sync_ui();
}

void TrainerController::replayer_last() {
  model_.replayer_last();
  sync_ui();
}

void TrainerController::replayer_jump(int32_t step_index) {
  model_.replayer_jump(step_index);
  sync_ui();
}

void TrainerController::open_in_browser(bool from_replayer) {
  const gs::app::TrainerBrowserTarget target =
      from_replayer ? model_.replayer_browser_target() : model_.feedback_browser_target();
  if (!target.valid()) {
    set_status("Open in Browser: no solution path or node available");
    return;
  }
  Document* d = app_.open_path(fs::path(target.solution_path));
  if (!d || !d->workspace()) {
    set_status("Open in Browser: could not open " + target.solution_path);
    return;
  }
  const std::string node_path = target.node_path.empty() ? "-" : target.node_path;
  gs::app::Workspace* ws = d->workspace();
  d->command("view.tab.browser");
  ws->set_tab(gs::app::Tab::kBrowser);
  ws->document().set_ui_state(node_path, ws->browser().view().encode());
  if (ws->browser().source()) ws->browser().go_to(node_path);
  d->apply_settings();
  set_status("Opened in Browser: " + node_path);
  app_.event("trainer:open-in-browser:" + node_path);
}

void TrainerController::open_new_session_sheet() {
  if (!win_) return;
  auto& w = **win_;
  const auto& cfg = model_.config();
  w.set_new_session_name(ss(cfg.name.empty() ? "Training Session" : cfg.name));
  w.set_new_session_mode(mode_to_sheet_index(cfg.mode));
  w.set_new_session_primary(ss(cfg.primary_path));
  std::string postflop_joined;
  for (size_t i = 0; i < cfg.postflop_paths.size(); ++i) {
    if (i > 0) postflop_joined += ", ";
    postflop_joined += cfg.postflop_paths[i];
  }
  w.set_new_session_postflop(ss(postflop_joined));
  w.set_new_session_rotation(cfg.rotation == gs::api::SeatRotation::kRotating ? 1 : 0);
  w.set_new_session_hero_seat(ss(std::to_string(cfg.hero_seat)));
  w.set_new_session_start_path(ss(cfg.start_path.empty() ? "-" : cfg.start_path));
  w.set_new_session_feedback(cfg.feedback == gs::app::TrainerFeedbackMode::kPlay ? 1 : 0);
  w.set_new_session_flop_draw(cfg.flop_draw == gs::api::FlopDrawMode::kUniform ? 1 : 0);
  w.set_new_session_seed(ss(std::to_string(cfg.seed == 0 ? 1 : cfg.seed)));
  w.set_new_session_bot_speed(ss(std::to_string(cfg.bot_speed_ms)));
  w.set_new_session_error(ss(""));
  refresh_library_solutions();
  w.set_sessions_open(false);
  w.set_new_session_open(true);
}

void TrainerController::refresh_library_solutions() {
  library_solution_paths_.clear();
  auto names = std::make_shared<slint::VectorModel<slint::SharedString>>();
  if (auto* lib = app_.library()) {
    if (gs::api::Store* st = lib->store()) {
      const auto resp = nlohmann::json::parse(
          st->list_json(R"({"schema":"gs.store.query/1","limit":500,"include_missing":false})"), nullptr, false);
      if (resp.is_object() && resp.contains("records") && resp["records"].is_array()) {
        for (const auto& r : resp["records"]) {
          if (!r.is_object() || r.value("missing", false)) continue;
          std::string p;
          if (r.contains("files") && r["files"].is_array()) {
            for (const auto& f : r["files"]) {
              if (!f.is_object() || f.value("missing", false)) continue;
              const std::string candidate = f.value("path", "");
              if (!candidate.empty()) {
                p = candidate;
                break;
              }
            }
          }
          if (p.empty()) continue;
          std::string label = r.value("title", "");
          if (label.empty()) label = fs::path(p).filename().string();
          names->push_back(ss(label));
          library_solution_paths_.push_back(p);
        }
      }
    } else {
      for (const auto& rec : lib->model().records()) {
        if (rec.missing) continue;
        const std::string p = rec.primary_path();
        if (p.empty()) continue;
        const std::string label = rec.title.empty() ? rec.file_name() : rec.title;
        names->push_back(ss(label));
        library_solution_paths_.push_back(p);
      }
    }
  }
  if (win_) {
    (*win_)->set_library_solutions(names);
    (*win_)->set_new_session_library_index(-1);
  }
}

void TrainerController::start_session_from_sheet() {
  if (!win_) return;
  auto& w = **win_;

  gs::app::TrainerSessionConfig cfg;
  cfg.name = trim(std::string(w.get_new_session_name()));
  if (cfg.name.empty()) cfg.name = "Training Session";
  cfg.mode = sheet_index_to_mode(w.get_new_session_mode());
  cfg.primary_path = trim(std::string(w.get_new_session_primary()));
  cfg.postflop_paths = expand_postflop_paths(std::string(w.get_new_session_postflop()));
  if (cfg.primary_path.empty() && cfg.mode == gs::api::PracticeMode::kPostflopDrill && !cfg.postflop_paths.empty()) {
    cfg.primary_path = cfg.postflop_paths.front();
    cfg.postflop_paths.erase(cfg.postflop_paths.begin());
  }
  if (cfg.primary_path.empty()) {
    w.set_new_session_error(ss("Choose a primary solution (.isol) file first."));
    return;
  }

  cfg.rotation = w.get_new_session_rotation() == 1 ? gs::api::SeatRotation::kRotating : gs::api::SeatRotation::kFixed;
  {
    const std::string seat_s = trim(std::string(w.get_new_session_hero_seat()));
    if (seat_s.empty()) {
      cfg.hero_seat = 0;
    } else {
      errno = 0;
      char* end = nullptr;
      const long long parsed = std::strtoll(seat_s.c_str(), &end, 10);
      if (errno == ERANGE || end == seat_s.c_str() || !end || *end != '\0' || parsed < 0 || parsed > 9) {
        w.set_new_session_error(ss("Hero seat must be a whole number between 0 and 9."));
        return;
      }
      cfg.hero_seat = int32_t(parsed);
    }
  }
  cfg.start_path = trim(std::string(w.get_new_session_start_path()));
  if (cfg.start_path.empty()) cfg.start_path = "-";
  cfg.feedback = w.get_new_session_feedback() == 1 ? gs::app::TrainerFeedbackMode::kPlay
                                                   : gs::app::TrainerFeedbackMode::kPractice;
  cfg.flop_draw =
      w.get_new_session_flop_draw() == 1 ? gs::api::FlopDrawMode::kUniform : gs::api::FlopDrawMode::kNatural;
  {
    const std::string seed_s = trim(std::string(w.get_new_session_seed()));
    if (seed_s.empty()) {
      cfg.seed = 1;
    } else {
      if (seed_s[0] == '-') {
        w.set_new_session_error(ss("Seed must be a positive integer."));
        return;
      }
      errno = 0;
      char* end = nullptr;
      const unsigned long long parsed = std::strtoull(seed_s.c_str(), &end, 10);
      if (errno == ERANGE || end == seed_s.c_str() || !end || *end != '\0' || parsed == 0) {
        w.set_new_session_error(ss("Seed must be a positive integer."));
        return;
      }
      cfg.seed = uint64_t(parsed);
    }
  }
  {
    const std::string spd_s = trim(std::string(w.get_new_session_bot_speed()));
    if (spd_s.empty()) {
      cfg.bot_speed_ms = 250;
    } else {
      errno = 0;
      char* end = nullptr;
      const long long parsed = std::strtoll(spd_s.c_str(), &end, 10);
      if (errno == ERANGE || end == spd_s.c_str() || !end || *end != '\0' || parsed < 0 || parsed > 60000) {
        w.set_new_session_error(ss("Bot speed must be between 0 and 60000 ms."));
        return;
      }
      cfg.bot_speed_ms = int32_t(parsed);
    }
  }

  const gs::api::Status st = start_session(cfg);
  if (!st.ok()) {
    w.set_new_session_error(ss(st.message.empty() ? "Could not start session" : st.message));
    return;
  }
  w.set_new_session_error(ss(""));
  w.set_new_session_open(false);
  w.invoke_focus_table();
}

void TrainerController::browse_primary_file() {
  DialogRequest r;
  r.kind = DialogKind::kOpen;
  r.title = "Choose Primary Solution";
  r.directory = app_.library_folder(gs::app::LibraryFolder::kSolutions);
  r.filters = {{"iSolver solutions", {"isol"}}};
  r.parent = win_ ? &(*win_)->window() : nullptr;
  std::weak_ptr<bool> alive = alive_;
  app_.dialogs().run(r, [this, alive](std::optional<fs::path> p) {
    const auto flag = alive.lock();
    if (!flag || !*flag || !p || !win_) return;
    (*win_)->set_new_session_primary(ss(p->string()));
  });
}

void TrainerController::browse_postflop_path(bool folder) {
  DialogRequest r;
  r.kind = folder ? DialogKind::kFolder : DialogKind::kOpen;
  r.title = folder ? "Choose Postflop Solutions Folder" : "Choose Postflop Solution File";
  r.directory = app_.library_folder(gs::app::LibraryFolder::kSolutions);
  if (!folder) r.filters = {{"iSolver solutions", {"isol"}}};
  r.parent = win_ ? &(*win_)->window() : nullptr;
  std::weak_ptr<bool> alive = alive_;
  app_.dialogs().run(r, [this, alive](std::optional<fs::path> p) {
    const auto flag = alive.lock();
    if (!flag || !*flag || !p || !win_) return;
    (*win_)->set_new_session_postflop(ss(p->string()));
  });
}

void TrainerController::open_sessions_sheet() {
  if (!win_) return;
  refresh_saved_sessions();
  (*win_)->set_new_session_open(false);
  (*win_)->set_sessions_open(true);
}

void TrainerController::refresh_saved_sessions() {
  if (!win_) return;
  gs::api::Status st;
  const auto list = model_.saved_sessions(st);
  if (!st.ok()) {
    set_status("Saved sessions: " + st.message);
  }
  auto rows = std::make_shared<slint::VectorModel<TrSessionRowData>>();
  const std::string& cur_id = model_.session_id();
  for (const auto& s : list) {
    TrSessionRowData r{};
    r.session_id = ss(s.session_id);
    r.name = ss(s.name.empty() ? s.session_id : s.name);
    r.created = ss(s.created);
    r.mode_label = ss(mode_name(s.mode));
    r.hands = int(s.hands);
    r.actual_text = ss(fmt_bb(s.actual_bb));
    r.aivat_text = ss(fmt_bb(s.aivat_bb));
    r.ev_loss_text = ss(fmt_bb_unsigned(s.ev_loss_bb));
    r.active = !cur_id.empty() && s.session_id == cur_id;
    rows->push_back(std::move(r));
  }
  (*win_)->set_saved_sessions(rows);
}

void TrainerController::export_jsonl_dialog() {
  DialogRequest r;
  r.kind = DialogKind::kSave;
  r.title = "Export Trainer Session (JSONL)";
  r.directory = app_.model().library_root();
  r.file_name = sanitize_filename(model_.config().name) + ".jsonl";
  r.filters = {{"JSON Lines", {"jsonl"}}};
  r.parent = win_ ? &(*win_)->window() : nullptr;
  std::weak_ptr<bool> alive = alive_;
  app_.dialogs().run(r, [this, alive](std::optional<fs::path> p) {
    const auto flag = alive.lock();
    if (!flag || !*flag || !p) return;
    const gs::api::Status st = model_.export_jsonl(p->string());
    if (!st.ok())
      set_status("Export JSONL failed: " + st.message);
    else
      set_status("Exported JSONL: " + p->filename().string());
    app_.event("trainer:export-jsonl");
  });
}

void TrainerController::export_hh_dialog() {
  DialogRequest r;
  r.kind = DialogKind::kSave;
  r.title = "Export Hand History";
  r.directory = app_.model().library_root();
  r.file_name = sanitize_filename(model_.config().name) + ".txt";
  r.filters = {{"Hand History", {"txt"}}};
  r.parent = win_ ? &(*win_)->window() : nullptr;
  std::weak_ptr<bool> alive = alive_;
  app_.dialogs().run(r, [this, alive](std::optional<fs::path> p) {
    const auto flag = alive.lock();
    if (!flag || !*flag || !p) return;
    const gs::api::Status st = model_.export_hh(p->string());
    if (!st.ok())
      set_status("Export HH failed: " + st.message);
    else
      set_status("Exported hand history: " + p->filename().string());
    app_.event("trainer:export-hh");
  });
}

void TrainerController::set_status(const std::string& msg) {
  status_message_ = msg;
  if (win_) (*win_)->set_status_message(ss(status_message_));
}

void TrainerController::sync_ui() {
  if (!win_) return;
  const gs::app::TrainerTableView tv = model_.table_view();
  const gs::app::TrainerSessionView sv = model_.session_view();
  const gs::app::TrainerReplayerView rv = model_.replayer_view();
  sync_table(tv, rv);
  sync_session(sv, rv);
  sync_breakdown(sv);
  sync_replayer(rv);
  (*win_)->set_status_message(ss(status_message_));
}

void TrainerController::sync_table(const gs::app::TrainerTableView& tv, const gs::app::TrainerReplayerView& rv) {
  auto& w = **win_;
  w.set_session_active(tv.active);
  w.set_hand_over(tv.hand_over);
  w.set_hero_to_act(tv.hero_to_act);
  w.set_hand_index(int(tv.hand_index));
  w.set_session_name(ss(tv.session_name.empty() ? "Trainer" : tv.session_name));
  w.set_mode_label(ss(tv.mode_label));
  w.set_feedback_label(ss(tv.feedback_label));
  w.set_source_label(ss(tv.source_label));
  w.set_pot_text(ss(rv.active ? rv.pot_text : tv.pot_text));
  w.set_status_line(ss(rv.active ? rv.header : tv.status_line));
  w.set_hand_result_line(ss(tv.hand_result_line));

  // Seat layout: hero in bottom row, remaining seats in clockwise order across top row.
  const auto& seats = (rv.active && !rv.seats.empty()) ? rv.seats : tv.seats;
  auto top = std::make_shared<slint::VectorModel<TrSeatData>>();
  auto bottom = std::make_shared<slint::VectorModel<TrSeatData>>();
  int hero_idx = -1;
  for (size_t i = 0; i < seats.size(); ++i) {
    if (seats[i].is_hero) {
      hero_idx = int(i);
      break;
    }
  }
  if (hero_idx < 0 && !seats.empty()) hero_idx = 0;
  if (hero_idx >= 0) {
    bottom->push_back(to_slint_seat(seats[size_t(hero_idx)]));
    for (size_t off = 1; off < seats.size(); ++off) {
      const size_t idx = (size_t(hero_idx) + off) % seats.size();
      top->push_back(to_slint_seat(seats[idx]));
    }
  }
  w.set_top_seats(top);
  w.set_bottom_seats(bottom);

  // 5 board slots (prefer replayer board while replayer is active).
  const auto& board = (rv.active && !rv.board.empty()) ? rv.board : tv.board;
  auto board_model = std::make_shared<slint::VectorModel<TrBoardCardData>>();
  for (const auto& c : board) board_model->push_back(to_slint_board_card(c));
  while (board_model->row_count() < 5) {
    TrBoardCardData empty{};
    empty.suit = -1;
    empty.present = false;
    board_model->push_back(std::move(empty));
  }
  w.set_board(board_model);

  // Legal action buttons.
  auto actions_model = std::make_shared<slint::VectorModel<TrActionData>>();
  for (const auto& a : tv.actions) {
    TrActionData d{};
    d.index = a.index;
    d.label = ss(a.label);
    d.shortcut = ss(a.shortcut);
    d.color_key = ss(a.color_key);
    actions_model->push_back(std::move(d));
  }
  w.set_actions(actions_model);

  // Practice/Play feedback strip.
  const auto& fb = tv.feedback;
  w.set_feedback_visible(fb.visible);
  w.set_feedback_header(ss(fb.header));
  w.set_feedback_ev_loss(ss(fb.ev_loss_text));
  w.set_feedback_has_ev_loss(fb.has_ev_loss);
  w.set_feedback_estimated(fb.values_estimated);
  w.set_feedback_source(ss(fb.source_label));
  w.set_feedback_can_open_browser(model_.feedback_browser_target().valid());
  w.set_feedback_probs(to_slint_probs(fb.probs));
}

void TrainerController::sync_graph(const gs::app::TrainerGraphView& g) {
  auto& w = **win_;
  const double src_w = g.view_width > 1.0 ? g.view_width : 360.0;
  const double src_h = g.view_height > 1.0 ? g.view_height : 140.0;
  const double dst_w = graph_w_ > 20.0f ? double(graph_w_) : src_w;
  const double dst_h = graph_h_ > 20.0f ? double(graph_h_) : src_h;
  const double sx = dst_w / src_w;
  const double sy = dst_h / src_h;

  w.set_graph_view_width(float(dst_w));
  w.set_graph_view_height(float(dst_h));
  w.set_actual_path(ss(rescale_svg_path(g.actual_path, sx, sy)));
  w.set_allin_path(ss(rescale_svg_path(g.allin_path, sx, sy)));
  w.set_aivat_path(ss(rescale_svg_path(g.aivat_path, sx, sy)));
  w.set_graph_zero_y(float(g.zero_y * sy));
  w.set_graph_min_label(ss(g.min_label));
  w.set_graph_max_label(ss(g.max_label));
  w.set_graph_has_data(g.has_data);
}

void TrainerController::sync_session(const gs::app::TrainerSessionView& sv, const gs::app::TrainerReplayerView& rv) {
  auto& w = **win_;
  w.set_total_hands(int(sv.hands));
  w.set_actual_summary(ss(sv.actual_summary));
  w.set_allin_summary(ss(sv.allin_summary));
  w.set_aivat_summary(ss(sv.aivat_summary));
  w.set_variance_text(ss(sv.variance_text));
  w.set_ev_loss_summary(ss(sv.ev_loss_summary));
  w.set_aivat_estimated(sv.aivat_estimated);

  last_graph_ = sv.graph;
  sync_graph(sv.graph);

  auto hands = std::make_shared<slint::VectorModel<TrHandRowData>>();
  for (const auto& h : sv.hand_list) {
    TrHandRowData d{};
    d.hand_index = int(h.hand_index);
    d.hero_cards = ss(h.hero_cards);
    d.board_text = ss(h.board_text);
    d.pot_type = ss(h.pot_type);
    d.actual_text = ss(h.actual_text);
    d.aivat_text = ss(h.aivat_text);
    d.ev_loss_text = ss(h.ev_loss_text);
    d.has_mistake = h.has_mistake;
    d.selected = rv.active && h.hand_index == rv.hand_index;
    hands->push_back(std::move(d));
  }
  w.set_hand_rows(hands);
}

void TrainerController::sync_breakdown(const gs::app::TrainerSessionView& sv) {
  auto& w = **win_;
  w.set_breakdown_tab(breakdown_tab_);
  const std::vector<gs::app::TrainerBreakdownItem>* src = &sv.by_seat;
  switch (breakdown_tab_) {
    case 1:
      src = &sv.by_pot_type;
      break;
    case 2:
      src = &sv.by_street;
      break;
    case 3:
      src = &sv.by_source;
      break;
    default:
      src = &sv.by_seat;
      break;
  }
  auto rows = std::make_shared<slint::VectorModel<TrBreakdownData>>();
  for (const auto& item : *src) {
    TrBreakdownData d{};
    d.key = ss(item.key);
    d.hands = int(item.hands);
    d.actual_text = ss(item.actual_text);
    d.allin_text = ss(item.allin_text);
    d.aivat_text = ss(item.aivat_text);
    d.ev_loss_text = ss(item.ev_loss_text);
    rows->push_back(std::move(d));
  }
  w.set_breakdown_rows(rows);
}

void TrainerController::sync_replayer(const gs::app::TrainerReplayerView& rv) {
  auto& w = **win_;
  w.set_replayer_active(rv.active);
  w.set_replayer_hand_index(int(rv.hand_index));
  w.set_replayer_step(rv.current_step);
  w.set_replayer_total_steps(rv.total_steps);
  w.set_replayer_header(ss(rv.header));
  w.set_replayer_settlement(ss(rv.settlement_text));

  auto steps = std::make_shared<slint::VectorModel<TrStepData>>();
  for (const auto& st : rv.steps) {
    TrStepData d{};
    d.step_index = st.step_index;
    d.summary = ss(st.summary);
    d.source_label = ss(st.source_label);
    d.node_path = ss(st.node_path);
    d.is_hero = st.is_hero;
    d.ev_loss_text = ss(st.ev_loss_text);
    d.has_ev_loss = st.has_ev_loss;
    d.active = st.step_index == rv.current_step;
    steps->push_back(std::move(d));
  }
  w.set_replayer_steps(steps);

  w.set_replayer_detail_header(ss(rv.decision_detail.header));
  w.set_replayer_detail_ev_loss(ss(rv.decision_detail.ev_loss_text));
  w.set_replayer_detail_has_ev_loss(rv.decision_detail.has_ev_loss);
  w.set_replayer_can_open_browser(model_.replayer_browser_target().valid());
  w.set_replayer_probs(to_slint_probs(rv.decision_detail.probs));
}

}  // namespace isolver
