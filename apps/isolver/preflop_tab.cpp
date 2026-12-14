#include "preflop_tab.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>

#include "app.hpp"
#include "app/format.hpp"
#include "app/live_fields.hpp"  // UA6
#include "app/live_seats.hpp"
#include "component_adapters.hpp"
#include "tree_tab.hpp"

namespace isolver {

using gs::app::NumberFormat;
using gs::app::PreflopTabModel;

namespace {

slint::SharedString ss(const std::string& s) { return slint::SharedString(s); }

template <class T>
std::shared_ptr<slint::VectorModel<T>> vec() {
  return std::make_shared<slint::VectorModel<T>>();
}

std::shared_ptr<slint::VectorModel<slint::SharedString>> strings(const std::vector<std::string>& v) {
  auto m = vec<slint::SharedString>();
  for (const auto& s : v) m->push_back(ss(s));
  return m;
}

void sync_strings(DocumentWindow&, std::shared_ptr<slint::Model<slint::SharedString>> cur,
                  const std::vector<std::string>& v, const std::function<void(std::shared_ptr<slint::Model<slint::SharedString>>)>& set) {
  bool same = cur && cur->row_count() == v.size();
  for (size_t i = 0; same && i < v.size(); ++i) same = cur->row_data(i) == ss(v[i]);
  if (!same) set(strings(v));
}

int phase_of(gs::api::JobState s) {
  using S = gs::api::JobState;
  switch (s) {
    case S::kEmpty: return 0;
    case S::kBuilding: return 1;
    case S::kReady: return 2;
    case S::kRunning: return 3;
    case S::kStopping: return 4;
    case S::kStopped:
    case S::kFinished: return 5;
    default: return -1;
  }
}

std::string preset_detail(const gs::app::PreflopSetup& s) {
  std::string t = std::to_string(s.seats) + " seats · " + NumberFormat::fixed(s.stack_bb, 0) + "bb";
  if (s.profile == gs::app::PreflopProfile::kStandard) t += " · open " + s.sizes.open;
  if (s.profile == gs::app::PreflopProfile::kPushFold) t += " · all-in or fold";
  if (s.rake != gs::app::RakePreset::kNone) t += " · rake";
  return t;
}

}  // namespace

PreflopTabController::PreflopTabController(App& app, gs::app::Workspace& ws, DocumentWindow& window, Host host)
    : app_(app), ws_(&ws), window_(window), host_(std::move(host)) {
  model_ = std::make_unique<PreflopTabModel>(ws);
  model_->set_rake_library(&app_.model().rake_library());  // UA5
  model_->set_abstraction_sources(&app_.model().abstraction_library(), &app_.model().abstraction_builds());  // UA7
  fields_ = vec<TreeFieldData>();
  control_probes_ = std::make_shared<slint::VectorModel<TreeProbe>>(std::vector<TreeProbe>(size_t(tree_slot::kCount)));
  field_probes_ = std::make_shared<slint::VectorModel<TreeProbe>>(std::vector<TreeProbe>(size_t(PreflopTabModel::kFieldCount)));
  bind();
  push();
  apply_browser();
}

PreflopTabController::~PreflopTabController() {
  *alive_ = false;
  stop_walk();
}

void PreflopTabController::detach() {
  *alive_ = false;
  stop_walk();
  model_.reset();
  ws_ = nullptr;
}

// Never joins on the UI thread: on a live job each line() query waits for a batch boundary, so a join could
// stall closing the window or a rebuild (mc7.md §8, merge note 8). The walker owns what it touches (the
// solution, its cancel flag) and stops after the current query; its result is dropped (cancelled).
void PreflopTabController::stop_walk() {
  if (cancel_) cancel_->store(true);
  if (walker_.joinable()) walker_.detach();
  walking_ = false;
}

void PreflopTabController::bind() {
  auto& g = window_.global<TreeState>();
  g.set_fields(fields_);
  g.set_control_probes(control_probes_);
  g.set_field_probes(field_probes_);
  g.set_probes_on(tree_probes_enabled());
  g.set_probe_epoch(++probe_epoch_);
  g.set_log_lines(window_.get_log_lines());
  auto& p = window_.global<PreflopState>();
  std::vector<PreflopPresetRow> presets;
  for (const auto& x : model_->presets()) {
    PreflopPresetRow r{};
    r.title = ss(x.title);
    r.detail = ss(preset_detail(x.setup));
    r.group = ss(x.setup.profile == gs::app::PreflopProfile::kPushFold ? "Push / fold (equal stacks)" : "Full game");
    presets.push_back(r);
  }
  p.set_presets(std::make_shared<slint::VectorModel<PreflopPresetRow>>(presets));
  p.set_profile_items(strings(model_->choice_items("pf.profile")));
  p.set_seat_items(strings(model_->choice_items("pf.seats")));
  p.set_rake_items(strings(model_->choice_items("pf.rake")));
  p.set_mode_items(strings(model_->choice_items("pf.mode")));
  p.set_capped_items(strings(model_->choice_items("pf.capped_raises")));  // MC20b
  p.set_max_postflop_items(strings(model_->choice_items("pf.max_postflop")));

  std::weak_ptr<bool> alive = alive_;
  auto live = [this, alive] { return alive.lock() && ws_ && model_; };
  g.on_field_edited([this, live](int i, slint::SharedString t) {
    if (!live()) return;
    model_->edit_field(i, std::string(t));
    push();
  });
  g.on_field_done([this, live](int i) {
    if (!live()) return;
    if (i >= 0 && i < PreflopTabModel::kFieldCount) event("pf-edit:" + model_->fields()[size_t(i)].id);
    model_->commit_field(i);
    refresh();
  });
  g.on_flag_toggled([this, live](slint::SharedString id, bool on) {
    if (!live()) return;
    event("pf-flag:" + std::string(id) + (on ? ":on" : ":off"));
    model_->set_flag(std::string(id), on);
    refresh();
  });
  g.on_choice_set([this, live](slint::SharedString id, int index) {
    if (!live()) return;
    event("pf-choice:" + std::string(id) + ":" + std::to_string(index));
    if (id == "pf.rake" && index == model_->rake_editor_item()) {  // UA5: Custom... opens the rake editor
      window_.global<PreflopState>().set_rake(index);  // (push_rake moves it back when the sheet closes)
      if (host_.command) host_.command("rake.editor");
      return;
    }
    if (id == "pf.abstraction" && index == model_->abstraction_editor_item()) {  // UA7: Custom... opens the sheet
      push_abstraction_state(true);  // the choice goes back to the document's
      window_.global<PreflopState>().set_abstraction(model_->choice("pf.abstraction"));
      if (host_.command) host_.command("abstraction.new");
      return;
    }
    model_->set_choice(std::string(id), index);
    refresh();
  });
  g.on_action([this, live](slint::SharedString id) {
    if (live() && id == "log.copy_last") window_.invoke_copy_last_log();
    // MC21b: a field's "edited at N spots" mark opens the Preflop Tree Editor at the first such spot.
    if (live() && std::string_view(id).starts_with("pf.mark:") && host_.command) {
      const int i = std::atoi(std::string(std::string_view(id).substr(8)).c_str());
      if (i >= 0 && i < PreflopTabModel::kFieldCount) {
        const std::string& at = model_->fields()[size_t(i)].mark_path;
        event("pf-mark:" + model_->fields()[size_t(i)].id);
        host_.command(at.empty() ? std::string("tree.editor") : "tree.editor_at:" + at);
      }
    }
  });
  g.on_copy_log([this, live] {
    if (live()) window_.invoke_copy_log();
  });
  g.on_clear_log([this, live] {
    if (live()) window_.invoke_clear_log();
  });
  p.on_preset_chosen([this, live](int i) {
    if (!live() || i < 0) return;
    const auto& ps = model_->presets();
    if (size_t(i) >= ps.size()) return;
    event("pf-preset:" + ps[size_t(i)].key);
    model_->load_preset(size_t(i));
    if (!model_->prompt()) status("Loaded the preset “" + ps[size_t(i)].title + "” (Undo takes it back)");
    refresh();
  });
  p.on_seat_clicked([this, live](int i) {
    if (live() && i >= 0) click_seat(size_t(i));
  });
  p.on_spots_toggled([this, live] {
    if (live()) open_spots(!spots_open_);
  });
  p.on_abstraction_action([this, live](slint::SharedString id) {  // UA7: the Postflop section's buttons
    if (!live() || !host_.command) return;
    event("pf-abstraction:" + std::string(id));
    host_.command(std::string(id));
    push_abstraction_state(true);
  });
  p.on_flop_action([this, live](slint::SharedString id) {  // UA1: the flop root row
    if (!live() || !host_.command) return;
    event("pf-flop:" + std::string(id));
    host_.command(std::string(id));
  });
  p.on_spot_chosen([this, live](int row) {
    if (!live() || row < 0) return;
    // Rows include the group headers: map back to the entry.
    size_t r = 0;
    std::string group;
    for (size_t i = 0; i < spots_.size(); ++i) {
      if (spots_[i].group != group) {
        group = spots_[i].group;
        if (r++ == size_t(row)) return;  // a header
      }
      if (r++ == size_t(row)) {
        choose_spot(i);
        return;
      }
    }
  });
}

// ---- Commands -------------------------------------------------------------------------------------------

bool PreflopTabController::command(std::string_view id) {
  if (!ws_ || !model_) return false;
  if (id == "tree.build" && !model_->can_build()) {
    status("Build is blocked: " + model_->blocked_text());
    return true;
  }
  return false;
}

void PreflopTabController::refresh() {
  if (!ws_ || !model_) return;
  model_->sync();
  push();
  ask_prompt();
  const auto& d = ws_->document();
  if (d.undo_stack().revision() != doc_rev_ || d.edited() != doc_edited_) {
    doc_rev_ = d.undo_stack().revision();
    doc_edited_ = d.edited();
    if (host_.changed) host_.changed();
    push_job();
  }
}

void PreflopTabController::tick() {
  if (!ws_ || !model_) return;
  window_.global<TreeState>().set_log_scroll_tick(window_.get_log_scroll_tick());
  push_job();
  // UA3: a build in a terminal shows up; UA7: the app's own build's progress, and the Browser's link.
  if (ws_->tab() == gs::app::Tab::kTree || app_.model().abstraction_builds().busy() || ws_->browse_mode())
    push_abstraction_state(false);
  // The solution the Browser shows changed (a rebuild): the spot list belongs to the old tree.
  const auto& src = ws_->browser().source();
  if (spots_for_ && src.get() != spots_for_ && !walking_) {
    spots_.clear();
    spots_for_ = nullptr;
    if (spots_open_) start_walk();
    push_spots();
  }
}

void PreflopTabController::push_rake() {
  if (!ws_ || !model_) return;
  auto& p = window_.global<PreflopState>();
  sync_strings(window_, p.get_rake_items(), model_->choice_items("pf.rake"), [&](auto m) { p.set_rake_items(m); });
  p.set_rake(model_->choice("pf.rake"));
  p.set_custom_note(ss(model_->custom_note()));
}

// ---- Model -> window ------------------------------------------------------------------------------------

// UA3: the card abstraction's state in the cache (missing / cached / building): on each model change, and every
// few seconds otherwise (a `gsabs build` in a terminal finishes, or its marker goes stale).
void PreflopTabController::push_abstraction_state(bool now) {
  const auto t = std::chrono::steady_clock::now();
  // Every 3 s; 4 times a second while the app builds one (UA7: its percentage).
  const auto every = app_.model().abstraction_builds().busy() || app_.model().abstraction_builds().revision() != abs_builds_rev_
                         ? std::chrono::milliseconds(250)
                         : std::chrono::milliseconds(3000);
  if (!now && t - abs_checked_ < every) return;
  abs_builds_rev_ = app_.model().abstraction_builds().revision();
  abs_checked_ = t;
  const auto st = model_->abstraction_state();
  auto& p = window_.global<PreflopState>();
  p.set_abstraction_state(ss(st.label));
  p.set_abstraction_state_kind(st.label == "Cached" ? 1 : st.label == "Building" ? 2 : st.label == "Synthetic" ? 3 : 0);
  p.set_abstraction_detail(ss(st.detail));
  // UA7: the section's buttons and the Browser's "Build abstraction…".
  const bool busy = app_.model().abstraction_builds().busy();
  p.set_abstraction_can_build(st.can_build);
  p.set_abstraction_can_find(st.state == gs::api::AbstractionFileState::kMissing && !st.label.empty() &&
                             st.label == "Missing" && !busy && !ws_->browse_mode());
  p.set_abstraction_can_cancel(st.app_build);
  p.set_abstraction_can_build_solution(ws_->browse_mode() && !busy && solution_spec_known());
}

// UA7: the browsed blueprint's abstraction can be built here: a preset's, or one the library has the settings of.
bool PreflopTabController::solution_spec_known() const {
  const auto& d = ws_->document().doc();
  const gs::app::BlueprintAbstraction b =
      gs::app::blueprint_abstraction(d.engine ? d.engine->options_json : std::string());
  if (b.fingerprint.empty()) return false;
  if (b.preset >= 0) return true;
  const auto* e = app_.model().abstraction_library().find(b.fingerprint);
  return e && e->spec.has_value();
}

void PreflopTabController::push() {
  if (!ws_ || !model_) return;
  push_job();
  if (model_->revision() == pushed_) {
    push_abstraction_state(false);
    return;
  }
  pushed_ = model_->revision();
  auto& g = window_.global<TreeState>();
  g.set_editable(!ws_->browse_mode());
  std::vector<TreeFieldData> rows;
  for (const auto& f : model_->fields()) {
    TreeFieldData d{};
    d.text = ss(f.text);
    d.rev = f.rev;
    d.state = f.error ? 3 : f.text.empty() ? 1 : 0;
    d.message = ss(f.message);
    d.tip = ss(f.tip);
    d.enabled = f.enabled;
    d.mark = ss(f.mark);
    rows.push_back(d);
  }
  pk::sync(*fields_, rows);
  g.set_blocked_text(ss(model_->blocked_text().empty() ? "" : "Fix: " + model_->blocked_text()));
  auto& p = window_.global<PreflopState>();
  p.set_preset_selected(model_->preset_selected());
  sync_strings(window_, p.get_profile_items(), model_->choice_items("pf.profile"),
               [&](auto m) { p.set_profile_items(m); });
  p.set_profile(model_->choice("pf.profile"));
  p.set_game_label(ss(model_->game_label()));
  p.set_seats(model_->choice("pf.seats"));
  sync_strings(window_, p.get_rake_items(), model_->choice_items("pf.rake"), [&](auto m) { p.set_rake_items(m); });
  p.set_rake(model_->choice("pf.rake"));
  p.set_mode(model_->choice("pf.mode"));
  p.set_perf(model_->choice("pf.perf"));
  p.set_open_limps(model_->flag("pf.open_limps"));
  // MC20b: third-player raises and the per-position opens (labelled by the seat count's positions; their empty
  // fields show the default open).
  p.set_capped(model_->choice("pf.capped_raises"));
  p.set_capped_enabled(model_->choice_enabled("pf.capped_raises"));
  sync_strings(window_, p.get_max_postflop_items(), model_->choice_items("pf.max_postflop"),
               [&](auto m) { p.set_max_postflop_items(m); });
  p.set_max_postflop(model_->choice("pf.max_postflop"));
  p.set_max_postflop_enabled(model_->choice_enabled("pf.max_postflop"));
  sync_strings(window_, p.get_open_positions(), model_->open_positions(), [&](auto m) { p.set_open_positions(m); });
  p.set_open_default(ss(model_->fields()[size_t(PreflopTabModel::kOpen)].text));
  p.set_postflop(model_->flag("pf.postflop"));
  p.set_postflop_enabled(model_->choice_enabled("pf.postflop"));
  // UA3: the Postflop section (the abstraction's build state also refreshes on its own, push_abstraction_state).
  p.set_postflop_note(ss(model_->postflop_note()));
  p.set_postflop_editable(model_->postflop_editable());
  sync_strings(window_, p.get_abstraction_items(), model_->choice_items("pf.abstraction"),
               [&](auto m) { p.set_abstraction_items(m); });
  p.set_abstraction(model_->choice("pf.abstraction"));
  p.set_abstraction_enabled(model_->choice_enabled("pf.abstraction"));
  push_abstraction_state(true);
  p.set_seats_enabled(model_->choice_enabled("pf.seats"));
  p.set_game_enabled(model_->choice_enabled("pf.rake"));
  p.set_seats_line(ss(model_->seats_line()));
  sync_strings(window_, p.get_rule_lines(), model_->rule_lines(), [&](auto m) { p.set_rule_lines(m); });
  p.set_cap_line(ss(model_->cap_line()));
  p.set_custom_note(ss(model_->custom_note()));
  p.set_diag_text(ss(model_->diagnostics_text()));
  p.set_tree_edits_text(ss(model_->tree_edits_text()));  // MC21b
  p.set_tree_edits_error(model_->tree_edits_error());
  p.set_diag_error(model_->diagnostics_text().starts_with("Error"));
  p.set_engine_line(ss(model_->engine_line()));
  // MC18: the stop metric (a seat's gain where the job reports it, else the primary metric); the job's trace
  // records the stop metric too.
  const gs::app::MetricDisplay md = model_->stop_metric();
  p.set_target_label(ss("Target: " + model_->target_label() + (md.lower_is_better ? ", lower is better" : "")));
  p.set_target_unit(ss(model_->target_unit()));  // MC18: "% pot" when a seat's gain is the stop metric
  sync_strings(window_, p.get_stop_on_items(), model_->choice_items("pf.stop_on"),
               [&](auto m) { p.set_stop_on_items(m); });
  p.set_stop_on(model_->choice("pf.stop_on"));
  p.set_trace_caption(ss(md.label + (md.unit.empty() ? "" : " in " + md.unit) +
                         " vs time (log scale); the line is the target"));
}

void PreflopTabController::push_job() {
  if (!ws_ || !model_) return;
  const gs::app::JobModel& job = ws_->job();
  const auto st = job.state();
  std::string t;
  switch (st) {
    case gs::api::JobState::kEmpty: t = "No tree yet: Build compiles the rules into the tree, then Go solves."; break;
    case gs::api::JobState::kBuilding: t = "Building the preflop tree…"; break;
    case gs::api::JobState::kReady: t = "Ready: Go starts solving."; break;
    case gs::api::JobState::kRunning: t = "Solving: Stop pauses; the strategies are browsable meanwhile."; break;
    case gs::api::JobState::kStopping: t = "Stopping…"; break;
    case gs::api::JobState::kStopped: t = "Stopped: Go resumes; the strategies are browsable."; break;
    case gs::api::JobState::kFinished:
      t = job.progress().stop_reason.empty() ? "Finished." : "Finished: " + job.progress().stop_reason + ".";
      break;
    case gs::api::JobState::kFailed: t = "Failed: " + job.progress().error.message; break;
    default: break;
  }
  if (job.stale()) t += " The setup changed since the build: Rebuild to apply it.";
  auto& g = window_.global<TreeState>();
  g.set_job_phase(phase_of(st));
  g.set_job_phase_text(ss(t));
  const auto s = job.stats();
  const auto& pr = job.progress();
  auto& p = window_.global<PreflopState>();
  // The big line is the value in its unit ("115 mbb/hand"); what it measures goes in the caption beside it.
  // UA6: formats that keep to the line's template (gs::app::live).
  const gs::app::MetricDisplay pmd = gs::app::primary_metric_display(job.engine_id());
  const auto pv = job.metric(pmd.id);
  p.set_metric_text(ss(pv ? gs::app::live::metric(pmd, *pv) : std::string()));
  std::string detail;
  if (!s.primary.empty()) {
    std::string what = s.primary_label;
    if (!what.empty()) what[0] = char(std::tolower(static_cast<unsigned char>(what[0])));
    detail = what + " · it " + gs::app::live::iteration(pr.iteration) + " · " + gs::app::live::elapsed(pr.elapsed_s);
    if (!s.samples.empty()) detail += " · " + s.samples;
  }
  p.set_metric_detail(ss(detail));
  // The right column's tree rows and capability notes (cheap; Slint skips equal values).
  std::vector<InfoRow> rows;
  for (const auto& r : model_->tree_rows()) rows.push_back(InfoRow{ss(r.label), ss(r.value)});
  auto cur = p.get_tree_rows();
  bool same = cur && cur->row_count() == rows.size();
  for (size_t i = 0; same && i < rows.size(); ++i) same = *cur->row_data(i) == rows[i];
  if (!same) p.set_tree_rows(std::make_shared<slint::VectorModel<InfoRow>>(rows));
  sync_strings(window_, p.get_capability_notes(), model_->capability_notes(),
               [&](auto m) { p.set_capability_notes(m); });
  // MC18: the node locks section (locked nodes, gains, the exploit's value); it follows the job and the locks.
  p.set_locks_shown(model_->locks_shown());
  std::vector<InfoRow> lrows;
  if (model_->locks_shown())
    for (const auto& r : model_->lock_rows()) lrows.push_back(InfoRow{ss(r.label), ss(r.value)});
  auto lcur = p.get_lock_rows();
  bool lsame = lcur && lcur->row_count() == lrows.size();
  for (size_t i = 0; lsame && i < lrows.size(); ++i) lsame = *lcur->row_data(i) == lrows[i];
  if (!lsame) p.set_lock_rows(std::make_shared<slint::VectorModel<InfoRow>>(lrows));
  window_.set_can_build(ws_->can("tree.build") && model_->can_build());
}

// ---- The spot selector ----------------------------------------------------------------------------------

void PreflopTabController::apply_browser() {
  if (!ws_) return;
  auto& p = window_.global<PreflopState>();
  const gs::app::BrowserModel& b = ws_->browser();
  const gs::app::BrowserSnapshot* s = b.snapshot();
  const bool active = ws_->preflop() && b.source() && s && s->node().seats.size() >= 2;
  p.set_active(active);
  if (!active) return;
  const auto& v = b.view();
  const std::string key = s->node().header.path + "|" + std::to_string(int(v.grid.kind)) + ":" +
                          std::to_string(v.grid.seat) + "|" + std::to_string(s->epoch) + "|" +
                          std::to_string(s->nav->line.size());
  if (key == strip_key_) return;
  strip_key_ = key;
  // Amounts in the spot's big blinds (game.bb: the presets use 100 chips, a file may use another scale).
  const double bb = gs::app::spot_big_blind(ws_->active_spot_json());
  strip_ = gs::app::build_seat_strip(s->nav->line, s->node(), v, bb);
  std::vector<PreflopSeatChip> chips;
  for (const auto& c : strip_.seats) {
    PreflopSeatChip x{};
    x.position = ss(c.position);
    x.stack = ss(c.stack);
    x.action = ss(c.action);
    x.state = int(c.state);
    x.selected = c.selected;
    x.tip = ss(c.tip);
    x.live = c.live;
    chips.push_back(x);
  }
  auto cur = p.get_chips();
  bool same = cur && cur->row_count() == chips.size();
  for (size_t i = 0; same && i < chips.size(); ++i) same = *cur->row_data(i) == chips[i];
  if (!same) p.set_chips(std::make_shared<slint::VectorModel<PreflopSeatChip>>(chips));
  p.set_pot_text(ss(strip_.pot));
  p.set_state_text(ss(strip_.state));
  p.set_summary(ss(strip_.summary));
  // gui_contracts.md §4.14: sampled values are estimates (the capabilities). UA1 (unified_app.md §3.1): per node,
  // "≈ abstracted" where strategies are per card bucket (a blueprint's flop, turn and river).
  std::string badge = gs::app::node_badge(s->node());
  if (badge.empty())
    if (const auto caps = ws_->capabilities(); caps && caps->sampled) badge = "≈ estimates (sampled)";
  p.set_badge_text(ss(badge));
  // UA1: the flop root row.
  const gs::app::FlopRootPanel fp = gs::app::flop_root_panel(s->node());
  flop_panel_ = fp;
  p.set_flop_kind(int(fp.kind));
  p.set_flop_text(ss(fp.text));
  push_spots();
}

void PreflopTabController::click_seat(size_t chip) {
  if (chip >= strip_.seats.size() || !host_.command) return;
  event("pf-seat:" + strip_.seats[chip].position);
  host_.command(strip_.seats[chip].command);
}

void PreflopTabController::open_spots(bool open) {
  spots_open_ = open;
  window_.global<PreflopState>().set_spots_open(open);
  event(open ? "pf-spots:open" : "pf-spots:close");
  if (open && !walking_ && ws_ && ws_->browser().source().get() != spots_for_) start_walk();
  push_spots();
}

void PreflopTabController::start_walk() {
  if (!ws_) return;
  stop_walk();
  gs::app::SolutionRef sol = ws_->browser().source();
  if (!sol) return;
  walking_ = true;
  spots_.clear();
  spots_for_ = sol.get();
  cancel_ = std::make_shared<std::atomic<bool>>(false);
  auto cancel = cancel_;
  std::weak_ptr<bool> alive = alive_;
  // The thread itself reads no state of the controller (stop_walk may detach it): only the posted result
  // touches it, on the UI thread, after checking that the controller is alive and this walk was not cancelled.
  // MC21b: titles name a raise's size where its node offers several.
  const double bb = gs::app::spot_big_blind(ws_->browse_mode() ? ws_->loader().spot_json()
                                                                : ws_->document().doc().spot_json);
  walker_ = std::thread([this, sol, cancel, alive, bb] {
    auto list = gs::app::preflop_spot_list([&](const std::string& path) { return sol->line(path); }, 4, 4000,
                                           [&] { return cancel->load(); }, bb);
    if (cancel->load()) return;
    slint::invoke_from_event_loop([this, alive, cancel, list = std::move(list)]() mutable {
      const auto live = alive.lock();
      if (!live || !*live || cancel->load()) return;
      spots_ = std::move(list);
      walking_ = false;
      if (walker_.joinable()) walker_.join();  // it has posted this and returns: no wait
      event("pf-spots:ready:" + std::to_string(spots_.size()));
      push_spots();
    });
  });
  push_spots();
}

void PreflopTabController::push_spots() {
  if (!ws_) return;
  auto& p = window_.global<PreflopState>();
  const std::string here = ws_->browser().path();
  const std::string key = std::to_string(spots_.size()) + "|" + here + "|" + (walking_ ? "w" : "") +
                          (spots_open_ ? "o" : "");
  if (key == spots_shown_key_) return;
  spots_shown_key_ = key;
  p.set_spots_status(ss(walking_ ? "Finding spots…" : spots_.empty() && spots_for_ ? "No spots found" : ""));
  std::vector<PreflopSpotRow> rows;
  std::string group;
  for (const auto& e : spots_) {
    if (e.group != group) {
      group = e.group;
      rows.push_back(PreflopSpotRow{ss(group), true, false});
    }
    rows.push_back(PreflopSpotRow{ss(e.title), false, e.path == here});
  }
  p.set_spots(std::make_shared<slint::VectorModel<PreflopSpotRow>>(rows));
}

void PreflopTabController::choose_spot(size_t index) {
  if (!ws_ || index >= spots_.size()) return;
  const auto e = spots_[index];
  event("pf-spot:" + e.title);
  open_spots(false);
  ws_->browser().go_to(e.path);
  if (ws_->tab() != gs::app::Tab::kBrowser && host_.command) host_.command("view.tab.browser");
  status(e.group + ": " + e.title);
}

// MC21b (mc21.md §8.4): a change that would leave tree edits without their spot, a seat count over node edits
// and a preset over edits ask first; the change is written (one undo step) with the answer.
void PreflopTabController::ask_prompt() {
  if (asking_ || !model_ || !model_->prompt()) return;
  const PreflopTabModel::Prompt q = *model_->prompt();
  asking_ = true;
  ConfirmSpec spec;
  spec.title = q.title;
  spec.message = q.message;
  spec.detail = q.detail;
  spec.accept = q.accept;
  spec.destructive = q.destructive;
  spec.cancel = q.cancel;
  event("pf-prompt:" + q.title);
  std::weak_ptr<bool> alive = alive_;
  app_.confirm(spec, [this, alive](DialogChoice c) {
    if (alive.expired() || !ws_ || !model_) return;
    asking_ = false;
    const int choice = c == DialogChoice::kAccept ? 0 : c == DialogChoice::kDestructive ? 2 : 1;
    event("pf-prompt-answer:" + std::to_string(choice));
    model_->answer_prompt(choice);
    refresh();
  });
}

}  // namespace isolver
