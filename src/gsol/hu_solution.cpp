#include "gsol/hu_solution.hpp"

#include <filesystem>
#include <stdexcept>
#include <system_error>

#include "gpusolver/chance.hpp"
#include "gpusolver/node_values.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/tree_layout.hpp"
#include "gpusolver/variant.hpp"
#include "gsol/node_fill.hpp"
#include "gsol/summaries.hpp"

namespace gs::solfile {

namespace {

std::array<PrivateHands, 2> spot_hands(const HuSpot& sp) {
  const CardMask bm = mask_of(sp.board);
  return {private_hands(sp.ranges[0], bm), private_hands(sp.ranges[1], bm)};
}

// True when a and b name the same file (after a save to a, which exists).
bool same_file(const std::string& a, const std::string& b) {
  std::error_code ec;
  const bool eq = std::filesystem::equivalent(a, b, ec);
  return !ec && eq;
}

// True when two reads of a file's header and section table agree (same header text, data start, size and
// sections): the sections at the recorded offsets are still the bytes the first read described.
bool same_contents(const FileInfo& a, const FileInfo& b) {
  if (a.header_text != b.header_text || a.data_start != b.data_start || a.file_size != b.file_size ||
      a.sections.size() != b.sections.size())
    return false;
  for (size_t i = 0; i < a.sections.size(); ++i) {
    const SectionRef &x = a.sections[i], &y = b.sections[i];
    if (x.name != y.name || x.codec != y.codec || x.street != y.street || x.offset != y.offset || x.length != y.length)
      return false;
  }
  return true;
}

std::string header_string(const FileInfo& fi, const char* key) {
  const json::Value* v = fi.header.find(key);
  return v && v->is_string() ? v->as_string() : std::string();
}

// The CpuSolver layout (solver_cpu.cpp CpuEngine::layout_options): one chunk, no river scratch, lanes 1.
LayoutOptions cpu_layout_options(bool iso, bool browse_only) {
  LayoutOptions lo;
  lo.use_isomorphism = iso;
  lo.terminal_lanes = 1;
  lo.river_scratch = false;
  lo.alias_regrets = browse_only;
  return lo;
}

class LoadedSolution final : public session::SolveBackend {
 public:
  LoadedSolution(FileInfo fi, HuSpot spot, const OpenOptions& o) : fi_(std::move(fi)), spot_(std::move(spot)) {
    // Header facts.
    const json::Value& layout = fi_.header["layout"];
    iso_ = layout["isomorphism"].as_bool("layout.isomorphism");
    if (const json::Value* q = layout.find("quant");
        q && (!q->is_string() || (q->as_string() != "u16" && q->as_string() != "u8")))
      throw FormatError(q->is_string() ? ("gs.sol: unknown layout.quant " + q->as_string())
                                       : "gs.sol: layout.quant must be a string");
    save_mode_ = header_string(fi_, "save_mode");
    if (save_mode_.empty()) save_mode_ = "standard";
    // Standard, Full, and Lean files open through their strategy sections; No rivers / No turns are v0.3 (E12).
    if (save_mode_ != "standard" && save_mode_ != "full" && save_mode_ != "lean")
      throw std::domain_error("gs.sol: save mode " + save_mode_ + " cannot be opened by this version");
    spot_key_ = header_string(fi_, "spot_key");
    solution_id_ = header_string(fi_, "solution_id");
    if (const json::Value* p = fi_.header.find("provenance"); p && p->is_object()) provenance_ = json::canonical(*p);
    else provenance_ = "{}";

    // Tree and hands: E8 switches the load path to the stored `tree` section (verified against its header
    // fingerprint) rather than rebuilding from the spot's default size rules.
    tree_ = std::make_unique<ActionTree>(load_stored_tree(fi_, spot_.config));
    // Bet-size provenance (E8b): optional section; absent in files written before E8b (provenance stays unknown).
    if (const SectionRef* tp = fi_.find("tree_provenance")) {
      tree_provenance_ = read_section(fi_, *tp);
      load_tree_provenance(tree_provenance_, *tree_);
    }
    auto ph = spot_hands(spot_);
    verify_hands(fi_, ph);

    // Solver (cpu backend; the full arena, gui.md §3.7, or without the regret region when browsing only).
    CpuSolverOptions so;
    so.use_isomorphism = iso_;
    so.num_threads = o.threads;
    so.qos = o.qos;
    so.browse_only = o.browse_only;
    auto cpu = std::make_unique<CpuSolver>(*tree_, spot_.board, std::move(ph), so);
    verify_boards(fi_, *tree_, cpu->layout());

    // Strategies, then one value pass (E2's per-node values, as a stopped solve has them).
    load_strategies(fi_, *cpu);
    summary_root_ = read_section(fi_, *fi_.find("summary/root"));
    // Node locks of the solve (E10): kept for Solution::locks_json and Save As; the strategies hold them already.
    if (const SectionRef* lk = fi_.find("locks")) {
      locks_ = read_section(fi_, *lk);
      try {
        if (!json::parse(locks_).is_object()) throw FormatError("gs.sol: locks section is not a JSON object");
      } catch (const json::ParseError& e) {
        throw FormatError(std::string("gs.sol: locks section: ") + e.what());
      }
    }
    const json::Value summary = json::parse(summary_root_);
    iteration_ = uint32_t(summary["iteration"].as_int("summary/root.iteration"));
    for (const auto& [k, v] : summary.as_object()) {
      if (k == "ev" || k == "mes") {
        const auto& a = v.as_array(k);
        for (size_t s = 0; s < a.size() && s < 2; ++s)
          metrics_.push_back({(k == "ev" ? "ev_seat" : "mes_seat") + std::to_string(s), a[s].as_number(k), iteration_});
      } else if (k == "exploitability_chips" || k == "exploitability_pct") {
        metrics_.push_back({k, v.as_number(k), iteration_});
      }
    }
    // The values carry the solve's iteration (at least 1: 0 means "no pass yet", nodeview.md §6).
    cpu->set_iterations(std::max<uint32_t>(1, iteration_));
    solver_ = std::move(cpu);
    for (int s = 0; s < 2; ++s) hidx_[size_t(s)] = hand_index_map(solver_->hands(s));
    values_ = std::make_unique<ValueEvaluator>(*solver_);
    values_->value_pass();
    source_ = std::make_unique<EvaluatorValueSource>(*solver_, *values_, nullptr);
    nav_ = std::make_unique<nav::Navigator>(*solver_, spot_.board, iso_, spot_.meta);
    nav_->set_value_source(source_.get());
  }

