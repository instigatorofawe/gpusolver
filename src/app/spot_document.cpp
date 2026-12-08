#include "app/spot_document.hpp"

#include "app/preflop.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <nlohmann/json.hpp>
#include <random>
#include <system_error>

#include "app/file_io.hpp"

namespace gs::app {

using gs::api::Code;
using gs::api::Status;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr std::array<std::string_view, 4> kSaveModes = {"full", "standard", "no_rivers", "no_turns"};
constexpr std::array<std::string_view, 3> kPerf = {"background", "balanced", "max"};

Status fail(Code c, std::string msg, std::string loc = {}) { return {c, std::move(msg), std::move(loc)}; }

// The minimal S3 spot of default_spot_document() when no template is at hand (gui.md §2.2 New Spot).
constexpr const char* kFallbackSpot = R"({"schema":"gs.spot/2",
 "game":{"variant":"nlhe","bb":10,"rake":{"pct":0,"cap":null},"chip_unit":1},
 "seats":[{"id":"BB","stack":975,"committed":27.5,
           "range":"99-22,AJs-A2s,AJo-A8o,KJs-K2s,KJo-K9o,QJs-Q4s,Q9o+,J6s+,J9o+,T6s+,T9o,96s+,98o,85s+,75s+,64s+,53s+,43s"},
          {"id":"BTN","stack":975,"committed":27.5,
           "range":"22+,A2s+,A2o+,K2s+,K8o+,Q5s+,Q9o+,J7s+,J9o+,T7s+,T9o,96s+,86s+,75s+,64s+,54s"}],
 "start":{"street":"flop","board":"QsJh2h","pot":55},
 "tree":{"kind":"sizes","syntax":"pio","sizes":{
   "flop":[{"seat":"BB","bet":"33","raise":""},{"seat":"BTN","bet":"33","raise":""}],
   "turn":[{"seat":"BB","bet":"75","raise":"3x"},{"seat":"BTN","bet":"75","raise":"3x"}],
   "river":[{"seat":"BB","bet":"75","raise":"3x"},{"seat":"BTN","bet":"75","raise":"3x"}],
   "donk":{"turn":"","river":""}},
  "add_allin_spr":1.5,"force_allin_spr":0.15,"merging":0.1,"cap_mode":"nl","dont_3bet":false,
  "force_flop":"none","edits":[]}})";

std::string random_id() {
  static std::mt19937_64 rng{std::random_device{}()};
  char buf[17];
  std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(rng()));
  return buf;
}

int64_t unix_now() {
  return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}

}  // namespace

std::string_view save_mode_name(gs::api::SaveMode m) {
  return size_t(m) < kSaveModes.size() ? kSaveModes[size_t(m)] : "standard";
}
std::optional<gs::api::SaveMode> save_mode_from_name(std::string_view s) {
  for (size_t i = 0; i < kSaveModes.size(); ++i)
    if (kSaveModes[i] == s) return gs::api::SaveMode(i);
  return std::nullopt;
}
std::string_view perf_name(gs::api::Performance p) { return size_t(p) < kPerf.size() ? kPerf[size_t(p)] : "balanced"; }
std::optional<gs::api::Performance> perf_from_name(std::string_view s) {
  for (size_t i = 0; i < kPerf.size(); ++i)
    if (kPerf[i] == s) return gs::api::Performance(i);
  return std::nullopt;
}

bool SpotDocument::operator==(const SpotDocument& o) const {
  // Spots compare as JSON values (formatting differences do not count).
  if (name != o.name || engine != o.engine || solutions != o.solutions || last_path != o.last_path ||
      view != o.view)
    return false;
  if (targets.has_value() != o.targets.has_value()) return false;
  if (targets && (targets->target_metric != o.targets->target_metric ||
                  targets->max_iterations != o.targets->max_iterations ||
                  targets->max_seconds != o.targets->max_seconds ||
                  targets->target_seat != o.targets->target_seat))
    return false;
  if (spot_json == o.spot_json) return true;
  const json a = json::parse(spot_json, nullptr, false), b = json::parse(o.spot_json, nullptr, false);
  return !a.is_discarded() && a == b;
}

