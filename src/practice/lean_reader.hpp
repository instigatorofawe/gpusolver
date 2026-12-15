// TR2 (docs/design/trainer.md §7.2): lean strategy-only reader for hu_postflop, mw3_postflop, and
// nlhe_postflop3 gs.sol/2 files (reads header, tree, hands, boards, summary/root, and chunk index tables only;
// decompresses strategy/values chunks on demand through a bounded LRU cache without allocating a solver arena).
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "gpusolver/api/types.hpp"
#include "practice/source.hpp"

namespace gs::practice {

struct LeanReaderOptions {
  size_t max_cached_chunks = 32;      // <= ~32 MiB chunk LRU cache
  std::string abstraction_file = {};  // optional gs.abs/1 override for nlhe_postflop3
};

// Returns true if `file` is a gs.sol/2 file supported by the lean reader (hu_postflop, mw3_postflop, nlhe_postflop3).
bool can_open_lean(const std::string& file);

// Opens `file` as a lightweight arena-free gs::practice::Source. Returns nullptr with `out` set on error.
std::shared_ptr<Source> open_lean_source(const std::string& file, api::Status& out,
                                         const LeanReaderOptions& opts = {});

}  // namespace gs::practice
