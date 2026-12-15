// The preflop backend's class and helpers (preflop_backend.cpp), shared by the files that define its members:
// preflop_backend.cpp (build, solve, values, provenance, the engines' registry facts), preflop_backend_query.cpp
// (walks and the node queries), preflop_backend_locks.cpp (MC18 node locks), preflop_backend_bridge.cpp (MC11's
// heads-up projection, MC12a's LBR), preflop_backend_files.cpp (saves, checkpoints, opened files) and
// preflop_estimate.cpp (estimate()). Internal to src/mccfr_engine.
#pragma once

#include "mccfr_engine/preflop_backend.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>

#include <nlohmann/json.hpp>

#include "api/node_flags.hpp"
#include "api/stub/mccfr_stub.hpp"
#include "gpusolver/equity/tables.hpp"
#include "gpusolver/hand_categories.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/mccfr/store.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/pushfold/pfref.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "gpusolver/thread_pool.hpp"
#include "gsol/gsol.hpp"
#include "mccfr_engine/aivat.hpp"
#include "mccfr_engine/lbr.hpp"
#include "mccfr_engine/lbr_multiway.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/flop_backend.hpp"
#include "mccfr_engine/mccfr_options.hpp"
#include "mccfr_engine/node_equity.hpp"
#include "mccfr_engine/preflop_locks.hpp"
#include "mccfr_engine/preflop_solution.hpp"
#include "mccfr_engine/variant_backend.hpp"
#include "nav/navigator.hpp"
#include "session/uuid.hpp"
#include "spot/spot.hpp"

namespace gs::mccfr_engine::preflop_impl {

struct LbrSnapshot;  // bridge.cpp

using namespace detail;  // Options, parse_options, open_value_options, state_to_json / state_from_json, hint_near
                         // (mccfr_options.hpp)
using api::ActionKind;
using api::Capabilities;
using api::ChanceView;
using api::Code;
using api::LineResult;
using api::MetricVec;
using api::NavResult;
using api::NodeHeader;
using api::NodeQuery;
using api::NodeView;
using api::SaveMode;
using api::SaveResult;
using api::Status;
using nlohmann::json;
using session::BuildError;
using session::BuildRequest;
using session::PathResolution;
using session::SaveContext;
namespace stub = gs::api::stub;
using stub::McKind;
using stub::McNode;
using stub::McTree;
namespace nlhe = gs::mccfr::nlhe;
using pushfold::TerminalModel;

constexpr int K = 169;

uint32_t save_bit(SaveMode m);
ThreadQos qos_for(api::Performance p);

// ---------------------------------------------------------------------------------------------------------
// The spot

struct Spot {
  std::string normalized, key, rules_fp;
  std::unique_ptr<McTree> view;
  std::unique_ptr<rules::PreflopTree> tree;
  nlhe::GameSettings settings;  // rake and ranges
  bool full_ranges = true;
  int64_t postflop_roots = 0;  // flop roots that match a tree.postflop entry (MC10)
};
Spot load_spot(const std::string& text);
std::shared_ptr<const pushfold::ClassTables> load_tables(int seats, TerminalModel model, const std::string& dir,
                                                       const session::SolveBackend::LogFn& log);
// The exact heads-up combo equities (nlhe_game.hpp: heads-up showdowns in expectation). Null when they are not
// at hand (logged); `generate` follows the heads-up rule (seconds, on first use).
std::shared_ptr<const equity::HuComboTable> load_hu_combo(const std::string& dir, bool generate,
                                                          const session::SolveBackend::LogFn& log);
// MC8: the class-level equities of a tree's EQR leaves (nlhe_game.hpp), null if it has none (load_leaf_equity in
// preflop_backend.cpp says where they come from).
std::shared_ptr<const nlhe::LeafEquity> load_leaf_equity(const rules::PreflopTree& tree, const nlhe::Blueprint* bp,
                                                         const std::string& dir,
                                                         const session::SolveBackend::LogFn& log, bool generate);

// ---------------------------------------------------------------------------------------------------------
// The backend

enum class Kind { kMccfr, kPushfold, kLoaded };

class PreflopBackend final : public session::SolveBackend {
 public:
  explicit PreflopBackend(Kind k) : kind_(k) {}

  // ---- Build
  // MC14: nlhe_mccfr solves a standalone three-way postflop spot with the three-way postflop backend
  // (flop_backend.hpp); JobCore builds and serves that one in place of this.
  std::unique_ptr<session::SolveBackend> route(const BuildRequest& req) override;
  void build(const BuildRequest& req, const PhaseFn& set_phase, const LogFn& log) override;

