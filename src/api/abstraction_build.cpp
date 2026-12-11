// UA7 (docs/design/ua7.md §2.2): the app's abstraction builds, its abstraction files and their summaries, over
// MC9's pipeline (gs_abs). See include/gpusolver/api/abstractions.hpp.
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <new>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <system_error>
#include <thread>

#include "gpusolver/abs/abstraction.hpp"
#include "gpusolver/abs/build.hpp"
#include "gpusolver/abs/control.hpp"
#include "gpusolver/abs/features.hpp"
#include "gpusolver/api/abstractions.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/thread_pool.hpp"

namespace gs::api {

namespace fs = std::filesystem;
namespace ca = gs::cardabs;
using json = nlohmann::json;

namespace {

const char* const kPresetIds[] = {"bringup", "default", "b500", "b2000", "b5000", "b10000", "b20000"};
const char* const kStreetNames[] = {"flop", "turn", "river"};

// The build's settings: MC9's defaults with the spec's buckets, Lloyd updates and seed.
ca::BuildConfig config_of(const AbstractionBuildSpec& spec) {
  ca::BuildConfig c;  // MC9's defaults (= every preset's, but k)
  c.buckets = spec.buckets;
  c.max_iters = {spec.lloyd_updates, spec.lloyd_updates, spec.lloyd_updates};
  c.seed = spec.seed;
  c.preset = "custom";
  for (const char* id : kPresetIds) {
    c.preset = id;
    if (ca::effective_preset(c) == id) return c;  // every table-shaping setting is the preset's
  }
  c.preset = "custom";
  return c;
}

std::string now_utc() {
  const std::time_t t = std::time(nullptr);
  char buf[32];
  std::tm tm{};
  gmtime_r(&t, &tm);
  std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
  return buf;
}

std::string machine() {
  struct utsname u{};
  if (uname(&u) != 0) return "unknown";
  return std::string(u.sysname) + " " + u.release + " " + u.machine;  // no host name
}

fs::path dir_of(const std::string& dir) { return dir.empty() ? ca::default_cache_dir() : fs::path(dir); }

AbstractionFileInfo info_of(const fs::path& p) {
  AbstractionFileInfo i;
  i.path = p.string();
  std::error_code ec;
  i.file_bytes = fs::file_size(p, ec);
  if (ec) i.file_bytes = 0;
  const auto t = fs::last_write_time(p, ec);
  if (!ec) {
    const auto sys = std::chrono::system_clock::now() +
                     std::chrono::duration_cast<std::chrono::system_clock::duration>(t - fs::file_time_type::clock::now());
    i.modified = std::chrono::duration_cast<std::chrono::seconds>(sys.time_since_epoch()).count();
  }
  try {
    const ca::AbstractionSummary s = ca::read_summary(p);
    i.fingerprint = s.fingerprint;
    i.buckets = s.buckets;
    i.iterations = s.iterations;
    i.lloyd_updates = std::max({s.max_iters[0], s.max_iters[1], s.max_iters[2]});
    i.preset = s.preset;
    i.seed = s.seed;
    i.created = s.created;
    i.full_size = s.classes[0] == ca::kFlopClasses && s.classes[1] == ca::kTurnClasses &&
                  s.classes[2] == ca::kRiverClasses;
    i.complete = true;
    i.named_by_fingerprint = p.filename().string() == s.fingerprint.substr(7) + ca::kFileExtension;
  } catch (const std::exception& e) {
    i.error = e.what();
  }
  return i;
}

// ua7.md §4.4: tiny tables from the spec (deterministic: the same spec gives the same fingerprint).
ca::Abstraction test_abstraction(const AbstractionBuildSpec& spec, const std::string& preset) {
  ca::AbstractionParts p;
  p.full_size = false;
  json clustering = {{"preset", preset}, {"seed", std::to_string(spec.seed)}, {"test_tables", true}};
  for (int s = 0; s < 3; ++s) {
    auto& sp = p.streets[size_t(s)];
    sp.buckets = spec.buckets[size_t(s)];
    sp.table.resize(64);
    const uint32_t m = std::min<uint32_t>(sp.buckets, 64);
    for (uint64_t i = 0; i < sp.table.size(); ++i) sp.table[i] = uint16_t((i * 7 + spec.seed + uint64_t(s)) % m);
    sp.centroid_dim = s == 2 ? uint32_t(ca::kOchsClusters) : uint32_t(ca::kHistBins);
    sp.centroids.assign(size_t(sp.buckets) * sp.centroid_dim, uint16_t(s + 1));
    sp.stats.assign(sp.buckets, ca::BucketStat{1, 990});
    sp.hs_denominator = ca::kHs2Max;
    clustering[kStreetNames[s]] = {{"k", sp.buckets}, {"max_iters", spec.lloyd_updates},
                                   {"iterations", spec.lloyd_updates}};
  }
  p.ochs_k = uint32_t(ca::kOchsClusters);
  p.ochs_centres.assign(size_t(ca::kOchsClusters) * ca::kHistBins, 1);
  for (size_t c = 0; c < 169; ++c) p.ochs_cluster_of_class[c] = uint8_t(c % size_t(ca::kOchsClusters));
  p.features_json = R"({"note":"test tables (UA7 tests and GUI gate): not an abstraction to solve with"})";
  p.clustering_json = clustering.dump();
  p.checks_json = R"({"failures":0})";
  return ca::Abstraction(std::move(p));
}

// The phases walked for test tables: about 2 s, cancel honoured at every step.
void walk_test_phases(const ca::BuildControl& bc) {
  for (int ph = 0; ph < int(ca::BuildPhase::kWrite); ++ph) {
    ca::report_phase(&bc, ca::BuildPhase(ph));
    for (int k = 1; k <= 4; ++k) {
      ca::throw_if_cancelled(&bc);
      std::this_thread::sleep_for(std::chrono::milliseconds(33));
      ca::report_fraction(&bc, k / 4.0);
    }
  }
  ca::throw_if_cancelled(&bc);
}

}  // namespace

Status check_abstraction_spec(const AbstractionBuildSpec& spec) noexcept {
  for (int s = 0; s < 3; ++s)
    if (spec.buckets[size_t(s)] < kMinAbstractionBuckets || spec.buckets[size_t(s)] > kMaxAbstractionBuckets)
      return {Code::kInvalidArgument,
              std::string(kStreetNames[s]) + " buckets must be " + std::to_string(kMinAbstractionBuckets) + " to " +
                  std::to_string(kMaxAbstractionBuckets),
              std::string("/buckets/") + kStreetNames[s]};
  if (spec.lloyd_updates < 1 || spec.lloyd_updates > kMaxLloydUpdates)
    return {Code::kInvalidArgument, "Lloyd updates must be 1 to " + std::to_string(kMaxLloydUpdates),
            "/lloyd_updates"};
  if (spec.threads < 0 || spec.threads > 1024)
    return {Code::kInvalidArgument, "threads must be 0 (all) to 1024", "/threads"};
  return {};
}

std::string abstraction_spec_preset(const AbstractionBuildSpec& spec) noexcept {
  try {
    const std::string p = config_of(spec).preset;
    return p == "custom" ? std::string() : p;
  } catch (...) {
    return {};
  }
}

bool abstraction_spec_of_preset(const std::string& preset_id, AbstractionBuildSpec& out) noexcept {
  try {
    const ca::BuildConfig c = ca::preset_config(preset_id);
    AbstractionBuildSpec s;
    s.buckets = c.buckets;
    s.lloyd_updates = c.max_iters[2];
    s.seed = c.seed;
    out = s;
    return true;
  } catch (...) {
    return false;
  }
}

int32_t abstraction_build_threads(int32_t requested) noexcept {
  if (requested > 0) return requested;
  const unsigned hw = std::thread::hardware_concurrency();
  return int32_t(std::max(1u, hw));
}

std::vector<std::string> abstraction_build_phases() noexcept {
  try {
    std::vector<std::string> v;
    for (int p = 0; p < ca::kBuildPhaseCount; ++p) v.emplace_back(ca::build_phase_name(ca::BuildPhase(p)));
    return v;
  } catch (...) {
    return {};
  }
}

AbstractionBuildEstimate estimate_abstraction_build(const AbstractionBuildSpec& spec) noexcept {
  AbstractionBuildEstimate e;
  try {
    e.status = check_abstraction_spec(spec);
    if (!e.status.ok()) return e;
    e.threads = abstraction_build_threads(spec.threads);
    const ca::BuildEstimate m = ca::estimate_build(config_of(spec), e.threads);
    e.seconds = m.seconds;
    e.peak_bytes = m.peak_bytes;
    e.file_bytes = m.file_bytes;
    e.phase_seconds.assign(m.phase_seconds.begin(), m.phase_seconds.end());
    e.available_bytes = platform::available_memory_bytes();
  } catch (const std::exception& ex) {
    e.status = {Code::kInternal, ex.what(), ""};
  }
  return e;
}

AbstractionFileInfo read_abstraction_file(const std::string& path) noexcept {
  try {
    return info_of(fs::path(path));
  } catch (const std::exception& e) {
    AbstractionFileInfo i;
    i.path = path;
    i.error = e.what();
    return i;
  }
}

std::vector<AbstractionFileInfo> list_abstraction_files(const std::string& dir) noexcept {
  std::vector<AbstractionFileInfo> out;
  try {
    const fs::path d = dir_of(dir);
    std::error_code ec;
    std::vector<fs::path> files;
    for (fs::directory_iterator it(d, ec), end; !ec && it != end; it.increment(ec)) {
      std::error_code e2;
      if (it->path().extension() == ca::kFileExtension && it->is_regular_file(e2)) files.push_back(it->path());
    }
    std::sort(files.begin(), files.end());
    for (const fs::path& f : files) out.push_back(info_of(f));
  } catch (...) {
  }
  return out;
}

Status build_abstraction(const AbstractionBuildSpec& spec, AbstractionBuildControl& control,
                         AbstractionFileInfo& out) noexcept {
  try {
    if (Status st = check_abstraction_spec(spec); !st.ok()) return st;
    const fs::path dir = dir_of(spec.dir);
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (!fs::is_directory(dir, ec)) return {Code::kIo, "cannot create the folder " + dir.string(), ""};
    const ca::BuildConfig cfg = config_of(spec);
    const ca::BuildControl bc{&control.cancel, &control.phase, &control.fraction};
    ca::throw_if_cancelled(&bc);
    // A fresh marker of this preset: `gsabs build --preset` (or another app) is building it into this folder now.
    // A second build would double the memory and remove that build's marker when it ends.
    if (!cfg.preset.empty() && cfg.preset != "custom") {
      const fs::path m = ca::build_marker_path(cfg.preset, dir);
      const auto t = fs::last_write_time(m, ec);
      if (!ec && fs::file_time_type::clock::now() - t < std::chrono::seconds(kAbstractionBuildFreshSeconds))
        return {Code::kBusy, "gsabs build --preset " + cfg.preset + " is building it already", m.string()};
    }
    // A preset keeps `gsabs build`'s marker while it runs (UA3: the setup tab shows it as building); its destructor
    // removes it however this ends.
    const ca::BuildMarker marker(cfg.preset, dir);
    ca::Abstraction a;
    if (spec.test_tables) {
      walk_test_phases(bc);
      a = test_abstraction(spec, cfg.preset);
    } else {
      ThreadPoolOptions po;
      po.num_threads = abstraction_build_threads(spec.threads);
      po.qos = ThreadQos::kUtility;  // the GUI keeps its share of the cores (threading.md §3.6)
      ThreadPool pool(po);
      ca::BuildReport rep;
      a = ca::build_abstraction(cfg, &pool, {}, &rep, &bc);
      const json timings = {{"total_s", rep.seconds_total},
                            {"river_strength_s", rep.seconds_river_strength},
                            {"river_features_s", rep.seconds_river_features},
                            {"turn_features_s", rep.seconds_turn_features},
                            {"flop_features_s", rep.seconds_flop_features},
                            {"checks_s", rep.seconds_checks},
                            {"kmeans_s",
                             {{"flop", rep.seconds_kmeans[0]},
                              {"turn", rep.seconds_kmeans[1]},
                              {"river", rep.seconds_kmeans[2]}}}};
      a.set_provenance_json(json{{"tool", "isolver"},
                                 {"created", now_utc()},
                                 {"machine", machine()},
                                 {"threads", rep.threads},
                                 {"peak_rss_bytes", rep.peak_rss_bytes},
                                 {"timings", timings}}
                                .dump());
    }
    ca::throw_if_cancelled(&bc);
    ca::report_phase(&bc, ca::BuildPhase::kWrite);
    const fs::path path = ca::cache_path(a.fingerprint(), dir);
    if (!fs::is_regular_file(path, ec)) a.write_file(path);  // atomic: temporary name, fsync, rename
    ca::report_fraction(&bc, 1.0);
    out = info_of(path);
    if (!out.complete) return {Code::kIo, "the written file does not read back: " + out.error, path.string()};
    return {};
  } catch (const ca::BuildCancelled&) {
    return {Code::kCancelled, "the abstraction build was cancelled", ""};
  } catch (const std::bad_alloc&) {
    return {Code::kOutOfMemory, "not enough memory for the abstraction build", ""};
  } catch (const std::exception& e) {
    return {Code::kInternal, e.what(), ""};
  } catch (...) {
    return {Code::kInternal, "the abstraction build failed", ""};
  }
}

Status import_abstraction_file(const std::string& path, const std::string& dir, AbstractionFileInfo& out) noexcept {
  try {
    const fs::path src(path), d = dir_of(dir);
    std::error_code ec;
    if (!fs::is_regular_file(src, ec)) return {Code::kIo, "not a file: " + path, path};
    ca::ReadOptions ro;
    ro.verify = true;
    ro.require_full_size = false;  // test tables import too; the library says when a file is not full size
    std::string fp;
    try {
      fp = ca::Abstraction::read_file(src, ro).fingerprint();
    } catch (const ca::FormatError& e) {
      return {Code::kFormat, std::string("not a valid card abstraction file: ") + e.what(), path};
    }
    fs::create_directories(d, ec);
    const fs::path dest = ca::cache_path(fp, d);
    if (!fs::is_regular_file(dest, ec)) {
      const fs::path tmp = dest.string() + ".tmp-" + std::to_string(::getpid());
      fs::copy_file(src, tmp, fs::copy_options::overwrite_existing, ec);
      if (ec) {
        fs::remove(tmp, ec);
        return {Code::kIo, "cannot copy into " + d.string() + ": " + ec.message(), path};
      }
      fs::rename(tmp, dest, ec);
      if (ec) {
        std::error_code e2;
        fs::remove(tmp, e2);
        return {Code::kIo, "cannot rename into " + dest.string() + ": " + ec.message(), path};
      }
    }
    out = info_of(dest);
    return {};
  } catch (const std::bad_alloc&) {
    return {Code::kOutOfMemory, "not enough memory to check the file", path};
  } catch (const std::exception& e) {
    return {Code::kIo, e.what(), path};
  } catch (...) {
    return {Code::kInternal, "import failed", path};
  }
}

Status delete_abstraction_file(const std::string& fingerprint, const std::string& dir) noexcept {
  try {
    std::string fp;
    try {
      fp = ca::normalize_fingerprint(fingerprint);
    } catch (const std::exception&) {
      return {Code::kInvalidArgument, "not a fingerprint: " + fingerprint, ""};
    }
    const fs::path p = ca::cache_path(fp, dir_of(dir));
    std::error_code ec;
    if (!fs::is_regular_file(p, ec)) return {Code::kNotFound, "no file " + p.string(), p.string()};
    if (!fs::remove(p, ec) || ec) return {Code::kIo, "cannot delete " + p.string() + ": " + ec.message(), p.string()};
    return {};
  } catch (const std::exception& e) {
    return {Code::kIo, e.what(), ""};
  } catch (...) {
    return {Code::kInternal, "delete failed", ""};
  }
}

std::string abstraction_cache_folder() noexcept {
  try {
    return ca::default_cache_dir().string();
  } catch (...) {
    return {};
  }
}

}  // namespace gs::api
