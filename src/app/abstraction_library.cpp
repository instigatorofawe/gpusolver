#include "app/abstraction_library.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <nlohmann/json.hpp>
#include <system_error>

#include "app/file_io.hpp"
#include "app/format.hpp"
#include "app/preflop.hpp"

namespace gs::app {

using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr const char* kSchema = "isolver.abstractions/1";
const char* const kStreets[] = {"flop", "turn", "river"};

const json* member_of(const json& o, const char* k) {
  if (!o.is_object()) return nullptr;
  const auto it = o.find(k);
  return it == o.end() || it->is_null() ? nullptr : &*it;
}

std::string lower(std::string_view s) {
  std::string o(s);
  for (char& c : o) c = char(std::tolower(static_cast<unsigned char>(c)));
  return o;
}

// "sha256:<64 lowercase hex>" from that or bare hex; "" for anything else.
std::string canon_fp(std::string_view f) {
  if (f.starts_with("sha256:")) f.remove_prefix(7);
  if (f.size() != 64) return {};
  std::string o = "sha256:";
  for (char c : f) {
    const char l = char(std::tolower(static_cast<unsigned char>(c)));
    if (!std::isxdigit(static_cast<unsigned char>(l))) return {};
    o += l;
  }
  return o;
}

json spec_json(const gs::api::AbstractionBuildSpec& s) {
  return {{"buckets", {s.buckets[0], s.buckets[1], s.buckets[2]}},
          {"lloyd_updates", s.lloyd_updates},
          {"seed", std::to_string(s.seed)}};
}

std::optional<gs::api::AbstractionBuildSpec> spec_of(const json& j) {
  if (!j.is_object()) return std::nullopt;
  gs::api::AbstractionBuildSpec s;
  const json* b = member_of(j, "buckets");
  if (!b || !b->is_array() || b->size() != 3) return std::nullopt;
  for (size_t i = 0; i < 3; ++i) {
    if (!(*b)[i].is_number_unsigned()) return std::nullopt;
    s.buckets[i] = (*b)[i].get<uint32_t>();
  }
  if (const json* u = member_of(j, "lloyd_updates"); u && u->is_number_unsigned()) s.lloyd_updates = u->get<uint32_t>();
  if (const json* sd = member_of(j, "seed"); sd && sd->is_string()) {
    try {
      size_t pos = 0;
      s.seed = std::stoull(sd->get<std::string>(), &pos);
      if (pos != sd->get<std::string>().size()) return std::nullopt;
    } catch (...) {
      return std::nullopt;
    }
  }
  if (!gs::api::check_abstraction_spec(s).ok()) return std::nullopt;
  return s;
}

bool same_spec(const gs::api::AbstractionBuildSpec& a, const gs::api::AbstractionBuildSpec& b) {
  return a.buckets == b.buckets && a.lloyd_updates == b.lloyd_updates && a.seed == b.seed;
}

// The settings a file's header gives (its preset's, or its buckets, Lloyd limit and seed).
std::optional<gs::api::AbstractionBuildSpec> spec_of_file(const gs::api::AbstractionFileInfo& f) {
  if (!f.complete) return std::nullopt;
  gs::api::AbstractionBuildSpec s;
  if (!f.preset.empty() && f.preset != "custom" && gs::api::abstraction_spec_of_preset(f.preset, s)) return s;
  s.buckets = f.buckets;
  if (f.lloyd_updates) s.lloyd_updates = f.lloyd_updates;
  if (!f.seed.empty()) {
    try {
      s.seed = std::stoull(f.seed);
    } catch (...) {
      return std::nullopt;
    }
  }
  if (!gs::api::check_abstraction_spec(s).ok()) return std::nullopt;
  return s;
}

int64_t mtime_of(const fs::path& p) {
  std::error_code ec;
  const auto t = fs::last_write_time(p, ec);
  return ec ? 0 : int64_t(t.time_since_epoch().count());
}

}  // namespace

std::array<uint32_t, 3> AbstractionEntry::buckets() const {
  if (file && file->complete) return file->buckets;
  if (spec) return spec->buckets;
  return {0, 0, 0};
}

