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
// A backend whose capabilities do not list "nlhe" (a PLO solution, pl4.md §11.3) is served by the hand-space
// path when hand_space_runouts() holds (PL7e, pl7e.md §3: range-level child NodeView aggregates, weights from
// query_hands "holds" at the chance node); any other one answers kUnsupported.
RunoutReport runout_report(session::SolveBackend& b, const RunoutQuery& q, const std::function<bool()>& cancelled);
// Whether capabilities list the hold'em variant (PL4b: the 1,326-combo runout report).
bool holdem_variant(const Capabilities& c);
// PL7e (pl7e.md §3): whether a solution without 1,326-combo node views gets runout reports from its hand
// tables: a heads-up postflop solution with hand_tables that is exact (no card abstraction, not sampled; the
// PLO4 blueprint keeps runouts off).
bool hand_space_runouts(const Capabilities& c);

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
// Checks and compiles gs.spot/2 text (check_spot's rules). nullptr with `out` = the first error
// (kInvalidArgument, or kFormat for a gs.spot/1; location = its JSON pointer) when the spot is not valid; a
// PLO spot is refused at /game/variant (describe_tree serves PLO spots: it needs no compiled hold'em spot).
// When `tree_provenance_json` is non-empty (gs.tree_provenance/1 from a live build), attaches it to the tree
// so entered size texts match.
std::shared_ptr<const SpotTree> spot_tree(const std::string& spot_json, Status& out,
                                          const std::string& tree_provenance_json = {});

// E8: template tree description (counts + outline + normalized spot/key) without building a solver.
TreeDescription describe_tree_impl(const std::string& spot_json, const std::string& from_path, int32_t depth);

// MC21a (preflop_describe.cpp): a preflop-rooted spot (check_spot's routing: start.street "preflop", or a rules
// tree without a street), and its description: the rules tree with tree.edits applied, compiled with provenance.
// `from_path` is a C4 path or an edit selector. When the tree builds but the spot has errors (stale or refused
// edits), status is the first error and the rest is filled.
bool preflop_rooted_spot(const std::string& spot_json);
TreeDescription describe_preflop(const std::string& spot_json, const std::string& from_path, int32_t depth);

}  // namespace gs::api::detail