std::optional<SpotDocument> SpotDocument::parse(const std::string& text, Status* error) {
  auto set = [&](Status s) {
    if (error) *error = std::move(s);
    return std::nullopt;
  };
  const json j = json::parse(text, nullptr, false);
  if (j.is_discarded() || !j.is_object()) return set(fail(Code::kParseError, "not a JSON object"));
  SpotDocument d;
  const std::string schema = j.value("schema", "");
  if (schema == "gs.spot/2") {  // a bare spot (File ▸ Open of a .json spot)
    d.spot_json = j.dump();
    if (error) *error = {};
    return d;
  }
  // gs.spot/1 and gs.spotdoc/1 were deleted without a converter (preflop_scope.md §9.1 #8): say so plainly.
  std::string inner;
  if (const auto sp = j.find("spot"); sp != j.end() && sp->is_object()) inner = sp->value("schema", "");
  if (schema == "gs.spot/1" || schema == "gs.spotdoc/1" || inner == "gs.spot/1")
    return set(fail(Code::kFormat, std::string(kLegacySpotFileMessage), "/schema"));
  if (schema != "gs.spotdoc/2")
    return set(fail(Code::kFormat, "not a gs.spotdoc/2 document (schema \"" + schema + "\")", "/schema"));
  const auto spot = j.find("spot");
  if (spot == j.end() || !spot->is_object()) return set(fail(Code::kFormat, "missing spot", "/spot"));
  d.spot_json = spot->dump();
  try {
    if (const auto n = j.find("name"); n != j.end() && n->is_string()) d.name = *n;
    if (const auto e = j.find("engine"); e != j.end() && e->is_object()) {
      Engine en;
      en.engine_id = e->value("engine_id", en.engine_id);
      en.threads = std::max<int32_t>(0, e->value("threads", 0));
      if (const auto p = perf_from_name(e->value("perf", std::string()))) en.perf = *p;
      if (const auto o = e->find("options"); o != e->end() && o->is_object()) en.options_json = o->dump();
      d.engine = en;
    }
    if (const auto t = j.find("targets"); t != j.end() && t->is_object()) {
      gs::api::Targets tg;
      // Absent = the engine's default (gs.spotdoc/2): 0.3 % pot for HU spots, none for preflop spots (MC7).
      if (is_preflop_spot(d.spot_json)) tg.target_metric = 0;
      tg.target_metric = t->value("target_metric", tg.target_metric);
      tg.max_iterations = t->value("max_iterations", tg.max_iterations);
      tg.max_seconds = t->value("max_seconds", tg.max_seconds);
      tg.target_seat = t->value("target_seat", tg.target_seat);
      d.targets = tg;
    }
    if (const auto s = j.find("solutions"); s != j.end() && s->is_array()) {
      for (const auto& x : *s) {
        if (!x.is_object()) continue;
        SavedSolution sol;
        sol.file = x.value("file", "");
        sol.solution_id = x.value("solution_id", "");
        if (const auto m = save_mode_from_name(x.value("mode", std::string()))) sol.mode = *m;
        if (const auto m = x.find("metric"); m != x.end() && m->is_number()) sol.metric = m->get<double>();
        if (!sol.file.empty()) d.solutions.push_back(std::move(sol));
      }
    }
    if (const auto u = j.find("ui"); u != j.end() && u->is_object()) {
      d.last_path = u->value("last_path", "");
      d.view = u->value("view", "");
    }
  } catch (const json::exception& e) {
    return set(fail(Code::kFormat, std::string("bad gs.spotdoc/2 field: ") + e.what()));
  }
  if (error) *error = {};
  return d;
}

std::string SpotDocument::to_json() const {
  json j = json::object();
  j["schema"] = "gs.spotdoc/2";
  if (!name.empty()) j["name"] = name;
  j["spot"] = json::parse(spot_json.empty() ? "{}" : spot_json, nullptr, false);
  if (j["spot"].is_discarded()) j["spot"] = json::object();
  if (engine) {
    json o = json::parse(engine->options_json, nullptr, false);
    if (!o.is_object()) o = json::object();
    j["engine"] = {{"engine_id", engine->engine_id},
                   {"threads", engine->threads},
                   {"perf", perf_name(engine->perf)},
                   {"options", o}};
  }
  if (targets) {
    json tj = {{"target_metric", targets->target_metric},
               {"max_iterations", targets->max_iterations},
               {"max_seconds", targets->max_seconds}};
    if (targets->target_seat >= 0) tj["target_seat"] = targets->target_seat;
    j["targets"] = std::move(tj);
  }
  json sols = json::array();
  for (const auto& s : solutions) {
    json x = {{"file", s.file}, {"solution_id", s.solution_id}, {"mode", save_mode_name(s.mode)}};
    if (s.metric) x["metric"] = *s.metric;
    sols.push_back(std::move(x));
  }
  j["solutions"] = std::move(sols);
  if (!last_path.empty() || !view.empty()) {
    json u = json::object();
    if (!last_path.empty()) u["last_path"] = last_path;
    if (!view.empty()) u["view"] = view;
    j["ui"] = std::move(u);
  }
  return j.dump(2) + "\n";
}