  std::string backend_name() const override { return "cpu"; }
  uint64_t memory_bytes() const override { return memory_; }
  Capabilities capabilities() const override;
  std::string spot_json() const override { return spot_.normalized; }
  std::string provenance_json() const override;

  // ---- Solve
  void set_performance(api::Performance perf, int32_t threads) override;
  int32_t threads() const override;
  void iterate(uint32_t n) override;
  uint32_t iteration() const override;
  MetricVec measure() override;
  std::string primary_metric() const override {
    return kind_ == Kind::kPushfold ? "nashconv_mbb" : "avg_pos_regret_mbb";
  }

  // ---- Values
  void value_pass() override;
  uint32_t values_iteration() const override { return values_iteration_; }

  // ---- Checkpoints (mccfr.md §8: autosave while Running)
  SaveResult checkpoint(const std::string& file) override;
  std::string checkpoint_file() const override { return engine_ ? opts_.checkpoint_file : std::string(); }
  double checkpoint_every_s() const override { return engine_ ? opts_.checkpoint_every_s : 0.0; }

  // ---- Node locking (MC18; preflop_locks.hpp, gui_contracts.md §4.13): nlhe_mccfr jobs only.
  api::LockResult set_locks(const std::string& doc, bool apply) override;
  std::string locks_json() const override { return kind_ == Kind::kLoaded ? loaded_locks_ : locks_json_; }

  // ---- Queries (MC10: a path may continue past a flop root of a blueprint into its postflop subtree)
  PathResolution resolve(const std::string& path) override;
  LineResult line(const std::string& path) override;
  NodeView node(const NodeQuery& q) override;
  NavResult navigate(const NodeQuery& q) override;
  ChanceView chance(const std::string& path) override;
  std::string canonical_path(const std::string& any_form, Status& out) override;
  api::HandRow hand_row(const std::string& path, int32_t combo, bool want_values) override;

  // ---- MC11: the projection of a 2-way or 3-way flop root (gui_contracts.md §4.16; preflop_scope.md §5.6)
  // A path below the projected spot's root (the suffix after the flop step) in that spot's own tree: canonical, or
  // the error of walking it (as describe_tree reads the spot: no hands are needed to walk a tree).
  static std::string projected_node(const spot::HuSpot& hs, const std::string& suffix, Status& out);
  static std::string projected_node_mw(const spot::MultiwaySpot& ms, const std::string& suffix, Status& out);
  api::Projection project(const api::ProjectQuery& q) override;
  // MC11: the abstract postflop strategy of the blueprint root on `path` (any path at or below its flop decision).
  std::shared_ptr<const session::AbstractRootPolicy> abstract_policy(const std::string& path, Status& out) override;

  // MC12a: the LBR evaluator, with a copy of the current strategy (a query: runs on the worker between batches).
  // MC12b: 3+ seats run the multiway LBR.
  LbrRunner lbr_runner(const api::LbrQuery& q, Status& out) override;
  // MC12b: a copy of the current strategy for head-to-head matches (bridge.cpp).
  std::shared_ptr<const session::PolicySnapshot> policy_snapshot(Status& out) override;

  // ---- Save
  SaveResult save(const std::string& file, SaveMode mode, const SaveContext& ctx) override;

  // ---- Loaded solutions
  void load(const std::string& path, const std::string& abstraction_file = {});

  void load_pfref(const std::string& path);

 private:
  // MC12a / MC12b: everything an evaluation of the current strategy needs, owned (bridge.cpp); null and `out` set when
  // there is no strategy to measure.
  std::shared_ptr<LbrSnapshot> make_snapshot(Status& out);

  std::string engine_id() const {
    if (kind_ == Kind::kLoaded) return loaded_engine_;
    return kind_ == Kind::kPushfold ? kPushfoldExactId : kNlheMccfrId;
  }
  nlhe::GameSettings game_settings() const;
  // MC10: the blueprint's postflop trees and card buckets (build: options; throws BuildError / invalid_argument).
  void setup_blueprint(const LogFn& log, const std::string& resume_path);
  void init_post_nav();
  bool post_ready() const { return bp_ && bk_; }
  const nlhe::PostflopPolicy* post_policy() const {
    if (engine_ && post_ready()) return &engine_->postflop_policy();
    return loaded_post_.get();
  }
  nlhe::Policy policy() {
    return nlhe::Policy{profile(), post_ready() ? post_policy() : nullptr};
  }
  uint64_t tables_bytes() const;
  json base_provenance() const;

