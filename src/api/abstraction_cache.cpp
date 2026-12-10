// UA3 (unified_app.md §3.6, gui_contracts.md §4.20): the card-abstraction presets and their state in the cache, for
// the preflop setup tab's Postflop section. File-system reads only; no abstraction is loaded.
#include <chrono>
#include <filesystem>
#include <stdexcept>
#include <system_error>

#include "gpusolver/abs/abstraction.hpp"
#include "gpusolver/api/engine.hpp"

namespace gs::api {

namespace fs = std::filesystem;

std::vector<AbstractionPreset> abstraction_presets() noexcept {
  // The fingerprints of `gsabs build --preset <id>` (deterministic builds, mc9.md §6.4): bring-up from the golden
  // file (tests/fixtures/abs/bringup.golden), default from mc9.md §11.2, the ladder from mc11b.md §4.
  // b20000's is UNVERIFIED: it is the box's build with the preset's settings under the name "custom" (--buckets
  // 20000; mc11b.md §4 left it to that file). The fingerprint hashes the tables, not the preset's name, so a
  // `--preset b20000` build should give the same one, but none has been run (docs/design/ua3.md §5, open question
  // 2). If it differs, that build's file has another name and the app shows the preset as Missing (with a note),
  // never as Cached.
  try {
    return {
        {"bringup", 200, "sha256:1a81b40ed640abab0a68da8130d7becfca7bdf3eaa12fea9c59d53a035ac945f"},
        {"default", 1000, "sha256:83302f478e69102d490a5a33c2ce6781d8d46fc83fee033336696f384409fed3"},
        {"b500", 500, "sha256:74ab45dda0ac49fe7a01a9277d7658ba636d60c77874bd2e963d24b587d11070"},
        {"b2000", 2000, "sha256:21b943685ccc4f56893648ca7395ae1d3883f47c2dc69481c07a15b604f7786c"},
        {"b5000", 5000, "sha256:01ca6c30cce565b37d54d0fed0940de8485f00d5ea596d2d622426bd05b91f1b"},
        {"b10000", 10000, "sha256:2c287325d0573030029aa24c57ca6c836cc84733b5fa8511787292d5479009ae"},
        {"b20000", 20000, "sha256:00a2fc26e2c66c65ff7bc9af5cdebd4962cf06b6b4b6f9b12966b2cbcc8270ea", false},
    };
  } catch (...) {
    return {};
  }
}

AbstractionCacheEntry abstraction_cache_entry(const std::string& fingerprint, const std::string& preset_id) noexcept {
  AbstractionCacheEntry e;
  try {
    std::error_code ec;
    if (!fingerprint.empty()) {
      const fs::path p = cardabs::cache_path(cardabs::normalize_fingerprint(fingerprint));
      e.path = p.string();
      if (fs::is_regular_file(p, ec)) {
        e.state = AbstractionFileState::kCached;
        return e;
      }
    }
    if (!preset_id.empty()) {
      const fs::path m = cardabs::build_marker_path(preset_id);
      const auto t = fs::last_write_time(m, ec);
      if (!ec) {
        const auto age = fs::file_time_type::clock::now() - t;
        if (age < std::chrono::seconds(kAbstractionBuildFreshSeconds)) e.state = AbstractionFileState::kBuilding;
      }
    }
  } catch (...) {  // a malformed fingerprint: no file to look for
    e.path.clear();
  }
  return e;
}

}  // namespace gs::api
