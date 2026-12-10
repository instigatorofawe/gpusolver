// C3' app core, UA5 (unified_app.md §3.8, docs/design/ua5.md): rake structures and the rake library.
//
// A rake structure is what a site charges: a percentage of the pot, a cap (or none), no flop no drop, and cap tiers
// by player count (players dealt in, or players who saw the flop): the last tier whose `players_gte` is at most the
// count replaces the cap; no such tier: the cap (gs.spot/2 game.rake.cap_tiers, spot_v2.md §4, the poker core's
// RakeRule). Structures are kept in big blinds, so one structure fits any chip scale; a spot keeps the rake itself
// (game.rake, in its chips), never a reference to a structure, so files stay self-contained.
//
// The library: the built-in structures (none, the two presets of the preflop tab, two tiered examples), then the
// user's own, saved by name in a small JSON file under the config directory (AppPaths::rake_file,
// "rake_structures.json"). The preflop tab's Rake choice lists them; the heads-up tree tab's "from structure" picker
// fills Rake % and Rake cap from one and the players dealt in. UI thread only.
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gs::app {

inline constexpr int kMaxRakeTierRows = 10;    // gs::kMaxRakeTiers
inline constexpr int kMinRakeTierPlayers = 2;  // gs.spot/2 players_gte: 2..10
inline constexpr int kMaxRakeTierPlayers = 10;

enum class RakeTierBasis : uint8_t { kDealt, kSawFlop };

struct RakeTierRow {
  int players_gte = 2;
  double cap_bb = 0;
  bool operator==(const RakeTierRow&) const = default;
};

struct RakeStructure {
  std::string name;
  double pct = 0;                // percent of the pot, 0..100
  std::optional<double> cap_bb;  // nullopt = no cap
  bool no_flop_no_drop = true;
  RakeTierBasis by = RakeTierBasis::kDealt;
  std::vector<RakeTierRow> tiers;  // strictly ascending players_gte
  bool builtin = false;
  bool operator==(const RakeStructure&) const = default;
};

// "" when the structure is usable, else why (as RakeRule::validate and the spot check: pct 0..100, caps >= 0, at most
// 10 tiers, players_gte 2..10 strictly ascending). The name is not checked here.
std::string validate_rake(const RakeStructure& s);
// The rake the same (pct, cap, no flop no drop, tiers; tolerance 1e-9 bb), names aside.
bool same_rake(const RakeStructure& a, const RakeStructure& b);
// The cap of a hand with `count` players (dealt in or at the flop, per s.by): the core's RakeRule::cap_for.
std::optional<double> rake_cap_for(const RakeStructure& s, int count);
// The structure in words: "5%, cap 1 bb heads-up, 2 bb for 3-4 players, 3 bb for 5+ (players dealt in), no flop no
// drop"; "No rake" for 0%. Tiers by players who saw the flop with preflop pots raked end "preflop pots raked too
// (cap 1 bb)": the cap those pots get (nobody saw their flop, so no tier applies).
std::string rake_summary(const RakeStructure& s);

// gs.spot/2 game.rake for a spot of `bb` chips per big blind (caps in chips; no_flop_no_drop written only when off;
// cap_tiers only with tiers), compact JSON.
std::string rake_json(const RakeStructure& s, double bb);
// game.rake read back in big blinds (name empty). nullopt for text that is not a rake object of the right types.
std::optional<RakeStructure> rake_from_json(std::string_view rake_json, double bb);
// The game.rake of a spot (or of the spot in a gs.spotdoc/2), in big blinds of its game.bb; a spot without one is no
// rake. nullopt when the text is not a spot or its rake is malformed.
std::optional<RakeStructure> spot_rake(std::string_view spot_or_doc_json);

// The heads-up tree tab's "from structure" (a postflop pot of two players): the cap for `dealt` players dealt in
// (tiers by players at the flop count two), as Rake % and Rake cap in the spot's chips.
struct FlatRake {
  double pct = 0;
  std::optional<double> cap_chips;  // nullopt = no cap
};
FlatRake heads_up_rake(const RakeStructure& s, int dealt, double bb);
// The spot (or gs.spotdoc/2) with game.rake = {pct, cap} (cap_tiers removed, no_flop_no_drop kept); nullopt when the
// text is not a spot object.
std::optional<std::string> with_flat_rake(std::string_view spot_or_doc_json, const FlatRake& r);

// None, "5%, cap 4bb (50NL)", "5%, cap 0.6bb (500NL)" (the preflop tab's presets, items 0..2), then two tiered
// examples (by players dealt in, by players who saw the flop).
const std::vector<RakeStructure>& builtin_rake_structures();

class RakeLibrary {
 public:
  // `file` empty: in memory only (tests, a window without the app).
  explicit RakeLibrary(std::filesystem::path file = {});

  // A missing file is an empty user list. A file that cannot be read or is not a library keeps the list empty, says
  // why (and that the file is kept), and marks it unreadable: the next save() first moves it aside (backup_path())
  // instead of writing over it. Entries that do not read, or are named as a built-in, are not listed but kept: save()
  // writes them back after the user's structures.
  bool load(std::string* error = nullptr);
  // Writes the library. After an unreadable load, the old file is first renamed to a free backup name
  // ("rake_structures.unreadable.json", "rake_structures.unreadable-2.json", ...); `note` then says where it went.
  // Refuses (false, the file untouched) when that rename fails.
  bool save(std::string* error = nullptr, std::string* note = nullptr);
  const std::filesystem::path& file() const { return file_; }
  bool unreadable() const { return unreadable_; }   // the file failed to load and has not been moved aside yet
  int kept_entries() const { return int(kept_.size()); }  // entries load() could not list, written back by save()
  // The backup name save() would use for an unreadable file now.
  std::filesystem::path backup_path() const;

  // The built-in structures, then the user's (in the order they were saved).
  std::vector<RakeStructure> all() const;
  const std::vector<RakeStructure>& user() const { return user_; }
  const RakeStructure* find(std::string_view name) const;  // built-in or user, by name (case-insensitive)
  // The first structure (built-in first) with the same rake as `r`, or nullptr.
  const RakeStructure* match(const RakeStructure& r) const;

  // Adds a user structure, or replaces the one named `replace` (empty: the one with s.name). Refuses an empty name,
  // a built-in's name, another user structure's name (when renaming), or an invalid rake. "" on success, else why.
  std::string put(RakeStructure s, std::string_view replace = {});
  bool remove(std::string_view name);  // user structures only
  uint64_t revision() const { return revision_; }

  std::string to_json() const;  // {"schema": "isolver.rake/1", "structures": [...]}
  // Reads a library text; entries that do not read or validate, repeat a name or take a built-in's are skipped
  // (counted in `skipped`; their JSON text in `rejected`, to keep them).
  static std::optional<std::vector<RakeStructure>> parse(std::string_view text, std::string* error = nullptr,
                                                         int* skipped = nullptr,
                                                         std::vector<std::string>* rejected = nullptr);

 private:
  std::filesystem::path file_;
  std::vector<RakeStructure> user_;
  std::vector<std::string> kept_;  // entries load() skipped, as JSON text: written back as they were
  bool unreadable_ = false;
  uint64_t revision_ = 0;
};

}  // namespace gs::app
