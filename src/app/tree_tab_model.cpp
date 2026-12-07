#include "app/tree_tab_model.hpp"

#include <algorithm>
#include <cctype>
#include <nlohmann/json.hpp>

#include "app/format.hpp"
#include "app/library.hpp"
#include "gpusolver/api/poker.hpp"

namespace gs::app {

using nlohmann::json;

namespace {

bool same_targets(const std::optional<gs::api::Targets>& a, const std::optional<gs::api::Targets>& b) {
  if (a.has_value() != b.has_value()) return false;
  return !a || (a->target_metric == b->target_metric && a->max_iterations == b->max_iterations &&
                a->max_seconds == b->max_seconds);
}

FieldCheck merge(FieldCheck own, const std::vector<std::pair<std::string, FieldCheck>>& diags, std::string_view id) {
  if (own.state == FieldState::kError) return own;
  for (const auto& [f, c] : diags) {
    if (f != id) continue;
    if (c.state == FieldState::kError || (c.state == FieldState::kWarning && own.state != FieldState::kWarning)) {
      own.state = c.state;
      own.message = c.message;
    }
    if (own.state == FieldState::kError) break;
  }
  return own;
}

}  // namespace

TreeTabModel::TreeTabModel(Workspace& ws, const Settings& settings, UiPoster post)
    : ws_(ws), settings_(settings), estimator_(std::make_unique<EstimateWorker>(std::move(post))),
      fields_(size_t(kNumSetupFields)) {
  estimator_->on_result = [this](const std::string& spot, const gs::api::EngineOptions& opts,
                                 const gs::api::Estimate& e) {
    // Drop answers for superseded requests (e.g. a result arriving during the next edit's 150 ms debounce).
    if (estimate_cache_key(spot, opts) != estimate_key_) return;
    ws_.note_estimate(spot, opts, e);
    const gs::api::Targets t = ws_.go_targets();
    estimate_ = present_estimate(e, settings_.solver.memory_warning, &t);
    ++revision_;
    if (on_changed) on_changed();
  };
  sync();
  if (setup_) same_sizes_ = setup_->sizes_equal();
}

TreeTabModel::~TreeTabModel() { estimator_.reset(); }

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
  if (setup_) {
    const gs::api::SpotCheck chk = gs::api::check_spot(d.spot_json);
    for (const auto& g : chk.diagnostics) {
      const std::string f = setup_->field_for_pointer(g.pointer);
      const FieldState st = g.severity >= 2 ? FieldState::kError : g.severity == 1 ? FieldState::kWarning : FieldState::kOk;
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
    const FieldCheck own = is_calc_field(id) ? calc_check(id, f.text) : setup_ ? setup_->check(id, f.text) : FieldCheck{};
    f.check = f.text == f.value ? merge(own, diags_, id) : own;
  }
  request_estimate();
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
  if (id == "range.oop") active_seat_ = 0;
  if (id == "range.ip") active_seat_ = 1;
  if (is_calc_field(id)) {
    f.check = calc_check(id, text);
    if (!f.check.ok()) return false;
    return apply_calc(id, text);
  }
  if (!setup_) return false;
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
  return commit_doc(id, edit_label(id), [&](SpotDocument& x) { x.targets = t; });
}

// ---------------------------------------------------------------------------------------------------------
// Toggles and choices
// ---------------------------------------------------------------------------------------------------------

bool TreeTabModel::flag(std::string_view id) const {
  if (id == "ui.same_sizes") return same_sizes_;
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
  if (!setup_) return false;
  const auto next = setup_->set_choice(id, value);
  return next && commit({}, edit_label(id), *next);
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
  return save_range_file(library_root, n, setup_->range(seat), error);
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
  const bool changed = commit({}, "Use Template", *next);
  if (setup_) same_sizes_ = setup_->sizes_equal();
  return changed;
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
    if (schema == "gs.spotdoc/1" && j.contains("spot") && j["spot"].is_object())
      spot = j["spot"].dump();
    else if (schema == "gs.spot/1")
      spot = j.dump();
    else {
      if (message) *message = "not a gs.spot/1 or gs.spotdoc/1 document";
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
  const bool changed = commit({}, "Paste Config", spot);
  if (setup_) same_sizes_ = setup_->sizes_equal();
  if (message)
    *message = !changed ? "the pasted setup is the spot's already"
                        : notes ? "pasted (" + std::to_string(notes) + (notes == 1 ? " note" : " notes") + " in the log)"
                                : "pasted";
  return changed;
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
  estimator_->request(seen_.spot_json, o);
  if (estimate_.state != EstimateView::State::kNone) estimate_.state = EstimateView::State::kPending;
}

bool TreeTabModel::tick(Clock::time_point now) {
  sync();
  return estimator_->tick(now);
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
  const Field& f = field(seat == 0 ? "range.oop" : "range.ip");
  sheet_ = std::make_unique<RangeSheet>(seat, "Range: " + setup_->seat_label(seat), f.value, setup_->board_mask());
  sheet_error_.clear();
  ++revision_;
  return true;
}

bool TreeTabModel::close_sheet(bool apply, std::string* error) {
  if (!sheet_) return false;
  ++revision_;
  if (apply && sheet_->changed() && setup_) {
    // OK with a range the field would refuse (Clear, or every live combo erased: "empty range") keeps the
    // sheet open with the reason; its edits are not lost.
    const int seat = sheet_->seat();
    const FieldCheck c = setup_->check(seat == 0 ? "range.oop" : "range.ip", sheet_->result());
    if (c.state == FieldState::kError) {
      sheet_error_ = c.message;
      sheet_error_weights_ = sheet_->weights();
      if (error) *error = c.message;
      return false;
    }
  }
  std::unique_ptr<RangeSheet> s = std::move(sheet_);
  sheet_error_.clear();
  if (!apply || !s->changed()) return false;
  const int seat = s->seat();
  return set_range(seat, s->result(), std::string("Edit ") + (seat == 0 ? "OOP" : "IP") + " Range");
}

std::string TreeTabModel::sheet_error() const {
  return sheet_ && !sheet_error_.empty() && sheet_->weights() == sheet_error_weights_ ? sheet_error_ : std::string();
}

}  // namespace gs::app
