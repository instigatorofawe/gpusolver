#include "app/tree_tab_model.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <nlohmann/json.hpp>

#include "app/format.hpp"
#include "app/file_io.hpp"
#include "app/library.hpp"
#include "app/paths.hpp"
#include "app/preflop.hpp"  // spot_big_blind (UA5)
#include "app/spot_document.hpp"
#include "gpusolver/api/poker.hpp"

namespace gs::app {

using nlohmann::json;

namespace {

bool same_targets(const std::optional<gs::api::Targets>& a, const std::optional<gs::api::Targets>& b) {
  if (a.has_value() != b.has_value()) return false;
  return !a || (a->target_metric == b->target_metric && a->max_iterations == b->max_iterations &&
                a->max_seconds == b->max_seconds && a->target_seat == b->target_seat);
}

FieldCheck merge(FieldCheck own, const std::vector<std::pair<std::string, FieldCheck>>& diags, std::string_view id) {
  if (own.state == FieldState::kError) return own;
  auto rank = [](FieldState s) {
    return s == FieldState::kError ? 3 : s == FieldState::kWarning ? 2 : s == FieldState::kInfo ? 1 : 0;
  };
  for (const auto& [f, c] : diags) {
    if (f != id) continue;
    if (rank(c.state) > rank(own.state)) {
      own.state = c.state;
      own.message = c.message;
    }
    if (own.state == FieldState::kError) break;
  }
  return own;
}

const gs::api::Capabilities* engine_caps(std::string_view engine_id) {
  static const gs::api::EngineInfoVec kEngines = gs::api::engines();
  const std::string target = estimate_engine_id(std::string(engine_id));
  for (const auto& e : kEngines)
    if (e.id == target) return &e.caps;
  return nullptr;
}

struct ToggleSpec {
  std::string_view id;
  std::array<std::string_view, 3> fields;
  int n;
  std::string_view off;  // the off value written to each field
  std::string_view label;
};
constexpr std::array<ToggleSpec, 6> kToggles = {{
    {"opt.one_size.bet.on", {"opt.one_size.bet"}, 1, "", "Toggle One Bet Size After a Raise"},
    {"opt.one_size.raise.on", {"opt.one_size.raise"}, 1, "", "Toggle One Raise Size After a Raise"},
    {"opt.merging.on", {"opt.merging_pct"}, 1, "0", "Toggle Merging"},
    {"opt.cap.on", {"opt.bets.flop", "opt.bets.turn", "opt.bets.river"}, 3, "", "Toggle Betting Cap"},
    {"calc.accuracy.on", {"calc.accuracy"}, 1, "0", "Toggle Accuracy Stop"},
    {"calc.max_seconds.on", {"calc.max_seconds"}, 1, "", "Toggle Time Limit"},
}};

const ToggleSpec* toggle_spec(std::string_view id) {
  for (const auto& t : kToggles)
    if (t.id == id) return &t;
  return nullptr;
}

const ToggleSpec* toggle_for_field(std::string_view field) {
  for (const auto& t : kToggles)
    for (int k = 0; k < t.n; ++k)
      if (t.fields[size_t(k)] == field) return &t;
  return nullptr;
}

bool has_value(const std::string& v) { return !v.empty() && v != "0"; }

std::string lower(std::string s) {
  for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

void scan_trees(const std::filesystem::path& dir, int depth, std::vector<TreeTabModel::TreeConfig>& out) {
  namespace fs = std::filesystem;
  using K = TreeTabModel::TreeConfig::Kind;
  if (depth > 8) return;
  std::error_code ec;
  std::vector<fs::path> folders, files;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    const fs::path p = it->path();
    const std::string name = p.filename().string();
    if (name.empty() || name[0] == '.') continue;
    std::error_code e2;
    if (it->is_directory(e2)) folders.push_back(p);
    else if (lower(p.extension().string()) == ".ispot" || lower(p.extension().string()) == ".txt") files.push_back(p);
  }
  auto by_name = [](const fs::path& a, const fs::path& b) {
    return lower(a.filename().string()) < lower(b.filename().string());
  };
  std::sort(folders.begin(), folders.end(), by_name);
  std::sort(files.begin(), files.end(), by_name);
  for (const auto& f : folders) {
    out.push_back({f.filename().string(), depth, K::kFolder, f, {}});
    scan_trees(f, depth + 1, out);
  }
  for (const auto& f : files)
    out.push_back({f.stem().string(), depth, lower(f.extension().string()) == ".txt" ? K::kPioText : K::kSpot, f, {}});
}

}  // namespace

TreeTabModel::TreeTabModel(Workspace& ws, const Settings& settings, UiPoster post)
    : ws_(ws), settings_(settings), post_(post), estimator_(std::make_unique<EstimateWorker>(std::move(post))),
      range_worker_(std::make_shared<QueryWorker>()), fields_(size_t(kNumSetupFields)) {
  estimator_->on_result = [this](const std::string& spot, const gs::api::EngineOptions& opts,
                                 const gs::api::Estimate& e) {
    // Drop answers for superseded requests (e.g. a result arriving during the next edit's 150 ms debounce).
    if (estimate_cache_key(spot, opts) != estimate_key_) return;
    ws_.note_estimate(spot, opts, e);
    last_est_host_bytes_ = e.status.ok() ? estimate_host_bytes(e) : 0;
    last_est_avail_bytes_ = e.status.ok() ? e.bytes_available : 0;
    const gs::api::Targets t = ws_.go_targets();
    estimate_ = present_estimate(e, settings_.solver.memory_warning, &t);
    ++revision_;
    if (on_changed) on_changed();
  };
  sync();
}

TreeTabModel::~TreeTabModel() {
  alive_->store(false, std::memory_order_release);
  for (auto& sl : range_slots_) sl.epoch->fetch_add(1, std::memory_order_relaxed);
  plo_sheet_.reset();
  range_worker_.reset();
  estimator_.reset();
}

void TreeTabModel::set_settings(const Settings& s) {
  if (s == settings_) return;
  settings_ = s;
  reload({});  // the calculation fields fall back on the settings
  ++revision_;
}

const TreeTabModel::Field& TreeTabModel::field(std::string_view id) const {
  static const Field kNone;
  const int i = field_index(id);
  return i < 0 ? kNone : fields_[size_t(i)];
}

TreeTabModel::Field& TreeTabModel::row(std::string_view id) { return fields_[size_t(field_index(id))]; }

// ---------------------------------------------------------------------------------------------------------
// Document <-> fields
// ---------------------------------------------------------------------------------------------------------

bool TreeTabModel::sync() {
  const SpotDocument& d = ws_.document().doc();
  if (have_seen_ && d.spot_json == seen_.spot_json && d.engine == seen_.engine && same_targets(d.targets, seen_.targets) &&
      seen_browse_ == ws_.browse_mode())
    return false;
  reload({});
  ++revision_;
  return true;
}

void TreeTabModel::reload(std::string_view keep) {
  const SpotDocument& d = ws_.document().doc();
  const bool first = !have_seen_;
  seen_.spot_json = d.spot_json;
  seen_.engine = d.engine;
  seen_.targets = d.targets;
  seen_browse_ = ws_.browse_mode();
  have_seen_ = true;
  std::string err;
  setup_ = SpotSetup::parse(d.spot_json, &err);
  diags_.clear();
  notes_.clear();
  has_unmapped_error_ = false;
  unmapped_error_.clear();
  cap_mode_error_.clear();
  if (setup_) {
    const bool pl = setup_->is_pot_limit();
    const gs::api::SpotCheck chk = gs::api::check_spot(d.spot_json);
    for (const auto& g : chk.diagnostics) {
      const std::string f = setup_->field_for_pointer(g.pointer);
      const FieldState st = g.severity >= 2 ? FieldState::kError
                            : g.severity == 1 ? FieldState::kWarning
                            : (pl && !f.empty()) ? FieldState::kInfo
                                                 : FieldState::kOk;
      if (!f.empty() && st != FieldState::kOk) {
        FieldCheck c;
        c.state = st;
        c.message = g.message;
        diags_.emplace_back(f, c);
      } else {
        if (g.severity >= 2) {
          has_unmapped_error_ = true;
          if (unmapped_error_.empty())
            unmapped_error_ = (g.pointer.empty() ? std::string() : g.pointer + ": ") + g.message;
          if (g.pointer.ends_with("/tree/cap_mode") && cap_mode_error_.empty()) cap_mode_error_ = g.message;
        }
        notes_.push_back(std::string(g.severity >= 2 ? "Error: " : g.severity == 1 ? "Warning: " : "Note: ") + g.message +
                         (g.pointer.empty() ? "" : "  (" + g.pointer + ")"));
      }
    }
  } else {
    has_unmapped_error_ = true;
    unmapped_error_ = err;
    notes_.push_back("Error: " + err);
  }
  const bool ro = read_only();
  const bool omaha = setup_ && setup_->is_omaha();
  const std::string var = omaha ? setup_->variant() : std::string();
  const std::vector<int32_t> brd = omaha ? setup_->board() : std::vector<int32_t>{};
  auto range_key = [&](const std::string& t) {
    std::string k = var + "|" + t + "|";
    for (int32_t c : brd) k += std::to_string(c) + ",";
    return k;
  };
  for (size_t i = 0; i < fields_.size(); ++i) {
    const std::string_view id = setup_fields()[i].id;
    Field& f = fields_[i];
    const std::string v = is_calc_field(id) ? calc_value(id) : setup_ ? setup_->value(id) : std::string();
    if (id == keep) {
      f.value = v;  // the user's text produced it: keep what they typed
    } else if (first || v != f.value) {
      f.value = v;
      f.text = v;
      ++f.rev;
    }
    f.enabled = !ro;
    if (omaha && (id == "range.oop" || id == "range.ip")) {
      const int seat = id == "range.oop" ? 0 : 1;
      RangeCountSlot& sl = range_slots_[size_t(seat)];
      const std::string prev_summary = f.check.summary;
      const FieldCheck fast = setup_->check_fast(id, f.text);
      const std::string rk = range_key(f.text);
      if (sl.has_cached && sl.cached_key == rk) {
        f.check = f.text == f.value ? merge(sl.cached_check, diags_, id) : sl.cached_check;
      } else if (!fast.ok() || !fast.summary.empty()) {
        // Syntax error or stored iso_f32_b64 weights (check_fast already produces full summary).
        sl.pending_debounce = false;
        sl.inflight = false;
        sl.show_counting = false;
        sl.epoch->fetch_add(1, std::memory_order_relaxed);
        f.check = f.text == f.value ? merge(fast, diags_, id) : fast;
      } else {
        FieldCheck shown = fast;
        if (shown.summary.empty()) shown.summary = sl.show_counting ? std::string("counting…") : prev_summary;
        f.check = f.text == f.value ? merge(shown, diags_, id) : shown;
        schedule_range_count(seat, var, f.text, brd, /*immediate=*/first || id != keep);
      }
      continue;
    }
    const FieldCheck own = is_calc_field(id) ? calc_check(id, f.text) : setup_ ? setup_->check(id, f.text) : FieldCheck{};
    f.check = f.text == f.value ? merge(own, diags_, id) : own;
  }
  // A toggle that is off shows its parked texts (or nothing), disabled; they are not the document's values.
  for (const auto& t : kToggles) {
    if (toggle_on(t.id)) continue;
    const std::vector<std::string>* parked = nullptr;
    for (const auto& [k, v] : park_)
      if (k == t.id) parked = &v;
    for (int k = 0; k < t.n; ++k) {
      Field& f = row(t.fields[size_t(k)]);
      const std::string want = parked && size_t(k) < parked->size() ? (*parked)[size_t(k)] : std::string();
      if (f.text != want) {
        f.text = want;
        ++f.rev;
      }
      f.enabled = false;
      f.check = FieldCheck{};
      f.check.state = FieldState::kEmpty;
    }
  }
  request_estimate();
}

bool TreeTabModel::is_toggle(std::string_view id) { return toggle_spec(id) != nullptr; }

std::string_view TreeTabModel::toggle_of(std::string_view field) {
  const ToggleSpec* t = toggle_for_field(field);
  return t ? t->id : std::string_view();
}

bool TreeTabModel::toggle_in_document(std::string_view toggle) const {
  const ToggleSpec* t = toggle_spec(toggle);
  if (!t) return false;
  for (int k = 0; k < t->n; ++k)
    if (has_value(field(t->fields[size_t(k)]).value)) return true;
  return false;
}

bool TreeTabModel::toggle_on(std::string_view toggle) const {
  if (toggle_in_document(toggle)) return true;
  return std::find(ui_on_.begin(), ui_on_.end(), toggle) != ui_on_.end();
}

bool TreeTabModel::set_values(const std::string& label, const std::vector<std::pair<std::string, std::string>>& values) {
  const SpotDocument& d = ws_.document().doc();
  std::string spot = d.spot_json;
  gs::api::Targets t = d.effective_targets(settings_.targets());
  bool calc = false;
  for (const auto& [id, text] : values) {
    if (is_calc_field(id)) {
      const double v = parse_number(text).value_or(0);
      if (id == "calc.accuracy") t.target_metric = v;
      else if (id == "calc.max_seconds") t.max_seconds = v;
      else if (id == "calc.max_iter") t.max_iterations = uint32_t(v);
      calc = true;
      continue;
    }
    const auto s = SpotSetup::parse(spot);
    if (!s) return false;
    const auto next = s->apply(id, text);
    if (!next) return false;
    spot = *next;
  }
  return commit_doc({}, label, [&](SpotDocument& x) {
    x.spot_json = spot;
    if (calc) x.targets = t;
  });
}

bool TreeTabModel::commit(std::string_view id, const std::string& label, const std::string& new_spot) {
  return commit_doc(id, label, [&](SpotDocument& d) { d.spot_json = new_spot; });
}

bool TreeTabModel::commit_doc(std::string_view id, const std::string& label,
                              const std::function<void(SpotDocument&)>& change) {
  DocumentModel& doc = ws_.document();
  UndoStack& u = doc.undo_stack();
  // One typing burst in one field = one undo step: take the burst's previous step back and record the
  // whole burst again. Not across a save (the clean mark would move into the redo side) or another edit.
  const bool coalesce = !id.empty() && editing_ == id && burst_has_step_ && u.revision() == coalesce_revision_ &&
                        u.can_undo() && !u.is_clean();
  if (coalesce) doc.undo();
  const bool changed = doc.update(label, change);
  // The burst ended where it began (a digit typed, then Backspace): no step, and no stale Redo of the
  // intermediate text either.
  if (coalesce && !changed) u.drop_redo();
  editing_ = std::string(id);
  burst_has_step_ = changed;
  coalesce_revision_ = u.revision();
  reload(id);
  ++revision_;
  return changed || coalesce;
}

bool TreeTabModel::edit(std::string_view id, const std::string& text) {
  const int i = field_index(id);
  if (i < 0 || read_only()) return false;
  Field& f = fields_[size_t(i)];
  f.text = text;
  ++revision_;
  // Typing into an option's field means the option is on (its checkbox follows).
  if (const ToggleSpec* t = toggle_for_field(id); t && std::find(ui_on_.begin(), ui_on_.end(), t->id) == ui_on_.end())
    ui_on_.emplace_back(t->id);
  if (id == "range.oop") active_seat_ = 0;
  if (id == "range.ip") active_seat_ = 1;
  if (is_calc_field(id)) {
    f.check = calc_check(id, text);
    if (!f.check.ok()) return false;
    return apply_calc(id, text);
  }
  if (!setup_) return false;
  if (setup_->is_omaha() && (id == "range.oop" || id == "range.ip")) {
    const int seat = id == "range.oop" ? 0 : 1;
    const std::string prev_summary = f.check.summary;
    FieldCheck c;
    const auto next = setup_->apply_fast(id, text, false, &c);
    if (c.ok() && c.summary.empty()) c.summary = prev_summary;
    f.check = c;
    if (!next) {
      RangeCountSlot& sl = range_slots_[size_t(seat)];
      sl.pending_debounce = false;
      sl.inflight = false;
      sl.show_counting = false;
      sl.epoch->fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    if (*next == ws_.document().doc().spot_json) {  // e.g. a space added: nothing to record
      reload(id);
      return false;
    }
    return commit(id, edit_label(id), *next);
  }
  FieldCheck c;
  const auto next = setup_->apply(id, text, same_sizes_ && id.starts_with("size.") && id.find("donk") == std::string_view::npos, &c);
  f.check = c;
  if (!next) return false;
  if (*next == ws_.document().doc().spot_json) {  // e.g. a space added: nothing to record
    reload(id);
    return false;
  }
  return commit(id, edit_label(id), *next);
}

void TreeTabModel::end_edit() {
  // An option whose field was just committed with nothing that turns it on ("", "0") is off again: its
  // checkbox follows the field, as typing a value turned it on.
  if (const ToggleSpec* t = toggle_for_field(editing_); t && !toggle_in_document(t->id))
    std::erase(ui_on_, std::string(t->id));
  editing_.clear();
  burst_has_step_ = false;
  for (auto& f : fields_)
    if (f.check.ok() && f.text != f.value) {
      f.text = f.value;
      ++f.rev;
      ++revision_;
    }
  reload({});
}

bool TreeTabModel::has_invalid_fields() const {
  for (const auto& f : fields_)
    if (f.check.state == FieldState::kError) return true;
  return false;
}

std::vector<std::string> TreeTabModel::invalid_fields() const {
  std::vector<std::string> v;
  for (size_t i = 0; i < fields_.size(); ++i)
    if (fields_[i].check.state == FieldState::kError) v.emplace_back(setup_fields()[i].label);
  return v;
}

std::string TreeTabModel::build_block_reason() const {
  std::string out;
  for (size_t i = 0; i < fields_.size(); ++i) {
    if (fields_[i].check.state != FieldState::kError) continue;
    if (!out.empty()) out += "; ";
    out += std::string(setup_fields()[i].label);
    if (!fields_[i].check.message.empty()) out += ": " + fields_[i].check.message;
  }
  if (out.empty() && has_unmapped_error_) out = unmapped_error_;
  return out;
}

// ---------------------------------------------------------------------------------------------------------
// PL7a: Omaha game / limit / pot-limit preview / solve guards (plo_ui.md §3.2, §3.3)
// ---------------------------------------------------------------------------------------------------------

std::vector<std::string> TreeTabModel::variant_options() const {
  const bool omaha = is_omaha();
  std::vector<std::string> out;
  if (const auto* caps = engine_caps(ws_.engine_id())) {
    for (const auto& v : caps->variants)
      if (is_omaha_variant(v) == omaha) out.push_back(v);
  }
  if (out.empty()) out.push_back(setup_ ? setup_->variant() : (omaha ? "plo4" : "nlhe"));
  return out;
}

std::vector<std::string> TreeTabModel::variant_labels() const {
  std::vector<std::string> out;
  for (const auto& v : variant_options()) out.push_back(variant_display_name(v));
  return out;
}

int TreeTabModel::variant_index() const {
  const std::string cur = setup_ ? setup_->variant() : std::string("nlhe");
  const auto opts = variant_options();
  for (size_t i = 0; i < opts.size(); ++i)
    if (opts[i] == cur) return int(i);
  return 0;
}

bool TreeTabModel::limit_supported(std::string_view limit) const {
  const auto* caps = engine_caps(ws_.engine_id());
  if (!caps) return true;
  return std::find(caps->limits.begin(), caps->limits.end(), limit) != caps->limits.end();
}

std::string TreeTabModel::limit_disabled_reason(std::string_view limit) const {
  if (limit_supported(limit)) return {};
  return limit == "nl" ? "This engine solves pot-limit only" : "This engine solves no-limit only";
}

std::string TreeTabModel::cap_max_radio_text() const {
  return is_pot_limit() ? "The last allowed raise is the pot-limit maximum (PL)"
                        : "The last allowed raise goes all-in (NL)";
}

std::string TreeTabModel::pot_limit_preview() const {
  if (!setup_ || !setup_->is_pot_limit()) return {};
  const int64_t pot = std::llround(setup_->pot());
  const int64_t stack = std::llround(std::min(setup_->stack(0), setup_->stack(1)));
  if (pot <= 0 || stack <= 0) return {};
  const int64_t bet = gs::api::pot_limit_max("pl", pot, stack, 0);
  if (bet >= stack)
    return "Pot-limit at the root: a pot bet is " + NumberFormat::thousands(bet) + " (all-in).";
  const int64_t raise_to = gs::api::pot_limit_max("pl", pot, stack, bet);
  return "Pot-limit at the root: a pot bet is " + NumberFormat::thousands(bet) + "; a pot raise over it goes to " +
         NumberFormat::thousands(raise_to) + (raise_to >= stack ? " (all-in)." : ".");
}

bool TreeTabModel::is_srp_flop_blocked() const {
  if (!setup_ || !setup_->is_omaha()) return false;
  return setup_->start_street() == 0 && setup_->spr() >= 5.0;
}

std::string TreeTabModel::solve_block_reason() const {
  if (!setup_ || !setup_->is_omaha()) return {};
  return plo_exact_solve_block_reason(ws_.document().doc().spot_json, last_est_host_bytes_, last_est_avail_bytes_);
}

bool TreeTabModel::range_counting(std::string_view id) const {
  if (!is_omaha()) return false;
  const int seat = id == "range.oop" ? 0 : id == "range.ip" ? 1 : -1;
  if (seat < 0) return false;
  const auto& sl = range_slots_[size_t(seat)];
  return sl.pending_debounce || sl.inflight;
}

std::string TreeTabModel::solve_note() const {
  if (!setup_ || !setup_->is_omaha()) return {};
  const int st = setup_->start_street();
  if (st == 2) return setup_->variant() == "plo6" ? "River root (PLO6): slow, about 9-18 min" : "";
  if (st == 1) return "Turn root: about 2-5 min, 0.6-6.6 GB";
  // Flop root (non-SRP): 3-bet pot (~SPR 2..5) vs 4-bet pot (< 2).
  if (!is_srp_flop_blocked() && setup_->spr() >= 2.0) return "3-bet-pot flop: about 6-35 min";
  return {};
}

// ---------------------------------------------------------------------------------------------------------
// Calculation fields (the .ispot's engine block and targets over Settings ▸ Solver)
// ---------------------------------------------------------------------------------------------------------

SpotDocument::Engine TreeTabModel::engine_block() const {
  const SpotDocument& d = ws_.document().doc();
  if (d.engine) return *d.engine;
  SpotDocument::Engine e;
  e.threads = settings_.solver.threads;
  e.perf = ws_.job().performance();
  e.options_json = settings_.engine_options().engine_json;
  return e;
}

std::string TreeTabModel::calc_value(std::string_view id) const {
  const SpotDocument& d = ws_.document().doc();
  const gs::api::Targets t = d.effective_targets(settings_.targets());
  if (id == "calc.threads") {  // 0 = the profile's default: shown empty ("auto")
    const int n = d.engine ? d.engine->threads : settings_.solver.threads;
    return n > 0 ? std::to_string(n) : std::string();
  }
  if (id == "calc.accuracy") return format_number(t.target_metric);
  if (id == "calc.max_iter") return t.max_iterations ? std::to_string(t.max_iterations) : std::string();
  if (id == "calc.max_seconds") return t.max_seconds > 0 ? format_number(t.max_seconds) : std::string();
  return "";
}

FieldCheck TreeTabModel::calc_check(std::string_view id, const std::string& text) const {
  if (setup_) return setup_->check(id, text);
  return {};
}

bool TreeTabModel::apply_calc(std::string_view id, const std::string& text) {
  bool empty = false;
  const double v = parse_number(text, &empty).value_or(0);
  const SpotDocument& d = ws_.document().doc();
  if (id == "calc.threads") {
    SpotDocument::Engine e = engine_block();
    e.threads = int32_t(v);
    const bool changed = commit_doc(id, edit_label(id), [&](SpotDocument& x) { x.engine = e; });
    if (changed && ws_.job().state() != gs::api::JobState::kEmpty) ws_.job().set_performance(ws_.job().performance(), e.threads);
    return changed;
  }
  gs::api::Targets t = d.effective_targets(settings_.targets());
  if (id == "calc.accuracy") t.target_metric = v;
  if (id == "calc.max_iter") t.max_iterations = uint32_t(v);
  if (id == "calc.max_seconds") t.max_seconds = v;
  return commit_doc(id, edit_label(id), [&](SpotDocument& x) { x.targets = t; });
}

// ---------------------------------------------------------------------------------------------------------
// Toggles and choices
// ---------------------------------------------------------------------------------------------------------

bool TreeTabModel::flag(std::string_view id) const {
  if (id == "ui.same_sizes") return same_sizes_;
  if (id == "ui.tree_only") return tree_only_;
  if (is_toggle(id)) return toggle_on(id);
  if (id == "opt.force_flop.oop_bet" || id == "opt.force_flop.oop_check_ip_bet")
    return setup_ && setup_->choice("opt.force_flop") == id.substr(15);
  if (id == "calc.isomorphism") {
    const json o = json::parse(engine_block().options_json, nullptr, false);
    return o.is_object() && o.contains("isomorphism") && o["isomorphism"].is_boolean() ? o["isomorphism"].get<bool>()
                                                                                       : settings_.solver.isomorphism;
  }
  return setup_ && setup_->flag(id);
}

bool TreeTabModel::set_flag(std::string_view id, bool on) {
  if (read_only()) return false;
  end_edit();
  if (id == "ui.same_sizes") {
    same_sizes_ = on;
    ++revision_;
    if (on && setup_ && !setup_->sizes_equal()) copy_sizes(0);
    return true;
  }
  if (id == "ui.tree_only") {
    tree_only_ = on;
    ++revision_;
    return true;
  }
  if (id == "opt.force_flop.oop_bet" || id == "opt.force_flop.oop_check_ip_bet") {
    // Two boxes, at most one on (Pio's force flop actions).
    if (!setup_) return false;
    const std::string_view v = id.substr(15);
    if (!on && setup_->choice("opt.force_flop") != v) return false;
    const auto next = setup_->set_choice("opt.force_flop", on ? v : std::string_view("none"));
    return next && commit({}, edit_label("opt.force_flop"), *next);
  }
  if (const ToggleSpec* t = toggle_spec(id)) {
    auto parked = std::find_if(park_.begin(), park_.end(), [&](const auto& p) { return p.first == id; });
    std::vector<std::pair<std::string, std::string>> values;
    if (!on) {
      std::erase(ui_on_, std::string(id));
      if (!toggle_in_document(id)) {
        ++revision_;
        reload({});
        return true;
      }
      std::vector<std::string> keep;
      for (int k = 0; k < t->n; ++k) {
        keep.push_back(field(t->fields[size_t(k)]).value);
        values.emplace_back(std::string(t->fields[size_t(k)]), std::string(t->off));
      }
      if (parked != park_.end()) parked->second = keep;
      else park_.emplace_back(std::string(id), keep);
      return set_values(std::string(t->label), values);
    }
    if (std::find(ui_on_.begin(), ui_on_.end(), id) == ui_on_.end()) ui_on_.emplace_back(id);
    std::vector<std::string> vals;
    if (parked != park_.end()) {
      for (const auto& v : parked->second)
        if (has_value(v)) vals = parked->second;
    }
    if (vals.empty()) {
      if (id == "opt.cap.on") vals = {"3", "3", "3"};
      if (id == "opt.merging.on") vals = {"10"};
      if (id == "calc.accuracy.on") {
        const double d = settings_.targets().target_metric;
        vals = {format_number(d > 0 ? d : 0.3)};
      }
    }
    if (vals.empty() || toggle_in_document(id)) {
      ++revision_;
      reload({});
      return true;
    }
    for (int k = 0; k < t->n && size_t(k) < vals.size(); ++k)
      values.emplace_back(std::string(t->fields[size_t(k)]), vals[size_t(k)]);
    return set_values(std::string(t->label), values);
  }
  if (id == "calc.isomorphism") {
    if (flag(id) == on) return false;
    SpotDocument::Engine e = engine_block();
    json o = json::parse(e.options_json, nullptr, false);
    if (!o.is_object()) o = json::object();
    o["isomorphism"] = on;
    e.options_json = o.dump();
    const bool changed = commit_doc({}, "Toggle Isomorphism", [&](SpotDocument& x) { x.engine = e; });
    if (changed && ws_.job().state() != gs::api::JobState::kEmpty) ws_.job().set_setup_edited();  // chosen at Build
    return changed;
  }
  if (!setup_) return false;
  const auto next = setup_->set_flag(id, on);
  return next && commit({}, edit_label(id), *next);
}

std::string TreeTabModel::choice(std::string_view id) const {
  if (id == "calc.backend") return ws_.is_on("solver.backend.cpu") ? "cpu" : "hybrid";
  if (id == "calc.perf")
    return ws_.is_on("solver.perf.background") ? "background" : ws_.is_on("solver.perf.max") ? "max" : "balanced";
  if (id == "calc.stop_on") {
    const gs::api::Targets t = ws_.document().doc().effective_targets(settings_.targets());
    return std::to_string(t.target_seat);
  }
  return setup_ ? setup_->choice(id) : std::string();
}

bool TreeTabModel::set_choice(std::string_view id, std::string_view value) {
  if (read_only()) return false;
  end_edit();
  if (id == "calc.backend" || id == "calc.perf") {
    const std::string cmd = std::string(id == "calc.backend" ? "solver.backend." : "solver.perf.") + std::string(value);
    const bool ok = ws_.perform(cmd).ok();
    sync();
    ++revision_;
    return ok;
  }
  if (id == "calc.stop_on") {
    int32_t seat = -1;
    try {
      seat = std::stoi(std::string(value));
    } catch (...) {
      return false;
    }
    const int n_seats = setup_ ? setup_->seat_count() : 2;
    if (seat < -1 || seat >= n_seats) return false;
    gs::api::Targets t = ws_.document().doc().effective_targets(settings_.targets());
    if (t.target_seat == seat && ws_.document().doc().targets.has_value()) return false;
    t.target_seat = seat;
    return commit_doc({}, "Change Stop Metric", [&](SpotDocument& x) { x.targets = t; });
  }
  if (!setup_) return false;
  if (id == "game.variant") {
    const auto opts = variant_options();
    if (std::find(opts.begin(), opts.end(), value) == opts.end()) return false;
  }
  if (id == "game.limit" && !limit_supported(value)) return false;
  const auto next = setup_->set_choice(id, value);
  return next && commit({}, edit_label(id), *next);
}

std::vector<std::string> TreeTabModel::stop_on_options() const {
  std::vector<std::string> opts = {"Exploitability (both)"};
  if (setup_) {
    for (int i = 0; i < setup_->seat_count(); ++i) opts.push_back(setup_->seat_label(i) + " gain");
  } else {
    opts.push_back("OOP gain");
    opts.push_back("IP gain");
  }
  return opts;
}

int TreeTabModel::stop_on_index() const {
  const gs::api::Targets t = ws_.document().doc().effective_targets(settings_.targets());
  const int n_seats = setup_ ? setup_->seat_count() : 2;
  return t.target_seat >= 0 && t.target_seat < n_seats ? int(t.target_seat) + 1 : 0;
}

bool TreeTabModel::set_stop_on_index(int index) {
  return set_choice("calc.stop_on", std::to_string(index - 1));
}

std::string TreeTabModel::stop_on_suffix() const {
  const int idx = stop_on_index();
  if (idx <= 0) return "% of the pot exploitability";
  const auto opts = stop_on_options();
  if (size_t(idx) < opts.size()) return "% of the pot " + opts[size_t(idx)];
  return "% of the pot gain";
}

// ---------------------------------------------------------------------------------------------------------
// Actions
// ---------------------------------------------------------------------------------------------------------

bool TreeTabModel::swap_ranges() {
  if (read_only() || !setup_) return false;
  end_edit();
  const auto next = setup_->swap_ranges();
  return next && commit({}, "Swap Ranges", *next);
}

bool TreeTabModel::copy_sizes(int from_seat) {
  if (read_only() || !setup_) return false;
  end_edit();
  const auto next = setup_->copy_sizes(from_seat);
  return next && commit({}, from_seat == 0 ? "Copy OOP Sizes to IP" : "Copy IP Sizes to OOP", *next);
}

bool TreeTabModel::clear_sizes() {
  if (read_only() || !setup_) return false;
  end_edit();
  const auto next = setup_->clear_sizes();
  return next && commit({}, "Clear Bet Sizes", *next);
}

bool TreeTabModel::set_range(int seat, const std::string& text, const std::string& label) {
  if (read_only() || !setup_) return false;
  end_edit();
  const std::string id = seat == 0 ? "range.oop" : "range.ip";
  FieldCheck c;
  const auto next = setup_->apply(id, text, false, &c);
  if (!next) {
    Field& f = row(id);
    f.text = text;
    f.check = c;
    ++f.rev;
    ++revision_;
    return false;
  }
  active_seat_ = seat & 1;
  return commit({}, label, *next);
}

bool TreeTabModel::set_board(std::span<const int32_t> cards) {
  if (read_only() || !setup_) return false;
  end_edit();
  const auto next = setup_->apply("board", format_board(cards));
  return next && commit({}, "Edit Board", *next);
}

bool TreeTabModel::load_range(int seat, const std::filesystem::path& file, std::string* error) {
  const auto text = load_range_file(file, error);
  if (!text) return false;
  if (!set_range(seat, *text, "Load Range")) {
    if (error) *error = row(seat == 0 ? "range.oop" : "range.ip").check.message;
    return false;
  }
  return true;
}

std::optional<std::filesystem::path> TreeTabModel::save_range(int seat, const std::filesystem::path& library_root,
                                                              const std::string& name, std::string* error,
                                                              bool replace, bool* exists) {
  if (exists) *exists = false;
  if (!setup_) return std::nullopt;
  std::string n = name;
  while (!n.empty() && std::isspace(static_cast<unsigned char>(n.back()))) n.pop_back();
  if (n.ends_with(".txt")) n.resize(n.size() - 4);
  if (n.empty()) {
    if (error) *error = "the range needs a name";
    return std::nullopt;
  }
  std::string lib_err;
  if (!ensure_library(library_root, &lib_err)) {
    if (error) *error = lib_err;
    return std::nullopt;
  }
  if (!replace) {
    const auto target = range_file_path(library_root, n, error);
    if (!target) return std::nullopt;
    std::error_code ec;
    if (std::filesystem::exists(*target, ec)) {
      if (exists) *exists = true;
      if (error) *error = "“" + target->stem().string() + "” exists already";
      return std::nullopt;
    }
  }
  // L4: while the range editor is open on this seat, its range is the one saved (Save Current Range).
  const std::string text = sheet_ && sheet_->seat() == seat       ? sheet_->result()
                           : plo_sheet_ && plo_sheet_->seat() == seat ? plo_sheet_->result()
                                                                      : setup_->range(seat);
  return save_range_file(library_root, n, text, error);
}

std::string TreeTabModel::proposed_range_name(int seat) const {
  if (!setup_) return "";
  const std::string b = format_board(setup_->board());
  return setup_->seat_id(seat) + (b.empty() ? "" : " " + b);
}

bool TreeTabModel::apply_template(const SetupTemplate& t, std::string* error) {
  if (read_only()) return false;
  end_edit();
  const auto next = apply_setup_template(ws_.document().doc().spot_json, t, error);
  if (!next) return false;
  return commit({}, "Use Template", *next);
}

std::string TreeTabModel::config_text() const {
  // The spot as the user wrote it (Pio-syntax sizes stay Pio syntax), pretty-printed.
  const std::string& spot = ws_.document().doc().spot_json;
  const json j = json::parse(spot, nullptr, false);
  return j.is_discarded() ? spot : j.dump(2);
}

bool TreeTabModel::paste_config(const std::string& text, std::string* message, std::vector<std::string>* log) {
  if (log) log->clear();
  if (read_only()) return false;
  end_edit();
  std::string spot;
  size_t notes = 0;
  const json j = json::parse(text, nullptr, false);
  if (j.is_object()) {
    const std::string schema = j.value("schema", std::string());
    const std::string inner = j.contains("spot") && j["spot"].is_object() ? j["spot"].value("schema", std::string())
                                                                            : std::string();
    if (schema == "gs.spotdoc/2" && j.contains("spot") && j["spot"].is_object()) {
      spot = j["spot"].dump();
    } else if (schema == "gs.spot/2") {
      spot = j.dump();
    } else if (schema == "gs.spot/1" || schema == "gs.spotdoc/1" || inner == "gs.spot/1") {
      if (message) *message = "gs.spot/1 is no longer supported (made by an older version of iSolver); paste a gs.spot/2 spot";
      return false;
    } else {
      if (message) *message = "not a gs.spot/2 or gs.spotdoc/2 document";
      return false;
    }
  } else {
    // Pio's tree configuration text (Tree ▸ Paste Config's format, spot_adapter.md §6).
    const gs::api::PioConfigImport r = gs::api::import_pio_config(text, ws_.document().doc().spot_json, false);
    // Every line the importer could not map is reported (gui.md §2.3), whether the import worked or not.
    if (log)
      for (const auto& d : r.diagnostics) log->push_back(d.message);
    if (!r.status.ok()) {
      if (message) *message = r.status.message;
      return false;
    }
    spot = r.spot_json;
    notes = r.diagnostics.size();
  }
  std::string err;
  if (!commit_checked(spot, "Paste Config", &err, log)) {
    if (message) *message = err;
    return false;
  }
  if (message)
    *message = !err.empty() ? "the pasted setup is the spot's already"
               : notes      ? "pasted (" + std::to_string(notes) + (notes == 1 ? " note" : " notes") + " in the log)"
                            : "pasted";
  return err.empty();
}

bool TreeTabModel::commit_checked(const std::string& spot, const std::string& label, std::string* message,
                                  std::vector<std::string>* log, const std::function<void(SpotDocument&)>& extra) {
  std::string err;
  const auto parsed = SpotSetup::parse(spot, &err);
  if (!parsed) {
    if (message) *message = err;
    return false;
  }
  const gs::api::SpotCheck chk = gs::api::check_spot(spot);
  std::string first_err;
  for (const auto& d : chk.diagnostics) {
    if (d.severity < 2) continue;
    const std::string fid = parsed->field_for_pointer(d.pointer);
    const FieldSpec* fs = fid.empty() ? nullptr : find_field(fid);
    const std::string where = fs ? std::string(fs->label) : d.pointer;
    const std::string line = where.empty() ? d.message : where + ": " + d.message;
    if (first_err.empty()) first_err = line;
    if (log) log->push_back("Error: " + line);
  }
  if (!first_err.empty()) {
    if (message) *message = first_err;
    return false;
  }
  const bool changed = commit_doc({}, label, [&](SpotDocument& d) {
    d.spot_json = spot;
    if (extra) extra(d);
  });
  // Unchanged is not a failure: the message says so and the caller reports it.
  if (message) *message = changed ? "" : "the setup is the spot's already";
  return true;
}

// ---------------------------------------------------------------------------------------------------------
// Trees folder
// ---------------------------------------------------------------------------------------------------------

std::vector<TreeTabModel::TreeConfig> TreeTabModel::tree_configs(const std::vector<SpotTemplate>& bundled,
                                                                 const std::filesystem::path& library_root,
                                                                 std::string_view variant_family) {
  using K = TreeConfig::Kind;
  std::vector<TreeConfig> out;
  out.push_back({"Templates", 0, K::kFolder, {}, {}});
  for (const auto& t : setup_templates({}, variant_family)) out.push_back({t.title, 1, K::kBuiltin, {}, t.id});
  const bool want_omaha = variant_family == "omaha";
  for (const auto& t : bundled) {
    if (!t.builtin) continue;
    bool file_omaha = false;
    if (const auto d = load_spot_document(t.path)) file_omaha = is_omaha_spot(d->spot_json);
    if (file_omaha == want_omaha) out.push_back({t.title, 1, K::kSpot, t.path, {}});
  }
  if (!library_root.empty()) scan_trees(library_folder(library_root, LibraryFolder::kTrees), 0, out);
  return out;
}

bool TreeTabModel::load_tree_config(const TreeConfig& c, std::string* message, std::vector<std::string>* log) {
  using K = TreeConfig::Kind;
  if (log) log->clear();
  if (read_only() || !setup_ || c.kind == K::kFolder) return false;
  end_edit();
  const std::string& cur = ws_.document().doc().spot_json;
  std::string spot, err;
  std::optional<SpotDocument> saved;  // kSpot: the whole file
  if (c.kind == K::kBuiltin) {
    for (const std::string_view fam : {std::string_view("nlhe"), std::string_view("omaha")})
      for (const auto& t : setup_templates({}, fam))
        if (t.id == c.template_id)
          if (const auto next = apply_setup_template(cur, t, &err)) spot = *next;
  } else if (c.kind == K::kSpot) {
    gs::api::Status st;
    if (auto d = load_spot_document(c.file, &st)) {
      spot = d->spot_json;
      saved = std::move(*d);
    } else {
      err = st.message.empty() ? "cannot read " + c.file.filename().string() : st.message;
    }
  } else {
    const auto text = read_file(c.file);
    if (!text) {
      err = "cannot read " + c.file.filename().string();
    } else {
      const gs::api::PioConfigImport r = gs::api::import_pio_config(*text, cur, tree_only_);
      if (log)
        for (const auto& d : r.diagnostics) log->push_back(d.message);
      if (r.status.ok()) spot = r.spot_json;
      else err = r.status.message;
    }
  }
  if (spot.empty()) {
    if (message) *message = err.empty() ? "cannot load " + c.title : err;
    return false;
  }
  if (tree_only_ && c.kind != K::kPioText) {
    const auto other = SpotSetup::parse(spot, &err);
    const auto merged = other ? setup_->with_tree_of(*other) : std::nullopt;
    if (!merged) {
      if (message) *message = err.empty() ? c.title + " has no betting structure" : err;
      return false;
    }
    spot = *merged;
  }
  if (tree_only_) return commit_checked(spot, "Load Betting Structure", message, log);
  // Save current parameters wrote the whole document: its stop conditions and engine settings come back
  // with it (a file without them, such as a bundled template, keeps the current ones).
  return commit_checked(spot, "Load Tree Configuration", message, log, [&](SpotDocument& d) {
    if (saved && saved->targets) d.targets = saved->targets;
    if (saved && saved->engine) d.engine = saved->engine;
  });
}

std::optional<std::filesystem::path> TreeTabModel::save_tree_config(const std::filesystem::path& library_root,
                                                                     const std::string& name, std::string* error,
                                                                     bool replace, bool* exists) {
  namespace fs = std::filesystem;
  if (exists) *exists = false;
  std::string lib_err;
  if (!ensure_library(library_root, &lib_err)) {
    if (error) *error = lib_err;
    return std::nullopt;
  }
  // Each '/'-separated component is sanitized, so a name cannot leave the Trees folder.
  fs::path p = library_folder(library_root, LibraryFolder::kTrees);
  std::vector<std::string> parts;
  std::string part;
  for (const char c : name + "/") {
    if (c == '/' || c == '\\') {
      while (!part.empty() && std::isspace(static_cast<unsigned char>(part.back()))) part.pop_back();
      if (!part.empty() && part != "." && part != "..") parts.push_back(sanitize_file_name(part));
      part.clear();
    } else {
      part += c;
    }
  }
  if (parts.empty()) {
    if (error) *error = "the configuration needs a name";
    return std::nullopt;
  }
  std::string leaf = parts.back();
  parts.pop_back();
  for (const auto& d : parts) p /= d;
  if (lower(fs::path(leaf).extension().string()) == ".ispot") leaf = fs::path(leaf).stem().string();
  p /= leaf + ".ispot";
  std::error_code ec;
  if (!replace && fs::exists(p, ec)) {
    if (exists) *exists = true;
    if (error) *error = "“" + leaf + "” exists already";
    return std::nullopt;
  }
  fs::create_directories(p.parent_path(), ec);
  SpotDocument d = ws_.document().doc();
  d.name = leaf;
  d.solutions.clear();
  d.last_path.clear();
  d.view.clear();
  const gs::api::Status st = save_spot_document(d, p);
  if (!st.ok()) {
    if (error) *error = st.message;
    return std::nullopt;
  }
  return p;
}

std::string TreeTabModel::proposed_config_name() const { return ws_.document().display_name(); }

std::string TreeTabModel::extra_lines_text() const {
  if (!setup_) return "";
  const auto c = setup_->edit_counts();
  if (c.added == 0 && c.removed == 0 && c.other == 0) return "No extra lines";
  std::string s = std::to_string(c.added) + " added, " + std::to_string(c.removed) + " removed";
  if (c.other) s += ", " + std::to_string(c.other) + (c.other == 1 ? " other edit" : " other edits");
  return s;
}

bool TreeTabModel::has_extra_lines() const {
  if (!setup_) return false;
  const auto c = setup_->edit_counts();
  return c.added != 0 || c.removed != 0 || c.other != 0;
}

std::string TreeTabModel::spr_text() const {
  if (!setup_ || setup_->pot() <= 0) return "";
  return "SPR " + NumberFormat::fixed(setup_->spr(), 1);
}

// ---------------------------------------------------------------------------------------------------------
// Estimate
// ---------------------------------------------------------------------------------------------------------

void TreeTabModel::request_estimate() {
  const gs::api::EngineOptions o = ws_.build_options();
  const std::string key = estimate_cache_key(seen_.spot_json, o);
  if (key == estimate_key_) return;
  estimate_key_ = key;
  last_est_host_bytes_ = 0;
  last_est_avail_bytes_ = 0;
  estimator_->request(seen_.spot_json, o);
  if (estimate_.state != EstimateView::State::kNone) estimate_.state = EstimateView::State::kPending;
}

void TreeTabModel::schedule_range_count(int seat, const std::string& variant, const std::string& text,
                                        const std::vector<int32_t>& board, bool immediate) {
  RangeCountSlot& sl = range_slots_[size_t(seat & 1)];
  std::string key = variant + "|" + text + "|";
  for (int32_t c : board) key += std::to_string(c) + ",";
  if ((sl.pending_debounce || sl.inflight) && sl.pending_key == key) return;
  sl.pending_key = key;
  sl.variant = variant;
  sl.text = text;
  sl.board = board;
  sl.dirty_at = Clock::now();
  sl.show_counting = false;
  sl.epoch->fetch_add(1, std::memory_order_relaxed);
  sl.inflight = false;
  sl.pending_debounce = true;
  if (immediate) dispatch_range_count(seat & 1, sl.dirty_at);
}

void TreeTabModel::dispatch_range_count(int seat, Clock::time_point /*now*/) {
  RangeCountSlot& sl = range_slots_[size_t(seat & 1)];
  sl.pending_debounce = false;
  sl.inflight = true;
  const uint64_t ep = sl.epoch->fetch_add(1, std::memory_order_relaxed) + 1;
  sl.dispatched_epoch = ep;
  const std::string key = sl.pending_key;
  const std::string spot_json = seen_.spot_json;
  const std::string text = sl.text;
  const std::string id = seat == 0 ? "range.oop" : "range.ip";
  auto epoch_ptr = sl.epoch;
  auto alive = alive_;
  UiPoster post = post_;
  range_worker_->submit([this, seat, ep, key, spot_json, text, id, epoch_ptr, alive, post]() {
    if (epoch_ptr->load(std::memory_order_relaxed) != ep) return;
    const auto setup = SpotSetup::parse(spot_json);
    if (!setup) return;
    const FieldCheck res = setup->check(id, text);
    if (epoch_ptr->load(std::memory_order_relaxed) != ep) return;
    post([this, seat, ep, key, id, res, alive]() {
      if (!alive->load(std::memory_order_acquire)) return;
      RangeCountSlot& slot = range_slots_[size_t(seat & 1)];
      if (slot.dispatched_epoch != ep || slot.pending_key != key) return;
      slot.inflight = false;
      slot.show_counting = false;
      slot.cached_key = key;
      slot.cached_check = res;
      slot.has_cached = true;
      Field& f = row(id);
      f.check = f.text == f.value ? merge(res, diags_, id) : res;
      ++revision_;
      if (on_changed) on_changed();
    });
  });
}

bool TreeTabModel::tick(Clock::time_point now) {
  sync();
  bool did = estimator_->tick(now);
  if (is_omaha()) {
    for (int s = 0; s < 2; ++s) {
      RangeCountSlot& sl = range_slots_[size_t(s)];
      if (sl.pending_debounce && now - sl.dirty_at >= std::chrono::milliseconds(150)) {
        dispatch_range_count(s, now);
        did = true;
      }
      if ((sl.pending_debounce || sl.inflight) && !sl.show_counting &&
          now - sl.dirty_at >= std::chrono::milliseconds(300)) {
        sl.show_counting = true;
        Field& f = row(s == 0 ? "range.oop" : "range.ip");
        if (f.check.ok()) f.check.summary = "counting…";
        ++revision_;
        did = true;
      }
    }
  }
  if (plo_sheet_ && plo_sheet_->tick(now)) {
    ++revision_;
    did = true;
  }
  return did;
}

// ---------------------------------------------------------------------------------------------------------
// Board picker
// ---------------------------------------------------------------------------------------------------------

void TreeTabModel::open_board_picker() {
  if (read_only()) return;
  picking_ = true;
  picked_ = setup_ ? setup_->board() : std::vector<int32_t>{};
  ++revision_;
}

void TreeTabModel::pick_card(int card) {
  if (!picking_ || card < 0 || card >= kNumCards) return;
  const auto it = std::find(picked_.begin(), picked_.end(), card);
  if (it != picked_.end())
    picked_.erase(it);
  else if (picked_.size() < 5)
    picked_.push_back(card);
  ++revision_;
}

void TreeTabModel::type_board(const std::string& text) {
  if (!picking_) return;
  std::vector<int32_t> cards;
  std::string compact;
  for (char c : text)
    if (!std::isspace(static_cast<unsigned char>(c)) && c != ',') compact += c;
  for (size_t i = 0; i + 1 < compact.size() && cards.size() < 5; i += 2) {
    const auto c = parse_card(std::string_view(compact).substr(i, 2));
    if (!c || std::find(cards.begin(), cards.end(), *c) != cards.end()) break;
    cards.push_back(*c);
  }
  picked_ = std::move(cards);
  ++revision_;
}

std::vector<PickerCard> TreeTabModel::picker_cards() const {
  std::vector<int> sel(picked_.begin(), picked_.end());
  return gs::app::picker_cards(CardMask{0}, sel);
}

bool TreeTabModel::close_board_picker(bool apply) {
  if (!picking_) return false;
  picking_ = false;
  ++revision_;
  if (!apply || picked_.size() < 3) return false;
  return set_board(picked_);
}

// ---------------------------------------------------------------------------------------------------------
// Range editor sheet
// ---------------------------------------------------------------------------------------------------------

bool TreeTabModel::open_sheet(int seat) {
  if (read_only() || !setup_) return false;
  end_edit();
  seat &= 1;
  active_seat_ = seat;
  const int other = 1 - seat;
  const Field& f = field(seat == 0 ? "range.oop" : "range.ip");
  const Field& of = field(other == 0 ? "range.oop" : "range.ip");
  sheet_.reset();
  plo_sheet_.reset();
  if (is_omaha()) {
    plo_sheet_ = std::make_unique<PloRangeSheet>(seat, "Range: " + setup_->seat_label(seat), setup_->variant(),
                                                 f.value, setup_->board(), of.value, setup_->seat_label(other));
    auto alive = alive_;
    plo_sheet_->enable_async(post_, [this, alive]() {
      if (!alive->load(std::memory_order_acquire)) return;
      ++revision_;
      if (on_changed) on_changed();
    });
  } else {
    sheet_ = std::make_unique<RangeSheet>(seat, "Range: " + setup_->seat_label(seat), f.value, setup_->board_mask(),
                                          of.value, setup_->seat_label(other));
  }
  sheet_error_.clear();
  ++revision_;
  return true;
}

bool TreeTabModel::close_sheet(bool apply, std::string* error) {
  if (plo_sheet_) {
    ++revision_;
    if (apply) plo_sheet_->flush_eval();
    if (apply && plo_sheet_->changed() && setup_) {
      const int seat = plo_sheet_->seat();
      const int other = 1 - seat;
      if (!plo_sheet_->read_only_node_weights()) {
        const FieldCheck c = setup_->check(seat == 0 ? "range.oop" : "range.ip", plo_sheet_->result());
        if (c.state == FieldState::kError) {
          sheet_error_ = c.message;
          plo_sheet_error_text_ = plo_sheet_->result();
          plo_sheet_error_other_text_ = plo_sheet_->other_result();
          if (error) *error = c.message;
          return false;
        }
      }
      if (plo_sheet_->other_changed()) {
        const FieldCheck oc = setup_->check(other == 0 ? "range.oop" : "range.ip", plo_sheet_->other_result());
        if (oc.state == FieldState::kError) {
          sheet_error_ = setup_->seat_label(other) + ": " + oc.message;
          plo_sheet_error_text_ = plo_sheet_->result();
          plo_sheet_error_other_text_ = plo_sheet_->other_result();
          if (error) *error = sheet_error_;
          return false;
        }
      }
    }
    std::unique_ptr<PloRangeSheet> ps = std::move(plo_sheet_);
    sheet_error_.clear();
    if (!apply || !ps->changed()) return false;
    const int seat = ps->seat();
    const int other = 1 - seat;
    if (ps->other_changed()) {
      return set_values("Edit & Swap Ranges", {{seat == 0 ? "range.oop" : "range.ip", ps->result()},
                                               {other == 0 ? "range.oop" : "range.ip", ps->other_result()}});
    }
    if (ps->stored_as_weights()) {
      const auto next = setup_->with_range(seat, ps->result());
      return next && commit(seat == 0 ? "range.oop" : "range.ip",
                            std::string("Edit ") + (seat == 0 ? "OOP" : "IP") + " Range", *next);
    }
    return set_range(seat, ps->result(), std::string("Edit ") + (seat == 0 ? "OOP" : "IP") + " Range");
  }
  if (!sheet_) return false;
  ++revision_;
  if (apply && sheet_->changed() && setup_) {
    // OK with a range the field would refuse (Clear, or every live combo erased: "empty range") keeps the
    // sheet open with the reason; its edits are not lost.
    const int seat = sheet_->seat();
    const int other = 1 - seat;
    const FieldCheck c = setup_->check(seat == 0 ? "range.oop" : "range.ip", sheet_->result());
    if (c.state == FieldState::kError) {
      sheet_error_ = c.message;
      sheet_error_weights_ = sheet_->weights();
      sheet_error_other_weights_ = sheet_->other_weights();
      if (error) *error = c.message;
      return false;
    }
    if (sheet_->other_changed()) {
      const FieldCheck oc = setup_->check(other == 0 ? "range.oop" : "range.ip", sheet_->other_result());
      if (oc.state == FieldState::kError) {
        sheet_error_ = setup_->seat_label(other) + ": " + oc.message;
        sheet_error_weights_ = sheet_->weights();
        sheet_error_other_weights_ = sheet_->other_weights();
        if (error) *error = sheet_error_;
        return false;
      }
    }
  }
  std::unique_ptr<RangeSheet> s = std::move(sheet_);
  sheet_error_.clear();
  if (!apply || !s->changed()) return false;
  const int seat = s->seat();
  const int other = 1 - seat;
  if (s->other_changed()) {
    return set_values("Edit & Swap Ranges", {{seat == 0 ? "range.oop" : "range.ip", s->result()},
                                             {other == 0 ? "range.oop" : "range.ip", s->other_result()}});
  }
  return set_range(seat, s->result(), std::string("Edit ") + (seat == 0 ? "OOP" : "IP") + " Range");
}

std::optional<std::filesystem::path> TreeTabModel::save_hand_order(const std::filesystem::path& library_root,
                                                                   const std::string& name, std::string* error,
                                                                   bool replace, bool* exists) {
  if (exists) *exists = false;
  if (!sheet_) return std::nullopt;
  std::string n = name;
  while (!n.empty() && std::isspace(static_cast<unsigned char>(n.back()))) n.pop_back();
  if (n.ends_with(".txt")) n.resize(n.size() - 4);
  if (n.empty()) {
    if (error) *error = "the preflop order needs a name";
    return std::nullopt;
  }
  std::error_code ec;
  std::filesystem::create_directories(library_folder(library_root, LibraryFolder::kPreflopOrders), ec);
  if (ec) {
    if (error) *error = "cannot create PreflopOrders folder: " + ec.message();
    return std::nullopt;
  }
  if (!replace) {
    const auto target = hand_order_file_path(library_root, n, error);
    if (!target) return std::nullopt;
    if (std::filesystem::exists(*target, ec)) {
      if (exists) *exists = true;
      if (error) *error = "“" + target->stem().string() + "” exists already";
      return std::nullopt;
    }
  }
  return save_hand_order_file(library_root, n, sheet_->hand_order(), error);
}

std::string TreeTabModel::sheet_error() const {
  if (plo_sheet_ && !sheet_error_.empty() && plo_sheet_->result() == plo_sheet_error_text_ &&
      plo_sheet_->other_result() == plo_sheet_error_other_text_)
    return sheet_error_;
  return sheet_ && !sheet_error_.empty() && sheet_->weights() == sheet_error_weights_ &&
                 sheet_->other_weights() == sheet_error_other_weights_
             ? sheet_error_
             : std::string();
}

}  // namespace gs::app

// ---- UA5: the rake "from structure" picker --------------------------------------------------------------------

namespace gs::app {

namespace {
const RakeLibrary& library_or_builtins(const RakeLibrary* lib) {
  static const RakeLibrary kBuiltinsOnly;
  return lib ? *lib : kBuiltinsOnly;
}
}  // namespace

void TreeTabModel::set_rake_library(const RakeLibrary* library) {
  rake_lib_ = library;
  ++revision_;
}

std::vector<std::string> TreeTabModel::rake_structure_items() const {
  std::vector<std::string> v = {"Choose a structure..."};
  for (const RakeStructure& s : library_or_builtins(rake_lib_).all()) v.push_back(s.name);
  return v;
}

int TreeTabModel::rake_structure() const {
  if (rake_pick_name_.empty() || !rake_fill_) return 0;
  // Still what the fill wrote (an edit of Rake % or Rake cap, an undo, another document: no structure shown).
  const std::string& spot = ws_.document().doc().spot_json;
  const std::optional<RakeStructure> cur = spot_rake(spot);
  if (!cur || !cur->tiers.empty()) return 0;
  const double bb = spot_big_blind(spot);
  const std::optional<double> cap = cur->cap_bb ? std::optional<double>(*cur->cap_bb * bb) : std::nullopt;
  const bool same_cap = cap.has_value() == rake_fill_->cap_chips.has_value() &&
                        (!cap || std::fabs(*cap - *rake_fill_->cap_chips) <= 1e-6 * std::max(1.0, *cap));
  if (std::fabs(cur->pct - rake_fill_->pct) > 1e-9 || !same_cap) return 0;
  const std::vector<RakeStructure> all = library_or_builtins(rake_lib_).all();
  for (size_t i = 0; i < all.size(); ++i)
    if (all[i].name == rake_pick_name_) return int(i) + 1;
  return 0;
}

bool TreeTabModel::set_rake_structure(int index) {
  if (read_only() || index < 1) return false;
  const std::vector<RakeStructure> all = library_or_builtins(rake_lib_).all();
  if (index > int(all.size())) return false;
  end_edit();
  const RakeStructure& st = all[size_t(index - 1)];
  const std::string& spot = ws_.document().doc().spot_json;
  const FlatRake r = heads_up_rake(st, rake_players_, spot_big_blind(spot));
  const std::optional<std::string> next = with_flat_rake(spot, r);
  if (!next) return false;
  rake_pick_name_ = st.name;
  rake_fill_ = r;
  rake_pick_ = index;
  const bool changed = commit({}, "Rake From Structure", *next);
  ++revision_;
  return changed;
}

bool TreeTabModel::set_rake_players(int players) {
  players = std::clamp(players, kMinRakeTierPlayers, kMaxRakeTierPlayers);
  if (players == rake_players_) return false;
  rake_players_ = players;
  ++revision_;
  const int pick = rake_structure();
  return pick > 0 && set_rake_structure(pick);
}

std::string TreeTabModel::rake_structure_note() const {
  const int pick = rake_structure();
  if (pick == 0) {
    // A spot opened with cap tiers: Rake cap shows the tier's cap the solve uses (SpotSetup), say where it comes from.
    const std::optional<RakeStructure> cur = spot_rake(ws_.document().doc().spot_json);
    if (cur && !cur->tiers.empty()) {
      if (cur->by != RakeTierBasis::kSawFlop)
        return "The spot's cap tiers count players dealt in, which a heads-up spot does not record: choose a "
               "structure and the players dealt in, or type the cap";
      const std::optional<double> cap = rake_cap_for(*cur, 2);
      char c[48];
      std::snprintf(c, sizeof c, "%g bb", cap ? *cap : 0.0);
      return std::string("The spot's cap tiers give two players who saw the flop ") + (cap ? "a cap of " + std::string(c)
                                                                                         : std::string("no cap")) +
             ": Rake cap shows it, and editing it replaces the tiers";
    }
    return "A heads-up pot's cap can depend on how many were dealt in: choose a structure and the players dealt in";
  }
  const std::vector<RakeStructure> all = library_or_builtins(rake_lib_).all();
  const RakeStructure& st = all[size_t(pick - 1)];
  if (!(st.pct > 0)) return "No rake";
  const std::optional<double> cap = rake_cap_for(st, st.by == RakeTierBasis::kSawFlop ? 2 : rake_players_);
  char pct[32];
  std::snprintf(pct, sizeof pct, "%g%%", st.pct);
  std::string capt = "no cap";
  if (cap) {
    char c[32];
    std::snprintf(c, sizeof c, "cap %g bb", *cap);
    capt = c;
  }
  const std::string count = st.tiers.empty() ? std::string()
                            : st.by == RakeTierBasis::kSawFlop
                                ? " (two players saw the flop)"
                                : " with " + std::to_string(rake_players_) + " players dealt in";
  return std::string(pct) + ", " + capt + count;
}

}  // namespace gs::app
