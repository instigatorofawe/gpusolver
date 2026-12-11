// gs.sol/2 files of game "nlhe_preflop" (MC6; contract gsol_format.md §8): the solutions of nlhe_mccfr and
// pushfold_exact on a preflop-rooted spot whose flop roots are leaves.
//
// Header (§8.1): schema, game "nlhe_preflop", seats, solution_id, save_mode (full | standard | preflop_only),
// spot (normalized gs.spot/2) and spot_key, rules_fingerprint ("sha256:" of the canonical normalized spot.tree),
// provenance, tree {fingerprint fnv1a64 over tree/v2, nodes, section "tree/v2"}, layout {classes 169, quant
// "f32"}, and for Full saves `state` (the trainer's state: t, round, epoch and every option restore() checks).
// Sections, in this order:
//   tree/v2            raw, required: rules::tree_v2_bytes (every flop root a kind-4 leaf, §8.2)
//   strategy/preflop   chunked (kind 5: f32 strategy), required: per decision node in node-id order one record of
//                      169 x (k - 1) f32, class-major (the last action is the remainder)
//   summary/root       json, required: {"ev": [N, mbb/hand], "iteration": rounds, "samples": n, "metrics": {...}}
//   summary/preflop    json, optional: per decision node path, actor, actions, range action_freq, seat_combos
//   locks              json, optional (MC18): the gs.locks/1 document in effect (gsol_format.md §4.6); the strategy
//                      sections already hold the locked rows, a continued Full save re-applies it
//   state/regrets      chunked (kind 3: f32 state, zstd level 1, CRC-32), Full only: per decision node 169 x k f32
//   state/averages     chunked (kind 6: f64 state, zstd level 1, CRC-32), Full only: per decision node 169 x k f64
// (state/* in store order: Store::export_regrets / export_averages, mccfr.md §5.)
//
// MC10, game "nlhe_blueprint" (§8.1-8.2): the same file plus the postflop. The header adds `abstraction` {id,
// fingerprint, file_hint} and layout.buckets {flop, turn, river}; tree/v2 holds the blueprint's public tree
// (flop roots with postflop are kind-1 chance nodes with flags bit 1, followed by each root's template records:
// blueprint_tree_bytes); strategy/<street>/buckets (chunked, kind 5, one record per postflop decision of the
// street, per root in node-id order: B x (k - 1) f32, bucket-major) are required; state/* hold every decision
// node of the public tree in node-id order (classes x k each: 169 preflop, B postflop). A preflop_only save of
// a blueprint is an "nlhe_preflop" file (flop roots kind 4, no postflop sections).
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "gpusolver/api/types.hpp"
#include "gpusolver/mccfr/preflop_tree.hpp"
#include "gsol/gsol.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/game_variant.hpp"
#include "mccfr_engine/nlhe_game.hpp"