std::string abstraction_buckets_text(const std::array<uint32_t, 3>& b) {
  if (b[0] == b[1] && b[1] == b[2]) return NumberFormat::thousands(int64_t(b[0])) + " a street";
  return NumberFormat::thousands(int64_t(b[0])) + " / " + NumberFormat::thousands(int64_t(b[1])) + " / " +
         NumberFormat::thousands(int64_t(b[2]));
}

std::string default_abstraction_name(const std::array<uint32_t, 3>& b) {
  return "Custom " + (b[0] == b[1] && b[1] == b[2] ? NumberFormat::thousands(int64_t(b[0])) + " a street"
                                                   : abstraction_buckets_text(b));
}

std::string with_abstraction(std::string_view options_json, const std::string& fingerprint,
                             const std::array<uint32_t, 3>& buckets) {
  const std::string fp = canon_fp(fingerprint);
  if (fp.empty()) return std::string(options_json);
  json o = json::parse(options_json.empty() ? std::string_view("{}") : options_json, nullptr, false);
  if (!o.is_object()) o = json::object();
  o["abstraction"] = {{"fingerprint", fp}, {"file_hint", fp.substr(7) + ".gsabs"}};
  o["buckets"] = {{"flop", buckets[0]}, {"turn", buckets[1]}, {"river", buckets[2]}};
  return o.dump();
}

AbstractionLibrary::AbstractionLibrary(fs::path file, fs::path cache_dir)
    : file_(std::move(file)), cache_dir_(std::move(cache_dir)) {
  rebuild();
}

fs::path AbstractionLibrary::cache_dir() const {
  return cache_dir_.empty() ? fs::path(gs::api::abstraction_cache_folder()) : cache_dir_;
}

bool AbstractionLibrary::load(std::string* error) {
  records_.clear();
  kept_.clear();
  unreadable_ = false;
  std::error_code ec;
  if (file_.empty() || !fs::exists(file_, ec)) {
    rebuild();
    return true;
  }
  std::string why;
  const std::optional<std::string> text = read_file(file_, &why);
  json j;
  if (text) {
    j = json::parse(*text, nullptr, false);
    if (j.is_discarded() || !j.is_object())
      why = "not JSON";
    else if (!member_of(j, "schema") || !j["schema"].is_string() || j["schema"].get<std::string>() != kSchema)
      why = std::string("not an ") + kSchema + " file";
  }
  const json* entries = text && why.empty() ? member_of(j, "entries") : nullptr;
  if (!text || !why.empty() || (entries && !entries->is_array())) {
    unreadable_ = true;
    if (why.empty()) why = "\"entries\" is not a list";
    if (error)
      *error = why + ". " + file_.filename().string() + " is kept as it is; the next change first renames it to " +
               file_.stem().string() + ".unreadable" + file_.extension().string();
    rebuild();
    return false;
  }
  int skipped = 0;
  if (entries)
    for (const json& e : *entries) {
      Record r;
      const json* fp = member_of(e, "fingerprint");
      const json* nm = member_of(e, "name");
      if (fp && fp->is_string()) r.fingerprint = canon_fp(fp->get<std::string>());
      if (nm && nm->is_string()) r.name = nm->get<std::string>();
      bool ok = !r.fingerprint.empty() && !r.name.empty() && !record_of(r.fingerprint);
      if (ok)
        for (const Record& o : records_) ok = ok && lower(o.name) != lower(r.name);
      if (const json* sp = member_of(e, "spec")) {
        r.spec = spec_of(*sp);
        ok = ok && r.spec.has_value();
      }
      if (const json* b = member_of(e, "built"); b && b->is_string()) r.built = b->get<std::string>();
      if (const json* s = member_of(e, "seconds"); s && s->is_number()) r.seconds = s->get<double>();
      if (!ok) {
        kept_.push_back(e.dump());
        ++skipped;
        continue;
      }
      records_.push_back(std::move(r));
    }
  rebuild();
  if (skipped > 0 && error)
    *error = std::to_string(skipped) + " abstraction name(s) could not be read: not listed, but kept in the file";
  return true;
}

