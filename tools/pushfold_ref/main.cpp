// pushfold_ref: exact push/fold references for 2 and 3 seats, charts, .pfref fixtures, the sampled N-seat
// NashConv evaluator and the portfolio cross-check (MC5; docs/design/mc5.md, tools/pushfold_ref/README.md).
//
//   pushfold_ref solve   --seats N (--stack S | --stacks a,b[,c] | --stacks BTN=8,SB=5,BB=3) [--ante A]
//                        [--bb-chips C] [--model true_game|independent_classes] [table options]
//                        [solver options] [--out F.pfref]
//   pushfold_ref chart   --seats N --depths FROM:TO[:STEP] [--ante A] [--model M] [table options]
//                        [solver options] --out-dir D [--name NAME]
//   pushfold_ref check   F.pfref ... [table options] [--resolve [solver options]] [--max-nash-conv X]
//   pushfold_ref sampled F.pfref [--pad K] [--select N] [--evaluate N] [--seed S] [--threads T]
//   pushfold_ref import-portfolio J.json [table options] --out F.pfref
//   pushfold_ref compare A.pfref B.pfref [--gap-tol X]
//
// Table options: --tables DIR (files verified against the manifest sha256), --portfolio-tables G (the
// portfolio's generated Rust tables, <portfolio>/pushfold/shared/src/generated: quantized u16 equities,
// independent_classes only for three seats), else the gs_equity cache ($GPUSOLVER_EQUITY_DIR or the per-user
// cache; --generate allows generating missing tables, otherwise a missing table is an error, exit 77 with
// --skip-missing).
// Solver options: --algo dcfr|cfr+ --iterations N --target X (NashConv bb) --check-every N --threads T.
// Stacks are big blinds excluding the ante, in gs.spot/2 seat order (HU: BB, SB; 3-handed: SB, BB, BTN) or
// by position name.
#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "gpusolver/equity/colex.hpp"
#include "gpusolver/equity/tables.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/pushfold/pfref.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "gpusolver/pushfold/sampled.hpp"
#include "gpusolver/thread_pool.hpp"

namespace fs = std::filesystem;
using namespace gs::pushfold;
namespace rules = gs::mccfr::rules;