  // MC18: per decision (PreflopTree order) and class, whether the trainer locks the infoset
  // (pushfold::evaluate_exact's `locked`).
  std::vector<uint8_t> locked_flags() const;
  // E10b's reg_scale for "lock": false rows: a power of two near the starting pot in chips, over 1024 (one MCCFR
  // regret update at a reached infoset is of the order of the pot, so the written row has little inertia),
  // clamped to [2^-24, 1].
  double lock_regret_scale() const {
    const double pot = std::max(1.0, double(spot_.view->node(0).pot()));
    return std::clamp(std::exp2(std::round(std::log2(pot / 1024.0))), std::exp2(-24.0), 1.0);
  }

  // The current average strategy as a profile (cached per iteration).
  const std::vector<double>& profile();
  // ---- Walks: a path's nodes, preflop (McTree ids) then postflop (one blueprint root's template nodes)
  struct Walk {
    std::vector<int32_t> pre;      // McTree ids from the root (empty: the walk failed)
    int root = -1;                 // blueprint root of the postflop part (-1: none)
    std::vector<uint32_t> post;    // template node ids from the template root
    std::vector<uint8_t> nboard;   // per postflop node: board cards dealt there (3 to 5)
    std::vector<std::string> paths;  // per postflop node: canonical path
    std::vector<Card> board;       // every board card on the path (flop sorted, then turn, river)
    bool empty() const { return pre.empty(); }
    size_t size() const { return pre.size() + post.size(); }
    bool is_post(size_t i) const { return i >= pre.size(); }
    size_t pj(size_t i) const { return i - pre.size(); }
  };
  static Walk fail(Walk& w);
  Walk walk(const std::string& path, Status& err) const;
  // UA1 (gui_contracts.md §4.15): what a flop root of this solution leads to (kNone for any other preflop node).
  api::PostflopState flop_state(int32_t pre) const;
  std::string path_of(const Walk& w, size_t i) const {
    return w.is_post(i) ? w.paths[w.pj(i)] : spot_.view->node(w.pre[i]).path;
  }
  const spot::MwNode& tnode(const Walk& w, size_t i) const { return bp_->mw_tree_of(w.root).node(w.post[w.pj(i)]); }
  uint32_t public_id(const Walk& w, size_t i) const {
    return w.is_post(i) ? bp_->public_id(w.root, w.post[w.pj(i)]) : uint32_t(w.pre[i]);
  }
  CardMask board_mask(const Walk& w, size_t i) const;
  bool is_decision(const Walk& w, size_t i) const {
    return w.is_post(i) ? tnode(w, i).kind == gs::NodeKind::kDecision
                        : spot_.view->node(w.pre[i]).kind == McKind::kDecision;
  }
  int actor_of(const Walk& w, size_t i) const;
  int num_actions(const Walk& w, size_t i) const {
    if (!is_decision(w, i)) return 0;
    return w.is_post(i) ? tnode(w, i).num_children : int(spot_.view->node(w.pre[i]).actions.size());
  }
  // The child index taken at line node i (i + 1 < size).
  int taken(const Walk& w, size_t i) const;

  // Per-query cache of strategy rows (actions x 1326, every combo) along a walk.
  struct LineEval {
    explicit LineEval(const Walk& walk) : w(walk), strat(walk.size()), buckets(walk.size()) {}
    const Walk& w;
    std::vector<std::vector<float>> strat;
    std::vector<std::vector<uint16_t>> buckets;  // postflop decisions: the bucket per combo
  };
  static const std::vector<int>& class_combos(int cls);
  const std::vector<uint16_t>& buckets_at(LineEval& ev, size_t i);
  const std::vector<float>& strat_at(LineEval& ev, size_t i);
  // Seat's reach per combo at line node `upto`: initial weights times its own strategy along the line, zero on
  // the board dealt by then.
  std::vector<float> reach(LineEval& ev, size_t upto, int seat);
  std::vector<double> action_freq(LineEval& ev, size_t i, const std::vector<float>& r);
  // A postflop action of template node `node` (as the heads-up navigator labels it: street bet-to amounts).
  api::Action post_action(int r, uint32_t node, int a) const;
  NodeHeader header(LineEval& ev, size_t i, bool line_freq);
  const nlhe::PreflopGame& game() const { return engine_ ? engine_->game() : *value_game_; }
  ThreadPool* value_pool() { return engine_ ? &engine_->pool() : pool_.get(); }
  // MC19: the exact heads-up combo equities for values, heads-up games only (with more seats the folded seats'
  // cards are dead, which the table does not model: node_values ignores it there; review fix). A job uses the
  // table its build loaded or generated (logged there, not inside a value query); an opened file reads the
  // gs_equity cache on its first value query (a file read; nothing is generated on open, as for its leaf
  // equities). Null: showdowns on a sampled board (unbiased, noisier).
  const equity::HuComboTable* value_combo();
  const nlhe::NodeValues& values_at(const Walk& w);