bool AbstractionLibrary::save(std::string* error, std::string* note) {
  if (file_.empty()) return true;
  std::error_code ec;
  fs::create_directories(file_.parent_path(), ec);
  if (unreadable_ && fs::exists(file_, ec)) {
    fs::path bak;
    for (int i = 1;; ++i) {
      bak = file_.parent_path() / (file_.stem().string() + ".unreadable" + (i == 1 ? "" : "-" + std::to_string(i)) +
                                   file_.extension().string());
      if (!fs::exists(bak, ec)) break;
    }
    fs::rename(file_, bak, ec);
    if (ec) {
      if (error) *error = file_.filename().string() + " could not be read or moved aside: not saved";
      return false;
    }
    if (note) *note = "the unreadable " + file_.filename().string() + " was kept as " + bak.filename().string();
  }
  unreadable_ = false;
  return write_file_atomic(file_, to_json(), error);
}

std::string AbstractionLibrary::to_json() const {
  json a = json::array();
  for (const Record& r : records_) {
    json e = {{"fingerprint", r.fingerprint}, {"name", r.name}};
    if (r.spec) e["spec"] = spec_json(*r.spec);
    if (!r.built.empty()) e["built"] = r.built;
    if (r.seconds > 0) e["seconds"] = r.seconds;
    a.push_back(std::move(e));
  }
  for (const std::string& k : kept_) {
    json e = json::parse(k, nullptr, false);
    if (!e.is_discarded()) a.push_back(std::move(e));
  }
  return json{{"schema", kSchema}, {"entries", a}}.dump(1);
}

const AbstractionLibrary::Record* AbstractionLibrary::record_of(std::string_view fingerprint) const {
  const std::string fp = canon_fp(fingerprint);
  for (const Record& r : records_)
    if (!fp.empty() && r.fingerprint == fp) return &r;
  return nullptr;
}

AbstractionLibrary::Record* AbstractionLibrary::record_of(std::string_view fingerprint) {
  return const_cast<Record*>(static_cast<const AbstractionLibrary*>(this)->record_of(fingerprint));
}

void AbstractionLibrary::refresh() {
  const fs::path dir = cache_dir();
  std::error_code ec;
  std::map<std::string, Cached> next;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code e2;
    if (it->path().extension() != ".gsabs" || !it->is_regular_file(e2)) continue;
    const std::string key = it->path().string();
    const uint64_t size = it->file_size(e2);
    const int64_t mt = mtime_of(it->path());
    const auto old = files_.find(key);
    if (old != files_.end() && old->second.size == size && old->second.mtime == mt) {
      next[key] = old->second;
    } else {
      next[key] = Cached{size, mt, gs::api::read_abstraction_file(key)};
    }
  }
  files_ = std::move(next);
  // Markers of `gsabs build --preset` (UA3), fresh for kAbstractionBuildFreshSeconds.
  building_presets_.clear();
  for (const auto& p : gs::api::abstraction_presets()) {
    const fs::path m = dir / (p.id + ".gsabs-building");
    const auto t = fs::last_write_time(m, ec);
    if (!ec && fs::file_time_type::clock::now() - t < std::chrono::seconds(gs::api::kAbstractionBuildFreshSeconds))
      building_presets_.push_back(p.id);
  }
  rebuild();
}

