// mc8_eqr: MC8's measurements with EQR leaves (docs/design/mc8.md; preflop_scope.md §2.5, §6 V7, §8 M2).
//
//   mc8_eqr hu --spot FILE [--leaf eqr|equity] [--stack BB] [--iterations I] [--report i1,i2,..] [--threads t]
//              [--mode deterministic|hogwild] [--T n] [--seed s] [--fw-iterations n] [--fw-target bb]
//              [--tables-dir D] [--max-value-mbb X] [--max-nashconv-mbb Y] [--gate-window K]
//       M2's heads-up gate: "HU leaf preflop within 0.5 mbb of full width". The spot's rules on two seats (BB, SB;
//       100bb unless --stack), flop roots as leaves. Full width: pushfold_exact's class game (DCFR) to NashConv
//       <= --fw-target (default 1e-6 bb) or --fw-iterations. ES: nlhe_mccfr's engine, whose average is evaluated
//       exactly in the class game at each report point: NashConv and |v_ES - v*| for the SB (the seats' values
//       are opposite), in mbb per hand. With --max-value-mbb (and --max-nashconv-mbb), exit 1 unless they are
//       met: the value error as |mean of v_ES - v*| over the last K report points (--gate-window, default 1),
//       NashConv at the last point. The value of a profile is within its NashConv of v* and wanders inside that
//       band as training goes on (it is not monotone in the iterations), so a single point's value error
//       depends on where the point lands; the window mean smooths that, and the spread over the window (printed)
//       is the noise the bound must clear (mc8.md §4). The EQR leaf is a function of the hand classes, so the class game and the ES game are
//       the same game (the equity leaf too, in expectation).
//   mc8_eqr ablation --spot FILE [--iterations I] [--seeds K] [--threads t] [--T n] [--seed s] [--tables-dir D]
//                    [--json OUT] [--top N] [--gain-deals N] [--skip-missing]
//       The 2-vs-3 cap ablation (preflop_scope.md §2.5): the spot with max_postflop_players 2 and 3, both with
//       EQR leaves (the default table), K seeds each, I MCCFR iterations per run. Every decision on a line both
//       trees have is compared: action frequencies over the actor's range (combos x own reach) and the share of
//       that range whose action distribution changes (total variation, the cap-2 and cap-3 seed averages). With
//       K >= 2 the same measure between two seeds of one cap is the noise floor. Summaries for opens, defences
//       against a single open (fold / call / 3-bet), spots facing an open and a cold call (where the caps differ
//       by rule) and 3-bet pots; --json writes every node. --gain-deals N: M2's "6-max gain_s <= 5 mbb", each
//       seat's sampled best-response gain against the seed-averaged profile of each cap (pushfold::
//       evaluate_sampled over N deals per phase; reported, not gated).
//
// Tables: --tables-dir (hu_class.gseq; the ablation also threeway.gseq), else the gs_equity cache. The three-way
// table is never generated here (`gs_equity_tables generate --tables threeway`); --skip-missing exits 77 without
// it.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "gpusolver/equity/tables.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "gpusolver/pushfold/sampled.hpp"
#include "mccfr_engine/nlhe_engine.hpp"

namespace pf = gs::pushfold;
namespace rules = gs::mccfr::rules;
namespace nlhe = gs::mccfr::nlhe;
using nlohmann::json;

