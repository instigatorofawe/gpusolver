// gs::store::Library: the solution library index behind gs::api::Store (E7b; contract C11,
// docs/design/gui_contracts.md §4.6, schemas/gs.index.v1.sql, schemas/gs.store.v1.json).
//
// The index (<root>/.index/index.sqlite, SQLite, WAL) is a cache rebuilt from the files: the .isol headers and
// their small summary sections (never the strategy or state sections), the .ispot documents under <root>/Trees
// and <root>/tags.json (gs.tags/1, the truth for tags). An index of another version, or one SQLite cannot
// open, is deleted and rebuilt (by the next scan). Broken files are recorded in scan_errors and reported as
// issues; an unchanged broken file is not read again.
//
// Thread-safe (one connection behind a mutex). Methods throw StoreError (a code and a message) or
// std::bad_alloc; the facade (src/api/store_api.cpp) turns them into Status values.
#pragma once

#include <memory>
#include <stdexcept>
#include <string>

#include "gpusolver/api/types.hpp"

namespace gs::store {

class StoreError : public std::runtime_error {
 public:
  StoreError(api::Code c, const std::string& m, std::string location = {})
      : std::runtime_error(m), code(c), location(std::move(location)) {}
  api::Code code;
  std::string location;
};

class Library {
 public:
  // Opens or creates <root>/.index/index.sqlite (and the root folder). Does not scan.
  explicit Library(const std::string& root);
  ~Library();
  Library(const Library&) = delete;
  Library& operator=(const Library&) = delete;

  const std::string& root() const;
  // "" = the root (also drops rows of gone files inside it, flags outside files missing, re-reads tags.json);
  // a folder (recursively: *.isol anywhere, *.ispot under <root>/Trees); or one file. A single-file scan's
  // failure is also its status; a folder scan fails only when it cannot run (the folder does not exist).
  api::StoreScan scan(const std::string& path);
  std::string list_json(const std::string& query_json);  // gs.store.query/1 -> gs.store.list/1
  std::string get_json(const std::string& solution_id);  // gs.store.list/1, 0 or 1 record (+ spot, provenance)
  api::Status set_tags(const std::string& solution_id, const api::StringVec& tags);
  std::string tags_json();      // gs.store.tags/1
  std::string families_json();  // gs.store.families/1 (TR2: flop-set families + coverage)
  api::Status remove(const std::string& solution_id, bool delete_file);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// gs.store.list/1 / gs.store.tags/1 with no records and this status (errors of the facade).
std::string error_list_json(const api::Status& st);
std::string error_tags_json(const api::Status& st);

}  // namespace gs::store