  // ---- Build / solve: a loaded solution is browse-only (a Full file continues through Job::build_from_file).
  void build(const session::BuildRequest&, const PhaseFn&, const LogFn&) override {
    throw std::logic_error("a loaded solution cannot be rebuilt");
  }
  std::string backend_name() const override { return "cpu (loaded)"; }
  uint64_t memory_bytes() const override { return solver_->memory_bytes() + values_->memory_bytes(); }
  api::Capabilities capabilities() const override {
    api::Capabilities c;
    c.resumable = save_mode_ == "full";  // its file continues through Job::build_from_file
    c.isomorphism = iso_;
    // Save As (Solution::save, E7c, TR4): Standard and Lean always, Full when the opened file is Full (its state is copied).
    c.save_modes = (1u << uint32_t(api::SaveMode::kStandard)) | (1u << uint32_t(api::SaveMode::kLean));
    if (save_mode_ == "full") c.save_modes |= 1u << uint32_t(api::SaveMode::kFull);
    c.limits = {
        std::string(limit_name(spot_.config.limit))};  // PL4b: the solution's own limit (pl4.md §11.3)
    return c;
  }
  std::string spot_json() const override { return spot_.canonical_json; }
  std::string provenance_json() const override { return provenance_; }
  void set_performance(api::Performance, int32_t) override {}
  int32_t threads() const override { return solver_->num_threads(); }
  void iterate(uint32_t) override { throw std::logic_error("a loaded solution cannot continue solving"); }
  uint32_t iteration() const override { return iteration_; }
  api::MetricVec measure() override { return metrics_; }
  std::string primary_metric() const override { return "exploitability_pct"; }
  std::string locks_json() const override { return locks_; }
  void value_pass() override { values_->value_pass(); }
  uint32_t values_iteration() const override { return values_->has_values() ? values_->values_iteration() : 0; }