void AbstractionLibrary::rebuild() {
  std::vector<AbstractionEntry> out;
  const auto presets = gs::api::abstraction_presets();
  // The cache's files by fingerprint (the cache's own naming first, when two files hold one fingerprint).
  std::map<std::string, const gs::api::AbstractionFileInfo*> by_fp;
  std::vector<const gs::api::AbstractionFileInfo*> damaged;
  for (const auto& [path, c] : files_) {
    if (!c.info.complete) {
      damaged.push_back(&c.info);
      continue;
    }
    auto& slot = by_fp[c.info.fingerprint];
    if (!slot || (!slot->named_by_fingerprint && c.info.named_by_fingerprint)) slot = &c.info;
  }
  auto finish = [&](AbstractionEntry& e) {
    if (const Record* r = record_of(e.fingerprint)) {
      e.recorded = true;
      if (!r->name.empty()) e.name = r->name;
      if (r->spec && !e.spec) e.spec = r->spec;
      e.built = r->built;
      e.build_seconds = r->seconds;
    }
    if (const auto it = by_fp.find(e.fingerprint); it != by_fp.end()) {
      e.file = *it->second;
      e.state = AbstractionEntryState::kBuilt;
      if (e.built.empty()) e.built = it->second->created;
      if (!e.spec) e.spec = spec_of_file(*it->second);
    }
  };
  for (size_t i = 0; i < presets.size(); ++i) {
    AbstractionEntry e;
    e.preset = int(i);
    e.fingerprint = presets[i].fingerprint;
    e.name = abstraction_preset_title(presets[i]);
    gs::api::AbstractionBuildSpec s;
    if (gs::api::abstraction_spec_of_preset(presets[i].id, s)) e.spec = s;
    finish(e);
    if (e.state != AbstractionEntryState::kBuilt &&
        std::find(building_presets_.begin(), building_presets_.end(), presets[i].id) != building_presets_.end())
      e.state = AbstractionEntryState::kBuilding;
    out.push_back(std::move(e));
  }
  std::vector<AbstractionEntry> others;
  auto is_preset = [&](const std::string& fp) {
    for (const auto& p : presets)
      if (p.fingerprint == fp) return true;
    return false;
  };
  for (const auto& [fp, info] : by_fp) {
    if (is_preset(fp)) continue;
    AbstractionEntry e;
    e.fingerprint = fp;
    e.spec = spec_of_file(*info);
    e.name = info->preset.empty() || info->preset == "custom"
                 ? default_abstraction_name(info->buckets)
                 : info->preset + " (" + abstraction_buckets_text(info->buckets) + ")";
    finish(e);
    others.push_back(std::move(e));
  }
  for (const Record& r : records_) {
    if (is_preset(r.fingerprint) || by_fp.count(r.fingerprint)) continue;
    AbstractionEntry e;
    e.fingerprint = r.fingerprint;
    e.name = r.name;
    finish(e);
    others.push_back(std::move(e));
  }
  for (const auto* d : damaged) {
    AbstractionEntry e;
    e.name = fs::path(d->path).filename().string();
    e.file = *d;
    e.state = AbstractionEntryState::kDamaged;
    others.push_back(std::move(e));
  }
  // Default names that collide get "(2)", ... (the user's names are unique already).
  std::vector<std::string> taken;
  for (const AbstractionEntry& e : out) taken.push_back(lower(e.name));
  for (const AbstractionEntry& e : others)
    if (e.recorded) taken.push_back(lower(e.name));
  for (AbstractionEntry& e : others) {
    if (e.recorded) continue;
    const std::string base = e.name;
    std::string name = base;
    for (int n = 2; std::find(taken.begin(), taken.end(), lower(name)) != taken.end(); ++n)
      name = base + " (" + std::to_string(n) + ")";
    e.name = name;
    taken.push_back(lower(name));
  }
  std::stable_sort(others.begin(), others.end(),
                   [](const AbstractionEntry& a, const AbstractionEntry& b) { return lower(a.name) < lower(b.name); });
  for (AbstractionEntry& e : others) out.push_back(std::move(e));
  // The revision moves only when something shown changed.
  std::string key;
  for (const AbstractionEntry& e : out) {
    key += e.name + '|' + e.fingerprint + '|' + std::to_string(int(e.state)) + '|' +
           (e.file ? std::to_string(e.file->file_bytes) + e.file->error : std::string()) + '|' +
           (e.spec ? spec_json(*e.spec).dump() : std::string()) + '\n';
  }
  if (key != listed_key_) {
    listed_key_ = key;
    ++revision_;
  }
  entries_ = std::move(out);
}

const AbstractionEntry* AbstractionLibrary::find(std::string_view fingerprint) const {
  const int i = index_of(fingerprint);
  return i < 0 ? nullptr : &entries_[size_t(i)];
}