  void fill(LineEval& le, const NodeQuery& q, NodeView& v);
  // UA1: the two live seats' showdown equity rows at a postflop node, against each other's reach, cached by
  // path for the current strategy snapshot (a flop node sweeps 1,176 runouts: tens of milliseconds).
  const std::array<std::vector<float>, 2>& equity_at(const Walk& w, const std::vector<float>& rch,
                                                     const api::I32Vec& live);
  // UA4: a pot of three's joint weights and (when asked) showdown equity for its live seats (`pot` = the pot's
  // seats in postflop order), cached by path for the current strategy snapshot. A flop node sweeps 1,176 runouts
  // per live seat on the value pool.
  const PotEquity3& pot3_at(const Walk& w, const std::vector<float>& rch, const api::I32Vec& pot,
                            const std::array<bool, 3>& live, bool equity);

  // summary/preflop (gsol_format.md §8.3): per decision node path, actor, action tokens, range action_freq and
  // the actor's combos (reach-weighted, card removal between seats ignored, as line_freq).
  std::string summary_preflop(const std::vector<double>& prof);

  Kind kind_;
  Spot spot_;
  Options opts_;
  api::Performance perf_ = api::Performance::kBalanced;
  uint64_t memory_ = 0;
  std::shared_ptr<const pushfold::ClassTables> tables_;
  std::shared_ptr<const equity::HuComboTable> hu_combo_;
  std::shared_ptr<const equity::HuComboTable> value_combo_;  // MC19: an opened heads-up file's values (value_combo())
  bool value_combo_tried_ = false;
  std::shared_ptr<const nlhe::LeafEquity> leaf_;  // MC8: EQR leaves
  std::unique_ptr<nlhe::Engine> engine_;
  std::unique_ptr<ThreadPool> pool_;  // pushfold_exact and loaded solutions
  std::unique_ptr<pushfold::ClassGame> cg_;
  std::unique_ptr<pushfold::Solver> pf_;
  std::unique_ptr<nlhe::PreflopGame> value_game_;
  std::vector<double> profile_;
  uint64_t profile_key_ = 0;
  bool profile_valid_ = false;
  uint32_t values_iteration_ = 0;
  std::map<std::string, nlhe::NodeValues> value_cache_;  // by canonical path
  // UA1: the live seats' equity rows per postflop node (canonical path), for the strategy at equity_iteration_
  std::map<std::string, std::array<std::vector<float>, 2>> equity_cache_;
  uint32_t equity_iteration_ = 0;
  std::map<std::string, PotEquity3> pot3_cache_;  // UA4: pots of three, as equity_cache_
  uint32_t pot3_iteration_ = 0;
  // MC10
  std::shared_ptr<const nlhe::Blueprint> bp_;
  std::shared_ptr<const nlhe::Bucketing> bk_;
  std::string abs_json_;
  std::vector<std::vector<std::array<int32_t, spot::kMwMaxPlayers>>> street_base_;  // per template node: street-start commits
  std::unique_ptr<FilePostflopPolicy> loaded_post_;
  std::string missing_abs_;  // a loaded blueprint whose abstraction is not at hand: the message
  std::string no_values_;    // a loaded file without values (missing abstraction or leaf equities): why
  MetricVec last_metrics_;
  std::vector<double> ev_se_mbb_;  // sampled ev_seat<s>: the standard errors of the last measure() (mbb)
  std::string parent_id_;
  std::string locks_json_;  // MC18: the gs.locks/1 document in effect (normalized; "" = none)
  // loaded
  std::unique_ptr<PreflopFile> loaded_file_;
  std::vector<double> loaded_profile_;
  std::string loaded_engine_, loaded_mode_, loaded_provenance_, loaded_summary_root_, loaded_state_, loaded_id_;
  std::string loaded_locks_;  // the file's `locks` section
  uint32_t loaded_iteration_ = 0;
};

}  // namespace gs::mccfr_engine::preflop_impl
