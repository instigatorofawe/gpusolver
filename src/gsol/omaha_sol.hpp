// gs.sol/2 files of the exact heads-up postflop PLO engine hu_postflop_omaha (PL5, docs/design/pl5.md §2.1;
// gsol_format.md §8.8): game "hu_postflop_omaha", the heads-up sections of gsol_format.md §4 with u32 colex hand
// ids in `hands` and the header's layout.hand_space (plo.md §3.3, §6.1). Writer and reader over OmahaSolver; the
// backend (session/omaha_backend.cpp) saves live solves and opens files through them.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/solver_omaha.hpp"
#include "gpusolver/variant.hpp"
#include "gsol/gsol.hpp"

namespace gs::solfile {

inline constexpr const char* kGameHuPostflopOmaha = "hu_postflop_omaha";

// A save the format cannot hold (a record above the reader's chunk bound): the backend answers kUnsupported.
class UnsupportedSave : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// ---- Sections (pl5.md §2.1)
// Per seat 0 then 1: u32 n, n x u32 colex ids (ascending), n x f32 initial weights.
std::string omaha_hands_section(const std::array<HandSet, 2>& hands);
// gsol_format.md §4.3 from the solver's board instances; empty for a river root.
std::string omaha_boards_section(const OmahaSolver& s);
// strategy/<street> (§4.4) from the solver's average strategies; empty when the street has no decision node.
// Throws UnsupportedSave when a record would exceed `max_record` raw bytes (the reader's bound by default).
std::string omaha_strategy_section(const OmahaSolver& s, Street street, uint64_t max_record = kMaxChunkRaw);

// summary/root (§4.5): the pot-share EVs and MES, the exploitability of the saved solve.
struct OmahaSummary {
  std::array<double, 2> ev{}, mes{};
  double exploitability_chips = 0, exploitability_pct = 0;
  uint32_t iteration = 0;
};
std::string omaha_summary_json(const OmahaSummary& s);

// ---- Writing
struct OmahaSaveInput {
  const OmahaSolver* solver = nullptr;  // strategies (a browse-only solver too: Save As of an opened file)
  std::string spot_json;                // the normalized PLO gs.spot/2
  std::string spot_key;                 // "" = omitted
  std::string solution_id;              // UUIDv7
  std::string provenance_json = "{}";   // object
  std::string summary_root_json;        // omaha_summary_json() or the opened file's
  bool rivers = true;                   // false: a No rivers save (no strategy/river)
  std::vector<OptionalSection> optional;  // written after summary/root, required = false
  uint64_t max_record = kMaxChunkRaw;   // tests: a lower cap
};
// The whole file (tests). Throws UnsupportedSave, std::invalid_argument on bad input.
std::string omaha_file_bytes(const OmahaSaveInput& in);
// Atomic save (gsol_format.md §6). Never throws: kUnsupported for UnsupportedSave, other errors as save_container.
api::SaveResult save_omaha(const std::string& file, const OmahaSaveInput& in);

// ---- Reading (pl5.md §3.2)
// Rules 1-3 of gsol_format.md §5 and the game's header: game hu_postflop_omaha, 2 seats, save_mode standard or
// no_rivers, layout.hand_space naming a K-card colex space, the required sections. Throws FormatError, or
// std::runtime_error naming an I/O problem.
FileInfo read_omaha_info(const std::string& path);
bool omaha_rivers_stored(const FileInfo& fi);  // save_mode standard
struct OmahaHandsData {
  std::array<std::vector<HandIndex>, 2> ids;
  std::array<std::vector<float>, 2> weights;
};
// Parses `hands` (ids ascending and below `count`). Throws FormatError.
OmahaHandsData parse_omaha_hands(const std::string& bytes, HandIndex count);
// The section's two hand counts, without the arrays. Throws FormatError.
std::array<int, 2> omaha_hand_counts_of(const FileInfo& fi);
// Throws FormatError unless `hands` equals the solver's hand sets (ids and weights).
void verify_omaha_hands(const FileInfo& fi, const std::array<HandSet, 2>& hands);
// Throws FormatError unless `boards` (when the root is not a river) equals the solver's instances.
void verify_omaha_boards(const FileInfo& fi, const OmahaSolver& s);
// Every stored strategy/<street> into the solver (set_average_strategy per decision instance); a No rivers file has
// none for the river. Throws FormatError.
void load_omaha_strategies(const FileInfo& fi, OmahaSolver& s);

}  // namespace gs::solfile