  // ---- Queries (E3 / E8)
  api::TreeOutline outline(const std::string& from_path, int32_t depth) const { return nav_->outline(from_path, depth); }
  session::PathResolution resolve(const std::string& path) override {
    const auto r = nav_->resolve(path);
    return {r.status, r.display_path, r.resolved_path, r.suit_perm};
  }
  api::NavResult navigate(const api::NodeQuery& q) override { return nav_->navigate(q, iteration_); }
  api::LineResult line(const std::string& path) override { return nav_->line(path); }
  api::NodeView node(const api::NodeQuery& q) override { return nav_->node(q, iteration_); }
  api::ChanceView chance(const std::string& path) override { return nav_->chance(path); }
  std::string canonical_path(const std::string& any, api::Status& out) override { return nav_->canonical_path(any, out); }
  api::HandRow hand_row(const std::string& path, int32_t combo, bool want_values) override {
    if (want_values) return SolveBackend::hand_row(path, combo, true);
    return hu_hand_row(*nav_, *solver_, hidx_, path, combo);
  }

  // ---- Save (Solution::save, E7c; E7b for the Standard re-save): a loaded solution can be written again as
  // Standard, keeping its spot key, provenance and summary/root, and gaining the optional sections of v0.2
  // recomputed from the loaded strategies (the required sections re-quantize to the stored bytes). A Full file
  // re-saves as Full too: its header "state" and state/<street> sections are copied unchanged (the opened
  // solution never iterates, so its state is still the file's; the sections keep their CRC-32, so damage in
  // the source stays detectable). A new solution_id (ctx) records the loaded one as
  // provenance.parent_solution_id.
  api::SaveResult save(const std::string& file, api::SaveMode mode, const session::SaveContext& ctx) override {
    api::SaveResult r;
    if (mode != api::SaveMode::kStandard && mode != api::SaveMode::kFull && mode != api::SaveMode::kLean) {
      r.status = {api::Code::kUnsupported, "No rivers / No turns saves are v0.3 (E12)", ""};
      return r;
    }
    if (mode == api::SaveMode::kFull && save_mode_ != "full") {
      r.status = {api::Code::kUnsupported,
                  "only a Full file can be saved as Full (this file is " + save_mode_ + ": no solver state)",
                  ""};
      return r;
    }
    try {
      // A Full Save As copies the state from the opened file, so that file must still be the one opened (it
      // may have been replaced since, e.g. by the job that continued it saving over it) and must hold a state.
      std::vector<std::pair<SectionRef, std::string>> state;
      std::string state_json;
      if (mode == api::SaveMode::kFull) {
        const json::Value* hs = fi_.header.find("state");
        if (!hs || !hs->is_object()) {
          r.status = {api::Code::kUnsupported, "only a Full file can be saved as Full (no state in the header)", ""};
          return r;
        }
        for (Street street : {Street::kFlop, Street::kTurn, Street::kRiver}) {
          const std::string name = std::string("state/") + section_street(street);
          if (!street_decisions(*tree_, street).empty() && !fi_.find(name)) {
            r.status = {api::Code::kUnsupported, "only a Full file can be saved as Full (no " + name + ")", ""};
            return r;
          }
        }
        const api::Status changed = {api::Code::kIo,
                                     "the opened file " + fi_.path +
                                         " changed on disk since it was opened: open it again to save it as Full",
                                     ""};
        auto unchanged = [&] {
          try {
            return same_contents(read_info(fi_.path), fi_);
          } catch (const std::exception&) {
            return false;
          }
        };
        if (!unchanged()) {
          r.status = changed;
          return r;
        }
        state_json = json::canonical(*hs);
        for (const SectionRef& s : fi_.sections)
          if (s.name.rfind("state/", 0) == 0) state.emplace_back(s, read_section(fi_, s));
        if (!unchanged()) {  // replaced while the sections were read
          r.status = changed;
          return r;
        }
      }
      StandardInput in;
      in.solver = solver_.get();
      in.isomorphism = iso_;
      in.spot_json = spot_.canonical_json;
      in.spot_key = spot_key_;
      in.solution_id = ctx.solution_id.empty() ? solution_id_ : ctx.solution_id;
      in.provenance_json =
          in.solution_id != solution_id_ && !solution_id_.empty() ? with_parent(provenance_, solution_id_) : provenance_;
      in.summary_root_json = summary_root_;  // keep the solve's iteration and metrics (consistent with provenance)
      if (mode == api::SaveMode::kLean) {
        in.save_mode = "lean";
        in.quant_u8 = true;
      } else {
        in.optional = optional_sections(*this, *solver_, values_.get(), iteration_);
      }
      if (!tree_provenance_.empty()) in.optional.push_back({"tree_provenance", "json", "", tree_provenance_});
      if (!locks_.empty()) in.optional.push_back({"locks", "json", "", locks_});
      if (mode == api::SaveMode::kFull) {
        in.save_mode = "full";
        in.state_json = std::move(state_json);
        for (auto& [s, bytes] : state) in.optional.push_back({s.name, s.codec, s.street, std::move(bytes)});
      }
      r = save_standard(file, in);
      // Saved over the opened file itself: its sections moved, so read the new header (a later Full save copies
      // the state from it), the file's save mode is the one just written (a Standard/Lean save over a Full file
      // ends its Full capabilities), and the new file is now this solution's parent for later saves.
      if (r.status.ok() && same_file(file, fi_.path)) {
        save_mode_ = mode == api::SaveMode::kFull ? "full" : mode == api::SaveMode::kLean ? "lean" : "standard";
        try {
          FileInfo fresh = read_info(fi_.path);
          std::string prov = "{}";
          if (const json::Value* p = fresh.header.find("provenance"); p && p->is_object()) prov = json::canonical(*p);
          solution_id_ = header_string(fresh, "solution_id");
          provenance_ = std::move(prov);
          fi_ = std::move(fresh);
        } catch (const std::exception&) {  // the save itself succeeded; a later Full save from here fails cleanly
        }
      }
      return r;
    } catch (const std::bad_alloc&) {
      r.status = {api::Code::kOutOfMemory, "out of memory while saving", ""};
    } catch (const std::exception& e) {
      r.status = {api::Code::kInternal, e.what(), ""};
    }
    return r;
  }

