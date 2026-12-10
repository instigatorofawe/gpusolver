// Exact evaluation of a heads-up blueprint restricted to a few fixed flops (MC11c step 1; docs/design/mc11c.md §2-§3).
//
// The game is nlhe_mccfr's own (PreflopGame) with two seats and a restricted flop set (GameSettings::flops): the flop
// from the set by weight, the hole cards and the turn and river from the cards left, the blueprint's postflop over
// card buckets (or flop roots as leaves without one). Small enough to walk exactly: vectors over (flop, hand), (flop,
// turn, hand) and (flop, turn, river, hand), the opponent's reach times chance going down, the responder's values
// coming up, true card removal at every terminal (showdowns by the sorted-rank sweep with per-card blocker sums,
// folds by blocker sums). Every terminal pays what the game's utility() pays: its payoffs are read from the game
// on forced-rank deals (win, lose, split) or forced classes (EQR leaves), so rake, odd chips and dead money match.
//
// What it computes for a profile (Policy: the class profile preflop, bucket rows postflop):
//  * each seat's value (chips per hand);
//  * the best response with perfect recall of the responder's own bucket sequence ("PR"): the responder's infoset
//    at a postflop node is (node, class, flop bucket, ..., this street's bucket) instead of (node, this street's
//    bucket). A refinement of the abstract infosets with perfect recall, so the backward walk is exact for it, and
//    its gain is an UPPER bound on the gain of any strategy the abstraction can express. With fine buckets the
//    sequence nearly identifies the hand and the board, so this bound approaches the real-game best response and
//    shares its abstraction floor (mc11c.md §2.2);
//  * an abstract best response ("IR", a LOWER bound): a pure strategy over the abstract infosets (node, class)
//    preflop and (node, bucket) postflop, found by coordinate ascent. Sweep 0 starts from the profile's own play:
//    bottom-up, each abstract infoset takes the action that maximizes the sum over its members of (own reach under
//    the strategy above it, as it stands) x (opponent reach x chance) x (value under the picks below it); each such
//    change cannot lower the responder's value, so the result is at least the profile's value. Later sweeps repeat
//    from the previous picks. Groups the strategy above never reaches take the unweighted (counterfactual) argmax.
//    The exact abstract best response under imperfect recall is NP-hard in general; this is a valid abstract
//    deviation, so its gain is a lower bound on the abstract exploitability. With perfect recall (no postflop, or a
//    lossless map) sweep 0 is the exact best response and equals PR;
//  * preflop counterfactual action values per class and the opponent's reach mass per class (for the EV measures,
//    converge.hpp), and each seat's game value per hand class.
//
// Memory: a value vector at the river is (flops x 49 x 48 x 1326) doubles, 25 MB per flop; a walk holds a few dozen
// of them (bytes() for the fixed tables, peak_bytes() after a run). Runtime: dominated by river terminals, about
// (river nodes) x flops x 2352 x 1081 hand updates per pass. Two seats, full or weighted ranges, any rake; refused:
// hu_combo, more than two seats, no flop set.
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/nlhe_game.hpp"

namespace gs::mccfr::nlhe {

struct FlopsEvalOptions {
  bool pr_best_response = true;  // the perfect-recall best response (upper bound)
  int ir_sweeps = 1;             // abstract best-response sweeps (lower bound); 0 = none
  bool keep_ir_strategy = false; // FlopsEval::ir_pick
};

struct FlopsEval {
  std::array<double, 2> value{};  // chips per hand
  std::array<double, 2> br_pr{};  // perfect-recall best-response values (NaN when not computed)
  std::array<double, 2> br_ir{};  // abstract best-response values after the last sweep (NaN when none)
  std::array<std::vector<double>, 2> br_ir_sweeps;  // after each sweep
  // Preflop, in the profile layout (169 x action_offset(d) + class x k + a): the actor's counterfactual value of
  // the action (opponent reach and chance included, own reach excluded, the profile below), chips per dealt hand
  // of the class.
  std::vector<double> action_cfv;
  // Preflop, [d * 169 + class]: the probability, given the actor holds the class, that the opponent's hand and play
  // reach decision d (the actor's own reach excluded). action_cfv / opp_mass = the action's value given the node is
  // reached with the class.
  std::vector<double> opp_mass;
  // Per seat, per class: the probability that the seat holds the class, and its value given that (chips).
  std::array<std::vector<double>, 2> class_prob, class_value;
  // With keep_ir_strategy: per seat, per public node of the seat, the abstract best response's action per class
  // (preflop) or bucket (postflop); empty elsewhere.
  std::array<std::vector<std::vector<uint8_t>>, 2> ir_pick;
  double seconds = 0;

  double nash_conv_pr() const { return br_pr[0] - value[0] + br_pr[1] - value[1]; }
  double nash_conv_ir() const { return br_ir[0] - value[0] + br_ir[1] - value[1]; }
};

class HuFlopsEvaluator {
 public:
  // Precomputes the deal structure, bucket and rank tables and the infoset groups. The game must outlive the
  // evaluator. `pool` may be null (one thread). Throws std::invalid_argument for a game it cannot walk.
  HuFlopsEvaluator(const PreflopGame& game, ThreadPool* pool);
  ~HuFlopsEvaluator();
  HuFlopsEvaluator(const HuFlopsEvaluator&) = delete;
  HuFlopsEvaluator& operator=(const HuFlopsEvaluator&) = delete;

  FlopsEval evaluate(const Policy& policy, const FlopsEvalOptions& opt = {}) const;

  uint64_t bytes() const;       // the fixed tables
  uint64_t peak_bytes() const;  // value / reach buffers held at once in the last evaluate() (pool high-water mark)
  int flops() const;
  // The deal's joint hand-class distribution, [c0 * 169 + c1] = P(seat 0 holds c0 and seat 1 holds c1): the flop by
  // weight, the hands around it (the flop's card removal and the seats' range weights included; sums to 1). The
  // basis weights of the convergence distances on this game (converge::make_basis).
  const std::vector<double>& class_pair_prob() const;
  // River nodes of the public tree (decisions, chance and terminals at the river), a cost indicator.
  int64_t river_nodes() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// A PostflopPolicy over a table in store order: rows[offset(node) + bucket * k + a], every postflop decision of the
// game, normalized rows (an Engine's averages copied out, or a reference read from a file).
class TablePolicy final : public PostflopPolicy {
 public:
  TablePolicy() = default;
  TablePolicy(const PreflopGame& game, std::vector<float> rows);
  // Copies the engine's postflop averages (normalized).
  static TablePolicy of_engine(const Engine& e);
  void row(uint32_t node, uint32_t bucket, double* out) const override;
  const std::vector<float>& rows() const { return rows_; }
  // The row count the game needs (sum over postflop decisions of buckets x actions).
  static uint64_t size_for(const PreflopGame& game);

 private:
  std::vector<uint64_t> offset_;  // per public node (UINT64_MAX for non-postflop-decisions)
  std::vector<uint8_t> k_;
  std::vector<float> rows_;
};

}  // namespace gs::mccfr::nlhe