namespace gs::mccfr_engine {

namespace rules = gs::mccfr::rules;

inline constexpr const char* kGameNlhePreflop = "nlhe_preflop";
inline constexpr uint8_t kChunkKindF32Strategy = 5;  // strategy/preflop: f32 probabilities, k - 1 per class
inline constexpr uint8_t kChunkKindF64State = 6;     // state/averages: f64
inline constexpr const char* kGameNlheBlueprint = "nlhe_blueprint";

// MC10: the postflop part of a save (game nlhe_blueprint).
struct BlueprintSaveInput {
  const mccfr::nlhe::PreflopGame* game = nullptr;  // with has_postflop()
  std::string abstraction_json;                    // {"id", "fingerprint", "file_hint"}
  const mccfr::nlhe::PostflopPolicy* policy = nullptr;  // strategy/<street>/buckets
  // Full: every decision node's tables (k values per class), read straight from the store.
  std::function<const float*(uint32_t node, uint32_t cls)> regrets;
  std::function<const double*(uint32_t node, uint32_t cls)> averages;
};

struct PreflopSaveInput {
  std::string solution_id;
  std::string save_mode = "standard";  // full | standard | preflop_only
  std::string spot_json;               // normalized gs.spot/2
  std::string spot_key, rules_fingerprint;
  const rules::PreflopTree* tree = nullptr;
  std::span<const double> profile;  // average strategy, mccfr.md §5 layout (169 x actions)
  std::string provenance_json = "{}";
  std::string summary_root_json = "{}";
  std::string summary_preflop_json;  // "" = omitted
  std::string locks_json;            // MC18: the normalized gs.locks/1 document in effect ("" = no section)
  // Full: the header's `state` object and the two tables in store order (or the raw sections of a loaded file).
  std::string state_json;
  std::span<const float> regrets;
  std::span<const double> averages;
  const std::string* raw_regrets = nullptr;  // copied as is when set (Save As of a loaded Full file)
  const std::string* raw_averages = nullptr;
  // MC10: set for an nlhe_blueprint save (save_mode full or standard); state then comes from its callbacks.
  const BlueprintSaveInput* blueprint = nullptr;
  // Raw postflop strategy sections of a loaded blueprint (Save As without an engine), by street slot.
  const std::array<std::string, 3>* raw_postflop = nullptr;
  // PL8 second slice (docs/design/pl8.md §10.2): an Omaha preflop file. `classes` per decision row (169 hold'em),
  // `game` ("" = nlhe_preflop / nlhe_blueprint; else preflop_game_name()), layout.hand_space (canonical JSON;
  // "" = absent, hold'em). The profile, tree/v2 and state rows use `classes`.
  uint32_t classes = 169;
  std::string game;
  std::string hand_space_json;
};
// Writes the file atomically. Never throws.
api::SaveResult save_preflop(const std::string& file, const PreflopSaveInput& in);
// The whole file (tests).
std::string preflop_bytes(const PreflopSaveInput& in);

// "sha256:<hex>" of the canonical JSON of a normalized spot's `tree` (the bet abstraction, §8.1).
std::string rules_fingerprint(const std::string& normalized_spot_json);

// tree/v2 of a blueprint (the preflop records with every flop root that has postflop as a chance node, then
// the postflop templates per root).
std::string blueprint_tree_bytes(const mccfr::nlhe::PreflopGame& game);

struct PreflopFile {
  solfile::FileInfo info;
  bool blueprint = false;  // game nlhe_blueprint
  std::string abstraction_json;               // blueprints: the header's abstraction object
  std::string abstraction_fingerprint, abstraction_file_hint;
  std::array<uint32_t, 3> buckets{};          // blueprints: layout.buckets
  int seats = 0;
  std::string engine, save_mode, spot_json, spot_key, rules_fingerprint;
  std::string provenance_json, summary_root_json, summary_preflop_json, state_json;
  std::string locks_json;  // MC18: the `locks` section ("" = none)
  // PL8 second slice: the header's game, its preflop class count (169 for hold'em files) and, for Omaha files,
  // layout.hand_space (canonical JSON).
  std::string game;
  uint32_t classes = 169;
  std::string hand_space_json;
};
// PL8 second slice (plo.md §6.1): the game names of Omaha preflop files ("plo4_preflop", "plo5_preflop",
// "plo6_preflop"; hold'em: "nlhe_preflop"), the variant of such a name (nullopt for any other), and the canonical
// layout.hand_space of a variant ({"cards", "count", "order": "colex", "variant"}; "" for hold'em).
std::string preflop_game_name(Variant v);
std::optional<Variant> variant_of_preflop_game(const std::string& game);
std::string hand_space_json(Variant v);

// Header and section table of an nlhe_preflop file (§5 rules 1-3 and the game's required sections). Throws
// solfile::FormatError (or std::runtime_error for I/O).
PreflopFile read_preflop_header(const std::string& path);
// The file's tree/v2 equals the tree compiled from its spot (bytes and fingerprint). Throws FormatError.
void verify_tree(const PreflopFile& f, const rules::PreflopTree& tree);
// strategy/preflop as a profile (rows completed with the remainder). Throws FormatError.
std::vector<double> read_profile(const PreflopFile& f, const rules::PreflopTree& tree);
// state/regrets and state/averages in store order (169 x k per decision node). Throws FormatError.
void read_state(const PreflopFile& f, const rules::PreflopTree& tree, std::vector<float>& regrets,
                std::vector<double>& averages);
// Blueprints: the stored tree/v2 equals blueprint_tree_bytes(game) (and the rules fingerprint the spot's).
void verify_blueprint_tree(const PreflopFile& f, const mccfr::nlhe::PreflopGame& game);
// Blueprints: state/* for every decision node of the public tree (classes x k each, store order).
void read_state(const PreflopFile& f, const mccfr::PublicTree& pub, std::vector<float>& regrets,
                std::vector<double>& averages);

// MC10: a loaded blueprint's postflop strategy (strategy/<street>/buckets, f32 as stored).
class FilePostflopPolicy final : public mccfr::nlhe::PostflopPolicy {
 public:
  FilePostflopPolicy(const PreflopFile& f, const mccfr::nlhe::PreflopGame& game);  // throws FormatError
  void row(uint32_t node, uint32_t bucket, double* out) const override;
  uint64_t bytes() const;

 private:
  uint32_t n_pre_ = 0;
  std::vector<uint64_t> offset_;  // per postflop node: first value in its street's array
  std::vector<uint8_t> k_, slot_;
  std::array<std::vector<float>, 3> values_;
};

// The raw bytes of a section ("" when absent).
std::string raw_section(const PreflopFile& f, const std::string& name);

}  // namespace gs::mccfr_engine
