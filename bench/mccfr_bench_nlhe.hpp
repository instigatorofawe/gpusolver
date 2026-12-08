// A benchmark-only NLHE game for the MCCFR core (docs/design/mc4.md §3): the real public preflop tree of a
// gs.spot/2 rule profile (the nlhe_mccfr_stub's McTree, which reproduces the tree-count goldens), and, in
// blueprint mode, an abstracted heads-up postflop subtree per flop root built by the HU engine's ActionTree
// (preflop_scope.md §5.3 config B: flop 33/75%, turn and river 50/100%, raise 3x). True card removal: one
// deck, every seat's hole cards and the board dealt per traversal (full ranges: a partial Fisher-Yates
// shuffle, exact for equal weights, mccfr.md §2.2).
//
// Stand-ins, so the benchmark runs before MC2, MC3, MC6, MC8 and MC9 exist (their costs are in the same
// places, so the visit rates are representative; the values are not a real game):
//   * showdowns: OMPEval 7-card ranks, computed lazily once per seat and deal; k-way all-ins split main and
//     side pots by commitment layers (MC2 owns the real N-seat showdown with odd chips and rake);
//   * flop roots without postflop (preflop-only mode): valued by a showdown on the dealt board (MC8's EQR
//     leaves will cost about the same);
//   * postflop buckets: one random u16 load per (seat, street) from a table of the real size (1,286,792 /
//     13,960,050 / 123,156,254 entries: 277 MB), at an index hashed from the cards. The Waugh indexer's own
//     cost (MC2) is not included.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <omp/HandEvaluator.h>

#include "api/stub/mccfr_stub.hpp"
#include "gpusolver/action_tree.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/mccfr/game.hpp"
#include "gpusolver/showdown.hpp"

namespace gs::mccfr::bench {

using gs::kMaxSeats;  // gs_poker's seat limit (showdown.hpp), one source of truth (mc2.md §8)

struct NlheBenchOptions {
  std::string profile = "v1";  // "v1" (preflop_scope.md §2.2) or "pushfold"
  int seats = 6;
  int stack_bb = 100;
  bool postflop = false;  // blueprint mode: abstracted HU postflop below each flop root
  uint32_t buckets = 200;
  bool preflop_pass = true;  // preflop nodes AverageKind::kPass (else SWA everywhere)
  int max_raises = 3;                // raises per street after the opening bet
  double add_allin_threshold = 1e9;  // TreeConfig::add_allin_threshold (1e9: all-in always offered)
};

class NlheBenchGame {
 public:
  struct Deal {
    std::array<std::array<uint8_t, 2>, kMaxSeats> hole{};
    std::array<uint8_t, 5> board{};
    std::array<uint16_t, kMaxSeats> cls{};
    std::array<uint16_t, kMaxSeats> rank{};
    uint32_t rank_valid = 0;
    std::array<std::array<uint16_t, 3>, kMaxSeats> bucket{};
    uint32_t bucket_valid = 0;  // bit 3 * seat + street
  };

  explicit NlheBenchGame(const NlheBenchOptions& o);

  int num_players() const { return n_; }
  const PublicTree& tree() const { return tree_; }

  void deal(RngStream& rng, Deal& d) const {
    uint8_t deck[52];
    for (int i = 0; i < 52; ++i) deck[i] = uint8_t(i);
    const int need = 2 * n_ + 5;
    for (int i = 0; i < need; ++i) {
      const uint32_t j = uint32_t(i) + rng.below(uint32_t(52 - i));
      std::swap(deck[i], deck[j]);
    }
    for (int s = 0; s < n_; ++s) {
      d.hole[size_t(s)] = {deck[2 * s], deck[2 * s + 1]};
      d.cls[size_t(s)] = uint16_t(hand_class_of(Hole{deck[2 * s], deck[2 * s + 1]}));
    }
    for (int i = 0; i < 5; ++i) d.board[size_t(i)] = deck[2 * n_ + i];
    d.rank_valid = 0;
    d.bucket_valid = 0;
  }

  uint32_t infoset_class(uint32_t node, Deal& d) const {
    const PublicNode& n = tree_.nodes[node];
    if (n.aux == kPreflop) return d.cls[n.actor];
    return bucket(d, n.actor, int(n.aux) - 1);
  }
  uint32_t chance_child(uint32_t, Deal&) const { return 0; }
  double utility(uint32_t node, int p, Deal& d) const;

  // Summary for the benchmark report.
  struct Summary {
    int64_t preflop_decisions = 0, preflop_actions = 0, flop_roots = 0, postflop_decisions = 0,
            postflop_actions = 0, distinct_postflop_templates = 0;
    std::array<int64_t, 3> postflop_by_street{};
  };
  const Summary& summary() const { return summary_; }
  // Per postflop template: (pot, effective stack) -> decision nodes per street.
  std::vector<std::string> describe_templates() const;

 private:
  static constexpr uint32_t kPreflop = 0;  // PublicNode::aux of decision nodes: 0 preflop, 1 + street postflop

  struct Term {
    enum Kind : uint8_t { kFoldPre, kShowdownPre, kLeaf, kFoldPost, kShowdownPost } kind = kFoldPre;
    uint32_t pre = 0;            // McTree node where preflop ended (the terminal itself or the flop root)
    std::array<int32_t, 2> post{};  // postflop chips of OOP, IP since the flop root
    int8_t folder = -1;          // postflop: 0 OOP, 1 IP
    uint8_t oop = 0, ip = 0;     // seats of the heads-up pot
  };

  uint32_t add_preflop(uint32_t mc);
  uint32_t add_postflop(const ActionTree& at, uint32_t at_node, uint32_t mc_root, uint8_t oop, uint8_t ip);
  uint16_t rank_of_seat(Deal& d, int s) const;
  uint32_t bucket(Deal& d, int s, int street) const;
  double showdown(const Term& t, int p, Deal& d) const;

  NlheBenchOptions opts_;
  int n_ = 0;
  std::unique_ptr<api::stub::McTree> mc_;
  PublicTree tree_;
  std::vector<Term> terms_;
  std::vector<uint32_t> pre_of_;  // per public node: the McTree node of its preflop line
  std::map<std::pair<int64_t, int64_t>, std::unique_ptr<ActionTree>> templates_;
  std::array<std::vector<uint16_t>, 3> bucket_tables_;
  omp::HandEvaluator eval_;
  Summary summary_;
};

}  // namespace gs::mccfr::bench