namespace {

struct SkipError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

struct Args {
  std::string cmd;
  std::vector<std::string> pos;
  std::map<std::string, std::string> opt;
  bool has(const std::string& k) const { return opt.count(k) != 0; }
  std::string get(const std::string& k, const std::string& def = "") const {
    auto it = opt.find(k);
    return it == opt.end() ? def : it->second;
  }
  double num(const std::string& k, double def) const { return has(k) ? std::stod(get(k)) : def; }
  int64_t integer(const std::string& k, int64_t def) const { return has(k) ? std::stoll(get(k)) : def; }
};

const std::vector<std::string> kFlags = {"generate", "skip-missing", "resolve",
                                         "quiet",    "no-ev",        "expect-mismatch"};

Args parse_args(int argc, char** argv) {
  Args a;
  if (argc > 1) a.cmd = argv[1];
  for (int i = 2; i < argc; ++i) {
    std::string s = argv[i];
    if (s.rfind("--", 0) == 0) {
      s = s.substr(2);
      if (std::find(kFlags.begin(), kFlags.end(), s) != kFlags.end()) {
        a.opt[s] = "1";
      } else {
        if (i + 1 >= argc) throw std::invalid_argument("--" + s + " needs a value");
        a.opt[s] = argv[++i];
      }
    } else {
      a.pos.push_back(s);
    }
  }
  return a;
}

double now_s() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string fmtd(const char* f, double x) {
  char b[64];
  std::snprintf(b, sizeof b, f, x);
  return b;
}

std::unique_ptr<gs::ThreadPool> make_pool(const Args& a) {
  gs::ThreadPoolOptions o;
  o.num_threads = int(a.integer("threads", 0));
  return std::make_unique<gs::ThreadPool>(o);
}

// ---------------------------------------------------------------------------------------------------------
// Tables

std::vector<uint64_t> read_rust_array(const fs::path& p) {
  std::ifstream in(p);
  if (!in) throw std::runtime_error("cannot open " + p.string());
  std::stringstream ss;
  ss << in.rdbuf();
  const std::string s = ss.str();
  const size_t start = s.find("= [");
  if (start == std::string::npos) throw std::runtime_error("no array in " + p.string());
  std::vector<uint64_t> v;
  uint64_t cur = 0;
  bool in_num = false;
  for (size_t i = start + 3; i < s.size(); ++i) {
    const char c = s[i];
    if (c >= '0' && c <= '9') {
      cur = cur * 10 + uint64_t(c - '0');
      in_num = true;
    } else {
      if (in_num) v.push_back(cur);
      cur = 0;
      in_num = false;
      if (c == ';') break;
    }
  }
  return v;
}

// The portfolio's generated tables (class-level data only): heads-up u16 equities (strict upper triangle) and
// u8 deal counts (upper triangle with the diagonal); three-way [u16; 2] shares per colex slot (the third is
// the remainder) and u16 deal counts per seating.
ClassTables portfolio_tables(const fs::path& g, int seats) {
  constexpr int K = kClasses;
  constexpr double kQ = 65535.0;
  ClassTables t;
  t.classes = K;
  const fs::path he = g / "headsup" / "headsup_equity.rs", hm = g / "headsup" / "headsup_matchup.rs";
  const auto pe = read_rust_array(he);
  const auto pm = read_rust_array(hm);
  if (pe.size() != gs::equity::kClassPairsStrict || pm.size() != gs::equity::kClassPairs)
    throw std::runtime_error("portfolio heads-up tables: unexpected sizes");
  t.w2.assign(size_t(K) * K, 0.0);
  t.eq2.assign(size_t(K) * K, 0.0);
  for (int i = 0; i < K; ++i)
    for (int j = i; j < K; ++j) {
      const double w = double(pm[gs::equity::pair_index(i, j)]);
      t.w2[size_t(i) * K + size_t(j)] = t.w2[size_t(j) * K + size_t(i)] = w;
      if (i == j) {
        t.eq2[size_t(i) * K + size_t(i)] = 0.5;
      } else {
        const double e = double(pe[gs::equity::pair_index_strict(i, j)]) / kQ;
        t.eq2[size_t(i) * K + size_t(j)] = e;
        t.eq2[size_t(j) * K + size_t(i)] = 1.0 - e;
      }
    }
  t.provenance = "portfolio:headsup_equity.rs=" + gs::equity::sha256_file(he) +
                 " portfolio:headsup_matchup.rs=" + gs::equity::sha256_file(hm);
  if (seats >= 3) {
    const fs::path te = g / "threeway" / "threeway_equity.rs", tm = g / "threeway" / "threeway_matchup.rs";
    const auto qe = read_rust_array(te);
    const auto qm = read_rust_array(tm);
    if (qe.size() != 2 * size_t(gs::equity::kClassTriples) || qm.size() != gs::equity::kClassTriples)
      throw std::runtime_error("portfolio three-way tables: unexpected sizes");
    const size_t K3 = size_t(K) * K * K;
    t.w3.assign(K3, 0.0);
    t.s3.assign(K3, 0.0);
    uint32_t slot = 0;
    for (int hi = 0; hi < K; ++hi)
      for (int mid = 0; mid <= hi; ++mid)
        for (int lo = 0; lo <= mid; ++lo, ++slot) {
          const double w = double(qm[slot]);
          const double q0 = double(qe[2 * size_t(slot)]) / kQ, q1 = double(qe[2 * size_t(slot) + 1]) / kQ;
          const std::array<int, 3> c{lo, mid, hi};
          const std::array<double, 3> sh{q0, q1, 1.0 - q0 - q1};
          // The portfolio's own expansion (threeway/src/constants.rs, equities()), in its write order: the
          // high seat's cells first, then mid, then low, the last write winning when classes repeat. Equal
          // classes then get the quantized share of the lower position (mid == hi: both q1; lo == mid: both
          // q0), not the remainder, so the shares of such cells need not sum to 1: its game is zero-sum
          // only to the quantization (values within about 1e-8 bb).
          static constexpr int kPerm[6][3] = {{2, 0, 1}, {2, 1, 0}, {1, 0, 2},
                                              {1, 2, 0}, {0, 1, 2}, {0, 2, 1}};
          for (const auto& p : kPerm) {
            const size_t idx =
                (size_t(c[size_t(p[0])]) * K + size_t(c[size_t(p[1])])) * K + size_t(c[size_t(p[2])]);
            t.w3[idx] = w;
            t.s3[idx] = w * sh[size_t(p[0])];
          }
        }
    t.provenance += " portfolio:threeway_equity.rs=" + gs::equity::sha256_file(te) +
                    " portfolio:threeway_matchup.rs=" + gs::equity::sha256_file(tm);
  }
  return t;
}

ClassTables load_tables(const Args& a, int seats, TerminalModel model) {
  if (a.has("portfolio-tables")) {
    if (seats >= 3 && model == TerminalModel::kTrueGame)
      throw std::invalid_argument(
          "the portfolio has no E2[i,j|k] table: three seats need --model independent_classes");
    return portfolio_tables(a.get("portfolio-tables"), seats);
  }
  try {
    if (a.has("tables")) return load_equity_tables_from_dir(seats, model, a.get("tables"));
    gs::equity::EnsureOptions eo;
    eo.generate = a.has("generate");
    eo.generate_threeway = eo.generate;  // the three-way and E2 tables only on request (mc2t.md §9)
    if (eo.generate) eo.log = [](const std::string& m) { std::fprintf(stderr, "tables: %s\n", m.c_str()); };
    return load_equity_tables(seats, model, eo);
  } catch (const std::exception& e) {
    if (a.has("skip-missing")) throw SkipError(e.what());
    throw;
  }
}

// ---------------------------------------------------------------------------------------------------------
// Spots

std::vector<double> parse_stacks(const Args& a, int seats) {
  std::vector<double> st(size_t(seats), 0.0);
  if (a.has("stack")) {
    std::fill(st.begin(), st.end(), a.num("stack", 0));
    return st;
  }
  if (!a.has("stacks")) throw std::invalid_argument("--stack or --stacks is required");
  const auto names = rules::position_names(seats);
  std::stringstream ss(a.get("stacks"));
  std::string item;
  size_t i = 0;
  while (std::getline(ss, item, ',')) {
    const size_t eq = item.find('=');
    if (eq == std::string::npos) {
      if (i >= st.size()) throw std::invalid_argument("too many stacks");
      st[i++] = std::stod(item);
    } else {
      const std::string name = item.substr(0, eq);
      const auto it = std::find(names.begin(), names.end(), name);
      if (it == names.end())
        throw std::invalid_argument("no position " + name + " with " + std::to_string(seats) + " seats");
      st[size_t(it - names.begin())] = std::stod(item.substr(eq + 1));
      ++i;
    }
  }
  if (i != st.size()) throw std::invalid_argument("--stacks needs one stack per seat");
  return st;
}

int64_t default_bb_chips(double ante) {
  // 100 chips per bb (the preflop profiles); antes below a chip need more (0.125bb: 1000).
  for (const int64_t c : {100, 1000, 10000})
    if (std::fabs(ante * double(c) - std::round(ante * double(c))) < 1e-9) return c;
  return 100000;
}

SolveOptions solve_options(const Args& a, gs::ThreadPool* pool) {
  SolveOptions o;
  const std::string algo = a.get("algo", "dcfr");
  if (algo == "dcfr") {
    o.algorithm = Algorithm::kDcfr;
  } else if (algo == "cfr+") {
    o.algorithm = Algorithm::kCfrPlus;
  } else {
    throw std::invalid_argument("--algo dcfr|cfr+");
  }
  o.alpha = a.num("alpha", o.alpha);
  o.beta = a.num("beta", o.beta);
  o.gamma = a.num("gamma", o.gamma);
  o.max_iterations = a.integer("iterations", 10000);
  o.target_nash_conv_bb = a.num("target", 0);
  o.check_every = a.integer("check-every", 0);
  o.pool = pool;
  return o;
}

std::string solver_text(const SolveOptions& o, int64_t iterations) {
  std::string s = std::string("pushfold_exact ") + algorithm_name(o.algorithm);
  if (o.algorithm == Algorithm::kDcfr)
    s += " alpha=" + fmtd("%g", o.alpha) + " beta=" + fmtd("%g", o.beta) + " gamma=" + fmtd("%g", o.gamma);
  return s + " iterations=" + std::to_string(iterations);
}

TerminalModel model_of(const Args& a) {
  TerminalModel m = TerminalModel::kTrueGame;
  if (a.has("model") && !parse_terminal_model(a.get("model"), m))
    throw std::invalid_argument("--model true_game|independent_classes");
  return m;
}

void write_file(const fs::path& p, const std::string& s) {
  if (p.has_parent_path()) fs::create_directories(p.parent_path());
  std::ofstream out(p, std::ios::binary);
  out << s;
  if (!out) throw std::runtime_error("cannot write " + p.string());
}

void print_eval(const rules::PreflopTree& tree, const Evaluation& ev, std::span<const double> profile) {
  std::printf("  NashConv %.3e bb/hand;", ev.nash_conv_bb);
  for (size_t s = 0; s < ev.value_bb.size(); ++s)
    std::printf(" %s value %+.6f gain %.2e;", tree.positions()[s].c_str(), ev.value_bb[s], ev.gain_bb[s]);
  std::printf("\n");
  const auto& dec = tree.decision_nodes();
  for (size_t d = 0; d < dec.size(); ++d) {
    const auto edges = tree.edges(dec[d]);
    const size_t k = edges.size();
    const auto row = profile.subspan(size_t(tree.action_offset(int32_t(d))) * kClasses, kClasses * k);
    std::printf("  %-4s at %-24s", tree.positions()[size_t(tree.node(dec[d]).actor)].c_str(),
                tree.path(dec[d]).c_str());
    for (size_t a = 0; a < k; ++a)
      std::printf(" %s %6.2f%%", rules::PreflopTree::token(edges[a]).c_str(), range_pct(row, k, a));
    std::printf("\n");
  }
}

// ---------------------------------------------------------------------------------------------------------
// solve

struct Solved {
  rules::PreflopTree tree;
  SolveResult res;
  std::string solver;
};

Solved solve_spot(const rules::RulesSpot& spot, const ClassTables& tables, TerminalModel model,
                  const SolveOptions& so, bool quiet) {
  Solved out{compile_or_throw(spot), {}, {}};
  const ClassGame game(out.tree, tables, model);
  SolveOptions o = so;
  if (!quiet)
    o.on_check = [](int64_t it, double nc) {
      std::printf("  iteration %6" PRId64 ": NashConv %.3e bb\n", it, nc);
    };
  out.res = solve(game, o);
  out.solver = solver_text(so, out.res.iterations);
  return out;
}

int cmd_solve(const Args& a) {
  const int seats = int(a.integer("seats", 2));
  const TerminalModel model = model_of(a);
  const double ante = a.num("ante", 0);
  const auto stacks = parse_stacks(a, seats);
  const auto spot =
      pushfold_spot(seats, stacks, ante, a.integer("bb-chips", default_bb_chips(ante)), a.num("sb", 0.5));
  auto pool = make_pool(a);
  const double t0 = now_s();
  const ClassTables tables = load_tables(a, seats, model);
  std::printf("tables loaded in %.1f s: %s\n", now_s() - t0, tables.provenance.c_str());
  const SolveOptions so = solve_options(a, pool.get());
  const Solved s = solve_spot(spot, tables, model, so, a.has("quiet"));
  std::printf("solved %d seats, %s, %" PRId64 " iterations in %.2f s (%d threads)\n", seats,
              terminal_model_name(model), s.res.iterations, s.res.seconds, pool->num_threads());
  print_eval(s.tree, s.res.eval, s.res.profile);
  if (a.has("out")) {
    Pfref r = make_pfref(s.tree, s.res.profile, s.res.eval, model, tables.provenance, s.solver,
                         a.get("source", "gpusolver"), !a.has("no-ev"));
    write_file(a.get("out"), write_pfref(r));
  }
  return 0;
}

// ---------------------------------------------------------------------------------------------------------
// chart

std::vector<double> parse_depths(const std::string& s) {
  std::vector<double> v;
  double from = 0, to = 0, step = 1;
  if (std::sscanf(s.c_str(), "%lf:%lf:%lf", &from, &to, &step) < 2)
    throw std::invalid_argument("--depths FROM:TO[:STEP]");
  for (double x = from; x <= to + 1e-9; x += step) v.push_back(std::round(x * 1000) / 1000);
  return v;
}

// 13 x 13, percent of the action per class: row and column ranks A..2, pairs on the diagonal, suited above
// (row rank first), offsuit below (column rank first); "." below 0.5 %.
std::string grid_text(std::span<const double> row, size_t k, size_t a) {
  static constexpr const char* kRanks = "AKQJT98765432";
  std::string out = "   ";
  for (int c = 0; c < 13; ++c) (out += "   ") += kRanks[c];
  out += "\n";
  for (int r = 0; r < 13; ++r) {
    (out += "  ") += kRanks[r];
    for (int c = 0; c < 13; ++c) {
      const int cls = r * 13 + c;
      const double p = row[size_t(cls) * k + a];
      out += 100.0 * p < 0.5 ? std::string("   .") : fmtd(" %3.0f", 100.0 * p);
    }
    out += "\n";
  }
  return out;
}

int cmd_chart(const Args& a) {
  const int seats = int(a.integer("seats", 2));
  const TerminalModel model = model_of(a);
  const double ante = a.num("ante", 0);
  const auto depths = parse_depths(a.get("depths", "5:25:1"));
  const fs::path dir = a.get("out-dir", "charts");
  // Heads-up both terminal models are the same game (no third hand): one name.
  const std::string name = a.get(
      "name", seats == 2 ? std::string("hu") : std::to_string(seats) + "max_" + terminal_model_name(model));
  auto pool = make_pool(a);
  const ClassTables tables = load_tables(a, seats, model);
  const SolveOptions so = solve_options(a, pool.get());
  std::ostringstream csv, grids, summary;
  csv << "depth_bb,position,path,action,range_pct";
  for (int c = 0; c < kClasses; ++c) csv << ',' << gs::hand_class_name(c);
  csv << "\n";
  summary << "depth_bb,nash_conv_bb,iterations,seconds";
  bool header_done = false;
  for (const double S : depths) {
    std::vector<double> stacks(size_t(seats), S);
    const auto spot = pushfold_spot(seats, stacks, ante, a.integer("bb-chips", default_bb_chips(ante)));
    const Solved s = solve_spot(spot, tables, model, so, true);
    const auto& tree = s.tree;
    const auto& ev = s.res.eval;
    const auto& dec = tree.decision_nodes();
    if (!header_done) {
      for (const auto& p : tree.positions()) summary << ",value_" << p;
      for (size_t d = 0; d < dec.size(); ++d)
        summary << ",pct_" << tree.positions()[size_t(tree.node(dec[d]).actor)] << "_" << tree.path(dec[d]);
      summary << "\n";
      header_done = true;
    }
    summary << S << ',' << fmtd("%.3e", ev.nash_conv_bb) << ',' << s.res.iterations << ','
            << fmtd("%.2f", s.res.seconds);
    for (const double v : ev.value_bb) summary << ',' << fmtd("%.6f", v);
    grids << "== " << fmtd("%g", S) << " bb (" << terminal_model_name(model) << "), NashConv "
          << fmtd("%.2e", ev.nash_conv_bb) << " bb/hand; values";
    for (size_t i = 0; i < ev.value_bb.size(); ++i)
      grids << ' ' << tree.positions()[i] << ' ' << fmtd("%+.4f", ev.value_bb[i]);
    grids << "\n\n";
    for (size_t d = 0; d < dec.size(); ++d) {
      const auto edges = tree.edges(dec[d]);
      const size_t k = edges.size();
      const auto row = std::span<const double>(s.res.profile)
                           .subspan(size_t(tree.action_offset(int32_t(d))) * kClasses, kClasses * k);
      const std::string pos = tree.positions()[size_t(tree.node(dec[d]).actor)];
      for (size_t a2 = 1; a2 < k; ++a2) {  // the non-fold actions (push/fold: the all-in)
        const std::string tok = rules::PreflopTree::token(edges[a2]);
        const double pct = range_pct(row, k, a2);
        csv << S << ',' << pos << ',' << tree.path(dec[d]) << ',' << tok << ',' << fmtd("%.4f", pct);
        for (int c = 0; c < kClasses; ++c) csv << ',' << fmtd("%.4f", row[size_t(c) * k + a2]);
        csv << "\n";
        summary << ',' << fmtd("%.4f", pct);
        grids << pos << " at " << tree.path(dec[d]) << ": " << tok << " " << fmtd("%.2f", pct)
              << "% of hands (pairs on the diagonal, suited above, offsuit below)\n"
              << grid_text(row, k, a2) << "\n";
      }
    }
    summary << "\n";
    Pfref r =
        make_pfref(tree, s.res.profile, ev, model, tables.provenance, s.solver, "gpusolver", !a.has("no-ev"));
    if (a.has("pfref-dir"))
      write_file(fs::path(a.get("pfref-dir")) / (name + "_" + fmtd("%g", S) + "bb.pfref"), write_pfref(r));
    std::printf("%s %gbb: NashConv %.2e bb, %" PRId64 " iterations, %.2f s\n", name.c_str(), S,
                ev.nash_conv_bb, s.res.iterations, s.res.seconds);
    std::fflush(stdout);
  }
  write_file(dir / (name + ".csv"), csv.str());
  write_file(dir / (name + ".txt"), grids.str());
  write_file(dir / (name + "_summary.csv"), summary.str());
  return 0;
}

// ---------------------------------------------------------------------------------------------------------
// check

int cmd_check(const Args& a) {
  if (a.pos.empty()) throw std::invalid_argument("check needs .pfref files");
  auto pool = make_pool(a);
  int rc = 0;
  std::map<std::string, std::unique_ptr<ClassTables>> cache;
  for (const auto& f : a.pos) {
    const Pfref r = read_pfref_file(f);
    TerminalModel model;
    if (!parse_terminal_model(r.terminal_model, model))
      throw std::runtime_error(f + ": unknown terminal model");
    const rules::PreflopTree tree = compile_or_throw(spot_of(r));
    const std::string key = std::to_string(r.seats) + r.terminal_model;
    if (!cache.count(key)) cache[key] = std::make_unique<ClassTables>(load_tables(a, r.seats, model));
    const ClassTables& tables = *cache[key];
    if (!a.has("portfolio-tables") && r.tables != tables.provenance && r.source == "gpusolver")
      std::printf("%s: note: tables differ from the file's (%s)\n", f.c_str(), r.tables.c_str());
    const ClassGame game(tree, tables, model);
    const auto profile = profile_of(r, tree);
    const Evaluation ev = evaluate_exact(game, profile, pool.get());
    bool ok = true;
    // The stored profile is rounded to 9 significant digits: its NashConv may differ from the stored one by
    // about 1e-9 bb.
    const double nc_tol = std::max(1e-9, 1e-3 * r.nash_conv_bb);
    const double max_nc = a.num("max-nash-conv", 1e-6);
    double vdiff = 0, zero = 0;
    for (int s = 0; s < r.seats; ++s) {
      vdiff = std::max(vdiff, std::fabs(ev.value_bb[size_t(s)] - r.value_bb[size_t(s)]));
      zero += ev.value_bb[size_t(s)];
    }
    if (std::fabs(ev.nash_conv_bb - r.nash_conv_bb) > nc_tol) ok = false;
    if (ev.nash_conv_bb > max_nc) ok = false;
    // Zero-sum to rounding; a portfolio file on the portfolio's tables only to their quantization (above).
    const bool portfolio_game = a.has("portfolio-tables");
    if (vdiff > 1e-7 || std::fabs(zero) > (portfolio_game ? 1e-7 : 1e-9)) ok = false;
    // Structure: rows sum to 1, range % consistent, AA never folds where it acts first.
    double rowdev = 0, rdev = 0;
    for (const auto& d : r.decisions) {
      const size_t k = d.actions.size();
      for (int c = 0; c < kClasses; ++c) {
        double s = 0;
        for (size_t x = 0; x < k; ++x) s += d.p[x * kClasses + size_t(c)];
        rowdev = std::max(rowdev, std::fabs(s - 1));
      }
      std::vector<double> row(kClasses * k);
      for (int c = 0; c < kClasses; ++c)
        for (size_t x = 0; x < k; ++x) row[size_t(c) * k + x] = d.p[x * kClasses + size_t(c)];
      for (size_t x = 0; x < k; ++x) rdev = std::max(rdev, std::fabs(range_pct(row, k, x) - d.range_pct[x]));
    }
    if (rowdev > 1e-8 || rdev > 1e-3) ok = false;
    std::printf(
        "%s: %s; NashConv stored %.3e recomputed %.3e bb; max |value diff| %.2e bb; sum of values %.1e; "
        "row sums within %.1e, range %% within %.1e\n",
        f.c_str(), ok ? "ok" : "FAILED", r.nash_conv_bb, ev.nash_conv_bb, vdiff, zero, rowdev, rdev);
    if (a.has("resolve")) {
      SolveOptions so = solve_options(a, pool.get());
      const SolveResult res = solve(game, so);
      double vd = 0, rd = 0;
      for (int s = 0; s < r.seats; ++s)
        vd = std::max(vd, std::fabs(res.eval.value_bb[size_t(s)] - r.value_bb[size_t(s)]));
      const auto& dec = tree.decision_nodes();
      for (size_t d = 0; d < dec.size(); ++d) {
        const size_t k = tree.node(dec[d]).num_edges;
        const size_t base = size_t(tree.action_offset(int32_t(d))) * kClasses;
        const auto r1 = std::span<const double>(res.profile).subspan(base, kClasses * k);
        const auto r2 = std::span<const double>(profile).subspan(base, kClasses * k);
        for (size_t x = 0; x < k; ++x)
          rd = std::max(rd, std::fabs(range_pct(r1, k, x) - range_pct(r2, k, x)));
      }
      const bool rok =
          vd <= a.num("value-tol", 1e-6) && rd <= a.num("range-tol", 0.05) && res.eval.nash_conv_bb <= max_nc;
      std::printf("  re-solved (%" PRId64
                  " iterations, %.2f s): NashConv %.3e bb, max |value diff| %.2e bb, max "
                  "|range %% diff| %.4f pp: %s\n",
                  res.iterations, res.seconds, res.eval.nash_conv_bb, vd, rd, rok ? "ok" : "FAILED");
      ok = ok && rok;
    }
    if (!ok) rc = 1;
  }
  return rc;
}

// ---------------------------------------------------------------------------------------------------------
// sampled

// The spot of `r` with `pad` extra seats that always fold, acting before every original seat: the earliest
// non-blind positions (HU: the two seats become SB and BB, the extras and the button fold). No antes (the
// extras' antes would change the pot).
int cmd_sampled(const Args& a) {
  if (a.pos.size() != 1) throw std::invalid_argument("sampled needs one .pfref");
  const Pfref r = read_pfref_file(a.pos[0]);
  const int pad = int(a.integer("pad", 0));
  const rules::PreflopTree base = compile_or_throw(spot_of(r));
  const auto base_profile = profile_of(r, base);
  rules::RulesSpot sp = spot_of(r);
  std::vector<int> map(size_t(r.seats));  // original seat -> padded seat
  for (int s = 0; s < r.seats; ++s) map[size_t(s)] = s;
  if (pad > 0) {
    if (r.ante != 0) throw std::invalid_argument("--pad needs a spot without antes");
    const int n = r.seats + pad;
    if (n > rules::kMaxSeats) throw std::invalid_argument("too many seats");
    std::vector<int64_t> st(size_t(n), *std::max_element(r.stacks_chips.begin(), r.stacks_chips.end()));
    if (r.seats == 2) {
      // HU [BB, SB] -> [SB, BB, extras..., BTN]: BB -> 1, SB -> 0; the button is an extra folder too.
      map = {1, 0};
      st[1] = r.stacks_chips[0];
      st[0] = r.stacks_chips[1];
    } else {
      // [SB, BB, rest...] -> [SB, BB, extras..., rest...]
      for (int s = 0; s < r.seats; ++s) {
        map[size_t(s)] = s < 2 ? s : s + pad;
        st[size_t(map[size_t(s)])] = r.stacks_chips[size_t(s)];
      }
    }
    sp.stacks = st;
    sp.ids = rules::position_names(n);
  }
  const rules::PreflopTree tree = compile_or_throw(sp);
  std::vector<int> orig(size_t(tree.seats()), -1);
  for (int s = 0; s < r.seats; ++s) orig[size_t(map[size_t(s)])] = s;
  std::vector<double> profile = uniform_profile(tree);
  const auto& dec = tree.decision_nodes();
  std::vector<int32_t> base_decision(dec.size(), -1);  // decision of the original tree, or -1
  for (size_t d = 0; d < dec.size(); ++d) {
    const int32_t id = dec[d];
    const auto edges = tree.edges(id);
    const size_t k = edges.size();
    double* row = profile.data() + size_t(tree.action_offset(int32_t(d))) * kClasses;
    const int actor = tree.node(id).actor;
    if (orig[size_t(actor)] < 0) {  // an extra seat: always fold
      for (int c = 0; c < kClasses; ++c)
        for (size_t x = 0; x < k; ++x)
          row[size_t(c) * k + x] = edges[x].kind == rules::ActKind::kFold ? 1.0 : 0.0;
      continue;
    }
    // The node of the original tree: replay the line without the extras' folds.
    std::vector<int32_t> line;
    for (int32_t x = id; x != 0; x = tree.node(x).parent) line.push_back(x);
    std::reverse(line.begin(), line.end());
    int32_t b = 0;
    bool reachable = true;
    for (const int32_t x : line) {
      const int32_t parent = tree.node(x).parent;
      const int who = tree.node(parent).actor;
      const rules::Edge& e = tree.edge_into(x);
      if (orig[size_t(who)] < 0) {
        if (e.kind != rules::ActKind::kFold) {
          reachable = false;  // an extra seat entered the pot: not in the original game
          break;
        }
        continue;
      }
      const auto be = base.edges(b);
      int32_t next = -1;
      for (const auto& y : be)
        if (y.kind == e.kind && y.to == e.to) next = y.child;
      if (next < 0)
        throw std::runtime_error("padded tree does not reduce to the original at " + tree.path(id));
      b = next;
    }
    if (!reachable) continue;  // zero reach: keep uniform
    if (base.node(b).kind != rules::NodeKind::kDecision || base.node(b).actor != orig[size_t(actor)])
      throw std::runtime_error("padded tree does not reduce to the original at " + tree.path(id));
    base_decision[d] = base.node(b).decision;
    const double* src = base_profile.data() + size_t(base.action_offset(base.node(b).decision)) * kClasses;
    std::copy(src, src + kClasses * k, row);
  }
  auto pool = make_pool(a);
  SampledOptions so;
  so.seed = uint64_t(a.integer("seed", 1));
  so.select_deals = a.integer("select", 1 << 22);
  so.evaluate_deals = a.integer("evaluate", 1 << 22);
  so.ucb_alpha = a.num("ucb-alpha", so.ucb_alpha);
  so.pool = pool.get();
  const SampledResult s = evaluate_sampled(tree, profile, so);
  std::printf("%s: %d seats (%d padded folders), %" PRId64 " + %" PRId64 " deals, %.1f s, %d threads\n",
              a.pos[0].c_str(), tree.seats(), pad, s.select_deals, s.evaluate_deals, s.seconds,
              pool->num_threads());
  const double z = a.num("z", 4.0);
  // The file is an exact reference of the game the evaluator plays (the true game) unless it says otherwise;
  // --expect-mismatch takes any file with action values as the reference and passes only if the action
  // values reject it (the negative control: an independent-classes file).
  const bool expect_mismatch = a.has("expect-mismatch");
  const bool reference = r.source == "gpusolver" && r.terminal_model == "true_game" && !expect_mismatch;
  int rc = 0;
  for (int t = 0; t < tree.seats(); ++t) {
    const auto& x = s.seats[size_t(t)];
    std::printf("  %-4s value %+.5f +- %.5f, gain %.2e +- %.2e (plug-in %.2e, upper bound %.2e)",
                tree.positions()[size_t(t)].c_str(), x.value_bb, x.value_se_bb, x.gain_bb, x.gain_se_bb,
                x.gain_plugin_bb, x.gain_ucb_bb);
    const int o = orig[size_t(t)];
    if (o >= 0 && reference) {
      const double dv = x.value_bb - r.value_bb[size_t(o)];
      const double dg = x.gain_bb - r.gain_bb[size_t(o)];
      // Values within z SE; the lower gain estimate at most z SE above the exact gain; the exact gain under
      // the upper bound.
      const bool ok = std::fabs(dv) <= z * x.value_se_bb + 1e-12 && dg <= z * x.gain_se_bb + 1e-9 &&
                      !(r.gain_bb[size_t(o)] > x.gain_ucb_bb);
      std::printf("; exact value %+.5f (%.1f se), exact gain %.2e: %s", r.value_bb[size_t(o)],
                  x.value_se_bb > 0 ? dv / x.value_se_bb : 0.0, r.gain_bb[size_t(o)], ok ? "ok" : "OUTSIDE");
      if (!ok) rc = 1;
    }
    std::printf("\n");
  }
  std::printf("  NashConv (all seats) %.2e +- %.2e bb (plug-in %.2e; upper bound %.2e at %.0f%%, z %.2f)\n",
              s.nash_conv_bb, s.nash_conv_se_bb, s.nash_conv_plugin_bb, s.nash_conv_ucb_bb,
              100.0 * (1.0 - so.ucb_alpha), s.ucb_z);
  // Action values cell by cell against the file's `ev` rows: z = (sampled - exact) / SE per (decision,
  // class, action) of the original seats. Under the right game the mean of z^2 is about 1; a wrong terminal
  // model (independent classes) raises it by about 0.3-1 at 2^24 deals (mc5.md §12). Cells without variance
  // (a constant value, or never reached) must agree to the file's rounding.
  const bool has_ev = std::all_of(r.decisions.begin(), r.decisions.end(),
                                  [](const PfrefDecision& d) { return !d.ev.empty(); });
  if (has_ev && (reference || expect_mismatch)) {
    std::map<std::string, const PfrefDecision*> by_path;
    for (const auto& d : r.decisions) by_path[d.path] = &d;
    double z2 = 0, zmax = 0;
    int64_t cells = 0, over4 = 0, fixed_bad = 0;
    for (size_t d = 0; d < dec.size(); ++d) {
      if (base_decision[d] < 0) continue;
      const int32_t bid = base.decision_nodes()[size_t(base_decision[d])];
      const auto it = by_path.find(base.path(bid));
      if (it == by_path.end()) throw std::runtime_error("no decision " + base.path(bid) + " in the file");
      const PfrefDecision& pd = *it->second;
      const auto edges = tree.edges(dec[d]);
      const size_t k = edges.size();
      for (size_t x = 0; x < k; ++x)
        if (x >= pd.actions.size() || pd.actions[x] != rules::PreflopTree::token(edges[x]))
          throw std::runtime_error("actions of " + pd.path + " differ from the file's");
      const size_t off = size_t(tree.action_offset(int32_t(d))) * kClasses;
      for (int c = 0; c < kClasses; ++c)
        for (size_t x = 0; x < k; ++x) {
          const size_t i = off + size_t(c) * k + x;
          const double exact = pd.ev[x * kClasses + size_t(c)], m = s.action_value_bb[i];
          const double se = s.action_value_se_bb[i];
          const double round = 5e-6 * std::fabs(exact);  // the file's 6 significant digits
          if (se <= 1e-7) {
            fixed_bad += std::fabs(m - exact) > 1e-6 + 2 * round;
            continue;
          }
          const double zz = (m - exact) / std::sqrt(se * se + round * round);
          z2 += zz * zz;
          zmax = std::max(zmax, std::fabs(zz));
          over4 += std::fabs(zz) > 4;
          ++cells;
        }
    }
    const double mean_z2 = cells ? z2 / double(cells) : 0.0;
    const double tol = a.num("chi-tol", 0.1);
    const bool match = cells > 0 && mean_z2 <= 1 + tol && fixed_bad == 0;
    std::printf("  action values vs the file's: %" PRId64
                " cells, mean z^2 %.3f (gate %.3f), max |z| %.2f, %" PRId64 " with |z| > 4, %" PRId64
                " constant cells off: %s\n",
                cells, mean_z2, 1 + tol, zmax, over4, fixed_bad,
                match ? "consistent" : (expect_mismatch ? "rejected, as expected" : "INCONSISTENT"));
    if (match == expect_mismatch) rc = 1;
  } else if (expect_mismatch) {
    throw std::invalid_argument("--expect-mismatch needs a file with action values");
  }
  return rc;
}

// ---------------------------------------------------------------------------------------------------------
// Portfolio import and comparison

// Minimal JSON reader for the driver's output: {"key": number | [numbers] | "string", ...}.
std::map<std::string, std::vector<double>> read_flat_json(const std::string& text,
                                                          std::map<std::string, std::string>& strings) {
  std::map<std::string, std::vector<double>> out;
  size_t i = 0;
  auto skip = [&] {
    while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
  };
  auto str = [&] {
    if (text[i] != '"') throw std::runtime_error("json: expected a string");
    const size_t j = text.find('"', i + 1);
    std::string s = text.substr(i + 1, j - i - 1);
    i = j + 1;
    return s;
  };
  auto number = [&] {
    size_t used = 0;
    const double v = std::stod(text.substr(i, 64), &used);
    i += used;
    return v;
  };
  skip();
  if (text[i++] != '{') throw std::runtime_error("json: expected an object");
  for (;;) {
    skip();
    if (text[i] == '}') break;
    const std::string key = str();
    skip();
    if (text[i++] != ':') throw std::runtime_error("json: expected ':'");
    skip();
    if (text[i] == '[') {
      ++i;
      std::vector<double> v;
      for (;;) {
        skip();
        if (text[i] == ']') {
          ++i;
          break;
        }
        v.push_back(number());
        skip();
        if (text[i] == ',') ++i;
      }
      out[key] = v;
    } else if (text[i] == '"') {
      strings[key] = str();
    } else {
      out[key] = {number()};
    }
    skip();
    if (text[i] == ',') ++i;
  }
  return out;
}

// Decision of the push/fold tree by line: the positions that acted and whether each folded.
std::string line_signature(const rules::PreflopTree& tree, int32_t id) {
  std::vector<std::string> parts;
  for (int32_t x = id; x != 0; x = tree.node(x).parent) {
    const int32_t p = tree.node(x).parent;
    parts.push_back(tree.positions()[size_t(tree.node(p).actor)] + ":" +
                    (tree.edge_into(x).kind == rules::ActKind::kFold ? "F" : "A"));
  }
  std::reverse(parts.begin(), parts.end());
  std::string s;
  for (const auto& p : parts) s += (s.empty() ? "" : " ") + p;
  return s;
}

// The portfolio's strategy names by line (pushfold/{headsup,threeway}/src/solver.rs, Strategies).
const std::map<std::string, std::string> kHuLines = {{"", "bu_push"}, {"SB:A", "bb_call"}};
const std::map<std::string, std::string> k3Lines = {
    {"", "bu_push"},      {"BTN:F", "sb_push"},         {"BTN:F SB:A", "bb_call_sb"},
    {"BTN:A", "sb_call"}, {"BTN:A SB:F", "bb_call_bu"}, {"BTN:A SB:A", "bb_call_both"}};

int cmd_import_portfolio(const Args& a) {
  if (a.pos.size() != 1) throw std::invalid_argument("import-portfolio needs the driver's JSON");
  std::ifstream in(a.pos[0]);
  std::stringstream ss;
  ss << in.rdbuf();
  std::map<std::string, std::string> strs;
  const auto j = read_flat_json(ss.str(), strs);
  const int seats = strs.at("game") == "headsup" ? 2 : 3;
  const double sb = j.at("sb")[0], ante = j.at("ante")[0];
  std::vector<double> stacks;
  if (seats == 2) {
    stacks = {j.at("stack")[0], j.at("stack")[0]};
  } else {
    stacks = {j.at("stack_sb")[0], j.at("stack_bb")[0], j.at("stack_bu")[0]};  // SB, BB, BTN
  }
  const auto spot = pushfold_spot(seats, stacks, ante, a.integer("bb-chips", default_bb_chips(ante)), sb);
  const rules::PreflopTree tree = compile_or_throw(spot);
  const TerminalModel model = TerminalModel::kIndependentClasses;
  const ClassTables tables = load_tables(a, seats, seats == 2 ? TerminalModel::kTrueGame : model);
  const auto& names = seats == 2 ? kHuLines : k3Lines;
  std::vector<double> profile = uniform_profile(tree);
  const auto& dec = tree.decision_nodes();
  for (size_t d = 0; d < dec.size(); ++d) {
    const std::string sig = line_signature(tree, dec[d]);
    const auto it = names.find(sig);
    if (it == names.end()) throw std::runtime_error("no portfolio strategy for the line '" + sig + "'");
    const auto& v = j.at(it->second);
    if (v.size() != kClasses) throw std::runtime_error(it->second + ": expected 169 values");
    const auto edges = tree.edges(dec[d]);
    if (edges.size() != 2 || edges[0].kind != rules::ActKind::kFold)
      throw std::runtime_error("expected fold / all-in at " + sig);
    double* row = profile.data() + size_t(tree.action_offset(int32_t(d))) * kClasses;
    for (int c = 0; c < kClasses; ++c) {
      row[size_t(c) * 2 + 1] = v[size_t(c)];
      row[size_t(c) * 2 + 0] = 1.0 - v[size_t(c)];
    }
  }
  auto pool = make_pool(a);
  const ClassGame game(tree, tables, model);
  const Evaluation ev = evaluate_exact(game, profile, pool.get());
  Pfref r =
      make_pfref(tree, profile, ev, model, tables.provenance,
                 "portfolio " + strs.at("solver") + " iterations=" + fmtd("%.0f", j.at("iterations")[0]),
                 "portfolio@" + strs.at("commit"), !a.has("no-ev"));
  r.comments.push_back("portfolio reported exploitability (NashConv, f32) " +
                       fmtd("%.6e", j.at("exploitability")[0]) +
                       " bb/hand; evaluated here in f64 on the tables named below");
  std::printf("%s: portfolio exploitability %.4e, NashConv here %.4e bb (ratio %.5f)\n", a.pos[0].c_str(),
              j.at("exploitability")[0], ev.nash_conv_bb,
              j.at("exploitability")[0] > 0 ? ev.nash_conv_bb / j.at("exploitability")[0] : 0.0);
  print_eval(tree, ev, profile);
  if (a.has("out")) write_file(a.get("out"), write_pfref(r));
  return 0;
}

int cmd_compare(const Args& a) {
  if (a.pos.size() != 2) throw std::invalid_argument("compare needs two .pfref files");
  const Pfref x = read_pfref_file(a.pos[0]), y = read_pfref_file(a.pos[1]);
  if (x.seats != y.seats || x.stacks_chips != y.stacks_chips || x.ante != y.ante || x.bb != y.bb)
    throw std::runtime_error("the files describe different games");
  const double gap_tol = a.num("gap-tol", 1e-3);
  std::printf("A %s (%s, %s): NashConv %.3e\nB %s (%s, %s): NashConv %.3e\n", a.pos[0].c_str(),
              x.terminal_model.c_str(), x.source.c_str(), x.nash_conv_bb, a.pos[1].c_str(),
              y.terminal_model.c_str(), y.source.c_str(), y.nash_conv_bb);
  double maxv = 0;
  for (int s = 0; s < x.seats; ++s) {
    std::printf("  %-4s value A %+.6f B %+.6f diff %+.2e\n", x.positions[size_t(s)].c_str(),
                x.value_bb[size_t(s)], y.value_bb[size_t(s)], x.value_bb[size_t(s)] - y.value_bb[size_t(s)]);
    maxv = std::max(maxv, std::fabs(x.value_bb[size_t(s)] - y.value_bb[size_t(s)]));
  }
  double max_range = 0, max_p = 0, max_p_gap = 0;
  for (const auto& d : x.decisions) {
    const PfrefDecision* e = nullptr;
    for (const auto& z : y.decisions)
      if (z.path == d.path) e = &z;
    if (!e) throw std::runtime_error("no decision " + d.path + " in B");
    const size_t k = d.actions.size();
    double dp = 0, dpg = 0;
    int worst = 0, worst_g = -1;
    for (int c = 0; c < kClasses; ++c) {
      // the gap between the best and the second-best action of A (k = 2: |EV(A) - EV(F)|)
      double gap = INFINITY;
      if (!d.ev.empty()) {
        std::vector<double> evs(k);
        for (size_t q = 0; q < k; ++q) evs[q] = d.ev[q * kClasses + size_t(c)];
        std::sort(evs.begin(), evs.end());
        gap = k > 1 ? evs[k - 1] - evs[k - 2] : INFINITY;
      }
      for (size_t q = 0; q < k; ++q) {
        const double diff = std::fabs(d.p[q * kClasses + size_t(c)] - e->p[q * kClasses + size_t(c)]);
        if (diff > dp) {
          dp = diff;
          worst = c;
        }
        if (gap > gap_tol && diff > dpg) {
          dpg = diff;
          worst_g = c;
        }
      }
    }
    std::printf("  %-4s at %-18s range", d.actor.c_str(), d.path.c_str());
    for (size_t q = 0; q < k; ++q) {
      std::printf(" %s A %6.2f%% B %6.2f%% (%+.2f pp)", d.actions[q].c_str(), d.range_pct[q], e->range_pct[q],
                  d.range_pct[q] - e->range_pct[q]);
      max_range = std::max(max_range, std::fabs(d.range_pct[q] - e->range_pct[q]));
    }
    std::printf("; max |p diff| %.4f (%s)", dp, gs::hand_class_name(worst).c_str());
    if (worst_g >= 0)
      std::printf(", where A's gap > %.0e: %.4f (%s)", gap_tol, dpg, gs::hand_class_name(worst_g).c_str());
    std::printf("\n");
    max_p = std::max(max_p, dp);
    max_p_gap = std::max(max_p_gap, dpg);
  }
  std::printf(
      "summary: max |value diff| %.3e bb, max |range diff| %.3f pp, max |p diff| %.4f, where gap > %.0e: "
      "%.4f\n",
      maxv, max_range, max_p, gap_tol, max_p_gap);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const Args a = parse_args(argc, argv);
    if (a.has("only-if-env")) {
      const char* e = std::getenv(a.get("only-if-env").c_str());
      if (!e || !*e || std::string(e) == "0") {
        std::printf("skipped: set %s=1 to run\n", a.get("only-if-env").c_str());
        return 77;
      }
    }
    if (a.cmd == "solve") return cmd_solve(a);
    if (a.cmd == "chart") return cmd_chart(a);
    if (a.cmd == "check") return cmd_check(a);
    if (a.cmd == "sampled") return cmd_sampled(a);
    if (a.cmd == "import-portfolio") return cmd_import_portfolio(a);
    if (a.cmd == "compare") return cmd_compare(a);
    std::fprintf(stderr,
                 "usage: pushfold_ref solve|chart|check|sampled|import-portfolio|compare [options] "
                 "(see tools/pushfold_ref/README.md)\n");
    return 2;
  } catch (const SkipError& e) {
    std::printf("skipped: %s\n", e.what());
    return 77;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "pushfold_ref: %s\n", e.what());
    return 1;
  }
}
