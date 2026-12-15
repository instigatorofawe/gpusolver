// gs.sol/2 production writer and reader for heads-up postflop solutions (E7a; contract C9,
// docs/design/gsol_format.md: §1-7 the section encodings, §8 gs.sol/2; game "hu_postflop" since MC0b, §8.6).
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
#include "gpusolver/arena.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/solver.hpp"
#include "gpusolver/tree_layout.hpp"
#include "gsol/json.hpp"

namespace gs::solfile {

inline constexpr char kMagic[6] = {'G', 'S', 'S', 'O', 'L', '\0'};
inline constexpr uint32_t kVersion = 2;  // gs.sol/2 (MC0b); gs.sol/1 files are refused (kLegacyMessage)
inline constexpr const char* kSchema = "gs.sol/2";
inline constexpr const char* kGameHuPostflop = "hu_postflop";  // header `game` of a heads-up postflop solution
// The kFormat message for a gs.sol/1 file (version 1): no reader, no converter (user decision 2026-12-07,
// gsol_format.md §8.6 option B).
inline constexpr const char* kLegacyMessage =
    "this solution was made by an older version of iSolver (gs.sol/1) and can no longer be opened; solve the "
    "spot again";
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
// Largest-remainder u8 quantization of one hand's k action probabilities (TR4, lean saves).
// p[a * stride] = action a. Writes k values summing to 255.
void quantize_u8(const float* p, size_t stride, int k, uint8_t* q);

// ---- Sections
std::string tree_section(const ActionTree& tree);
// Bet-size provenance optional section (E8b; codec "json", gs.tree_provenance/1). Empty when !tree.has_provenance().
std::string tree_provenance_section(const ActionTree& tree);
// Parses gs.tree_provenance/1 JSON and attaches it to `tree` (validates schema, pool, node count). Throws FormatError.
void load_tree_provenance(const std::string& bytes, ActionTree& tree);
std::string hands_section(const std::array<std::vector<Hole>, 2>& hands, const std::array<std::vector<float>, 2>& weights);
// Board instances (§4.3); empty for a river-rooted tree (no chance nodes).
std::string boards_section(const TreeLayout& layout);
bool has_boards_section(const ActionTree& tree);
// strategy/<street> (§4.4) from the solver's average strategies; empty when the street has no decision nodes.
std::string strategy_section(const Solver& s, Street street);
// strategy/<street> (kind = 2, u8 largest-remainder summing to 255) for Lean saves (TR4).
std::string strategy_section_u8(const Solver& s, Street street);
// Bytes of the summary/root JSON from the solver's current average strategy (§4.5).
std::string summary_root(Solver& s);

// ---- v0.2 sections (E7b; gsol_format.md §4.6)
// Chunked sections share strategy/<street>'s layout (§4.4): a 16-byte head (u8 kind, 3 reserved bytes,
// u32 record_count, u32 chunk_count, u32 reserved), the chunk table, the chunk data. `kind`: 1 u16 strategy,
// 2 u8 strategy, 3 f32 solver state (state/<street>), 4 values (values/<street>).
inline constexpr uint8_t kChunkKindState = 3, kChunkKindValues = 4;
inline constexpr int kZstdLevelState = 1;  // state sections are large and compress little: the fastest level
inline constexpr int16_t kNoValueI16 = -32768;  // values/<street>: a hand without a value (blocked, no matchups)
// Head byte 1 of a chunked section (v0.2): flags. kChunkFlagCrc32: the head's last u32 holds the CRC-32 of the
// raw record bytes in record order (all chunks decoded and concatenated). state/<street> always sets it.
inline constexpr uint8_t kChunkFlagCrc32 = 1;
// CRC-32 (ISO-HDLC, the zlib / PNG crc32: reflected 0xEDB88320, init and final xor 0xFFFFFFFF), continued from
// `crc` (0 to start): crc32(crc32(0, a), b) == crc32 of a then b.
uint32_t crc32(uint32_t crc, const void* data, size_t n);
// Writes `records` records (record(i, out) appends record i to `out`), whole records per chunk of at most
// kChunkMaxRaw raw bytes (the §4.4 rule), zstd at `level` unless the chunk is small or does not shrink;
// `checksum` sets kChunkFlagCrc32.
using RecordWriter = std::function<void(uint64_t record, std::string& out)>;
std::string chunked_section(uint8_t kind, uint64_t records, const RecordWriter& record, int level = kZstdLevel,
                            bool checksum = false);
// Reads a chunked section of `kind` with `records` records of record_bytes(i) bytes each and calls
// consume(i, bytes) in order; every check of §5 rule 4, and the CRC-32 when the section has one
// (`require_checksum`: a section without one is malformed). The CRC is checked after the last record, so
// consume() may have seen damaged records when this throws. Throws FormatError.
using RecordSize = std::function<size_t(uint64_t record)>;
using RecordReader = std::function<void(uint64_t record, const char* bytes)>;
struct FileInfo;
struct SectionRef;
void read_chunked(const FileInfo& f, const SectionRef& s, uint8_t kind, uint64_t records, const RecordSize& record_bytes,
                  const RecordReader& consume, bool require_checksum = false);

// Decision node ids of a street (node-id order: the record order of every per-street section).
std::vector<uint32_t> street_decisions(const ActionTree& tree, Street street);
const char* section_street(Street s);  // "flop" | "turn" | "river"

// state/<street> (Full saves): per decision node instance (node-major, layout board order), the regrets then the
// cumulative strategy, each k x num_hands(actor) f32, action-major, every hand (blocked ones included), read
// from `arena` at s.layout()'s kRegret / kCumStrategy offsets. Empty when the street has no decision nodes.
std::string state_section(const Solver& s, const Arena& arena, Street street);
// The header's "state" member of a Full save: {"dtype":"f32","iteration":n,"dcfr":{...}}.
std::string state_header_json(uint32_t iteration);

struct OptionalSection {
  std::string name, codec, street;
  std::string bytes;
};

// ---- Writing
struct StandardInput {
  Solver* solver = nullptr;            // the solve (strategies, root values, best responses)
  bool isomorphism = false;            // the solve's suit isomorphism
  std::string spot_json;               // gs.spot/2 (canonicalized by the writer)
  std::string spot_key;                // "" = omitted
  std::string solution_id;             // UUIDv7
  std::string provenance_json = "{}";  // object (canonicalized)
  // summary/root JSON to store unchanged (canonicalized); "" = computed from the solver (summary_root). A
  // re-save of a loaded solution passes the stored one: the rebuilt solver never iterated and its values come
  // from the dequantized strategy, so recomputing would record iteration 0 and metrics that differ from the
  // provenance.
  std::string summary_root_json;
  // v0.2 (E7b): "standard", "full", or "lean" (TR4); the header member "state" (Full saves: state_header_json());
  // optional sections written after the required ones (required = false), in this order.
  std::string save_mode = "standard";
  bool quant_u8 = false;  // TR4: write strategy/<street> as kind = 2 (u8), layout.quant = "u8", save_mode = "lean"
  std::string state_json;
  std::vector<OptionalSection> optional;
};
// The whole file (tests; small spots).
std::string standard_bytes(const StandardInput& in);
// Atomic, crash-safe save: `<file>.tmp-<solution_id>`, F_FULLFSYNC, rename, directory fsync. Never throws;
// errors in the status.
api::SaveResult save_standard(const std::string& file, const StandardInput& in);

// ---- Generic container (MC6: gs.sol/2 files of other games, gsol_format.md §8)
struct ContainerSection {
  std::string name, codec, street;
  std::string bytes;
  bool required = true;
};
// The whole file: `header` (an object without "sections") gets the section table (64-byte aligned offsets) and is
// written canonically, then the sections in order.
std::string container_bytes(json::Value header, const std::vector<ContainerSection>& sections);
// The same, written atomically like save_standard (`<file>.tmp-<solution_id>`, sync, rename). Never throws.
api::SaveResult save_container(const std::string& file, const std::string& solution_id, const json::Value& header,
                               const std::vector<ContainerSection>& sections);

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
// Reads and validates the preamble, header and section table (rules 1-3 of §5) of a heads-up postflop file
// (game "hu_postflop", 2 seats, its required sections). Throws FormatError, or std::runtime_error naming an I/O
// problem (the facade maps it to kIo).
FileInfo read_info(const std::string& path);
// Rules 1-3 for any game (MC6): preamble, version, schema, the section table; a required section whose name
// `known_required` does not accept is a FormatError (§5 rule 3). The caller checks `game` and its sections.
FileInfo read_container(const std::string& path, const std::function<bool(const std::string&)>& known_required);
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

// ---- v0.2 reading (E7b)
// The stored state of a Full save: the header's state.iteration (FormatError without a Full header).
uint32_t state_iteration(const FileInfo& f);
// Restores every state/<street> section into `arena` at `layout`'s offsets (tree and hands must match the file:
// check them first). Throws FormatError when a street's section is missing or malformed.
void load_state(const FileInfo& f, const ActionTree& tree, const TreeLayout& layout, Arena& arena);
// Decodes values/<street> (gsol_format.md §4.6): sink(at, seat, ev, equity) per record and seat, num_hands(seat)
// floats each; ev is NaN for hands without a value.
using ValuesSink = std::function<void(NodeRef at, int seat, const float* ev, const float* equity)>;
void read_values(const FileInfo& f, const SectionRef& s, const Solver& solver, const ValuesSink& sink);

}  // namespace gs::solfile
