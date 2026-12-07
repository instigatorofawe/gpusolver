// E9: the v0.2 queries of gs::api (gui_contracts.md §4.3-§4.4) over any session::SolveBackend: runout reports,
// the line-frequency fallback for backends whose navigate() does not compute it, and tree outlines (from the
// spot's template tree for the HU engine; composed from navigate() / chance() for the W0 stub, whose
// synthetic tree is not the spot's). The facade (facade.cpp) runs the backend parts inside one worker round
// trip; not part of C1.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/api/types.hpp"
#include "nav/navigator.hpp"
#include "session/hu_spot.hpp"
#include "session/solve_backend.hpp"

namespace gs::api::detail {

// The runout report of q.path_template from the backend's v0.1 queries: one chance() and one node() at the
// chance node, then one navigate() per available card (gui_contracts.md §4.3). `cancelled` is polled between
// cards (the facade's watermark check): when it turns true the answer is kCancelled.
RunoutReport runout_report(session::SolveBackend& b, const RunoutQuery& q, const std::function<bool()>& cancelled);

// Fills NodeHeader::line_freq on `r` (every line header, and the node's header) from node() reach queries,
// for a backend that left them at -1 although the query asked kLineFreq. `path` is the query's path.
void fill_line_freq(session::SolveBackend& b, const std::string& path, NavResult& r);
void fill_line_freq(session::SolveBackend& b, const std::string& path, NodeView& v);

// The template outline composed from navigate() / chance() (one walk per node; the stub's trees are small).
TreeOutline compose_outline(session::SolveBackend& b, const std::string& from_path, int32_t depth);

// A spot's template tree (no solver): the HU engine's tree for the spot, with a tree-only navigator over it.
struct SpotTree {
  session::HuSpot spot;
  std::unique_ptr<ActionTree> tree;
  std::unique_ptr<nav::Navigator> nav;
};
// Checks and compiles gs.spot/1 text (check_spot's rules). nullptr with `out` = the first error
// (kInvalidArgument, location = its JSON pointer) when the spot is not valid.
std::shared_ptr<const SpotTree> spot_tree(const std::string& spot_json, Status& out);

// E8: loads a SpotTree from a gs.sol/1 file's stored `tree` section (not rebuilding from spot defaults),
// so Solution::outline() on a loaded solution reflects the stored tree.
std::shared_ptr<const SpotTree> spot_tree_from_file(const std::string& file, Status& out);

// E8: template tree description (counts + outline + normalized spot/key) without building a solver.
TreeDescription describe_tree_impl(const std::string& spot_json, const std::string& from_path, int32_t depth);

}  // namespace gs::api::detail