int AbstractionLibrary::index_of(std::string_view fingerprint) const {
  const std::string fp = canon_fp(fingerprint);
  if (fp.empty()) return -1;
  for (size_t i = 0; i < entries_.size(); ++i)
    if (entries_[i].fingerprint == fp) return int(i);
  return -1;
}

const AbstractionEntry* AbstractionLibrary::find_spec(const gs::api::AbstractionBuildSpec& spec) const {
  for (const AbstractionEntry& e : entries_)
    if (e.spec && same_spec(*e.spec, spec)) return &e;
  return nullptr;
}

std::string AbstractionLibrary::unique_name(const std::string& base, std::string_view except_fingerprint) const {
  const std::string except = canon_fp(except_fingerprint);
  std::string name = base;
  for (int n = 2;; ++n) {
    bool taken = false;
    for (const AbstractionEntry& e : entries_)
      taken = taken || ((except.empty() || e.fingerprint != except) && lower(e.name) == lower(name));
    if (!taken) return name;
    name = base + " (" + std::to_string(n) + ")";
  }
}

std::string AbstractionLibrary::rename(std::string_view fingerprint, const std::string& name) {
  const std::string fp = canon_fp(fingerprint);
  const AbstractionEntry* e = find(fp);
  if (!e) return "This abstraction is not in the library.";
  std::string n = name;
  while (!n.empty() && std::isspace(static_cast<unsigned char>(n.back()))) n.pop_back();
  while (!n.empty() && std::isspace(static_cast<unsigned char>(n.front()))) n.erase(n.begin());
  if (n.empty()) return "A name is needed.";
  if (n.size() > 80) return "Names have at most 80 characters.";
  for (const AbstractionEntry& o : entries_)
    if (o.fingerprint != fp && lower(o.name) == lower(n)) return "Another abstraction is named \"" + o.name + "\".";
  if (n == e->name) return {};
  if (Record* r = record_of(fp)) {
    r->name = n;
  } else {
    Record rec;
    rec.fingerprint = fp;
    rec.name = n;
    rec.spec = e->spec;
    records_.push_back(rec);
  }
  std::string err;
  rebuild();
  if (!save(&err)) return "Renamed, but the library could not be saved: " + err;
  return {};
}

std::string AbstractionLibrary::forget(std::string_view fingerprint) {
  const AbstractionEntry* e = find(fingerprint);
  if (!e) return "This abstraction is not in the library.";
  if (e->preset >= 0) return "Presets stay in the library.";
  if (e->state == AbstractionEntryState::kBuilt) return "Delete its file first.";
  const std::string fp = e->fingerprint;
  records_.erase(std::remove_if(records_.begin(), records_.end(), [&](const Record& r) { return r.fingerprint == fp; }),
                 records_.end());
  std::string err;
  rebuild();
  if (!save(&err)) return "Removed, but the library could not be saved: " + err;
  return {};
}

void AbstractionLibrary::record(const gs::api::AbstractionFileInfo& info,
                                const std::optional<gs::api::AbstractionBuildSpec>& spec, const std::string& name,
                                double seconds) {
  const std::string fp = canon_fp(info.fingerprint);
  if (fp.empty()) return;
  refresh();
  Record* r = record_of(fp);
  const AbstractionEntry* e = find(fp);
  if (!r) {
    Record rec;
    rec.fingerprint = fp;
    std::string base = name;
    if (base.empty()) base = e ? e->name : default_abstraction_name(info.buckets);
    rec.name = unique_name(base, fp);
    records_.push_back(rec);
    r = &records_.back();
  } else if (!name.empty()) {
    r->name = unique_name(name, fp);
  }
  if (spec) {
    gs::api::AbstractionBuildSpec s = *spec;
    s.dir.clear();
    s.threads = 0;
    s.test_tables = false;
    r->spec = s;
  }
  if (seconds > 0) {
    r->seconds = seconds;
    const std::time_t t = std::time(nullptr);
    char buf[32];
    std::tm tm{};
    gmtime_r(&t, &tm);
    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
    r->built = buf;
  }
  rebuild();
  save();
}

}  // namespace gs::app
