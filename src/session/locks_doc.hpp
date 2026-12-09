// gs.locks/1 documents (E10, E10b; gui_contracts.md §4.13, schemas/gs.locks.v1.json): the parser and the
// normalized form, shared by the engines that lock nodes (the heads-up engine: hu_locks.cpp; nlhe_mccfr: MC18,
// src/mccfr_engine/preflop_locks.cpp). Each engine resolves the paths and checks the rows against its own tree.
#pragma once

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "gpusolver/api/types.hpp"

namespace gs::session::locks_doc {

// A malformed document: message and JSON pointer.
struct DocError : std::invalid_argument {
  std::string pointer;
  DocError(const std::string& msg, std::string ptr) : std::invalid_argument(msg), pointer(std::move(ptr)) {}
};

struct ParsedLock {
  std::string path;
  bool all_runouts = false;
  bool lock = true;                      // false = write once without locking (E10b)
  std::vector<std::string> actions;      // optional guard
  std::vector<std::vector<float>> rows;  // k x 1326
  std::vector<uint8_t> combos;           // 1326 or empty
  std::optional<api::Status> error;      // set if this lock entry failed parsing
};

struct ParsedDoc {
  bool apply_to_class = false;
  std::vector<ParsedLock> locks;
};

// Parses a document. Throws DocError for a document-level problem (not JSON, no "schema":"gs.locks/1", a bad
// "isomorphism" or "locks"); an entry that fails is kept with its `error` set (every failing lock is reported).
ParsedDoc parse_doc(const std::string& text);
// The normalized document (stored in saves and returned by get_locks): compact, keys sorted, floats %.9g.
std::string normalized_json(const ParsedDoc& d);
// Whether combo c is locked by the entry: in its combos mask (if any) and a row with a positive sum.
bool locked_combo(const ParsedLock& l, int c);

}  // namespace gs::session::locks_doc
