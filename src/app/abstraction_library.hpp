// C3' app core, UA7 (docs/design/unified_app.md §3.10, docs/design/ua7.md §2.3, §2.4): the app's card-abstraction
// library. The entries are the seven MC9 presets (built or not), every gs.abs/1 file of the abstraction cache, and
// the abstractions the app built and the user named (kept with their settings after their file is deleted, so they
// can be built again). Names and settings are kept in `abstractions.json` in the app's configuration folder; the
// tables stay in the cache, content-addressed, and a document keeps only the fingerprint (engine options). UI
// thread only.
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "gpusolver/api/abstractions.hpp"
#include "gpusolver/api/engine.hpp"

namespace gs::app {

enum class AbstractionEntryState : uint8_t {
  kBuilt,     // its file is in the cache and reads
  kNotBuilt,  // known settings, no file (a preset not built yet, a deleted custom build)
  kBuilding,  // a `gsabs build --preset` marker in the cache (the app's own build: AbstractionBuilds)
  kDamaged,   // a .gsabs file whose header does not read (its error says why)
};

struct AbstractionEntry {
  std::string name;
  std::string fingerprint;  // "sha256:<hex>"; "" for a damaged file
  std::optional<gs::api::AbstractionBuildSpec> spec;  // the settings that build it (unknown: imported, odd header)
  int preset = -1;          // index into gs::api::abstraction_presets(), -1 for the others
  bool recorded = false;    // named or built by the app (abstractions.json)
  std::optional<gs::api::AbstractionFileInfo> file;  // the cache's file
  AbstractionEntryState state = AbstractionEntryState::kNotBuilt;
  std::string built;        // when the app built it (ISO 8601), else the header's created
  double build_seconds = 0;  // how long the app's build took (0: unknown)
  std::array<uint32_t, 3> buckets() const;
  bool usable() const { return !fingerprint.empty(); }  // a document can name it
  // Its file is complete but not full size (an import of a test build): no engine solves with it.
  bool test_tables() const { return file && file->complete && !file->full_size; }
};

// "1,000 a street" / "1,000 / 1,000 / 3,000".
std::string abstraction_buckets_text(const std::array<uint32_t, 3>& b);
// A custom abstraction's default name: "Custom 1,000 / 1,000 / 3,000".
std::string default_abstraction_name(const std::array<uint32_t, 3>& b);
// `options_json` (an engine_json object) naming the abstraction: fingerprint, its cache file name as file_hint, the
// bucket counts. Unchanged for a malformed fingerprint.
std::string with_abstraction(std::string_view options_json, const std::string& fingerprint,
                             const std::array<uint32_t, 3>& buckets);

class AbstractionLibrary {
 public:
  // `file` empty: names in memory only (tests). `cache_dir` empty: the abstraction cache of the moment
  // (gs::api::abstraction_cache_folder(), so $GPUSOLVER_ABS_DIR set later is followed).
  explicit AbstractionLibrary(std::filesystem::path file = {}, std::filesystem::path cache_dir = {});

  // A missing file is an empty record list. A file that does not read is refused (the presets and the cache's files
  // are still listed), kept as it is, and moved aside to abstractions.unreadable.json by the next save. Records that do
  // not read are kept and written back as they were.
  bool load(std::string* error = nullptr);
  bool save(std::string* error = nullptr, std::string* note = nullptr);
  const std::filesystem::path& file() const { return file_; }
  std::filesystem::path cache_dir() const;

  // Lists the cache again (a directory listing; headers only of new or changed files) and the build markers; bumps
  // revision() when anything listed changed.
  void refresh();
  const std::vector<AbstractionEntry>& entries() const { return entries_; }
  const AbstractionEntry* find(std::string_view fingerprint) const;  // "sha256:<hex>" or bare hex
  int index_of(std::string_view fingerprint) const;                  // -1 when not listed
  // The entry whose settings are `spec` (dir, threads and test tables aside), or nullptr.
  const AbstractionEntry* find_spec(const gs::api::AbstractionBuildSpec& spec) const;

  // Renames an entry (presets too); names are unique ignoring case. "" on success (saved), else why.
  std::string rename(std::string_view fingerprint, const std::string& name);
  // Forgets a custom entry without a file (its record). "" on success, else why.
  std::string forget(std::string_view fingerprint);
  // A build or import that ended: records the name (a unique one: "(2)" ... appended) and the settings, saves, lists.
  // `name` empty: the entry's current or default name.
  void record(const gs::api::AbstractionFileInfo& info, const std::optional<gs::api::AbstractionBuildSpec>& spec,
              const std::string& name, double seconds);
  std::string unique_name(const std::string& base, std::string_view except_fingerprint = {}) const;
  uint64_t revision() const { return revision_; }

  std::string to_json() const;

 private:
  struct Record {
    std::string fingerprint, name, built;
    std::optional<gs::api::AbstractionBuildSpec> spec;
    double seconds = 0;
  };
  struct Cached {
    uint64_t size = 0;
    int64_t mtime = 0;
    gs::api::AbstractionFileInfo info;
  };
  void rebuild();
  const Record* record_of(std::string_view fingerprint) const;
  Record* record_of(std::string_view fingerprint);

  std::filesystem::path file_, cache_dir_;
  std::vector<Record> records_;
  std::vector<std::string> kept_;  // records that did not read: written back as they were
  bool unreadable_ = false;
  std::map<std::string, Cached> files_;  // the cache's files by path
  std::vector<std::string> building_presets_;
  std::vector<AbstractionEntry> entries_;
  std::string listed_key_;
  uint64_t revision_ = 0;
};

}  // namespace gs::app