 private:
  FileInfo fi_;
  HuSpot spot_;
  bool iso_ = false;
  std::string save_mode_, spot_key_, solution_id_, provenance_, summary_root_, locks_, tree_provenance_;
  uint32_t iteration_ = 0;
  api::MetricVec metrics_;
  std::unique_ptr<ActionTree> tree_;
  std::unique_ptr<Solver> solver_;
  std::array<HandIndexMap, 2> hidx_{};
  std::unique_ptr<ValueEvaluator> values_;
  std::unique_ptr<EvaluatorValueSource> source_;  // before nav_: destroyed after it
  std::unique_ptr<nav::Navigator> nav_;
};

}  // namespace

HuSpot compile_stored_spot(const FileInfo& fi) {
  const json::Value* spot = fi.header.find("spot");
  if (!spot || !spot->is_object()) throw FormatError("gs.sol: header has no spot");
  try {
    return hu_spot_compiler()(json::canonical(*spot));
  } catch (const json::ParseError& e) {
    throw FormatError(std::string("gs.sol: stored spot: ") + e.what());
  }
}

ActionTree load_stored_tree(const FileInfo& fi, const TreeConfig& config) {
  const SectionRef* ts = fi.find("tree");
  if (!ts) throw FormatError("gs.sol: missing required section tree");
  const std::string stored_tree = read_section(fi, *ts);
  const std::string fp = fi.header["tree"]["fingerprint"].as_string("tree.fingerprint");
  if (fp != fingerprint(stored_tree)) throw FormatError("gs.sol: tree section does not match its fingerprint");
  const std::vector<TreeRecord> recs = parse_tree(stored_tree);
  if (const json::Value* nc = fi.header["tree"].find("nodes");
      nc && nc->is_number() && nc->as_int("tree.nodes") != int64_t(recs.size()))
    throw FormatError("gs.sol: tree section node count does not match header tree.nodes");
  std::vector<StoredTreeNode> nodes;
  nodes.reserve(recs.size());
  for (size_t i = 0; i < recs.size(); ++i) {
    const TreeRecord& r = recs[i];
    if (r.kind > 3 || r.street < 1 || r.street > 3 || r.action > 7 || (r.flags & ~1u) != 0)
      throw FormatError("gs.sol: bad tree record " + std::to_string(i));
    StoredTreeNode s;
    s.parent = r.parent == 0xFFFFFFFFu ? -1 : int32_t(r.parent);
    s.kind = NodeKind(r.kind);
    s.street = Street(r.street - 1);
    if (s.kind == NodeKind::kDecision || s.kind == NodeKind::kFold) {
      if (r.actor > 1) throw FormatError("gs.sol: bad tree record actor " + std::to_string(i));
      s.player = r.actor;
    } else {
      if (r.actor != 0xFF) throw FormatError("gs.sol: bad tree record actor " + std::to_string(i));
      s.player = 0;
    }
    s.action = {ActionKind(r.action), r.amount};
    s.num_children = r.children;
    s.runout = (r.flags & 1u) != 0;
    s.child_index = r.child_index;
    s.commit = {r.commit0, r.commit1};
    s.pot = r.pot;
    nodes.push_back(s);
  }
  try {
    ActionTree tree = ActionTree::from_stored(config, nodes);
    if (tree_section(tree) != stored_tree) throw FormatError("gs.sol: tree section does not round-trip cleanly");
    return tree;
  } catch (const FormatError&) {
    throw;
  } catch (const std::invalid_argument& e) {
    throw FormatError(std::string("gs.sol: invalid stored tree: ") + e.what());
  }
}

void verify_hands(const FileInfo& fi, const std::array<PrivateHands, 2>& ph) {
  const HandsData hd = parse_hands(read_section(fi, *fi.find("hands")));
  for (int p = 0; p < 2; ++p) {
    bool same = hd.combos[p].size() == ph[p].hands.size();
    for (size_t i = 0; same && i < ph[p].hands.size(); ++i)
      same = hd.combos[p][i] == combo_index(ph[p].hands[i]) && hd.weights[p][i] == ph[p].weights[i];
    if (!same) throw FormatError("gs.sol: hands section does not match the stored spot's ranges");
  }
}

void verify_tree_and_hands(const FileInfo& fi, const ActionTree& tree, const std::array<PrivateHands, 2>& ph) {
  const std::string stored_tree = read_section(fi, *fi.find("tree"));
  parse_tree(stored_tree);  // structural checks
  const std::string fp = fi.header["tree"]["fingerprint"].as_string("tree.fingerprint");
  if (fp != fingerprint(stored_tree)) throw FormatError("gs.sol: tree section does not match its fingerprint");
  if (tree_section(tree) != stored_tree)
    throw FormatError("gs.sol: tree fingerprint mismatch: the stored spot builds a different tree (" + fp + ")");
  verify_hands(fi, ph);
}

void verify_boards(const FileInfo& fi, const ActionTree& tree, const TreeLayout& layout) {
  if (!has_boards_section(tree)) return;
  const SectionRef* bs = fi.find("boards");
  if (!bs) throw FormatError("gs.sol: missing required section boards");
  const std::string stored = read_section(fi, *bs);
  if (const json::Value* bf = fi.header["layout"].find("boards_fingerprint");
      bf && bf->is_string() && bf->as_string() != fingerprint(stored))
    throw FormatError("gs.sol: boards section does not match its fingerprint");
  if (boards_section(layout) != stored)
    throw FormatError("gs.sol: board instances differ from the rebuilt layout (isomorphism or engine change)");
}

std::unique_ptr<session::SolveBackend> open_solution(const std::string& path, api::Status& out, const OpenOptions& o) {
  out = {};
  try {
    FileInfo fi = read_info(path);
    HuSpot spot = compile_stored_spot(fi);
    return std::make_unique<LoadedSolution>(std::move(fi), std::move(spot), o);
  } catch (const FormatError& e) {
    out = {api::Code::kFormat, e.what(), ""};
  } catch (const std::bad_alloc&) {
    out = {api::Code::kOutOfMemory, "out of memory opening " + path, ""};
  } catch (const std::domain_error& e) {
    out = {api::Code::kUnsupported, e.what(), ""};
  } catch (const std::invalid_argument& e) {  // spot compile / tree config / header field types
    out = {api::Code::kFormat, std::string("gs.sol: ") + e.what(), ""};
  } catch (const std::exception& e) {  // read_info's I/O errors
    out = {api::Code::kIo, e.what(), ""};
  } catch (...) {
    out = {api::Code::kInternal, "solution_open failed", ""};
  }
  return nullptr;
}

std::optional<api::TreeOutline> loaded_outline(const session::SolveBackend& b, const std::string& from_path,
                                               int32_t depth) {
  if (const auto* ls = dynamic_cast<const LoadedSolution*>(&b)) return ls->outline(from_path, depth);
  return std::nullopt;
}

api::HandRow hu_hand_row(const nav::Navigator& nav, const Solver& solver,
                         const std::array<HandIndexMap, 2>& hidx, const std::string& path, int32_t combo) {
  api::HandRow out;
  out.path = path;
  out.combo = combo;
  if (combo < 0 || combo >= api::kNumCombos) {
    out.status = {api::Code::kInvalidArgument, "combo out of range (expected 0..1325)", path};
    return out;
  }

  const auto w_opt = nav.walk(path, out.status);
  if (!w_opt) return out;
  const nav::Walk& w = *w_opt;
  const size_t last = w.size() - 1;
  const uint32_t node = w.nodes[last];
  const ActionTree& tree = nav.tree();
  const TreeNode& n = tree.node(node);
  out.path = nav.display_path(w, w.steps.size());
  if (n.kind != NodeKind::kDecision) {
    out.status = {api::Code::kInvalidArgument, "not a decision node", out.path};
    return out;
  }

  // Street-start commitments for this node (matches Navigator's street_base_).
  uint32_t base_node = node;
  while (tree.node(base_node).parent >= 0 &&
         tree.node(uint32_t(tree.node(base_node).parent)).kind != NodeKind::kChance) {
    base_node = uint32_t(tree.node(base_node).parent);
  }
  const std::array<int32_t, 2> sbase = tree.node(base_node).commit;

  const int actor = int(n.player);
  const int opp = 1 - actor;
  const int A = int(n.num_children);
  out.actor = actor;
  out.actions.reserve(size_t(A));
  const int64_t sc_actor = n.commit[actor] - sbase[actor];
  const int64_t sc_opp = n.commit[opp] - sbase[opp];
  const int64_t pot = tree.pot(node);
  const int64_t to_call = sc_opp - sc_actor;
  const auto kids = tree.children(node);
  for (int a = 0; a < A; ++a) {
    const TreeNode& c = tree.node(kids[size_t(a)]);
    api::Action x;
    x.seat = actor;
    x.total_commit = c.commit[actor];
    x.token = to_string(c.action);
    switch (c.action.kind) {
      case ActionKind::kFold:
        x.kind = api::ActionKind::kFold;
        x.street_to = sc_actor;
        x.pio_token = "f";
        x.label = "Fold";
        break;
      case ActionKind::kCheck:
        x.kind = api::ActionKind::kCheck;
        x.street_to = sc_actor;
        x.pio_token = "c";
        x.label = "Check";
        break;
      case ActionKind::kCall:
        x.kind = api::ActionKind::kCall;
        x.street_to = sc_opp;
        x.pio_token = "c";
        x.label = "Call";
        break;
      default: {
        x.kind = c.action.kind == ActionKind::kBet     ? api::ActionKind::kBet
                 : c.action.kind == ActionKind::kRaise ? api::ActionKind::kRaise
                                                       : api::ActionKind::kAllIn;
        x.street_to = c.action.amount;
        x.pio_token = "b" + std::to_string(x.total_commit);
        if (to_call > 0) x.pot_fraction = double(x.street_to) / double(pot + to_call);
        else x.pot_fraction = double(x.street_to - sc_actor) / double(pot);
        x.label = (x.kind == api::ActionKind::kBet     ? "Bet "
                   : x.kind == api::ActionKind::kRaise ? "Raise to "
                                                       : "All-in ") +
                  std::to_string(x.street_to);
        break;
      }
    }
    x.bucket = nav::size_bucket(x.kind, x.pot_fraction);
    out.actions.push_back(std::move(x));
  }

  constexpr std::array<uint8_t, 4> kIdentity{0, 1, 2, 3};
  auto solved_idx = [&](size_t state) -> int {
    const auto& perm = w.perms[state];
    const int sc = (perm == kIdentity) ? combo : combo_index(permute_suit(combo_hole(combo), perm));
    return hidx[size_t(actor)][size_t(sc)];
  };

  const CardMask cm = combo_mask(combo);
  const CardMask bm_last = mask_of(w.display_boards[last]);
  const bool blocked = overlaps(cm, bm_last);

  const size_t nh = size_t(solver.num_hands(actor));
  const int idx0 = solved_idx(0);
  float r = (!blocked && idx0 >= 0) ? solver.initial_weights(actor)[size_t(idx0)] : 0.f;
  std::vector<float> raw;
  if (r > 0.f) {
    for (size_t i = 0; i < w.steps.size(); ++i) {
      const nav::Step& st = w.steps[i];
      if (st.deal) continue;
      const uint32_t ni = w.nodes[i];
      const TreeNode& tni = tree.node(ni);
      if (int(tni.player) != actor) continue;
      const int hi = solved_idx(i);
      if (hi < 0) {
        r = 0.f;
        break;
      }
      const size_t k = size_t(tni.num_children);
      raw.resize(k * nh);
      solver.average_strategy(NodeRef{ni, w.boards[i]}, raw.data());
      r *= raw[size_t(st.action) * nh + size_t(hi)];
      if (!(r > 0.f)) {
        r = 0.f;
        break;
      }
    }
  }

  out.reach = r;
  out.present = r > 0.f;
  out.probs.assign(size_t(A), 0.f);
  if (!blocked) {
    const int hi = solved_idx(last);
    if (hi >= 0) {
      raw.resize(size_t(A) * nh);
      solver.average_strategy(NodeRef{node, w.boards[last]}, raw.data());
      for (int a = 0; a < A; ++a) out.probs[size_t(a)] = raw[size_t(a) * nh + size_t(hi)];
    }
  }
  return out;
}

uint64_t estimate_open_bytes(const FileInfo& fi, bool browse_only) {
  const HuSpot spot = compile_stored_spot(fi);
  const ActionTree tree = load_stored_tree(fi, spot.config);
  const auto ph = spot_hands(spot);
  const bool iso = fi.header["layout"]["isomorphism"].as_bool("layout.isomorphism");
  const TreeLayout layout(tree, spot.board, {ph[0].hands, ph[1].hands}, cpu_layout_options(iso, browse_only),
                          isomorphic_outcomes, {ph[0].weights, ph[1].weights});
  // The value rows of the evaluator (ValueEvaluator::reserve: EV and weight per flop / turn instance and hand).
  uint64_t upper = 0;
  for (const TreeNode& n : tree.nodes())
    if (n.street != Street::kRiver) upper += uint64_t(layout.num_boards(n.street));
  const uint64_t value_rows = upper * uint64_t(ph[0].size() + ph[1].size()) * 2 * sizeof(float);
  // Arena plus per-thread river workspaces and terminal indexes (an upper bound; checked against
  // CpuSolver::memory_bytes() in tests/api/test_gsol_e7a.cpp).
  return uint64_t(double(layout.arena_bytes()) * 1.1) + value_rows + (uint64_t(8) << 20);
}

std::string with_parent(const std::string& provenance_json, const std::string& parent) {
  json::Value p = json::parse(provenance_json.empty() ? "{}" : provenance_json);
  if (!p.is_object()) p = json::Value::object();
  if (!parent.empty()) p.set("parent_solution_id", json::Value::string(parent));
  return json::canonical(p);
}

api::SaveResult save_solve(const std::string& file, api::SaveMode mode, Solver& solver, bool isomorphism,
                           const std::string& spot_json, const std::string& spot_key,
                           const session::SaveContext& ctx, const std::string& backend,
                           const std::string& options_json, const SaveExtras& extras) {
  api::SaveResult r;
  if (mode != api::SaveMode::kStandard && mode != api::SaveMode::kFull && mode != api::SaveMode::kLean) {
    r.status = {api::Code::kUnsupported, "No rivers / No turns saves are v0.3 (E12)", ""};
    return r;
  }
  if (mode == api::SaveMode::kFull && !extras.state) {
    r.status = {api::Code::kUnsupported, "this solver cannot save its state (Full)", ""};
    return r;
  }
  try {
    StandardInput in;
    in.solver = &solver;
    in.isomorphism = isomorphism;
    in.spot_json = spot_json;
    in.spot_key = spot_key;
    in.solution_id = ctx.solution_id;
    in.provenance_json =
        with_parent(make_provenance(ctx.progress, backend, options_json, solver.iterations()), extras.parent_solution_id);
    if (!extras.derived_from_json.empty()) {  // MC11: the projection this solve was made from
      json::Value p = json::parse(in.provenance_json);
      p.set("derived_from", json::parse(extras.derived_from_json));
      in.provenance_json = json::canonical(p);
    }
    if (mode == api::SaveMode::kLean) {
      in.save_mode = "lean";
      in.quant_u8 = true;
      for (const OptionalSection& s : extras.optional) {
        if (s.name.rfind("values/", 0) == 0 || s.name.rfind("summary/", 0) == 0) continue;
        in.optional.push_back(s);
      }
    } else {
      in.optional = extras.optional;
      if (mode == api::SaveMode::kFull) {
        in.save_mode = "full";
        in.state_json = state_header_json(solver.iterations());
        for (OptionalSection& s : state_sections(solver, *extras.state)) in.optional.push_back(std::move(s));
      }
    }
    return save_standard(file, in);
  } catch (const std::bad_alloc&) {
    r.status = {api::Code::kOutOfMemory, "out of memory while saving", ""};
  } catch (const std::exception& e) {
    r.status = {api::Code::kInternal, e.what(), ""};
  }
  return r;
}

}  // namespace gs::solfile
