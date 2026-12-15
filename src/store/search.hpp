// gs.store.query/1 parsing, the Library search grammar and record filtering / ordering (contract C11,
// docs/design/gui_contracts.md §4.6, schemas/gs.store.v1.json). Pure functions over in-memory records, so the
// grammar is tested without an index.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "gpusolver/api/types.hpp"
#include "gpusolver/cards.hpp"

namespace gs::store {

struct FileRow {
  std::string path;
  std::optional<std::string> relative;  // inside the library root only
  int64_t bytes = 0, mtime_ns = 0;
  bool missing = false;
};
struct SeatRow {
  int index = 0;
  std::string id, role;
  std::optional<double> ev, equity, mes;
};
struct Record {
  std::string solution_id, spot_key, family_key, parent_id, title, save_mode, engine, engine_version, backend, created;
  int64_t iterations = 0;
  std::optional<double> wall_s, primary_value, exploitability_pct;
  std::string primary_metric;
  bool isomorphism = false;
  std::string variant, board, street;
  double pot = 0, eff_stack = 0, bb = 0, rake_pct = 0;
  std::string spot_json, header_json;
  std::vector<SeatRow> seats;
  std::vector<std::string> tags;
  std::vector<FileRow> files;  // existing first, then by path
  bool missing() const;        // every file is missing
  int64_t bytes() const;       // the largest file
};

// One search-text filter (§4.6 grammar).
struct Token {
  enum Kind { kBoardRanks, kBoardCards, kTag, kSpot, kFamily, kEngine, kMode, kExploLt, kExploLe, kMissing, kWord } kind;
  std::string text;          // the token as typed
  std::string value;         // lower-cased for tag / word; as given otherwise
  std::vector<int> ranks;    // kBoardRanks: 0 = deuce .. 12 = ace
  std::vector<Card> cards;   // kBoardCards
  double number = 0;         // explo
};

struct Query {
  std::vector<Token> tokens;
  std::optional<std::string> solution_id, spot_key, family_key, folder;
  std::vector<std::string> tags;  // lower-cased; all required
  std::optional<double> max_exploitability_pct;
  bool include_missing = true;
  std::string order_by = "created";
  bool descending = true;
  int64_t offset = 0, limit = 500;
  bool include_spot = false, include_provenance = false, include_nodes = false;
};

// Parses a gs.store.query/1 document. On error: kInvalidArgument (or kParseError for malformed JSON) with
// `location` = the offending member or search token.
api::Status parse_query(const std::string& json_text, Query& out);
// Parses the search text alone (the `text` member).
api::Status parse_search(const std::string& text, std::vector<Token>& out);

bool matches(const Query& q, const Record& r);
// Sorts by q.order_by / q.descending (ties: solution_id ascending; records without exploitability last).
void order(const Query& q, std::vector<const Record*>& rs);

std::string lower(std::string s);
std::vector<int> board_ranks(const std::string& board);  // ranks of the board's cards in board order

}  // namespace gs::store
