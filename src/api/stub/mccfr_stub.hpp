// nlhe_mccfr_stub: the synthetic MCCFR engine of MC0 (docs/design/mccfr.md §9), the W0 stub pattern for the
// N-seat preflop engine. It builds the real public preflop tree of a gs.spot/2 rule profile (the reference
// semantics of docs/design/spot_v2.md §5, the same as tools/mccfr/rules_tree.py, which the tests pin it to),
// then serves C1 queries with deterministic pseudo-random class strategies and values that converge with the
// iteration count. No sampling, no regrets: it lets the GUI's preflop browser (MC7), the C7 fixtures and the
// contract tests run before the engine (MC4, MC6) exists. Flop roots are chance nodes that deal 3 cards and
// end the solution (the M2 shape: postflop is not part of it). McTree is built by MC3's rule compiler; MC6's
// backend replaces the rest. Nothing here is used by a real engine.
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "gpusolver/api/types.hpp"
#include "gpusolver/mccfr/preflop_tree.hpp"
#include "gpusolver/mccfr/rules.hpp"
#include "session/solve_backend.hpp"

namespace gs::api::stub {

// Canonical position names in seat order (spot_v2.md §3): HU [BB, SB]; N >= 3: SB, BB, early ... late, BTN.
std::vector<std::string> mc_position_names(int seats);

// A parsed preflop-rooted gs.spot/2 document (tolerant: only what the stub needs).
struct McSpot {
  int n = 0;
  std::vector<std::string> ids, positions;
  std::vector<int64_t> stack;  // chips at the start of the hand, before blinds and antes
  int64_t bb = 100, sb = 50, ante = 0;
  double chip_unit = 1;
  std::string ante_mode = "none";
  int max_post = 2;
  bool open_limps = false;  // tree.open_limps: limps beyond the SB completing when folded to (rule 4a)
  gs::mccfr::rules::RulesSpot rules;  // the spot as the rule compiler reads it (MC3)
  std::vector<std::array<float, kNumCombos>> weights;  // per seat; absent range = every combo
  std::string spot_json;
};
// Throws std::invalid_argument for text that is not a preflop-rooted gs.spot/2 document with a rules tree, or
// a gs.spotdoc/2 holding one (empty text = the default spot), or whose rules the compiler's parser rejects (the
// message starts with the diagnostic's pointer).
McSpot parse_mc_spot(const std::string& spot_json);
// The default spot: 6-max, 100bb, blinds 0.5/1 (bb = 100 chips), no ante, rake-free, the v1 profile of
// preflop_scope.md §2.2 (the user's first 6-max game, decision 2026-12-07).
const std::string& default_mc_spot_json();

// The action form (token, label, pot fraction, size bucket) of edge e of decision `id` of a compiled preflop tree:
// the stub's and the engines' node headers, and the preflop outline (describe_tree, MC21a).
Action preflop_action(const gs::mccfr::rules::PreflopTree& t, int32_t id, const gs::mccfr::rules::Edge& e);

enum class McKind : uint8_t { kDecision, kFold, kShowdown, kFlop };
struct McNode {
  McKind kind = McKind::kDecision;
  int32_t parent = -1, index_in_parent = -1, actor = -1, level = 0;
  std::string path;                     // canonical ("-" = root)
  std::vector<int64_t> commit, dead, behind;  // per seat: street commitment (blinds count), antes, chips behind
  std::vector<uint8_t> folded;
  ActionVec actions;                    // decisions: in canonical order (fold, check, call, raises, all-in)
  std::vector<int32_t> children;        // parallel to actions
  std::string pot_type;                 // flop roots: limped / srp / 3bp / 4bp / 5bp+
  int64_t pot() const;
  int live() const;
};

// The public preflop tree, expanded (10-max with two sizes per level: about 58k nodes) by MC3's rule compiler
// (include/gpusolver/mccfr/preflop_tree.hpp) and copied into the stub's node form. A decision without a legal
// action throws std::invalid_argument ("/tree/preflop: ..."), a multiway flop root std::logic_error ("/tree: ...").
class McTree {
 public:
  explicit McTree(McSpot spot);
  const McSpot& spot() const { return spot_; }
  const std::vector<McNode>& nodes() const { return nodes_; }
  const McNode& node(int32_t id) const { return nodes_[size_t(id)]; }
  // Walks a canonical path (optional "seat:" prefixes are checked against the actor). Returns the node ids
  // from the root; empty with `err` set (kInvalidArgument malformed, kNotFound absent; location = the token).
  std::vector<int32_t> walk(const std::string& path, Status& err) const;

  struct Counts {
    int64_t decisions = 0, actions = 0, fold_terminals = 0, allin_terminals = 0, flop_roots = 0;
    std::array<int64_t, 11> allin_by_players{};
  };
  const Counts& counts() const { return counts_; }

 private:
  McSpot spot_;
  std::vector<McNode> nodes_;
  Counts counts_;
};

EngineInfo mccfr_stub_engine_info();

struct McStubOptions {
  double ms_per_iteration = 2;  // simulated work per iteration (sleep)
};
std::unique_ptr<session::SolveBackend> make_mccfr_stub_backend(McStubOptions opts = {});

}  // namespace gs::api::stub
