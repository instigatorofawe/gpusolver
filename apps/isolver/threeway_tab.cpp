#include "threeway_tab.hpp"

#include <cctype>

#include "app.hpp"
#include "app/format.hpp"
#include "component_adapters.hpp"
#include "tree_tab.hpp"

namespace isolver {

using gs::app::NumberFormat;
using gs::app::ThreeWayTabModel;

namespace {

slint::SharedString ss(const std::string& s) { return slint::SharedString(s); }

std::shared_ptr<slint::VectorModel<slint::SharedString>> strings(const std::vector<std::string>& v) {
  auto m = std::make_shared<slint::VectorModel<slint::SharedString>>();
  for (const auto& s : v) m->push_back(ss(s));
  return m;
}

void sync_strings(std::shared_ptr<slint::Model<slint::SharedString>> cur, const std::vector<std::string>& v,
                  const std::function<void(std::shared_ptr<slint::Model<slint::SharedString>>)>& set) {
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

}  // namespace

ThreeWayTabController::ThreeWayTabController(App&, gs::app::Workspace& ws, DocumentWindow& window, Host host)
    : ws_(&ws), window_(window), host_(std::move(host)) {
  model_ = std::make_unique<ThreeWayTabModel>(ws);
  fields_ = std::make_shared<slint::VectorModel<TreeFieldData>>();
  control_probes_ = std::make_shared<slint::VectorModel<TreeProbe>>(std::vector<TreeProbe>(size_t(tree_slot::kCount)));
  field_probes_ =
      std::make_shared<slint::VectorModel<TreeProbe>>(std::vector<TreeProbe>(size_t(ThreeWayTabModel::kFieldCount)));
  bind();
  push();
}

ThreeWayTabController::~ThreeWayTabController() { *alive_ = false; }

void ThreeWayTabController::detach() {
  *alive_ = false;
  model_.reset();
  ws_ = nullptr;
}

void ThreeWayTabController::bind() {
  auto& g = window_.global<TreeState>();
  g.set_fields(fields_);
  g.set_control_probes(control_probes_);
  g.set_field_probes(field_probes_);
  g.set_probes_on(tree_probes_enabled());
  g.set_probe_epoch(++probe_epoch_);
  g.set_log_lines(window_.get_log_lines());
  auto& t = window_.global<ThreeWayState>();
  t.set_engine_items(strings(model_->choice_items("tw.engine")));
  t.set_storage_items(strings(model_->choice_items("tw.storage")));
  t.set_isomorphism_items(strings(model_->choice_items("tw.isomorphism")));
  t.set_mode_items(strings(model_->choice_items("tw.mode")));

  std::weak_ptr<bool> alive = alive_;
  auto live = [this, alive] { return alive.lock() && ws_ && model_; };
  g.on_field_edited([this, live](int i, slint::SharedString text) {
    if (!live()) return;
    model_->edit_field(i, std::string(text));
    push();
  });
  g.on_field_done([this, live](int i) {
    if (!live()) return;
    if (i >= 0 && i < ThreeWayTabModel::kFieldCount) event("tw-edit:" + model_->fields()[size_t(i)].id);
    model_->commit_field(i);
    refresh();
  });
  g.on_choice_set([this, live](slint::SharedString id, int index) {
    if (!live()) return;
    event("tw-choice:" + std::string(id) + ":" + std::to_string(index));
    model_->set_choice(std::string(id), index);
    refresh();
  });
  g.on_action([this, live](slint::SharedString id) {
    if (live() && id == "log.copy_last") window_.invoke_copy_last_log();
  });
  g.on_copy_log([this, live] {
    if (live()) window_.invoke_copy_log();
  });
  g.on_clear_log([this, live] {
    if (live()) window_.invoke_clear_log();
  });
}

bool ThreeWayTabController::command(std::string_view id) {
  if (!ws_ || !model_) return false;
  if (id == "tree.build" && !model_->can_build()) {
    status("Build is blocked: " + model_->blocked_text());
    return true;
  }
  return false;
}

void ThreeWayTabController::refresh() {
  if (!ws_ || !model_) return;
  model_->sync();
  push();
  const auto& d = ws_->document();
  if (d.undo_stack().revision() != doc_rev_ || d.edited() != doc_edited_) {
    doc_rev_ = d.undo_stack().revision();
    doc_edited_ = d.edited();
    if (host_.changed) host_.changed();
    push_job();
  }
}

void ThreeWayTabController::tick() {
  if (!ws_ || !model_) return;
  window_.global<TreeState>().set_log_scroll_tick(window_.get_log_scroll_tick());
  push_job();
  if (ws_->tab() == gs::app::Tab::kTree && !model_->is_exact_engine())
    push_abstraction_state(false);  // a gsabs build in a terminal shows up
}

void ThreeWayTabController::push_abstraction_state(bool now) {
  const auto t = std::chrono::steady_clock::now();
  if (!now && t - abs_checked_ < std::chrono::seconds(3)) return;
  abs_checked_ = t;
  const auto st = model_->abstraction_state();
  auto& w = window_.global<ThreeWayState>();
  w.set_abstraction_state(ss(st.label));
  w.set_abstraction_state_kind(st.label == "Cached" ? 1 : st.label == "Building" ? 2 : st.label == "Synthetic" ? 3 : 0);
  w.set_abstraction_detail(ss(st.detail));
}

void ThreeWayTabController::push() {
  if (!ws_ || !model_) return;
  push_job();
  if (model_->revision() == pushed_) {
    if (!model_->is_exact_engine()) push_abstraction_state(false);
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
    rows.push_back(d);
  }
  pk::sync(*fields_, rows);
  g.set_blocked_text(ss(model_->blocked_text().empty() ? "" : "Fix: " + model_->blocked_text()));
  auto& t = window_.global<ThreeWayState>();
  sync_strings(t.get_seat_labels(), {model_->seat_label(0), model_->seat_label(1), model_->seat_label(2)},
               [&](auto m) { t.set_seat_labels(m); });
  t.set_spot_line(ss(model_->spot_line()));
  t.set_menu_note(ss(model_->menu_note()));
  t.set_menu_editable(model_->readable() && model_->spot().menu_editable);
  t.set_diag_text(ss(model_->diagnostics_text()));
  t.set_diag_error(model_->diagnostics_text().starts_with("Error"));
  const bool exact = model_->is_exact_engine();
  t.set_exact_engine(exact);
  t.set_engine(model_->choice("tw.engine"));
  t.set_storage(model_->choice("tw.storage"));
  t.set_isomorphism(model_->choice("tw.isomorphism"));
  if (!exact) {
    sync_strings(t.get_abstraction_items(), model_->choice_items("tw.abstraction"),
                 [&](auto m) { t.set_abstraction_items(m); });
    t.set_abstraction(model_->choice("tw.abstraction"));
    push_abstraction_state(true);
  }
  t.set_mode(model_->choice("tw.mode"));
  t.set_perf(model_->choice("tw.perf"));
  t.set_engine_line(ss(model_->engine_line()));
  const gs::app::MetricDisplay md = model_->metric();
  t.set_target_label(ss(model_->target_label()));
  t.set_target_unit(ss(md.unit));
  t.set_trace_caption(ss(md.label + " in " + md.unit + " vs time (log scale); the line is the target"));
}

void ThreeWayTabController::push_job() {
  if (!ws_ || !model_) return;
  const gs::app::JobModel& job = ws_->job();
  const auto st = job.state();
  std::string text;
  switch (st) {
    case gs::api::JobState::kEmpty: text = "No tree yet: Build makes the 3-way tree, then Go solves."; break;
    case gs::api::JobState::kBuilding: text = "Building the 3-way tree…"; break;
    case gs::api::JobState::kReady: text = "Ready: Go starts solving."; break;
    case gs::api::JobState::kRunning: text = "Solving: Stop pauses; the strategies are browsable meanwhile."; break;
    case gs::api::JobState::kStopping: text = "Stopping…"; break;
    case gs::api::JobState::kStopped: text = "Stopped: Go resumes; the strategies are browsable."; break;
    case gs::api::JobState::kFinished:
      text = job.progress().stop_reason.empty() ? "Finished." : "Finished: " + job.progress().stop_reason + ".";
      break;
    case gs::api::JobState::kFailed: text = "Failed: " + job.progress().error.message; break;
    default: break;
  }
  if (job.stale()) text += " The setup changed since the build: Rebuild to apply it.";
  auto& g = window_.global<TreeState>();
  g.set_job_phase(phase_of(st));
  g.set_job_phase_text(ss(text));
  const auto s = job.stats();
  const auto& pr = job.progress();
  auto& t = window_.global<ThreeWayState>();
  t.set_metric_text(ss(s.primary));
  std::string detail;
  if (!s.primary.empty()) {
    std::string what = s.primary_label;
    if (!what.empty()) what[0] = char(std::tolower(static_cast<unsigned char>(what[0])));
    detail = what + " · it " + std::to_string(pr.iteration) + " · " + NumberFormat::seconds(pr.elapsed_s);
    if (!s.samples.empty()) detail += " · " + s.samples;
  }
  t.set_metric_detail(ss(detail));
  std::vector<InfoRow> rows;
  for (const auto& r : model_->tree_rows()) rows.push_back(InfoRow{ss(r.label), ss(r.value)});
  auto cur = t.get_tree_rows();
  bool same = cur && cur->row_count() == rows.size();
  for (size_t i = 0; same && i < rows.size(); ++i) same = *cur->row_data(i) == rows[i];
  if (!same) t.set_tree_rows(std::make_shared<slint::VectorModel<InfoRow>>(rows));
  sync_strings(t.get_capability_notes(), model_->capability_notes(), [&](auto m) { t.set_capability_notes(m); });
  window_.set_can_build(ws_->can("tree.build") && model_->can_build());
}

}  // namespace isolver
