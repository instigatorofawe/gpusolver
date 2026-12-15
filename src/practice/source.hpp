// TR1 (docs/design/trainer.md §4, §7.1): unified strategy & value source interface for gs::practice.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "gpusolver/api/practice.hpp"
#include "gpusolver/api/types.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/showdown.hpp"
#include "session/solve_backend.hpp"

namespace gs::practice {

struct SourceNode {
  api::Status status;
  api::NodeKind kind = api::NodeKind::kDecision;
  bool is_flop_root = false;
  bool has_postflop_child = false;
  int street = 0;  // 0=preflop, 1=flop, 2=turn, 3=river
  int actor = -1;
  uint32_t folded_mask = 0;
  uint32_t allin_mask = 0;
  int64_t pot = 0;
  std::array<int64_t, 10> committed{};
  std::array<int64_t, 10> street_committed{};
  std::array<int64_t, 10> stacks{};
  std::array<int64_t, 10> dead{};
  std::string path;
  std::string pot_type;
  api::ActionVec actions;
  std::vector<std::string> child_paths;
};

struct SourceRow {
  api::Status status;
  std::vector<float> probs;
  bool present = true;
  double ev = 0.0;
  double ev_se = 0.0;
  bool has_ev = false;
  std::vector<double> action_ev;
  std::vector<double> action_ev_se;
  bool has_action_ev = false;
  bool values_estimated = false;
};

class Source {
 public:
  virtual ~Source() = default;

  virtual api::SourceKind kind() const = 0;
  virtual std::string label() const = 0;
  virtual int num_seats() const = 0;
  virtual std::vector<std::string> seat_ids() const = 0;
  virtual std::array<int64_t, 10> starting_stacks() const = 0;
  virtual std::array<int64_t, 10> blinds_and_antes() const = 0;
  virtual std::array<int64_t, 10> dead_antes() const = 0;
  virtual int64_t bb() const = 0;
  virtual int64_t odd_chip_unit() const { return 1; }
  virtual int64_t starting_pot() const = 0;  // >0 for postflop roots, 0 for preflop
  virtual int initial_street() const = 0;    // 0=preflop, 1=flop, 2=turn, 3=river
  virtual std::vector<Card> initial_board() const = 0;
  virtual RakeRule rake() const = 0;
  virtual std::string spot_key() const = 0;
  virtual std::string spot_json() const = 0;

  // Reach weights (1,326 combos) for `seat` at `path` (used by Dealer at start_path).
  virtual std::vector<float> seat_reach_at(const std::string& path, int seat) const = 0;

  // Structural node inspection (cached internally for speed).
  virtual SourceNode inspect(const std::string& path) const = 0;

  // Single-hand strategy row (and optional EV / action EV) at a decision node.
  virtual SourceRow query_row(const std::string& path, uint16_t combo, bool want_values) const = 0;

  // Builds the child path of a chance node given the dealt card(s) (1 card for turn/river, 3 for flop).
  virtual std::string chance_child_path(const std::string& chance_path,
                                        std::span<const Card> dealt_cards) const = 0;

  // Projection support for preflop-rooted solutions (HU and 3-way flop roots).
  virtual bool supports_projection() const { return false; }
  virtual api::Projection project_flop_root(const std::string& flop_root_with_flop,
                                            const std::string& tree_json = {}) const {
    (void)tree_json;
    api::Projection p;
    p.status = {api::Code::kUnsupported, "source does not support flop projection", flop_root_with_flop};
    return p;
  }

  // Exact or sampled net chips (for all seats) when a preflop drill terminates at a blueprint flop root.
  virtual bool evaluate_blueprint_leaf(const std::string& flop_root_path,
                                       std::span<const uint16_t> combos,
                                       std::span<const Card> board5,
                                       uint32_t folded_mask,
                                       uint64_t seed,
                                       std::array<double, 10>& out_net,
                                       double& out_se) const {
    (void)flop_root_path;
    (void)combos;
    (void)board5;
    (void)folded_mask;
    (void)seed;
    (void)out_net;
    (void)out_se;
    return false;
  }

  // Exact per-combo root EV for hole-card AIVAT baseline (empty if unavailable or sampled).
  virtual bool has_exact_root_ev() const { return false; }
  virtual std::vector<double> root_ev_by_combo(const std::string& start_path, int seat) const {
    (void)start_path;
    (void)seat;
    return {};
  }

  // Label to display when acting at a specific node (e.g., blueprint preflop vs blueprint postflop 2/3-way).
  virtual std::pair<api::SourceKind, std::string> node_source_info(const SourceNode& node) const {
    (void)node;
    return {kind(), label()};
  }
};

// Runner + metadata handle decoupling gs::practice from gs::api::Solution (no static-lib cycle).
using BackendRunner = std::function<api::Code(uint64_t epoch, const std::function<void(session::SolveBackend&)>& fn)>;

struct SolutionHandle {
  BackendRunner run;
  std::string spot_json;
  std::string provenance_json;
  api::Capabilities capabilities;
  std::function<void()> retain;   // optional: called once when Source takes ownership
  std::function<void()> release;  // optional: called in ~Source()
};

// Creates a Source wrapping a SolutionHandle (supports hu_postflop, mw3_postflop, nlhe_preflop,
// nlhe_blueprint, nlhe_postflop3, pushfold_exact, and test stubs).
std::shared_ptr<Source> make_backend_source(SolutionHandle handle, api::Status& out);

}  // namespace gs::practice
