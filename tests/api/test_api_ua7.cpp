// UA7 (docs/design/ua7.md §2.2, §6): the facade's abstraction builds, files, import and delete. The builds here use
// test tables (a valid gs.abs/1 file of a few KB, the phases walked in about two seconds), but for
// api_ua7_real_cancel_leaves_nothing (a real bring-up build cancelled early); the real pipeline's progress and the
// other cancel points are tested in tests/abs/test_abs_ua7.cpp.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "../temp_dir.hpp"
#include "../test_framework.hpp"
#include "gpusolver/api/abstractions.hpp"
#include "gpusolver/api/engine.hpp"

using namespace gs::api;
namespace fs = std::filesystem;

namespace {

std::vector<std::string> names_in(const fs::path& d) {
  std::vector<std::string> v;
  std::error_code ec;
  for (fs::directory_iterator it(d, ec), end; !ec && it != end; it.increment(ec)) v.push_back(it->path().filename().string());
  return v;
}

}  // namespace

TEST(api_ua7_specs_and_estimates) {
  AbstractionBuildSpec s;
  CHECK(abstraction_spec_of_preset("b2000", s));
  CHECK((s.buckets == std::array<uint32_t, 3>{2000, 2000, 2000}) && s.lloyd_updates == 100 &&
        s.seed == kDefaultAbstractionSeed);
  CHECK(abstraction_spec_preset(s) == "b2000");
  CHECK(!abstraction_spec_of_preset("b3000", s));
  // Every preset of the UA3 table round-trips; their fingerprints are the table's.
  for (const AbstractionPreset& p : abstraction_presets()) {
    AbstractionBuildSpec q;
    CHECK(abstraction_spec_of_preset(p.id, q));
    CHECK(abstraction_spec_preset(q) == p.id);
    CHECK(q.buckets[0] == p.buckets);
  }
  AbstractionBuildSpec c;
  c.buckets = {1000, 1000, 3000};
  CHECK(abstraction_spec_preset(c).empty());
  c.buckets = {1000, 1000, 1000};
  CHECK(abstraction_spec_preset(c) == "default");
  c.threads = 3;
  c.dir = "/elsewhere";
  CHECK(abstraction_spec_preset(c) == "default");  // threads and folder leave the tables alone
  c.seed = 7;
  CHECK(abstraction_spec_preset(c).empty());
  c.seed = kDefaultAbstractionSeed;
  c.lloyd_updates = 50;
  CHECK(abstraction_spec_preset(c).empty());

  AbstractionBuildSpec bad;
  bad.buckets = {1, 200, 200};
  CHECK(check_abstraction_spec(bad).code == Code::kInvalidArgument && check_abstraction_spec(bad).location == "/buckets/flop");
  bad.buckets = {200, 200, 70000};
  CHECK(check_abstraction_spec(bad).location == "/buckets/river");
  bad.buckets = {200, 200, 200};
  bad.lloyd_updates = 0;
  CHECK(check_abstraction_spec(bad).location == "/lloyd_updates");
  bad.lloyd_updates = 1001;
  CHECK(!check_abstraction_spec(bad).ok());
  CHECK(estimate_abstraction_build(bad).status.code == Code::kInvalidArgument);

  const std::vector<std::string> phases = abstraction_build_phases();
  CHECK(phases.size() == 16 && phases.front() == "river hand strength" && phases.back() == "writing the file");
  AbstractionBuildSpec d;
  d.threads = 16;
  const AbstractionBuildEstimate e = estimate_abstraction_build(d);
  CHECK(e.status.ok() && e.threads == 16 && e.phase_seconds.size() == phases.size());
  CHECK(e.seconds > 100 && e.seconds < 170);  // the box built it in 131 s
  CHECK(e.peak_bytes > 2'500'000'000ull && e.file_bytes > 55'000'000ull && e.file_bytes < 66'000'000ull);
  d.threads = 0;
  CHECK(estimate_abstraction_build(d).threads == abstraction_build_threads(0) && abstraction_build_threads(0) >= 1);
}

TEST(api_ua7_test_build_list_import_delete) {
  // Test-table builds walk their phases in a fixed ~2 s, so independent builds run at once: the custom build with
  // the preset's, then the custom spec's rebuild with a cancelled one (its own folder).
  gs::test::ScopedTempDir tmp("api_ua7");
  const fs::path cache = tmp.path() / "cache", other = tmp.path() / "other";
  AbstractionBuildSpec s;
  s.buckets = {300, 400, 500};
  s.lloyd_updates = 60;
  s.seed = 42;
  s.dir = cache.string();
  s.test_tables = true;
  // A preset's spec keeps gsabs's marker while it builds, and the header names the preset (built alongside).
  AbstractionBuildSpec pre;
  CHECK(abstraction_spec_of_preset("bringup", pre));
  pre.dir = cache.string();
  pre.test_tables = true;
  AbstractionBuildControl ctl3;
  AbstractionFileInfo pinfo;
  Status pst;
  bool marker_seen = false;
  std::thread preset([&] { pst = build_abstraction(pre, ctl3, pinfo); });
  std::thread watch([&] {
    for (int i = 0; i < 400 && !marker_seen; ++i) {
      marker_seen = fs::exists(cache / "bringup.gsabs-building");
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  });
  AbstractionBuildControl ctl;
  std::vector<int32_t> seen;
  std::atomic<bool> done{false};
  std::thread poll([&] {
    while (!done) {
      const int32_t p = ctl.phase.load();
      if (seen.empty() || seen.back() != p) seen.push_back(p);
      std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
  });
  AbstractionFileInfo info;
  const Status st = build_abstraction(s, ctl, info);
  done = true;
  poll.join();
  preset.join();
  watch.join();
  CHECK(st.ok());
  CHECK(info.complete && !info.full_size && info.named_by_fingerprint);
  CHECK((info.buckets == std::array<uint32_t, 3>{300, 400, 500}) && info.lloyd_updates == 60 && info.seed == "42");
  CHECK(info.preset == "custom");
  CHECK(fs::path(info.path).parent_path() == cache && fs::is_regular_file(info.path));
  CHECK(ctl.phase.load() == 15 && ctl.fraction.load() == 1.0);
  bool ordered = true;
  for (size_t i = 1; i < seen.size(); ++i) ordered = ordered && seen[i] > seen[i - 1];
  CHECK(ordered && seen.size() >= 8);
  CHECK(pst.ok());
  CHECK(marker_seen && !fs::exists(cache / "bringup.gsabs-building"));
  CHECK(pinfo.preset == "bringup" && pinfo.fingerprint != info.fingerprint);

  // Cancelled (meanwhile, below): kCancelled, nothing left in the folder.
  const fs::path cdir = tmp.path() / "cancelled";
  AbstractionBuildSpec cs = pre;
  cs.dir = cdir.string();
  AbstractionBuildControl ctl4;
  Status cst;
  std::chrono::steady_clock::duration cancel_took{};
  std::thread cancelled([&] {
    std::thread canceller([&] {
      while (ctl4.phase.load() < 3) std::this_thread::sleep_for(std::chrono::milliseconds(2));
      ctl4.cancel = true;
    });
    AbstractionFileInfo none;
    const auto t0 = std::chrono::steady_clock::now();
    cst = build_abstraction(cs, ctl4, none);
    canceller.join();
    cancel_took = std::chrono::steady_clock::now() - t0;
  });
  // Deterministic: the same spec gives the same file, which is not written again (the folder keeps exactly the
  // two files above).
  auto sorted_names = [](const fs::path& d) {
    std::vector<std::string> v = names_in(d);
    std::sort(v.begin(), v.end());
    return v;
  };
  const std::vector<std::string> before = sorted_names(cache);
  CHECK(before.size() == 2);
  AbstractionBuildControl ctl2;
  AbstractionFileInfo again;
  const auto mtime = fs::last_write_time(info.path);
  CHECK(build_abstraction(s, ctl2, again).ok() && again.fingerprint == info.fingerprint);
  CHECK(fs::last_write_time(info.path) == mtime);
  CHECK(sorted_names(cache) == before);
  cancelled.join();
  CHECK(cst.code == Code::kCancelled);
  CHECK(cancel_took < std::chrono::seconds(2));
  CHECK(names_in(cdir).empty());
  AbstractionFileInfo none;
  // Invalid spec: refused before anything is done.
  AbstractionBuildSpec badspec = s;
  badspec.buckets[1] = 0;
  AbstractionBuildControl ctl5;
  CHECK(build_abstraction(badspec, ctl5, none).code == Code::kInvalidArgument);

  // List: both files, and a damaged one with its reason.
  std::ofstream(cache / "junk.gsabs") << "not an abstraction";
  const std::vector<AbstractionFileInfo> all = list_abstraction_files(cache.string());
  CHECK(all.size() == 3);
  int complete = 0, damaged = 0;
  for (const AbstractionFileInfo& f : all) {
    complete += f.complete;
    if (!f.complete) {
      ++damaged;
      CHECK(!f.error.empty() && f.fingerprint.empty() && f.path.ends_with("junk.gsabs"));
    }
  }
  CHECK(complete == 2 && damaged == 1);
  CHECK(list_abstraction_files((tmp.path() / "absent").string()).empty());
  CHECK(read_abstraction_file(info.path).fingerprint == info.fingerprint);

  // Import into another folder (under its fingerprint's name), twice; a damaged file is refused.
  fs::create_directories(other);
  const fs::path renamed = tmp.path() / "my.gsabs";
  fs::copy_file(info.path, renamed);
  AbstractionFileInfo imp;
  CHECK(import_abstraction_file(renamed.string(), other.string(), imp).ok());
  CHECK(imp.fingerprint == info.fingerprint && imp.named_by_fingerprint && fs::path(imp.path).parent_path() == other);
  CHECK(import_abstraction_file(renamed.string(), other.string(), imp).ok());
  CHECK(names_in(other).size() == 1);
  CHECK(import_abstraction_file((cache / "junk.gsabs").string(), other.string(), imp).code == Code::kFormat);
  CHECK(import_abstraction_file((tmp.path() / "nothing.gsabs").string(), other.string(), imp).code == Code::kIo);
  CHECK(names_in(other).size() == 1);

  // Delete.
  CHECK(delete_abstraction_file(info.fingerprint, other.string()).ok());
  CHECK(names_in(other).empty());
  CHECK(delete_abstraction_file(info.fingerprint, other.string()).code == Code::kNotFound);
  CHECK(delete_abstraction_file("sha256:nothex", other.string()).code == Code::kInvalidArgument);

  // The cache folder follows GPUSOLVER_ABS_DIR.
  const char* old = std::getenv("GPUSOLVER_ABS_DIR");
  const std::string keep = old ? old : "";
  ::setenv("GPUSOLVER_ABS_DIR", cache.c_str(), 1);
  CHECK(fs::path(abstraction_cache_folder()) == cache);
  CHECK(list_abstraction_files("").size() == 3);
  if (old)
    ::setenv("GPUSOLVER_ABS_DIR", keep.c_str(), 1);
  else
    ::unsetenv("GPUSOLVER_ABS_DIR");
}

// A preset whose marker is fresh (gsabs builds it into the folder now) is refused with kBusy and its marker left
// alone; a stale marker (a killed build) is not in the way (review of UA7).
TEST(api_ua7_fresh_marker_refused) {
  gs::test::ScopedTempDir tmp("api_ua7_marker");
  const fs::path dir = tmp.path() / "cache";
  fs::create_directories(dir);
  const fs::path marker = dir / "bringup.gsabs-building";
  std::ofstream(marker) << "gsabs build --preset bringup\n";
  AbstractionBuildSpec pre;
  CHECK(abstraction_spec_of_preset("bringup", pre));
  pre.dir = dir.string();
  pre.test_tables = true;
  AbstractionBuildControl ctl;
  AbstractionFileInfo info;
  const Status st = build_abstraction(pre, ctl, info);
  CHECK(st.code == Code::kBusy && st.message.find("bringup") != std::string::npos);
  CHECK(fs::exists(marker) && names_in(dir).size() == 1 && ctl.phase.load() == -1);
  // A custom spec has no marker: not affected. (It runs alongside the stale case below, which waits until the
  // custom build is past its start, so it met the fresh marker.)
  AbstractionBuildSpec custom = pre;
  custom.buckets = {300, 300, 300};
  AbstractionBuildControl ctl2;
  AbstractionFileInfo cinfo;
  Status cst;
  std::atomic<bool> custom_done{false};
  std::thread custom_build([&] {
    cst = build_abstraction(custom, ctl2, cinfo);
    custom_done = true;
  });
  while (ctl2.phase.load() < 0 && !custom_done.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  // Stale (older than kAbstractionBuildFreshSeconds): the build runs and removes it.
  fs::last_write_time(marker, fs::file_time_type::clock::now() - std::chrono::seconds(kAbstractionBuildFreshSeconds + 60));
  AbstractionBuildControl ctl3;
  CHECK(build_abstraction(pre, ctl3, info).ok() && info.preset == "bringup");
  custom_build.join();
  CHECK(cst.ok());
  CHECK(!fs::exists(marker) && names_in(dir).size() == 2);
}

// E4 on the real pipeline (review of UA7): a bring-up build through the facade, cancelled during river hand
// strength, returns kCancelled; the preset's marker is there while it runs, and the folder is empty afterwards (no
// .gsabs, no temporary file, no marker). About 0.4 GB and under a second.
TEST(api_ua7_real_cancel_leaves_nothing) {
  gs::test::ScopedTempDir tmp("api_ua7_real_cancel");
  const fs::path dir = tmp.path() / "cache";
  AbstractionBuildSpec s;
  CHECK(abstraction_spec_of_preset("bringup", s));
  s.dir = dir.string();
  s.threads = 4;
  AbstractionBuildControl ctl;
  std::atomic<bool> done{false}, marker_seen{false};
  std::chrono::steady_clock::time_point cancelled_at{};
  std::thread watcher([&] {
    while (!done.load()) {
      if (ctl.phase.load() == 0 && ctl.fraction.load() > 0) {
        marker_seen = fs::exists(dir / "bringup.gsabs-building");
        cancelled_at = std::chrono::steady_clock::now();
        ctl.cancel = true;
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  });
  AbstractionFileInfo info;
  const Status st = build_abstraction(s, ctl, info);
  done = true;
  watcher.join();
  const double latency = std::chrono::duration<double>(std::chrono::steady_clock::now() - cancelled_at).count();
  std::printf("  real bring-up cancelled in river hand strength: kCancelled %.3f s after the cancel\n", latency);
  CHECK(st.code == Code::kCancelled && marker_seen.load());
  CHECK(latency < 3.0);
  CHECK(names_in(dir).empty());
}