gs::api::EngineOptions SpotDocument::engine_options(const gs::api::EngineOptions& fallback) const {
  if (!engine) return fallback;
  gs::api::EngineOptions o = fallback;
  o.engine_id = engine->engine_id;
  o.threads = engine->threads;
  o.perf = engine->perf;
  // Engine-specific keys of the document win; the fallback's keys the document does not set stay.
  json merged = json::parse(fallback.engine_json.empty() ? "{}" : fallback.engine_json, nullptr, false);
  if (!merged.is_object()) merged = json::object();
  const json mine = json::parse(engine->options_json, nullptr, false);
  if (mine.is_object())
    for (const auto& [k, v] : mine.items()) merged[k] = v;
  o.engine_json = merged.dump();
  return o;
}

gs::api::Targets SpotDocument::effective_targets(const gs::api::Targets& fallback) const {
  return targets ? *targets : fallback;
}

std::string SpotDocument::board() const {
  const json j = json::parse(spot_json, nullptr, false);
  if (!j.is_object()) return {};
  const auto s = j.find("start");
  if (s == j.end() || !s->is_object()) return {};
  const auto b = s->find("board");
  return b != s->end() && b->is_string() ? b->get<std::string>() : std::string();
}

std::string SpotDocument::title() const {
  if (!name.empty()) return name;
  const std::string b = board();
  return b.empty() ? "Untitled" : b;
}

std::optional<SpotDocument> load_spot_document(const fs::path& file, Status* error) {
  std::string err;
  const auto text = read_file(file, &err);
  if (!text) {
    if (error) *error = fail(Code::kIo, err);
    return std::nullopt;
  }
  return SpotDocument::parse(*text, error);
}

Status save_spot_document(const SpotDocument& doc, const fs::path& file) {
  std::string err;
  if (!write_file_atomic(file, doc.to_json(), &err)) return fail(Code::kIo, err);
  return {};
}

std::string solution_file_ref(const fs::path& document, const fs::path& solution) {
  if (document.empty()) return solution.string();
  std::error_code ec;
  const fs::path dir = fs::absolute(document, ec).parent_path().lexically_normal();
  const fs::path sol = fs::absolute(solution, ec).lexically_normal();
  const fs::path rel = sol.lexically_relative(dir);
  if (!rel.empty() && *rel.begin() != "..") return rel.generic_string();
  return sol.string();
}

fs::path resolve_solution_file(const fs::path& document, const std::string& ref) {
  const fs::path p(ref);
  if (p.is_absolute() || document.empty()) return p;
  return (document.parent_path() / p).lexically_normal();
}

SpotDocument default_spot_document(const fs::path& templates_dir) {
  if (!templates_dir.empty())
    if (auto d = load_spot_document(templates_dir / "S3_QsJh2h.ispot")) {
      d->solutions.clear();
      d->last_path.clear();
      return *d;
    }
  SpotDocument d;
  d.name = "New spot";
  d.spot_json = json::parse(kFallbackSpot).dump();
  return d;
}

std::vector<RecoveryEntry> list_recoveries(const fs::path& dir) {
  std::vector<RecoveryEntry> out;
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    const fs::path p = it->path();
    if (p.extension() != ".ispot") continue;
    RecoveryEntry e;
    e.id = p.stem().string();
    e.copy = p;
    if (const auto note = read_file(fs::path(p).replace_extension(".json"))) {
      const json j = json::parse(*note, nullptr, false);
      if (j.is_object()) {
        e.original = j.value("file", "");
        e.saved_at = j.value("saved_at", int64_t(0));
      }
    }
    out.push_back(std::move(e));
  }
  std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.saved_at > b.saved_at; });
  return out;
}

void discard_recovery(const RecoveryEntry& e) {
  std::error_code ec;
  fs::remove(e.copy, ec);
  fs::remove(fs::path(e.copy).replace_extension(".json"), ec);
}

// ---------------------------------------------------------------------------------------------------------
// DocumentModel
// ---------------------------------------------------------------------------------------------------------

DocumentModel::DocumentModel(SpotDocument doc, fs::path file)
    : doc_(std::move(doc)), file_(std::move(file)), recovery_id_(random_id()) {}

DocumentModel::~DocumentModel() {
  // A clean document needs no recovery copy; an edited one keeps it (the app asks about unsaved edits before
  // a window closes, so a copy left behind means a crash or a forced quit).
  if (!edited()) discard_recovery();
}

std::string DocumentModel::display_name() const {
  return file_.empty() ? doc_.title() : file_.stem().string();
}

