#include "app/abstraction_sheet.hpp"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <system_error>

#include "app/format.hpp"
#include "app/live_fields.hpp"
#include "app/preflop.hpp"

namespace gs::app {

namespace fs = std::filesystem;

namespace {

std::string key_of(const AbstractionEntry& e) {
  return !e.fingerprint.empty() ? e.fingerprint : e.file ? e.file->path : e.name;
}

std::string date_of(const std::string& iso) { return iso.size() >= 10 ? iso.substr(0, 10) : iso; }

std::string date_of_time(int64_t t) {
  if (t <= 0) return {};
  const std::time_t tt = std::time_t(t);
  std::tm tm{};
  localtime_r(&tt, &tm);
  char buf[16];
  std::strftime(buf, sizeof buf, "%Y-%m-%d", &tm);
  return buf;
}

std::string trim(std::string s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
  size_t i = 0;
  while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
  return s.substr(i);
}

// A whole number as typed ("1,000" and "1000" alike); nullopt for anything else.
std::optional<uint64_t> parse_count(const std::string& text) {
  std::string d;
  for (char c : trim(text)) {
    if (c == ',' || c == '_' || c == ' ') continue;
    if (!std::isdigit(static_cast<unsigned char>(c))) return std::nullopt;
    d += c;
  }
  if (d.empty() || d.size() > 19) return std::nullopt;
  return std::stoull(d);
}

std::string about_time(double s) {
  if (s < 60) return "about " + std::to_string(std::max(1, int(s + 0.5))) + " s";
  if (s < 3600) return "about " + std::to_string(int(s / 60 + 0.5)) + " min";
  const int h = int(s / 3600), m = int((s - h * 3600) / 60 + 0.5);
  return "about " + std::to_string(h) + " h " + (m < 10 ? "0" : "") + std::to_string(m) + " min";
}

}  // namespace

std::optional<StoreEstimate> blueprint_store_estimate(const std::string& spot_json, gs::api::EngineOptions options,
                                                      const std::array<uint32_t, 3>& buckets) {
  // Any valid fingerprint makes the engine count the postflop store; the default preset's stands in.
  std::string fp;
  for (const auto& p : gs::api::abstraction_presets())
    if (p.id == "default") fp = p.fingerprint;
  options.engine_json = with_abstraction(options.engine_json.empty() ? std::string("{}") : options.engine_json, fp,
                                         buckets);
  auto store_of = [&](const gs::api::EngineOptions& o) -> std::optional<StoreEstimate> {
    const gs::api::Estimate e = gs::api::estimate(spot_json, o);
    if (!e.status.ok()) return std::nullopt;
    const nlohmann::json d = nlohmann::json::parse(e.details_json, nullptr, false);
    if (!d.is_object() || !d.contains("postflop") || !d["postflop"].is_object()) return std::nullopt;
    const nlohmann::json& s = d["postflop"]["store_bytes"];
    if (!s.is_number_unsigned()) return std::nullopt;
    return StoreEstimate{s.get<uint64_t>(), e.bytes};
  };
  if (auto s = store_of(options)) return s;
  // An engine that does not count the store (a test stub): the blueprint engine's count of the same spot.
  if (options.engine_id == "nlhe_mccfr") return std::nullopt;
  options.engine_id = "nlhe_mccfr";
  return store_of(options);
}

std::string short_fingerprint(const std::string& fingerprint) {
  const std::string hex = fingerprint.starts_with("sha256:") ? fingerprint.substr(7) : fingerprint;
  if (hex.size() < 16) return hex;
  return hex.substr(0, 8) + "…" + hex.substr(hex.size() - 4);
}

AbstractionSheetModel::AbstractionSheetModel(AbstractionLibrary& library, AbstractionBuilds& builds)
    : lib_(library), builds_(builds) {
  gs::api::AbstractionBuildSpec s;
  gs::api::abstraction_spec_of_preset("default", s);
  set_texts_from(s);
  texts_[kThreads] = std::to_string(default_threads());
}

int AbstractionSheetModel::default_threads() const {
  // Every hardware thread but one, so the window keeps a core while it builds.
  return std::max(1, gs::api::abstraction_build_threads(0) - 1);
}

void AbstractionSheetModel::open(Page page, bool offer_use, const std::string& focus) {
  open_ = true;
  offer_use_ = offer_use;
  page_ = page;
  message_.clear();
  lib_.refresh();
  if (!focus.empty()) {
    const AbstractionEntry* e = lib_.find(focus);
    if (e) {
      selected_fp_ = key_of(*e);
      name_draft_ = e->name;
      if (page == Page::kNew && e->spec) {
        set_texts_from(*e->spec);
        texts_[kName].clear();
      }
    }
  } else if (selected_entry()) {
    name_draft_ = selected_entry()->name;
  }
  ++text_rev_;
}

void AbstractionSheetModel::set_page(Page p) {
  page_ = p;
  message_.clear();
}

// ---- Library ------------------------------------------------------------------------------------------------

std::vector<AbstractionSheetModel::Row> AbstractionSheetModel::rows() const {
  std::vector<Row> v;
  const AbstractionTaskSnapshot snap = builds_.snapshot();
  for (const AbstractionEntry& e : lib_.entries()) {
    Row r;
    r.title = e.name;
    r.preset = e.preset >= 0;
    const auto b = e.buckets();
    std::string d = b[0] == b[1] && b[1] == b[2] ? NumberFormat::thousands(b[0]) + " buckets a street"
                                                 : abstraction_buckets_text(b) + " buckets";
    if (e.file && e.file->complete) d += " · " + NumberFormat::bytes(e.file->file_bytes);
    const std::string when = !e.built.empty() ? date_of(e.built) : e.file ? date_of_time(e.file->modified) : "";
    if (!when.empty()) d += " · " + when;
    switch (e.state) {
      case AbstractionEntryState::kBuilt:
        r.state = e.file && !e.file->full_size ? "Test tables" : "Built";
        break;
      case AbstractionEntryState::kNotBuilt: r.state = "Not built"; break;
      case AbstractionEntryState::kBuilding: r.state = "Building (gsabs)"; break;
      case AbstractionEntryState::kDamaged:
        r.state = "Damaged";
        r.problem = true;
        d = e.file ? e.file->error : std::string();
        break;
    }
    if (app_building(e, snap)) r.state = "Building " + std::to_string(int(snap.fraction * 100)) + "%";
    r.detail = d;
    v.push_back(std::move(r));
  }
  return v;
}

bool AbstractionSheetModel::app_building(const AbstractionEntry& e, const AbstractionTaskSnapshot& snap) {
  return snap.running() && snap.kind == AbstractionTaskKind::kBuild && e.spec &&
         e.state != AbstractionEntryState::kBuilt && e.spec->buckets == snap.spec.buckets &&
         e.spec->lloyd_updates == snap.spec.lloyd_updates && e.spec->seed == snap.spec.seed;
}

bool AbstractionSheetModel::app_building(const AbstractionEntry& e) const { return app_building(e, builds_.snapshot()); }

const AbstractionEntry* AbstractionSheetModel::selected_entry() const {
  if (selected_fp_.empty()) return nullptr;
  for (const AbstractionEntry& e : lib_.entries())
    if (key_of(e) == selected_fp_) return &e;
  return nullptr;
}

void AbstractionSheetModel::select(int index) {
  message_.clear();
  const auto& es = lib_.entries();
  if (index < 0 || size_t(index) >= es.size()) {
    selected_fp_.clear();
    name_draft_.clear();
  } else {
    selected_fp_ = key_of(es[size_t(index)]);
    name_draft_ = es[size_t(index)].name;
  }
}

int AbstractionSheetModel::selected() const {
  if (selected_fp_.empty()) return -1;
  const auto& es = lib_.entries();
  for (size_t i = 0; i < es.size(); ++i)
    if (key_of(es[i]) == selected_fp_) return int(i);
  return -1;
}

std::vector<AbstractionSheetModel::Detail> AbstractionSheetModel::details() const {
  std::vector<Detail> d;
  const AbstractionEntry* e = selected_entry();
  if (!e) return d;
  if (!e->fingerprint.empty()) d.push_back({"Fingerprint", short_fingerprint(e->fingerprint)});
  if (e->state != AbstractionEntryState::kDamaged) {
    const auto b = e->buckets();
    d.push_back({"Buckets", "flop " + NumberFormat::thousands(b[0]) + ", turn " + NumberFormat::thousands(b[1]) +
                                ", river " + NumberFormat::thousands(b[2])});
  }
  if (e->preset >= 0) {
    d.push_back({"Settings", "MC9 preset " + gs::api::abstraction_presets()[size_t(e->preset)].id});
  } else if (e->spec) {
    d.push_back({"Settings", "Lloyd updates " + std::to_string(e->spec->lloyd_updates) + ", seed " +
                                 std::to_string(e->spec->seed)});
  } else if (e->state != AbstractionEntryState::kDamaged) {
    d.push_back({"Settings", "not known (imported or built elsewhere)"});
  }
  if (e->file && e->file->complete) {
    const auto& it = e->file->iterations;
    if (it[0] || it[1] || it[2])
      d.push_back({"Lloyd updates used", std::to_string(it[0]) + " / " + std::to_string(it[1]) + " / " +
                                             std::to_string(it[2])});
    d.push_back({"Size", NumberFormat::bytes(e->file->file_bytes)});
  }
  std::string built = !e->built.empty() ? date_of(e->built) : e->file ? date_of_time(e->file->modified) : "";
  if (e->build_seconds > 0) built += (built.empty() ? "" : ", ") + std::string("in ") + live::elapsed(e->build_seconds);
  if (!built.empty()) d.push_back({"Built", built});
  if (e->file) d.push_back({"File", e->file->path});
  switch (e->state) {
    case AbstractionEntryState::kBuilt:
      if (!e->file->full_size) d.push_back({"State", "Test tables: not an abstraction to solve with"});
      break;
    case AbstractionEntryState::kNotBuilt:
      d.push_back({"State", e->spec ? "Not built: Build makes it from its settings" : "Not built"});
      break;
    case AbstractionEntryState::kBuilding:
      // The marker is gsabs's; the app's own preset build keeps it too.
      d.push_back({"State", app_building(*e) ? "Building here" : "A gsabs build is writing it"});
      break;
    case AbstractionEntryState::kDamaged: d.push_back({"State", "Damaged: " + e->file->error}); break;
  }
  return d;
}

bool AbstractionSheetModel::can_rename() const {
  const AbstractionEntry* e = selected_entry();
  return e && e->usable() && !trim(name_draft_).empty() && trim(name_draft_) != e->name;
}

bool AbstractionSheetModel::rename() {
  const AbstractionEntry* e = selected_entry();
  if (!e || !e->usable()) {
    message_ = "Choose an abstraction to rename.";
    return false;
  }
  const std::string fp = e->fingerprint;
  message_ = lib_.rename(fp, name_draft_);
  if (const AbstractionEntry* n = lib_.find(fp)) name_draft_ = n->name;
  return message_.empty();
}

bool AbstractionSheetModel::can_delete() const {
  const AbstractionEntry* e = selected_entry();
  if (!e) return false;
  if (e->state == AbstractionEntryState::kBuilt || e->state == AbstractionEntryState::kDamaged) return true;
  return e->state == AbstractionEntryState::kNotBuilt && e->preset < 0;
}

std::string AbstractionSheetModel::delete_label() const {
  const AbstractionEntry* e = selected_entry();
  if (e && e->state == AbstractionEntryState::kNotBuilt && e->preset < 0) return "Remove";
  return "Delete File";
}

std::string AbstractionSheetModel::delete_question() const {
  const AbstractionEntry* e = selected_entry();
  if (!e) return {};
  if (e->state == AbstractionEntryState::kNotBuilt) return "Remove \"" + e->name + "\" and its settings from the library?";
  if (e->state == AbstractionEntryState::kDamaged) return "Delete the damaged file " + e->file->path + "?";
  std::string q = "Delete the file of \"" + e->name + "\" (" + NumberFormat::bytes(e->file->file_bytes) +
                  ")? Blueprints trained on it cannot browse postflop, and documents that name it cannot solve, "
                  "until it is built again.";
  if (e->spec) q += " Its settings stay in the library, so it can be built again.";
  return q;
}

bool AbstractionSheetModel::delete_selected() {
  const AbstractionEntry* e = selected_entry();
  message_.clear();
  if (!e || !can_delete()) {
    message_ = "Nothing to delete.";
    return false;
  }
  if (e->state == AbstractionEntryState::kNotBuilt) {
    message_ = lib_.forget(e->fingerprint);
    if (message_.empty()) select(-1);
    return message_.empty();
  }
  // The listed file (a damaged one, or the cache's file of the fingerprint).
  std::error_code ec;
  fs::remove(e->file->path, ec);
  if (ec) message_ = "Cannot delete " + e->file->path + ": " + ec.message();
  lib_.refresh();
  return message_.empty();
}

std::string AbstractionSheetModel::reveal_path() const {
  const AbstractionEntry* e = selected_entry();
  if (e && e->file) return e->file->path;
  return lib_.cache_dir().string();
}

bool AbstractionSheetModel::can_build_selected() const {
  const AbstractionEntry* e = selected_entry();
  return e && e->spec && e->state == AbstractionEntryState::kNotBuilt && !builds_.busy();
}

uint64_t AbstractionSheetModel::build_selected() {
  const AbstractionEntry* e = selected_entry();
  message_.clear();
  if (!e || !e->spec) {
    message_ = "Its settings are not known: it cannot be built here.";
    return 0;
  }
  gs::api::AbstractionBuildSpec s = *e->spec;
  s.threads = default_threads();
  if (const auto t = parse_count(texts_[kThreads]); t && *t >= 1 && *t <= 1024) s.threads = int32_t(*t);
  const uint64_t id = builds_.start(s, e->name, &message_);
  return id;
}

bool AbstractionSheetModel::can_use() const { return offer_use_ && use_blocked().empty(); }

std::string AbstractionSheetModel::use_blocked() const {
  if (!offer_use_) return {};
  const AbstractionEntry* e = selected_entry();
  if (!e) return "Choose an abstraction.";
  if (!e->usable() || e->state == AbstractionEntryState::kDamaged) return "A damaged file cannot be used.";
  if (e->test_tables() && !builds_.test_tables()) return "Test tables: an engine cannot solve with them.";
  return {};
}

uint64_t AbstractionSheetModel::import_file(const std::string& path) {
  message_.clear();
  return builds_.import_file(path, lib_.cache_dir().string(), &message_);
}

// ---- New abstraction ----------------------------------------------------------------------------------------

void AbstractionSheetModel::set_texts_from(const gs::api::AbstractionBuildSpec& s) {
  texts_[kFlop] = NumberFormat::thousands(s.buckets[0]);
  texts_[kTurn] = NumberFormat::thousands(s.buckets[1]);
  texts_[kRiver] = NumberFormat::thousands(s.buckets[2]);
  texts_[kUpdates] = std::to_string(s.lloyd_updates);
  texts_[kSeed] = std::to_string(s.seed);
  for (int i = 0; i < kFieldCount; ++i) messages_[size_t(i)] = field_message(i, texts_[size_t(i)]);
}

std::string AbstractionSheetModel::placeholder(int field) const {
  switch (field) {
    case kName: {
      const auto s = spec();
      if (!s) return "A name for the library";
      const std::string p = gs::api::abstraction_spec_preset(*s);
      if (!p.empty())
        for (const auto& pr : gs::api::abstraction_presets())
          if (pr.id == p) return abstraction_preset_title(pr);
      return lib_.unique_name(default_abstraction_name(s->buckets));
    }
    case kThreads: return std::to_string(default_threads());
    default: return {};
  }
}

std::string AbstractionSheetModel::field_message(int field, const std::string& text) const {
  if (field == kName) return trim(text).size() > 80 ? "At most 80 characters." : "";
  if (field == kThreads && trim(text).empty()) return {};
  const auto v = parse_count(text);
  switch (field) {
    case kFlop:
    case kTurn:
    case kRiver:
      if (!v || *v < gs::api::kMinAbstractionBuckets || *v > gs::api::kMaxAbstractionBuckets)
        return "A whole number from 2 to 65,535.";
      return {};
    case kUpdates:
      if (!v || *v < 1 || *v > gs::api::kMaxLloydUpdates) return "A whole number from 1 to 1,000.";
      return {};
    case kSeed:
      if (!v) return "A whole number (0 or more).";
      return {};
    case kThreads:
      if (!v || *v < 1 || *v > 1024) return "A whole number from 1 to 1,024 (empty: " + std::to_string(default_threads()) + ").";
      return {};
    default: return {};
  }
}

void AbstractionSheetModel::edit_field(int field, const std::string& text) {
  if (field < 0 || field >= kFieldCount) return;
  texts_[size_t(field)] = text;
  messages_[size_t(field)] = field_message(field, text);
  message_.clear();
}

std::vector<std::string> AbstractionSheetModel::start_items() const {
  std::vector<std::string> v;
  for (const auto& p : gs::api::abstraction_presets()) v.push_back(abstraction_preset_title(p));
  v.push_back("Custom");
  return v;
}

int AbstractionSheetModel::start_choice() const {
  const auto s = spec();
  const auto presets = gs::api::abstraction_presets();
  if (s) {
    const std::string p = gs::api::abstraction_spec_preset(*s);
    for (size_t i = 0; i < presets.size(); ++i)
      if (presets[i].id == p) return int(i);
  }
  return int(presets.size());
}

void AbstractionSheetModel::start_from(int index) {
  const auto presets = gs::api::abstraction_presets();
  if (index < 0 || size_t(index) >= presets.size()) return;
  gs::api::AbstractionBuildSpec s;
  if (!gs::api::abstraction_spec_of_preset(presets[size_t(index)].id, s)) return;
  set_texts_from(s);
  ++text_rev_;
}

std::optional<gs::api::AbstractionBuildSpec> AbstractionSheetModel::spec() const {
  for (int i = kFlop; i < kFieldCount; ++i)
    if (!field_message(i, texts_[size_t(i)]).empty()) return std::nullopt;
  gs::api::AbstractionBuildSpec s;
  s.buckets = {uint32_t(*parse_count(texts_[kFlop])), uint32_t(*parse_count(texts_[kTurn])),
               uint32_t(*parse_count(texts_[kRiver]))};
  s.lloyd_updates = uint32_t(*parse_count(texts_[kUpdates]));
  s.seed = *parse_count(texts_[kSeed]);
  s.threads = trim(texts_[kThreads]).empty() ? default_threads() : int32_t(*parse_count(texts_[kThreads]));
  return s;
}

std::vector<AbstractionSheetModel::EstimateRow> AbstractionSheetModel::estimate_rows() const {
  const auto s = spec();
  if (!s) return {{"Estimate", "Fix the settings above first.", true}};
  const std::string key = std::to_string(s->buckets[0]) + "/" + std::to_string(s->buckets[1]) + "/" +
                          std::to_string(s->buckets[2]) + "/" + std::to_string(s->lloyd_updates) + "/" +
                          std::to_string(s->threads) + "/" + (store_ ? "s" : "");
  if (key == est_key_) return est_rows_;
  std::vector<EstimateRow> rows;
  const gs::api::AbstractionBuildEstimate e = gs::api::estimate_abstraction_build(*s);
  if (!e.status.ok()) {
    rows.push_back({"Estimate", e.status.message, true});
  } else {
    rows.push_back({"Build time", about_time(e.seconds) + " with " + std::to_string(e.threads) + " threads", false});
    const bool tight = e.available_bytes > 0 && double(e.peak_bytes) > 0.7 * double(e.available_bytes);
    rows.push_back({"Peak memory", "about " + NumberFormat::bytes(e.peak_bytes) +
                                       (tight ? " (more than 70% of the " + NumberFormat::bytes(e.available_bytes) +
                                                    " available now)"
                                              : std::string()),
                    tight});
    rows.push_back({"File", "about " + NumberFormat::bytes(e.file_bytes), false});
    const uint32_t mx = std::max({s->buckets[0], s->buckets[1], s->buckets[2]});
    if (mx > 20000)
      rows.push_back({"Note", "Beyond the measured ladder (20,000 a street): the estimate is an extrapolation.", true});
  }
  if (store_) {
    if (const std::optional<StoreEstimate> st = store_(s->buckets))
      rows.push_back({"Blueprint store", NumberFormat::bytes(st->store_bytes) + " for this spot's postflop (whole job " +
                                             NumberFormat::bytes(st->job_bytes) + ")",
                      false});
  }
  est_key_ = key;
  est_rows_ = rows;
  return rows;
}

std::string AbstractionSheetModel::spec_note() const {
  const auto s = spec();
  if (!s) return {};
  const std::string p = gs::api::abstraction_spec_preset(*s);
  const AbstractionEntry* e = lib_.find_spec(*s);
  std::string note;
  if (!p.empty()) note = "These are the settings of the preset " + p + ".";
  if (e && e->state == AbstractionEntryState::kBuilt)
    note += (note.empty() ? "" : " ") + std::string("Already built as \"") + e->name + "\": use it from the Library.";
  else if (e && !p.empty())
    note += " Building it gives that preset's file.";
  else if (e)
    note += "In the library as \"" + e->name + "\" (not built).";
  return note;
}

std::string AbstractionSheetModel::build_blocked() const {
  const auto s = spec();
  if (!s) return "Fix the settings first.";
  if (builds_.busy()) return "A build is running: one at a time.";
  const AbstractionEntry* e = lib_.find_spec(*s);
  if (e && e->state == AbstractionEntryState::kBuilt) return "Already built.";
  if (e && e->state == AbstractionEntryState::kBuilding) return "gsabs is building it in another process.";
  if (!messages_[kName].empty()) return messages_[kName];
  return {};
}

bool AbstractionSheetModel::can_build() const { return build_blocked().empty(); }

uint64_t AbstractionSheetModel::build() {
  message_.clear();
  if (const std::string why = build_blocked(); !why.empty()) {
    message_ = why;
    return 0;
  }
  const gs::api::AbstractionBuildSpec s = *spec();
  std::string name = trim(texts_[kName]);
  if (name.empty()) name = placeholder(kName);
  return builds_.start(s, name, &message_);
}

// ---- Strip --------------------------------------------------------------------------------------------------

AbstractionSheetModel::Strip AbstractionSheetModel::strip() const {
  Strip st;
  const AbstractionTaskSnapshot s = builds_.snapshot();
  if (s.id == 0) return st;
  st.shown = true;
  st.running = s.running();
  const bool build = s.kind == AbstractionTaskKind::kBuild;
  const std::string what = build ? s.name : fs::path(s.import_path).filename().string();
  st.fraction = s.fraction;
  st.percent = std::to_string(int(s.fraction * 100)) + "%";
  st.elapsed = live::elapsed(s.elapsed_s);
  switch (s.state) {
    case AbstractionTaskState::kRunning:
      st.title = (build ? "Building " : "Importing ") + what;
      st.phase = build ? s.phase_name : "checking the file";
      st.eta = build && s.eta_s >= 0 ? live::elapsed(s.eta_s) + " left" : "";
      st.can_cancel = build;
      break;
    case AbstractionTaskState::kCancelling:
      st.title = "Cancelling " + what;
      st.phase = s.phase_name;
      break;
    case AbstractionTaskState::kDone:
      st.title = (build ? "Built " : "Imported ") + what + " in " + live::elapsed(s.elapsed_s);
      st.phase = short_fingerprint(s.result.fingerprint);
      break;
    case AbstractionTaskState::kCancelled: st.title = "Cancelled: " + what; break;
    case AbstractionTaskState::kFailed:
      st.title = (build ? "Build failed: " : "Import failed: ") + s.status.message;
      st.error = true;
      break;
    case AbstractionTaskState::kNone: st.shown = false; break;
  }
  return st;
}

}  // namespace gs::app
