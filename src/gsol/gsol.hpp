// gs.sol/1 production writer and reader (E7a; contract C9, docs/design/gsol_format.md).
//
// Writer: Standard mode (tree, hands, boards, strategy/<street> as u16 with zstd chunks, summary/root). Its output
// equals the hand-made golden writer's (tools/gsol_golden) byte for byte on the same input
// (tests/api/test_gsol_e7a.cpp). Runs on the job's worker (SolveBackend::save) or on a loaded solution.
// Reader: header and section table with every check of gsol_format.md §5, section and chunk decoding with
// bounds checks (hostile input gives an exception, never a crash), and the strategy bulk-load into a Solver.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/solver.hpp"
#include "gpusolver/tree_layout.hpp"
#include "gsol/json.hpp"

namespace gs::solfile {

inline constexpr char kMagic[6] = {'G', 'S', 'S', 'O', 'L', '\0'};
inline constexpr uint32_t kVersion = 1;
inline constexpr size_t kAlign = 64;
inline constexpr size_t kPreamble = 18;
inline constexpr size_t kTreeRecordBytes = 32;
inline constexpr size_t kChunkMaxRaw = size_t(1) << 20;   // writer: whole records, at most this many raw bytes
inline constexpr size_t kChunkMinCompress = 4096;        // smaller chunks are stored raw
inline constexpr int kZstdLevel = 3;
inline constexpr uint64_t kMaxHeaderBytes = uint64_t(64) << 20;
inline constexpr uint64_t kMaxChunkRaw = uint64_t(64) << 20;  // reader bound per chunk

class FormatError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

uint64_t fnv1a64(const void* p, size_t n);
std::string hex64(uint64_t v);
std::string fingerprint(const std::string& bytes);  // "fnv1a64:<16 hex>"

// Largest-remainder u16 quantization of one hand's k action probabilities (gsol_format.md §4.4).
// p[a * stride] = action a. Writes k values summing to 65535.
void quantize_u16(const float* p, size_t stride, int k, uint16_t* q);

// ---- Sections
std::string tree_section(const ActionTree& tree);
std::string hands_section(const std::array<std::vector<Hole>, 2>& hands, const std::array<std::vector<float>, 2>& weights);
// Board instances (§4.3); empty for a river-rooted tree (no chance nodes).
std::string boards_section(const TreeLayout& layout);
bool has_boards_section(const ActionTree& tree);
// strategy/<street> (§4.4) from the solver's average strategies; empty when the street has no decision nodes.
std::string strategy_section(const Solver& s, Street street);
// Bytes of the summary/root JSON from the solver's current average strategy (§4.5).
std::string summary_root(Solver& s);

// ---- Writing
struct StandardInput {
  Solver* solver = nullptr;            // the solve (strategies, root values, best responses)
  bool isomorphism = false;            // the solve's suit isomorphism
  std::string spot_json;               // gs.spot/1 (canonicalized by the writer)
  std::string spot_key;                // "" = omitted
  std::string solution_id;             // UUIDv7
  std::string provenance_json = "{}";  // object (canonicalized)
  // summary/root JSON to store unchanged (canonicalized); "" = computed from the solver (summary_root). A
  // re-save of a loaded solution passes the stored one: the rebuilt solver never iterated and its values come
  // from the dequantized strategy, so recomputing would record iteration 0 and metrics that differ from the
  // provenance.
  std::string summary_root_json;
};
// The whole file (tests; small spots).
std::string standard_bytes(const StandardInput& in);
// Atomic, crash-safe save: `<file>.tmp-<solution_id>`, F_FULLFSYNC, rename, directory fsync. Never throws;
// errors in the status.
api::SaveResult save_standard(const std::string& file, const StandardInput& in);

// Provenance object (gsol_format.md §3) from a final progress snapshot.
std::string make_provenance(const api::Progress& p, const std::string& backend, const std::string& options_json,
                            uint32_t iterations);

// ---- Reading
struct SectionRef {
  std::string name, codec, street;
  bool required = true;
  uint64_t offset = 0, length = 0;  // offset relative to data_start
};
struct FileInfo {
  std::string path;
  std::string header_text;
  json::Value header;
  std::vector<SectionRef> sections;
  uint64_t data_start = 0, file_size = 0;
  const SectionRef* find(const std::string& name) const;
};
// Reads and validates the preamble, header and section table (rules 1-3 of §5). Throws FormatError, or
// std::runtime_error naming an I/O problem (the facade maps it to kIo).
FileInfo read_info(const std::string& path);
std::string read_section(const FileInfo& f, const SectionRef& s);

struct TreeRecord {
  uint32_t parent = 0;
  uint8_t kind = 0, street = 0, actor = 0, action = 0, children = 0, flags = 0, child_index = 0;
  int32_t amount = 0, commit0 = 0, commit1 = 0, pot = 0;
};
std::vector<TreeRecord> parse_tree(const std::string& bytes);
struct HandsData {
  std::array<std::vector<uint16_t>, 2> combos;
  std::array<std::vector<float>, 2> weights;
};
HandsData parse_hands(const std::string& bytes);

// Decodes strategy/<street> and calls `sink(record, node, board, strategy)` per record with the action-major
// k x num_hands(actor) strategy (blocked hands uniform). The record order follows tree + layout; every chunk
// must be consumed exactly. Throws FormatError.
using StrategySink = std::function<void(NodeRef at, const float* strategy)>;
void read_strategy(const FileInfo& f, const SectionRef& s, const Solver& solver, const StrategySink& sink);
// Loads every strategy section into the solver (set_average_strategy per decision node instance).
void load_strategies(const FileInfo& f, Solver& solver);

}  // namespace gs::solfile