namespace {

constexpr int K = 169;

struct Args {
  std::string cmd, spot, tables_dir, json_out, leaf = "eqr";
  double stack_bb = 100;
  uint64_t iterations = 10'000'000;
  std::vector<uint64_t> report;
  int threads = 0, seeds = 1, top = 20;
  gs::mccfr::TrainerOptions o = nlhe::default_options(true);
  bool mode_given = false;
  int64_t fw_iterations = 100000;
  double fw_target_bb = 1e-6;
  double max_value_mbb = 0, max_nashconv_mbb = 0;
  int gate_window = 1;  // hu: the value gate averages the signed error over this many last report points
  bool skip_missing = false;
  int64_t gain_deals = 0;  // ablation: sampled gains (M2's 6-max gain_s) over this many deals per phase; 0 = none
};

struct SkipError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

std::vector<double> parse_doubles(const std::string& s) {
  std::vector<double> v;
  std::stringstream ss(s);
  std::string x;
  while (std::getline(ss, x, ',')) v.push_back(std::stod(x));
  return v;
}

Args parse(int argc, char** argv) {
  Args a;
  if (argc < 2) throw std::invalid_argument("usage: mc8_eqr hu|ablation --spot FILE [options]");
  a.cmd = argv[1];
  for (int i = 2; i < argc; ++i) {
    const std::string k = argv[i];
    auto val = [&]() -> std::string {
      if (i + 1 >= argc) throw std::invalid_argument(k + " needs a value");
      return argv[++i];
    };
    if (k == "--spot") a.spot = val();
    else if (k == "--leaf") a.leaf = val();
    else if (k == "--stack") a.stack_bb = std::stod(val());
    else if (k == "--iterations") a.iterations = uint64_t(std::stod(val()));
    else if (k == "--report") {
      for (double d : parse_doubles(val())) a.report.push_back(uint64_t(d));
    } else if (k == "--threads") a.threads = std::stoi(val());
    else if (k == "--mode") {
      const std::string m = val();
      a.o.mode = m == "deterministic" ? gs::mccfr::Mode::kDeterministic : gs::mccfr::Mode::kHogwild;
      a.mode_given = true;
    } else if (k == "--T") a.o.iterations_per_round = uint64_t(std::stod(val()));
    else if (k == "--seed") a.o.seed = std::stoull(val());
    else if (k == "--seeds") a.seeds = std::stoi(val());
    else if (k == "--fw-iterations") a.fw_iterations = int64_t(std::stod(val()));
    else if (k == "--fw-target") a.fw_target_bb = std::stod(val());
    else if (k == "--tables-dir") a.tables_dir = val();
    else if (k == "--json") a.json_out = val();
    else if (k == "--top") a.top = std::stoi(val());
    else if (k == "--max-value-mbb") a.max_value_mbb = std::stod(val());
    else if (k == "--max-nashconv-mbb") a.max_nashconv_mbb = std::stod(val());
    else if (k == "--gate-window") a.gate_window = std::stoi(val());
    else if (k == "--skip-missing") a.skip_missing = true;
    else if (k == "--gain-deals") a.gain_deals = int64_t(std::stod(val()));
    else throw std::invalid_argument("unknown option " + k);
  }
  if (a.spot.empty()) throw std::invalid_argument("--spot FILE is required");
  if (a.leaf != "eqr" && a.leaf != "equity") throw std::invalid_argument("--leaf eqr|equity");
  if (a.seeds < 1) throw std::invalid_argument("--seeds must be at least 1");
  if (a.gate_window < 1) throw std::invalid_argument("--gate-window must be at least 1");
  if (a.gate_window > 1 && a.gate_window > int(a.report.size()))
    throw std::invalid_argument("--gate-window " + std::to_string(a.gate_window) + " needs as many --report points");
  // The default epoch of trees with flop roots: 64 rounds (mccfr.md §6).
  a.o.epoch_iterations = 64 * a.o.iterations_per_round;
  if (a.o.mode == gs::mccfr::Mode::kDeterministic && a.o.iterations_per_round % a.o.batch != 0)
    a.o.batch = uint32_t(std::min<uint64_t>(a.o.batch, a.o.iterations_per_round));
  if (a.threads <= 0) a.threads = gs::default_thread_count();
  return a;
}

double now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// The gs.spot/2 object of a spot or spot document file.
json read_spot(const std::string& path) {
  std::ifstream f(path);
  if (!f) throw std::runtime_error("cannot read " + path);
  json j = json::parse(f);
  if (j.contains("spot")) j = j["spot"];
  if (!j.is_object() || j.value("schema", "") != "gs.spot/2") throw std::runtime_error(path + ": not a gs.spot/2 spot");
  return j;
}

rules::PreflopTree compile(const json& spot) {
  rules::CompileResult cr = rules::compile_json(spot.dump());
  if (!cr.ok) {
    std::string msg = "the spot does not compile:";
    for (const auto& d : cr.diagnostics)
      if (d.severity >= rules::Diagnostic::kError) msg += " " + d.pointer + ": " + d.message + ";";
    throw std::invalid_argument(msg);
  }
  return std::move(cr.tree);
}

std::filesystem::path table_path(const Args& a, gs::equity::TableKind k) {
  try {
    if (!a.tables_dir.empty()) {
      const auto p = std::filesystem::path(a.tables_dir) / gs::equity::table_file_name(k);
      if (!std::filesystem::exists(p)) throw std::runtime_error("missing " + p.string());
      return p;
    }
    gs::equity::EnsureOptions eo;
    eo.generate = !a.skip_missing;  // heads-up only; three-way never
    return gs::equity::ensure_table(k, eo);
  } catch (const std::exception& e) {
    if (a.skip_missing) throw SkipError(e.what());
    throw;
  }
}

std::shared_ptr<const nlhe::LeafEquity> leaf_equity(const Args& a, const rules::PreflopTree& t) {
  const nlhe::EqrNeeds need = nlhe::eqr_needs(t);
  if (!need.leaves) return nullptr;
  const gs::equity::HuClassTable hu = gs::equity::read_hu_class(table_path(a, gs::equity::TableKind::kHuClass));
  std::shared_ptr<const gs::equity::ThreewayTable> three;
  if (need.three_way)
    three = std::make_shared<const gs::equity::ThreewayTable>(
        gs::equity::read_threeway(table_path(a, gs::equity::TableKind::kThreeway)));
  return nlhe::make_leaf_equity(hu, three);
}

json eqr_leaf() { return {{"kind", "eqr"}}; }

// ---------------------------------------------------------------------------------------------------------
// hu

int cmd_hu(const Args& a) {
  json spot = read_spot(a.spot);
  const int64_t bb = spot["game"].value("bb", int64_t(100));
  const int64_t stack = int64_t(std::llround(a.stack_bb * double(bb)));
  spot["seats"] = json::array({{{"id", "BB"}, {"stack", stack}}, {{"id", "SB"}, {"stack", stack}}});
  spot["tree"]["max_postflop_players"] = 2;
  spot["tree"]["leaf_model"] = a.leaf == "eqr" ? eqr_leaf() : json{{"kind", "equity"}};
  spot["tree"].erase("postflop");
  const rules::PreflopTree tree = compile(spot);
  const auto& c = tree.counts();
  const pf::ClassTables tables = !a.tables_dir.empty()
                                     ? pf::load_equity_tables_from_dir(2, pf::TerminalModel::kTrueGame, a.tables_dir)
                                     : pf::load_equity_tables(2, pf::TerminalModel::kTrueGame, {});
  gs::ThreadPool pool(gs::ThreadPoolOptions{a.threads, 0, gs::ThreadQos::kUserInitiated});
  const pf::ClassGame cg(tree, tables, pf::TerminalModel::kTrueGame);
  std::printf("# hu leaf=%s stack=%gbb decisions=%lld actions=%lld flop_roots=%lld threads=%d\n", a.leaf.c_str(),
              a.stack_bb, (long long)c.decisions, (long long)c.actions, (long long)c.flop_roots, a.threads);

  // Full width.
  pf::SolveOptions so;
  so.max_iterations = a.fw_iterations;
  so.target_nash_conv_bb = a.fw_target_bb;
  so.check_every = 500;
  so.pool = &pool;
  const pf::SolveResult fw = pf::solve(cg, so);
  const double v_star = fw.eval.value_bb[1];  // the SB (seat 1); the BB's is its negative
  std::printf("full_width iterations %lld seconds %.1f nashconv_mbb %.3g value_sb_mbb %.4f\n",
              (long long)fw.iterations, fw.seconds, fw.eval.nash_conv_bb * 1000, v_star * 1000);
  std::fflush(stdout);

  // ES.
  nlhe::GameSettings g;
  g.leaf = leaf_equity(a, tree);
  std::shared_ptr<const gs::equity::HuComboTable> combo;
  if (a.leaf == "equity") {  // the equity leaf in expectation (exact heads-up showdowns, nlhe_game.hpp)
    combo = std::make_shared<gs::equity::HuComboTable>(
        gs::equity::read_hu_combo(table_path(a, gs::equity::TableKind::kHuCombo)));
    g.hu_combo = combo.get();
  }
  gs::mccfr::TrainerOptions o = a.o;
  if (!a.mode_given) o.mode = gs::mccfr::Mode::kDeterministic;  // reproducible gate
  nlhe::Engine e(rules::PreflopTree(tree), g, nullptr, o, a.threads);
  std::vector<uint64_t> pts = a.report;
  if (pts.empty()) pts.push_back(a.iterations);
  std::sort(pts.begin(), pts.end());
  double train_s = 0, last_nc = 0;
  std::vector<double> errs;  // signed v_ES - v* (SB, mbb) per report point
  for (uint64_t target : pts) {
    const uint64_t rounds = (target + o.iterations_per_round - 1) / o.iterations_per_round;
    const double t1 = now();
    if (rounds > e.rounds()) e.run_rounds(rounds - e.rounds());
    train_s += now() - t1;
    const pf::Evaluation ev = pf::evaluate_exact(cg, e.average_profile(), &pool);
    last_nc = ev.nash_conv_bb * 1000;
    errs.push_back((ev.value_bb[1] - v_star) * 1000);
    std::printf("es iterations %llu train_s %.1f nashconv_mbb %.4g value_sb_mbb %.4f value_err_mbb %+.4g\n",
                (unsigned long long)e.iteration(), train_s, last_nc, ev.value_bb[1] * 1000, errs.back());
    std::fflush(stdout);
  }
  // The gate's value error: the mean signed error over the last K points, and their spread (sample SD).
  const size_t w = std::min(errs.size(), size_t(a.gate_window));
  double mean = 0, sd = 0;
  for (size_t i = errs.size() - w; i < errs.size(); ++i) mean += errs[i];
  mean /= double(w);
  for (size_t i = errs.size() - w; i < errs.size(); ++i) sd += (errs[i] - mean) * (errs[i] - mean);
  sd = w > 1 ? std::sqrt(sd / double(w - 1)) : 0;
  const double value_err = std::fabs(mean);
  std::printf("window %zu points: mean value_err_mbb %+.4g, spread (SD) %.4g mbb\n", w, mean, sd);
  if (a.max_value_mbb > 0 || a.max_nashconv_mbb > 0) {
    const bool ok = (a.max_value_mbb <= 0 || value_err <= a.max_value_mbb) &&
                    (a.max_nashconv_mbb <= 0 || last_nc <= a.max_nashconv_mbb);
    std::printf("%s: |mean v_ES - v*| %.4g mbb over %zu points (bound %g), NashConv %.4g mbb (bound %g)\n",
                ok ? "PASS" : "FAIL", value_err, w, a.max_value_mbb, last_nc, a.max_nashconv_mbb);
    if (!ok) return 1;
  }
  return 0;
}

// ---------------------------------------------------------------------------------------------------------
// ablation

// What a decision node is, from its line.
struct NodeInfo {
  int32_t id = -1;
  std::string path, category, label;
  int actor = -1, level = 0, callers = 0, opener = -1;
};

std::string token_of(const rules::Edge& e) { return rules::PreflopTree::token(e); }

// Line facts of every decision node: callers since the last raise, the seat that opened (level 1's raiser).
std::vector<NodeInfo> node_infos(const rules::PreflopTree& t) {
  std::vector<NodeInfo> out;
  const auto& pos = t.positions();
  for (int32_t d : t.decision_nodes()) {
    NodeInfo ni;
    ni.id = d;
    ni.path = t.path(d);
    const rules::Node& nd = t.node(d);
    ni.actor = nd.actor;
    ni.level = nd.level;
    std::vector<int32_t> line;
    for (int32_t u = d; u >= 0; u = t.node(u).parent) line.push_back(u);
    std::reverse(line.begin(), line.end());
    int64_t cur = 0;
    for (int s = 0; s < t.seats(); ++s) cur = std::max(cur, t.commit(0)[size_t(s)]);
    for (size_t i = 0; i + 1 < line.size(); ++i) {
      const rules::Node& u = t.node(line[i]);
      const rules::Edge& e = t.edges(line[i])[t.node(line[i + 1]).index_in_parent];
      if (e.to > cur) {
        if (u.level == 0) ni.opener = u.actor;
        cur = e.to;
        ni.callers = 0;
      } else if (e.kind == rules::ActKind::kCall || e.kind == rules::ActKind::kAllIn) {
        ++ni.callers;
      }
    }
    const std::string me = pos[size_t(ni.actor)];
    if (nd.level == 0 && nd.facing == rules::Facing::kUnopened) {
      ni.category = "open";
      ni.label = me + " open";
    } else if (nd.level == 1 && nd.facing == rules::Facing::kRaise && ni.callers == 0) {
      ni.category = "defend";
      ni.label = me + " vs " + (ni.opener >= 0 ? pos[size_t(ni.opener)] : std::string("?")) + " open";
    } else if (nd.level == 1 && nd.facing == rules::Facing::kRaise) {
      ni.category = "vs_open_and_call";
      ni.label = me + " vs " + (ni.opener >= 0 ? pos[size_t(ni.opener)] : std::string("?")) + " open + " +
                 std::to_string(ni.callers) + " call";
    } else if (nd.level == 2 && nd.facing == rules::Facing::kRaise) {
      ni.category = "vs_3bet";
      ni.label = me + " vs 3-bet";
    } else {
      ni.category = "other";
      ni.label = me;
    }
    out.push_back(std::move(ni));
  }
  return out;
}

// The actor's own reach per class at a node (the product of its earlier action probabilities on the line).
std::vector<double> own_reach(const rules::PreflopTree& t, const std::vector<double>& prof, int32_t node) {
  std::vector<double> r(K, 1.0);
  const int me = t.node(node).actor;
  for (int32_t u = node; t.node(u).parent >= 0; u = t.node(u).parent) {
    const int32_t p = t.node(u).parent;
    const rules::Node& pn = t.node(p);
    if (pn.actor != me) continue;
    const size_t k = pn.num_edges, a = t.node(u).index_in_parent;
    const double* row = prof.data() + size_t(t.action_offset(pn.decision)) * K;
    for (int c = 0; c < K; ++c) r[size_t(c)] *= row[size_t(c) * k + a];
  }
  return r;
}

// The probability that a node is reached, ignoring card removal: the product over the seats of the
// combo-weighted mean own reach (for weighting nodes in the summaries).
double reach_prob(const rules::PreflopTree& t, const std::vector<double>& prof, int32_t node) {
  double total = 1;
  for (int s = 0; s < t.seats(); ++s) {
    std::vector<double> r(K, 1.0);
    for (int32_t u = node; t.node(u).parent >= 0; u = t.node(u).parent) {
      const int32_t p = t.node(u).parent;
      const rules::Node& pn = t.node(p);
      if (pn.actor != s) continue;
      const size_t k = pn.num_edges, a = t.node(u).index_in_parent;
      const double* row = prof.data() + size_t(t.action_offset(pn.decision)) * K;
      for (int c = 0; c < K; ++c) r[size_t(c)] *= row[size_t(c) * k + a];
    }
    double m = 0;
    for (int c = 0; c < K; ++c) m += gs::hand_class_size(c) * r[size_t(c)];
    total *= m / 1326.0;
  }
  return total;
}

// A node's strategy by action token: per class, the probabilities.
std::map<std::string, std::vector<double>> strategy(const rules::PreflopTree& t, const std::vector<double>& prof,
                                                    int32_t node) {
  std::map<std::string, std::vector<double>> out;
  const rules::Node& nd = t.node(node);
  const auto edges = t.edges(node);
  const size_t k = nd.num_edges;
  const double* row = prof.data() + size_t(t.action_offset(nd.decision)) * K;
  for (size_t a = 0; a < k; ++a) {
    std::vector<double> p(K);
    for (int c = 0; c < K; ++c) p[size_t(c)] = row[size_t(c) * k + a];
    out[token_of(edges[a])] = std::move(p);
  }
  return out;
}

// Action group of a token: F fold, X/C passive, R/A aggressive (an all-in that only calls counts as a call).
char group_of(const rules::PreflopTree& t, int32_t node, const std::string& tok) {
  for (const rules::Edge& e : t.edges(node))
    if (token_of(e) == tok) {
      if (e.kind == rules::ActKind::kFold) return 'F';
      if (e.kind == rules::ActKind::kCheck || e.kind == rules::ActKind::kCall) return 'C';
      int64_t cur = 0;
      for (int s = 0; s < t.seats(); ++s) cur = std::max(cur, t.commit(node)[size_t(s)]);
      return e.to > cur ? 'R' : 'C';
    }
  return '?';
}

std::vector<double> mean_profile(const std::vector<std::vector<double>>& ps) {
  std::vector<double> m(ps[0].size(), 0.0);
  for (const auto& p : ps)
    for (size_t i = 0; i < m.size(); ++i) m[i] += p[i] / double(ps.size());
  return m;
}

// Share of the range (weights w over classes) whose action distribution differs between two strategies: the
// weighted mean of the total variation 1/2 sum_a |p(a) - q(a)| (an action one side lacks has probability 0).
double changed_share(const std::map<std::string, std::vector<double>>& p,
                     const std::map<std::string, std::vector<double>>& q, const std::vector<double>& w) {
  std::map<std::string, int> toks;
  for (const auto& [k, v] : p) toks[k] = 1;
  for (const auto& [k, v] : q) toks[k] = 1;
  double num = 0, den = 0;
  for (int c = 0; c < K; ++c) {
    double tv = 0;
    for (const auto& [tok, one] : toks) {
      const auto ip = p.find(tok), iq = q.find(tok);
      const double a = ip == p.end() ? 0.0 : ip->second[size_t(c)];
      const double b = iq == q.end() ? 0.0 : iq->second[size_t(c)];
      tv += std::fabs(a - b);
    }
    num += w[size_t(c)] * tv / 2;
    den += w[size_t(c)];
  }
  return den > 0 ? num / den : 0.0;
}

// Range-weighted frequency of each action group.
std::map<char, double> group_freq(const rules::PreflopTree& t, int32_t node,
                                  const std::map<std::string, std::vector<double>>& s, const std::vector<double>& w) {
  std::map<char, double> f{{'F', 0.0}, {'C', 0.0}, {'R', 0.0}};
  double den = 0;
  for (int c = 0; c < K; ++c) den += w[size_t(c)];
  if (den <= 0) return f;
  for (const auto& [tok, p] : s) {
    double x = 0;
    for (int c = 0; c < K; ++c) x += w[size_t(c)] * p[size_t(c)];
    f[group_of(t, node, tok)] += x / den;
  }
  return f;
}

std::vector<double> range_weights(const std::vector<double>& reach) {
  std::vector<double> w(K);
  for (int c = 0; c < K; ++c) w[size_t(c)] = gs::hand_class_size(c) * reach[size_t(c)];
  return w;
}

struct Run {
  int cap = 2;
  rules::PreflopTree tree;
  std::vector<std::vector<double>> profiles;  // per seed
  std::vector<double> mean;
  double seconds = 0;
  uint64_t iterations = 0;
  json gains;  // --gain-deals: per seat
};

int cmd_ablation(const Args& a) {
  const json base = read_spot(a.spot);
  std::vector<Run> runs;
  for (int cap : {2, 3}) {
    json spot = base;
    spot["tree"]["max_postflop_players"] = cap;
    spot["tree"]["leaf_model"] = eqr_leaf();
    spot["tree"].erase("postflop");  // every flop root a leaf
    Run r;
    r.cap = cap;
    r.tree = compile(spot);
    runs.push_back(std::move(r));
  }
  // Tables first, so a missing one stops before any training.
  std::vector<std::shared_ptr<const nlhe::LeafEquity>> leaf;
  for (const Run& r : runs) leaf.push_back(leaf_equity(a, r.tree));
  std::printf("# ablation spot=%s seats=%d iterations=%llu seeds=%d T=%llu threads=%d mode=%s\n", a.spot.c_str(),
              runs[0].tree.seats(), (unsigned long long)a.iterations, a.seeds,
              (unsigned long long)a.o.iterations_per_round, a.threads, gs::mccfr::mode_name(a.o.mode));
  for (const Run& r : runs) {
    const auto& c = r.tree.counts();
    std::array<int, rules::kMaxSeats + 1> by_live{};
    for (const rules::Node& nd : r.tree.nodes())
      if (nd.kind == rules::NodeKind::kFlopRoot) ++by_live[nd.live];
    std::printf("# cap %d: decisions %lld actions %lld flop_roots %lld (2-way %d, 3-way %d) allin %lld fold %lld\n",
                r.cap, (long long)c.decisions, (long long)c.actions, (long long)c.flop_roots, by_live[2], by_live[3],
                (long long)c.allin_terminals, (long long)c.fold_terminals);
  }
  std::fflush(stdout);
  for (size_t i = 0; i < runs.size(); ++i) {
    Run& r = runs[i];
    for (int s = 0; s < a.seeds; ++s) {
      gs::mccfr::TrainerOptions o = a.o;
      o.seed = a.o.seed + uint64_t(s);
      nlhe::GameSettings g;
      g.leaf = leaf[i];
      nlhe::Engine e(rules::PreflopTree(r.tree), g, nullptr, o, a.threads);
      const uint64_t rounds = (a.iterations + o.iterations_per_round - 1) / o.iterations_per_round;
      const double t0 = now();
      e.run_rounds(rounds);
      const double dt = now() - t0;
      r.seconds += dt;
      r.iterations = e.iteration();
      r.profiles.push_back(e.average_profile());
      const auto reg = e.avg_pos_regret();
      double worst = 0;
      for (double x : reg) worst = std::max(worst, x);
      std::printf("# trained cap %d seed %llu: %llu iterations in %.1f s (%.2fM/s), max avg positive regret %.3g mbb\n",
                  r.cap, (unsigned long long)o.seed, (unsigned long long)e.iteration(), dt,
                  double(e.iteration()) / dt / 1e6, worst * 1000.0 / double(r.tree.spot().bb));
      std::fflush(stdout);
    }
    r.mean = mean_profile(r.profiles);
    if (a.gain_deals > 0) {
      // M2: "6-max gain_s <= 5 mbb", per seat, on the seed-averaged profile (pushfold::evaluate_sampled: the
      // phase-B gain is a lower estimate, the plug-in gain an upward-biased one; the joint upper bound needs
      // every seat to act at most once on a path, so it is NaN here).
      gs::ThreadPool pool(gs::ThreadPoolOptions{a.threads, 0, gs::ThreadQos::kUserInitiated});
      pf::SampledOptions so;
      so.select_deals = so.evaluate_deals = a.gain_deals;
      so.pool = &pool;
      so.seed = 77;
      so.leaf.eq2 = leaf[i]->eq2.data();
      if (leaf[i]->three) {
        const auto three = leaf[i]->three;
        so.leaf.share3 = [three](int x, int y, int z) { return three->share(x, y, z); };
      }
      const pf::SampledResult sr = pf::evaluate_sampled(r.tree, r.mean, so);
      std::printf("# gains cap %d (%lld deals, %.0f s): NashConv %.3g +- %.2g mbb (plug-in %.3g); per seat gain mbb",
                  r.cap, (long long)a.gain_deals, sr.seconds, sr.nash_conv_bb * 1000, sr.nash_conv_se_bb * 1000,
                  sr.nash_conv_plugin_bb * 1000);
      json g = json::array();
      for (const auto& x : sr.seats) {
        std::printf(" %.3g+-%.2g (plug-in %.3g)", x.gain_bb * 1000, x.gain_se_bb * 1000, x.gain_plugin_bb * 1000);
        g.push_back({{"gain_mbb", x.gain_bb * 1000}, {"gain_se_mbb", x.gain_se_bb * 1000},
                     {"gain_plugin_mbb", x.gain_plugin_bb * 1000}, {"value_mbb", x.value_bb * 1000}});
      }
      std::printf("\n");
      std::fflush(stdout);
      r.gains = g;
    }
  }

  // Compare every decision on a line both trees have.
  const Run& r2 = runs[0];
  const Run& r3 = runs[1];
  const std::vector<NodeInfo> infos = node_infos(r2.tree);
  const std::vector<NodeInfo> infos3 = node_infos(r3.tree);
  json nodes = json::array();
  struct Agg {
    int n = 0;
    double sum = 0, wsum = 0, wtot = 0, noise = 0, max = 0;
    std::string max_label;
  };
  std::map<std::string, Agg> agg;
  int missing = 0;
  std::vector<std::pair<double, size_t>> ranked;
  for (const NodeInfo& ni : infos) {
    const rules::PathWalk w = r3.tree.walk(ni.path);
    if (w.error != rules::PathWalk::kOk || w.line.empty() ||
        r3.tree.node(w.line.back()).kind != rules::NodeKind::kDecision) {
      ++missing;
      continue;
    }
    const int32_t id3 = w.line.back();
    const auto s2 = strategy(r2.tree, r2.mean, ni.id);
    const auto s3 = strategy(r3.tree, r3.mean, id3);
    const auto own2 = own_reach(r2.tree, r2.mean, ni.id), own3 = own_reach(r3.tree, r3.mean, id3);
    std::vector<double> reach(K);
    for (int c = 0; c < K; ++c) reach[size_t(c)] = (own2[size_t(c)] + own3[size_t(c)]) / 2;
    const auto wts = range_weights(reach);
    const double changed = changed_share(s2, s3, wts);
    double noise = std::nan("");
    if (a.seeds >= 2) {  // two seeds of each cap: the mean of the two caps' seed-to-seed differences
      const auto n2 = changed_share(strategy(r2.tree, r2.profiles[0], ni.id), strategy(r2.tree, r2.profiles[1], ni.id),
                                    range_weights(own_reach(r2.tree, r2.profiles[0], ni.id)));
      const auto n3 = changed_share(strategy(r3.tree, r3.profiles[0], id3), strategy(r3.tree, r3.profiles[1], id3),
                                    range_weights(own_reach(r3.tree, r3.profiles[0], id3)));
      noise = (n2 + n3) / 2;
    }
    const double reach2 = reach_prob(r2.tree, r2.mean, ni.id), reach3 = reach_prob(r3.tree, r3.mean, id3);
    const auto f2 = group_freq(r2.tree, ni.id, s2, range_weights(own2));
    const auto f3 = group_freq(r3.tree, id3, s3, range_weights(own3));
    json acts = json::object();
    for (const auto& [tok, p] : s3) {
      double x2 = 0, x3 = 0, den2 = 0, den3 = 0;
      const auto w2 = range_weights(own2), w3 = range_weights(own3);
      const auto ip = s2.find(tok);
      for (int c = 0; c < K; ++c) {
        if (ip != s2.end()) x2 += w2[size_t(c)] * ip->second[size_t(c)];
        x3 += w3[size_t(c)] * p[size_t(c)];
        den2 += w2[size_t(c)];
        den3 += w3[size_t(c)];
      }
      acts[tok] = {ip == s2.end() ? json(nullptr) : json(den2 > 0 ? x2 / den2 : 0.0), den3 > 0 ? x3 / den3 : 0.0};
    }
    for (const auto& [tok, p] : s2)
      if (!s3.count(tok)) acts[tok] = {0.0, nullptr};  // (cannot happen with superset menus; kept honest)
    json jn = {{"path", ni.path},
               {"actor", r2.tree.positions()[size_t(ni.actor)]},
               {"category", ni.category},
               {"label", ni.label},
               {"reach", {reach2, reach3}},
               {"fold", {f2.at('F'), f3.at('F')}},
               {"call", {f2.at('C'), f3.at('C')}},
               {"raise", {f2.at('R'), f3.at('R')}},
               {"changed_share", changed},
               {"actions", acts}};
    if (!std::isnan(noise)) jn["noise_share"] = noise;
    nodes.push_back(jn);
    ranked.push_back({changed * std::max(reach2, reach3), nodes.size() - 1});
    for (const std::string& key : {ni.category, std::string("all")}) {
      Agg& g = agg[key];
      ++g.n;
      g.sum += changed;
      const double rw = (reach2 + reach3) / 2;
      g.wsum += rw * changed;
      g.wtot += rw;
      if (!std::isnan(noise)) g.noise += noise;
      if (changed > g.max) {
        g.max = changed;
        g.max_label = ni.label + " [" + ni.path + "]";
      }
    }
  }
  int only3 = 0;
  for (const NodeInfo& ni : infos3) {
    const rules::PathWalk w = r2.tree.walk(ni.path);
    if (w.error != rules::PathWalk::kOk) ++only3;
  }

  std::printf("\n## Summary (share of the actor's range whose action changes, cap 2 -> cap 3)\n");
  std::printf("%-18s %6s %10s %14s %10s %s\n", "category", "nodes", "mean", "reach-wtd mean", a.seeds >= 2 ? "noise" : "",
              "max (node)");
  for (const char* cat : {"open", "defend", "vs_open_and_call", "vs_3bet", "other", "all"}) {
    const auto it = agg.find(cat);
    if (it == agg.end()) continue;
    const Agg& g = it->second;
    char noise[32] = "";
    if (a.seeds >= 2) std::snprintf(noise, sizeof noise, "%.2f%%", 100 * g.noise / g.n);
    std::printf("%-18s %6d %9.2f%% %13.2f%% %10s %.1f%% %s\n", cat, g.n, 100 * g.sum / g.n,
                g.wtot > 0 ? 100 * g.wsum / g.wtot : 0.0, noise, 100 * g.max, g.max_label.c_str());
  }
  std::printf("# lines only in the cap-3 tree: %d decisions; cap-2 decisions without a cap-3 line: %d\n", only3,
              missing);

  auto table = [&](const char* cat, const char* title) {
    std::printf("\n## %s (range %%: fold / call / raise, cap 2 -> cap 3; changed share)\n", title);
    for (const json& n : nodes) {
      if (n["category"] != cat) continue;
      std::printf("%-28s %-22s F %5.1f -> %5.1f  C %5.1f -> %5.1f  R %5.1f -> %5.1f  changed %5.1f%%",
                  n["label"].get<std::string>().c_str(), n["path"].get<std::string>().c_str(),
                  100 * n["fold"][0].get<double>(), 100 * n["fold"][1].get<double>(), 100 * n["call"][0].get<double>(),
                  100 * n["call"][1].get<double>(), 100 * n["raise"][0].get<double>(),
                  100 * n["raise"][1].get<double>(), 100 * n["changed_share"].get<double>());
      if (n.contains("noise_share")) std::printf(" (noise %.1f%%)", 100 * n["noise_share"].get<double>());
      std::printf("\n");
    }
  };
  table("open", "Opens");
  table("defend", "Defences against a single open (3-bet = R)");
  table("vs_open_and_call", "Facing an open and a cold call (cap 2: fold or all-in only)");
  std::sort(ranked.begin(), ranked.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
  std::printf("\n## Top %d nodes by reach x changed share\n", a.top);
  for (int i = 0; i < a.top && size_t(i) < ranked.size(); ++i) {
    const json& n = nodes[ranked[size_t(i)].second];
    std::printf("%-34s %-26s reach %.4f changed %5.1f%%\n", n["label"].get<std::string>().c_str(),
                n["path"].get<std::string>().c_str(), std::max(n["reach"][0].get<double>(), n["reach"][1].get<double>()),
                100 * n["changed_share"].get<double>());
  }

  if (!a.json_out.empty()) {
    json summary = json::object();
    for (const auto& [k, g] : agg)
      summary[k] = {{"nodes", g.n},
                    {"mean_changed_share", g.sum / g.n},
                    {"reach_weighted_changed_share", g.wtot > 0 ? g.wsum / g.wtot : 0.0},
                    {"max_changed_share", g.max},
                    {"max_node", g.max_label}};
    if (a.seeds >= 2)
      for (auto& [k, g] : agg) summary[k]["mean_noise_share"] = g.noise / g.n;
    json out = {{"spot", a.spot},
                {"iterations", a.iterations},
                {"seeds", a.seeds},
                {"traversals_per_iteration", a.o.iterations_per_round},
                {"mode", gs::mccfr::mode_name(a.o.mode)},
                {"seconds", {runs[0].seconds, runs[1].seconds}},
                {"leaf_model", "eqr (default factors)"},
                {"decisions", {runs[0].tree.counts().decisions, runs[1].tree.counts().decisions}},
                {"only_cap3_decisions", only3},
                {"gains", {runs[0].gains, runs[1].gains}},
                {"summary", summary},
                {"nodes", nodes}};
    std::ofstream f(a.json_out);
    f << out.dump(1) << "\n";
    std::printf("# wrote %s\n", a.json_out.c_str());
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const Args a = parse(argc, argv);
    if (a.cmd == "hu") return cmd_hu(a);
    if (a.cmd == "ablation") return cmd_ablation(a);
    throw std::invalid_argument("unknown command " + a.cmd + " (hu, ablation)");
  } catch (const SkipError& e) {
    std::fprintf(stderr, "skipped: %s\n", e.what());
    return 77;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "mc8_eqr: %s\n", e.what());
    return 1;
  }
}