std::string DocumentModel::window_title() const { return display_name() + (edited() ? " - Edited" : ""); }

void DocumentModel::replace(const SpotDocument& d) {
  const bool spot_changed = d.spot_json != doc_.spot_json;
  doc_ = d;
  if (spot_changed) ++spot_rev_;
  if (!edited()) dirty_since_ = {};
  else if (dirty_since_ == std::chrono::steady_clock::time_point{})
    dirty_since_ = std::chrono::steady_clock::now();
  if (on_changed) on_changed(spot_changed);
}

bool DocumentModel::update(const std::string& label, const std::function<void(SpotDocument&)>& change) {
  SpotDocument after = doc_;
  change(after);
  if (after == doc_) return false;
  const SpotDocument before = doc_;
  // Undo / redo restore the edited content only: the UI state and the solution list stay as they are now.
  const auto restore = [this](SpotDocument d) {
    d.last_path = doc_.last_path;
    d.view = doc_.view;
    d.solutions = doc_.solutions;
    replace(d);
  };
  undo_.push(label, [restore, before] { restore(before); }, [restore, after] { restore(after); });
  replace(after);
  return true;
}

void DocumentModel::set_ui_state(const std::string& last_path, const std::string& view) {
  if (doc_.last_path == last_path && doc_.view == view) return;
  doc_.last_path = last_path;
  doc_.view = view;
  if (on_changed) on_changed(false);
}

void DocumentModel::add_solution(const SavedSolution& s) {
  SavedSolution r = s;
  if (!file_.empty()) r.file = solution_file_ref(file_, s.file);
  std::erase_if(doc_.solutions, [&](const SavedSolution& x) { return x.solution_id == r.solution_id; });
  doc_.solutions.push_back(std::move(r));
  if (!file_.empty() && !edited()) {
    SpotDocument d = doc_;
    if (save_spot_document(d, file_).ok()) undo_.mark_clean();
  }
  if (on_changed) on_changed(false);
}

void DocumentModel::reset(SpotDocument doc, fs::path file) {
  discard_recovery();
  const bool spot_changed = doc.spot_json != doc_.spot_json;
  doc_ = std::move(doc);
  file_ = std::move(file);
  undo_.clear();
  undo_.mark_clean();
  dirty_since_ = {};
  if (spot_changed) ++spot_rev_;
  if (on_changed) on_changed(spot_changed);
}

bool DocumentModel::undo() { return undo_.undo(); }
bool DocumentModel::redo() { return undo_.redo(); }

bool DocumentModel::edited() const { return !undo_.is_clean(); }

Status DocumentModel::save() {
  if (file_.empty()) return fail(Code::kInvalidArgument, "the document has no file: use Save As");
  return save_as(file_);
}

Status DocumentModel::save_as(const fs::path& file) {
  // Solution references stay valid: absolute ones as they are, relative ones re-based on the new folder.
  SpotDocument d = doc_;
  if (!file_.empty() && file.parent_path() != file_.parent_path())
    for (auto& s : d.solutions) s.file = solution_file_ref(file, resolve_solution_file(file_, s.file));
  if (Status st = save_spot_document(d, file); !st.ok()) return st;
  doc_ = std::move(d);
  file_ = file;
  undo_.mark_clean();
  dirty_since_ = {};
  discard_recovery();
  if (on_changed) on_changed(false);
  return {};
}

bool DocumentModel::autosave_due(std::chrono::steady_clock::time_point now, std::chrono::seconds interval) const {
  return edited() && undo_.revision() != autosaved_revision_ &&
         dirty_since_ != std::chrono::steady_clock::time_point{} && now - dirty_since_ >= interval;
}

Status DocumentModel::autosave(const fs::path& recovery_dir, std::chrono::steady_clock::time_point now) {
  const fs::path copy = recovery_dir / (recovery_id_ + ".ispot");
  if (Status st = save_spot_document(doc_, copy); !st.ok()) return st;
  const json note = {{"file", file_.string()}, {"saved_at", unix_now()}};
  std::string err;
  if (!write_file_atomic(fs::path(copy).replace_extension(".json"), note.dump(2) + "\n", &err))
    return fail(Code::kIo, err);
  recovery_dir_ = recovery_dir;
  autosaved_revision_ = undo_.revision();
  dirty_since_ = now;  // the next copy after another interval of edits
  return {};
}

void DocumentModel::discard_recovery() {
  if (recovery_dir_.empty()) return;
  RecoveryEntry e;
  e.copy = recovery_dir_ / (recovery_id_ + ".ispot");
  gs::app::discard_recovery(e);
  recovery_dir_.clear();
}

}  // namespace gs::app
