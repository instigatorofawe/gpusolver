// mc6_validate: M1 validation of the nlhe_mccfr engine on push/fold (MC6; docs/design/mc6.md §5,
// preflop_scope.md §6 V2, V5, V6).
//
//   mc6_validate es --seats N --stacks a,b,.. [--ante X] [--model true_game|independent_classes]
//                   [--iterations I] [--report i1,i2,..] [--threads t] [--mode deterministic|hogwild]
//                   [--T n] [--batch b] [--pass-every P] [--average per_node|swa|pass] [--epoch-rounds r]
//                   [--seed s] [--ref file.pfref] [--tables-dir D] [--sampled-deals n] [--profile-out
//                   f.pfref]
//       Trains ES-MCCFR to each report point and prints NashConv: exact (pushfold_exact's evaluator, 2-3
//       seats) or sampled (evaluate_sampled: the phase-B estimate and the per-seat gain upper bounds, 4+
//       seats), the seats' values and, with --ref, |value - v*| against the exact reference.
//   mc6_validate determinism --seats N --stacks .. [--ante X] [--rounds R] [--threads-list 1,4,12] [..es
//   options]
//       Deterministic mode: the store hash after R rounds for each thread count, and R/2 + checkpoint + R/2.
//   mc6_validate reduction --seats N --ref R.pfref [--third POS] [--report i] [--max-pp X] [--max-value-bb Y]
//                          [..es options]
//       V6 reduction (preflop_scope.md §6): an N-seat push/fold spot in which every seat but the reference's
//       (heads-up: SB and BB; three-handed: SB, BB and POS, default BTN) is forced to fold, trained by ES on
//       the N-seat true game. Its profile, restricted to the live seats' decisions, is evaluated exactly in
//       the reference's game: NashConv, |value - v*| and the range % of every action against the reference.
//       Also zero-sum: the N-seat sampled root values sum to 0 and the folded seats' values are exactly 0.
//   mc6_validate invariants --seats N --stacks S [--rounds R]
//       Seat ids are free labels: the same spot with permuted ids trains to the same store bit for bit
//       (deterministic mode), and the sampled root values sum to 0 (zero-sum, no rake).
//   mc6_validate lock --seats N --stacks .. [--lock-seat POS] [--lock-pct P] [--report ..] [--max-gain-mbb G]
//                     [--min-agree F] [--agree-margin-bb M] [..es options]
//       MC18 node locking (docs/design/mc18.md): every decision of seat POS (default: the first to act) locked
//       to a class range by heads-up strength (the strongest P % of deals play the last action, all-in or call,
//       the next 5 % half the time, the rest the first action, fold), trained by ES next to the same spot
//       unlocked. At each report point, from the exact evaluator (2-3 seats): each seat's value and its
//       lock-aware best-response gain (a locked infoset plays its lock), the value against the unlocked solve
//       (the exploit's value), and for the unlocked seats the share of clearly decided classes (best action ahead
//       by more than M bb per dealt hand) whose strategy puts at least 0.9 on the exact best action. PASS when the
//       locked seat's gain is 0, every unlocked seat's is at most G mbb and the agreement at least F.
//
// --skip-missing: a missing equity table exits 77 (the CTest skip code) instead of 1, and nothing is
// generated.
//
// Stacks in big blinds excluding the ante (pushfold_spot's convention). Tables: --tables-dir, else the
// gs_equity cache (GPUSOLVER_EQUITY_DIR); three-way tables are never generated here.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "gpusolver/equity/tables.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/pushfold/pfref.hpp"
#include "gpusolver/pushfold/pushfold.hpp"
#include "gpusolver/pushfold/sampled.hpp"
#include "mccfr_engine/nlhe_engine.hpp"

namespace pf = gs::pushfold;
namespace rules = gs::mccfr::rules;
using gs::mccfr::nlhe::Engine;
using gs::mccfr::nlhe::GameSettings;

namespace {

struct Args {
  std::string cmd;
  int seats = 2;
  std::vector<double> stacks;
  double ante = 0;
  pf::TerminalModel model = pf::TerminalModel::kTrueGame;
  uint64_t iterations = 10'000'000;
  std::vector<uint64_t> report;
  int threads = 0;
  gs::mccfr::TrainerOptions o = gs::mccfr::nlhe::default_options(false);
  int epoch_rounds = 1;
  std::string ref, tables_dir, profile_out;
  int64_t sampled_deals = int64_t(1) << 24;
  std::vector<int64_t> sampled_list;  // per report point (else sampled_deals)
  uint64_t rounds = 8;
  std::vector<int> threads_list{1, 4, 12};
  bool expected_showdown = true;
  double max_nashconv =
      0;  // > 0: exit 1 unless the last NashConv is at most this (and, heads-up, |value - v*| too)
  double max_pp = 0, max_value_bb = 0;  // reduction: bounds (0 = not checked)
  std::string third = "BTN";            // reduction with a three-handed reference: the third live position
  bool skip_missing = false;
  // lock (MC18)
  std::string lock_seat;
  double lock_pct = 30;
  double max_gain_mbb = 0, min_agree = 0, agree_margin_bb = 0.25;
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
  if (argc < 2)
    throw std::invalid_argument("usage: mc6_validate es|determinism|reduction|invariants|lock [options]");
  a.cmd = argv[1];
  for (int i = 2; i < argc; ++i) {
    const std::string k = argv[i];
    auto val = [&]() -> std::string {
      if (i + 1 >= argc) throw std::invalid_argument(k + " needs a value");
      return argv[++i];
    };
    if (k == "--seats") a.seats = std::stoi(val());
    else if (k == "--stacks") a.stacks = parse_doubles(val());
    else if (k == "--ante") a.ante = std::stod(val());
    else if (k == "--model") {
      if (!pf::parse_terminal_model(val(), a.model)) throw std::invalid_argument("--model");
    } else if (k == "--iterations") a.iterations = uint64_t(std::stod(val()));
    else if (k == "--report") {
      for (double d : parse_doubles(val())) a.report.push_back(uint64_t(d));
    } else if (k == "--threads") a.threads = std::stoi(val());
    else if (k == "--mode") {
      const std::string m = val();
      a.o.mode = m == "hogwild" ? gs::mccfr::Mode::kHogwild : gs::mccfr::Mode::kDeterministic;
    } else if (k == "--T") a.o.iterations_per_round = uint64_t(std::stod(val()));
    else if (k == "--batch") a.o.batch = uint32_t(std::stoul(val()));
    else if (k == "--pass-every") a.o.pass_every = uint64_t(std::stoull(val()));
    else if (k == "--average") {
      const std::string m = val();
      a.o.average = m == "swa" ? gs::mccfr::AveragePolicy::kAllSwa
                    : m == "pass" ? gs::mccfr::AveragePolicy::kAllPass
                                  : gs::mccfr::AveragePolicy::kPerNode;
    } else if (k == "--epoch-rounds") a.epoch_rounds = std::stoi(val());
    else if (k == "--seed") a.o.seed = std::stoull(val());
    else if (k == "--ref") a.ref = val();
    else if (k == "--tables-dir") a.tables_dir = val();
    else if (k == "--profile-out") a.profile_out = val();
    else if (k == "--sampled-deals") a.sampled_deals = int64_t(std::stod(val()));
    else if (k == "--sampled-deals-list") {
      for (double d : parse_doubles(val())) a.sampled_list.push_back(int64_t(d));
    }
    else if (k == "--rounds") a.rounds = std::stoull(val());
    else if (k == "--showdown") a.expected_showdown = val() == "expected";
    else if (k == "--max-nashconv") a.max_nashconv = std::stod(val());
    else if (k == "--max-pp")
      a.max_pp = std::stod(val());
    else if (k == "--max-value-bb")
      a.max_value_bb = std::stod(val());
    else if (k == "--third")
      a.third = val();
    else if (k == "--skip-missing")
      a.skip_missing = true;
    else if (k == "--lock-seat")
      a.lock_seat = val();
    else if (k == "--lock-pct")
      a.lock_pct = std::stod(val());
    else if (k == "--max-gain-mbb")
      a.max_gain_mbb = std::stod(val());
    else if (k == "--min-agree")
      a.min_agree = std::stod(val());
    else if (k == "--agree-margin-bb")
      a.agree_margin_bb = std::stod(val());
    else if (k == "--threads-list") {
      a.threads_list.clear();
      for (double d : parse_doubles(val())) a.threads_list.push_back(int(d));
    } else throw std::invalid_argument("unknown option " + k);
  }
  if (a.stacks.size() == 1) a.stacks = std::vector<double>(size_t(a.seats), double(a.stacks[0]));
  if (!a.ref.empty() && a.stacks.empty()) a.stacks.assign(size_t(a.seats), 0.0);  // from the reference
  if (a.cmd == "reduction" && a.stacks.empty()) a.stacks.assign(size_t(a.seats), 0.0);  // from the reference
  if (int(a.stacks.size()) != a.seats) throw std::invalid_argument("--stacks: one per seat (or one for all)");
  a.o.epoch_iterations = a.epoch_rounds > 0 ? uint64_t(a.epoch_rounds) * a.o.iterations_per_round : 0;
  if (a.threads <= 0) a.threads = gs::default_thread_count();
  return a;
}

std::shared_ptr<const pf::ClassTables> load_tables(const Args& a, int seats, pf::TerminalModel model) {
  try {
    if (!a.tables_dir.empty())
      return std::make_shared<pf::ClassTables>(pf::load_equity_tables_from_dir(seats, model, a.tables_dir));
    gs::equity::EnsureOptions eo;
    eo.generate = !a.skip_missing;  // heads-up only; three-way never (generate_threeway stays false)
    return std::make_shared<pf::ClassTables>(pf::load_equity_tables(seats, model, eo));
  } catch (const std::exception& e) {
    if (a.skip_missing) throw SkipError(e.what());
    throw;
  }
}

std::shared_ptr<const pf::ClassTables> tables_for(const Args& a) {
  if (a.seats > pf::kMaxExactSeats && a.model == pf::TerminalModel::kTrueGame) return nullptr;
  return load_tables(a, a.seats, a.model);
}

std::shared_ptr<const gs::equity::HuComboTable> combo_for(const Args& a) {
  if (a.seats != 2 || a.model != pf::TerminalModel::kTrueGame || !a.expected_showdown) return nullptr;
  if (!a.tables_dir.empty())
    return std::make_shared<gs::equity::HuComboTable>(gs::equity::read_hu_combo(
        std::filesystem::path(a.tables_dir) / gs::equity::table_file_name(gs::equity::TableKind::kHuCombo)));
  gs::equity::EnsureOptions eo;
  eo.generate = true;
  return std::make_shared<gs::equity::HuComboTable>(
      gs::equity::read_hu_combo(gs::equity::ensure_table(gs::equity::TableKind::kHuCombo, eo)));
}

double now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

int cmd_es(const Args& a) {
  std::unique_ptr<pf::Pfref> ref;
  if (!a.ref.empty()) ref = std::make_unique<pf::Pfref>(pf::read_pfref_file(a.ref));
  // With a reference, its spot (seats, stacks, ante and chip scale exactly as solved).
  const rules::RulesSpot spot = ref ? pf::spot_of(*ref) : pf::pushfold_spot(a.seats, a.stacks, a.ante);
  if (spot.seats() != a.seats) throw std::invalid_argument("--seats differs from the reference");
  const auto tables = tables_for(a);
  const auto combo = combo_for(a);
  GameSettings gs;
  gs.model = a.model;
  gs.tables = tables.get();
  gs.hu_combo = combo.get();
  Engine e(pf::compile_or_throw(spot), gs, tables, a.o, a.threads);
  std::unique_ptr<pf::ClassGame> cg;
  if (tables && a.seats <= pf::kMaxExactSeats) cg = std::make_unique<pf::ClassGame>(e.tree(), *tables, a.model);
  std::printf("# es seats=%d stacks=", a.seats);
  for (int64_t s : spot.stacks) std::printf("%g,", double(s) / double(spot.bb));  // bb, the ante included
  std::printf(" showdown=%s", combo ? "expected" : "dealt");
  std::printf(" ante=%g model=%s mode=%s T=%llu batch=%u E=%llu P=%llu average=%d seed=%llu threads=%d\n", a.ante,
              pf::terminal_model_name(a.model), gs::mccfr::mode_name(a.o.mode),
              (unsigned long long)a.o.iterations_per_round, a.o.batch, (unsigned long long)a.o.epoch_iterations,
              (unsigned long long)a.o.pass_every, int(a.o.average), (unsigned long long)a.o.seed, a.threads);
  std::vector<uint64_t> pts = a.report;
  if (pts.empty()) pts.push_back(a.iterations);
  const double t0 = now();
  double train_s = 0;
  double last_nc = 0, last_err = 0;
  for (size_t pi = 0; pi < pts.size(); ++pi) {
    const uint64_t target = pts[pi];
    const uint64_t rounds = (target + a.o.iterations_per_round - 1) / a.o.iterations_per_round;
    const double t1 = now();
    if (rounds > e.rounds()) e.run_rounds(rounds - e.rounds());
    train_s += now() - t1;
    const auto prof = e.average_profile();
    std::printf("iterations %llu train_s %.2f", (unsigned long long)e.iteration(), train_s);
    std::vector<double> value;
    if (cg) {
      const pf::Evaluation ev = pf::evaluate_exact(*cg, prof, &e.pool());
      std::printf(" nashconv_bb %.6g gains", ev.nash_conv_bb);
      last_nc = ev.nash_conv_bb;
      for (double g : ev.gain_bb) std::printf(" %.3g", g);
      value = ev.value_bb;
    } else {
      pf::SampledOptions so;
      const int64_t deals = pi < a.sampled_list.size() ? a.sampled_list[pi] : a.sampled_deals;
      so.select_deals = deals;
      so.evaluate_deals = deals;
      so.pool = &e.pool();
      so.seed = 77;
      const pf::SampledResult r = pf::evaluate_sampled(e.tree(), prof, so);
      std::printf(" sampled_nashconv_bb %.4g se %.2g plugin %.4g ucb_z %.2f gain_ucb_mbb", r.nash_conv_bb,
                  r.nash_conv_se_bb, r.nash_conv_plugin_bb, r.ucb_z);
      double worst = 0;
      for (const auto& s : r.seats) {
        std::printf(" %.3g", s.gain_ucb_bb * 1000);
        worst = std::max(worst, s.gain_ucb_bb * 1000);
        value.push_back(s.value_bb);
      }
      std::printf(" max_gain_ucb_mbb %.3g deals %lld eval_s %.1f", worst, (long long)deals, r.seconds);
    }
    std::printf(" value_bb");
    for (double v : value) std::printf(" %.6f", v);
    if (ref) {
      double worst = 0;
      for (size_t s = 0; s < value.size() && s < ref->value_bb.size(); ++s)
        worst = std::max(worst, std::fabs(value[s] - ref->value_bb[s]));
      std::printf(" max_abs_value_err_bb %.3g ref_nashconv_bb %.2g", worst, ref->nash_conv_bb);
      last_err = worst;
    }
    std::printf(" hash %016llx\n", (unsigned long long)e.store_hash());
    std::fflush(stdout);
  }
  std::printf("# total_s %.1f\n", now() - t0);
  if (a.max_nashconv > 0) {
    // Heads-up the equilibrium value is unique and |value - v*| <= NashConv; with three seats it is not
    // (mc6.md §5.2), so only NashConv is bounded there.
    const bool ok = cg && last_nc <= a.max_nashconv && (!ref || a.seats > 2 || last_err <= last_nc);
    std::printf("%s: NashConv %.3g bb (bound %.3g), |value - v*| %.3g bb\n", ok ? "PASS" : "FAIL", last_nc,
                a.max_nashconv, last_err);
    if (!ok) return 1;
  }
  if (!a.profile_out.empty() && cg) {
    const auto prof = e.average_profile();
    const pf::Evaluation ev = pf::evaluate_exact(*cg, prof, &e.pool());
    const pf::Pfref out =
        pf::make_pfref(e.tree(), prof, ev, a.model, tables->provenance, "nlhe_mccfr es", "gpusolver mc6_validate");
    FILE* f = std::fopen(a.profile_out.c_str(), "wb");
    if (f) {
      const std::string s = pf::write_pfref(out);
      std::fwrite(s.data(), 1, s.size(), f);
      std::fclose(f);
    }
  }
  return 0;
}

int cmd_determinism(const Args& a) {
  Args d = a;
  d.o.mode = gs::mccfr::Mode::kDeterministic;
  const rules::RulesSpot spot = pf::pushfold_spot(a.seats, a.stacks, a.ante);
  const auto tables = d.model == pf::TerminalModel::kIndependentClasses ? tables_for(d) : nullptr;
  const auto combo = combo_for(d);
  GameSettings gs;
  gs.model = d.model;
  gs.tables = tables.get();
  gs.hu_combo = combo.get();
  uint64_t first = 0;
  bool same = true;
  for (int t : d.threads_list) {
    Engine e(pf::compile_or_throw(spot), gs, tables, d.o, t);
    const double t0 = now();
    e.run_rounds(d.rounds);
    const uint64_t h = e.store_hash();
    std::printf("threads %d rounds %llu iterations %llu hash %016llx seconds %.2f\n", t,
                (unsigned long long)d.rounds, (unsigned long long)e.iteration(), (unsigned long long)h, now() - t0);
    if (first == 0) first = h;
    same = same && h == first;
  }
  {
    Engine e1(pf::compile_or_throw(spot), gs, tables, d.o, d.threads_list.front());
    e1.run_rounds(d.rounds / 2);
    std::vector<float> r;
    std::vector<double> av;
    e1.export_tables(r, av);
    Engine e2(pf::compile_or_throw(spot), gs, tables, d.o, d.threads_list.back());
    e2.restore(e1.state(), r, av);
    e2.run_rounds(d.rounds - d.rounds / 2);
    std::printf("checkpoint %llu + %llu rounds (threads %d then %d) hash %016llx\n",
                (unsigned long long)(d.rounds / 2), (unsigned long long)(d.rounds - d.rounds / 2),
                d.threads_list.front(), d.threads_list.back(), (unsigned long long)e2.store_hash());
    same = same && e2.store_hash() == first;
  }
  std::printf("%s\n", same ? "IDENTICAL" : "DIFFERENT");
  return same ? 0 : 1;
}

// Copies the live seats' rows of an N-seat profile into the reference tree's layout: forced folds are
// skipped, every other node must match (actor through `big_of`, action kinds, terminal kinds).
std::vector<double> restrict_profile(const rules::PreflopTree& big, const std::vector<double>& prof,
                                     const rules::PreflopTree& small, const std::vector<int>& big_of) {
  constexpr size_t K = 169;
  std::vector<double> out(K * size_t(small.action_offset(int32_t(small.decision_nodes().size()))), 0.0);
  std::vector<bool> live(size_t(big.seats()), false);
  for (int b : big_of) live[size_t(b)] = true;
  auto walk = [&](auto& self, int32_t b, int32_t s) -> void {
    const rules::Node& bn = big.node(b);
    if (bn.kind == rules::NodeKind::kDecision && !live[size_t(bn.actor)]) {
      const auto e = big.edges(b);
      if (e.size() != 1 || e[0].kind != rules::ActKind::kFold)
        throw std::logic_error("reduction: a seat that must fold has another action at " + big.path(b));
      self(self, e[0].child, s);
      return;
    }
    const rules::Node& sn = small.node(s);
    if (bn.kind != sn.kind) throw std::logic_error("reduction: the trees differ at " + big.path(b));
    if (bn.kind != rules::NodeKind::kDecision) return;
    const auto be = big.edges(b), se = small.edges(s);
    if (big_of[size_t(sn.actor)] != bn.actor || be.size() != se.size())
      throw std::logic_error("reduction: the decisions differ at " + big.path(b));
    const size_t k = be.size();
    const double* src = prof.data() + K * size_t(big.action_offset(bn.decision));
    double* dst = out.data() + K * size_t(small.action_offset(sn.decision));
    std::copy(src, src + K * k, dst);
    for (size_t i = 0; i < k; ++i) {
      if (be[i].kind != se[i].kind) throw std::logic_error("reduction: the actions differ at " + big.path(b));
      self(self, be[i].child, se[i].child);
    }
  };
  walk(walk, 0, 0);
  return out;
}

int cmd_reduction(const Args& a) {
  if (a.ref.empty()) throw std::invalid_argument("reduction needs --ref");
  const pf::Pfref ref = pf::read_pfref_file(a.ref);
  const int k = ref.seats, n = a.seats;
  if (ref.ante != 0)
    throw std::invalid_argument(
        "reduction: the reference must have no ante (a folded seat's ante changes the pot)");
  if (n <= k || n > rules::kMaxSeats)
    throw std::invalid_argument("reduction: --seats must exceed the reference's");
  const rules::RulesSpot small_spot = pf::spot_of(ref);
  const std::vector<std::string> pos = rules::position_names(n);
  // Reference seat -> N-seat seat. Heads-up is [BB, SB]; three-handed [SB, BB, BTN].
  std::vector<int> big_of;
  if (k == 2) {
    big_of = {1, 0};
  } else {
    const auto it = std::find(pos.begin(), pos.end(), a.third);
    if (it == pos.end() || it - pos.begin() < 2)
      throw std::invalid_argument("reduction: --third must be a non-blind position of " + std::to_string(n) +
                                  " seats");
    big_of = {0, 1, int(it - pos.begin())};
  }
  rules::RulesSpot big = small_spot;
  big.ids = pos;
  big.stacks.assign(size_t(n), small_spot.stacks[size_t(k == 2 ? 0 : 1)]);  // the folders: the BB's stack
  for (int s = 0; s < k; ++s) big.stacks[size_t(big_of[size_t(s)])] = small_spot.stacks[size_t(s)];
  rules::PreflopRule fold, push;
  for (int b = 0; b < n; ++b)
    if (std::find(big_of.begin(), big_of.end(), b) == big_of.end())
      fold.when.position.push_back(pos[size_t(b)]);
  fold.allow = rules::kAllowFold;
  push.allow = rules::kAllowFold | rules::kAllowAllIn;
  big.preflop = {fold, push};

  const auto tables = load_tables(a, k, pf::TerminalModel::kTrueGame);
  const rules::PreflopTree small = pf::compile_or_throw(small_spot);
  const pf::ClassGame cg(small, *tables, pf::TerminalModel::kTrueGame);
  const std::vector<double> ref_prof = pf::profile_of(ref, small);
  GameSettings gs;  // the true game, dealt boards (several seats)
  Engine e(pf::compile_or_throw(big), gs, nullptr, a.o, a.threads);
  std::printf("# reduction seats=%d ref=%s live=", n, a.ref.c_str());
  for (int b : big_of) std::printf("%s,", pos[size_t(b)].c_str());
  std::printf(" T=%llu seed=%llu threads=%d\n", (unsigned long long)a.o.iterations_per_round,
              (unsigned long long)a.o.seed, a.threads);
  std::vector<uint64_t> pts = a.report;
  if (pts.empty()) pts.push_back(a.iterations);
  double nc = 0, max_dv = 0, max_pp = 0, zero_sum = 0, folded_ev = 0;
  double train_s = 0;
  for (const uint64_t target : pts) {
    const double t1 = now();
    const uint64_t rounds = (target + a.o.iterations_per_round - 1) / a.o.iterations_per_round;
    if (rounds > e.rounds()) e.run_rounds(rounds - e.rounds());
    train_s += now() - t1;
    const std::vector<double> prof = e.average_profile();
    const std::vector<double> mapped = restrict_profile(e.tree(), prof, small, big_of);
    const pf::Evaluation ev = pf::evaluate_exact(cg, mapped, &e.pool());
    nc = ev.nash_conv_bb;
    max_dv = 0;
    for (int s = 0; s < k; ++s)
      max_dv = std::max(max_dv, std::fabs(ev.value_bb[size_t(s)] - ref.value_bb[size_t(s)]));
    max_pp = 0;
    std::string worst;
    for (size_t d = 0; d < small.decision_nodes().size(); ++d) {
      const size_t nk = small.edges(small.decision_nodes()[d]).size();
      const size_t off = 169 * size_t(small.action_offset(int32_t(d)));
      const std::span<const double> mine(mapped.data() + off, 169 * nk),
          theirs(ref_prof.data() + off, 169 * nk);
      for (size_t act = 0; act < nk; ++act) {
        const double diff = std::fabs(pf::range_pct(mine, nk, act) - pf::range_pct(theirs, nk, act));
        if (diff > max_pp) {
          max_pp = diff;
          int wc = 0;  // the class that differs most there
          for (int c = 1; c < 169; ++c)
            if (std::fabs(mine[size_t(c) * nk + act] - theirs[size_t(c) * nk + act]) >
                std::fabs(mine[size_t(wc) * nk + act] - theirs[size_t(wc) * nk + act]))
              wc = c;
          char buf[96];
          std::snprintf(buf, sizeof buf, ", most in %s: %.4f vs %.4f", gs::hand_class_name(wc).c_str(),
                        mine[size_t(wc) * nk + act], theirs[size_t(wc) * nk + act]);
          worst = small.path(small.decision_nodes()[d]) + " " +
                  rules::PreflopTree::token(small.edges(small.decision_nodes()[d])[act]) + buf;
        }
      }
    }
    // Zero-sum on the N-seat game: the sampled values of every seat sum to 0, the folders' are exactly 0.
    const auto rv =
        gs::mccfr::nlhe::root_values(e.game(), prof, int64_t(1) << 16, a.o.seed + 7919, &e.pool());
    const double bb = double(small_spot.bb);
    zero_sum = 0;
    folded_ev = 0;
    for (int s = 0; s < n; ++s) {
      zero_sum += rv.mean[size_t(s)] / bb;
      if (std::find(big_of.begin(), big_of.end(), s) == big_of.end())
        folded_ev = std::max(folded_ev, std::fabs(rv.mean[size_t(s)]) / bb);
    }
    std::printf(
        "iterations %llu train_s %.2f nashconv_bb %.4g max_abs_value_err_bb %.3g max_range_pp %.4f (%s) "
        "value_bb",
        (unsigned long long)e.iteration(), train_s, nc, max_dv, max_pp, worst.c_str());
    for (double v : ev.value_bb) std::printf(" %.6f", v);
    std::printf(" ref_value_bb");
    for (double v : ref.value_bb) std::printf(" %.6f", v);
    std::printf(" zero_sum_bb %.3g folded_value_bb %.3g hash %016llx\n", zero_sum, folded_ev,
                (unsigned long long)e.store_hash());
    std::fflush(stdout);
  }
  bool ok = std::fabs(zero_sum) <= 1e-9 && folded_ev == 0;
  if (a.max_pp > 0) ok = ok && max_pp <= a.max_pp;
  if (a.max_value_bb > 0) ok = ok && max_dv <= a.max_value_bb;
  if (a.max_nashconv > 0) ok = ok && nc <= a.max_nashconv;
  std::printf(
      "%s: range %.4f pp (bound %g), |value - v*| %.3g bb (bound %g), NashConv %.3g bb (bound %g), "
      "zero-sum %.2g, folded seats %.2g\n",
      ok ? "PASS" : "FAIL", max_pp, a.max_pp, max_dv, a.max_value_bb, nc, a.max_nashconv, zero_sum,
      folded_ev);
  return ok ? 0 : 1;
}

int cmd_invariants(const Args& a) {
  Args d = a;
  d.o.mode = gs::mccfr::Mode::kDeterministic;
  const rules::RulesSpot spot = pf::pushfold_spot(a.seats, a.stacks, a.ante);
  rules::RulesSpot relabeled = spot;  // the same seats under other, permuted ids
  for (int s = 0; s < spot.seats(); ++s)
    relabeled.ids[size_t(s)] =
        "p" + std::to_string((s * 7 + 3) % spot.seats()) + "_" + spot.ids[size_t(spot.seats() - 1 - s)];
  GameSettings gs;
  Engine e1(pf::compile_or_throw(spot), gs, nullptr, d.o, d.threads);
  Engine e2(pf::compile_or_throw(relabeled), gs, nullptr, d.o, d.threads);
  e1.run_rounds(d.rounds);
  e2.run_rounds(d.rounds);
  const bool same = e1.store_hash() == e2.store_hash();
  const auto rv = gs::mccfr::nlhe::root_values(e1.game(), e1.average_profile(), int64_t(1) << 16,
                                               d.o.seed + 7919, &e1.pool());
  double sum = 0;
  for (double v : rv.mean) sum += v / double(spot.bb);
  const bool zero = std::fabs(sum) <= 1e-9;
  std::printf("seats %d rounds %llu hash %016llx relabeled %016llx %s; sampled values sum %.3g bb %s\n",
              spot.seats(), (unsigned long long)d.rounds, (unsigned long long)e1.store_hash(),
              (unsigned long long)e2.store_hash(), same ? "IDENTICAL" : "DIFFERENT", sum,
              zero ? "ZERO-SUM" : "NOT ZERO-SUM");
  return same && zero ? 0 : 1;
}

// MC18: lock one seat to a strength range and check the other seats against exact best responses.
int cmd_lock(const Args& a) {
  if (a.seats > pf::kMaxExactSeats) throw std::invalid_argument("lock: 2 or 3 seats (the exact evaluator)");
  const rules::RulesSpot spot = pf::pushfold_spot(a.seats, a.stacks, a.ante);
  const auto tables = tables_for(a);
  const auto combo = combo_for(a);
  GameSettings gs;
  gs.model = a.model;
  gs.tables = tables.get();
  gs.hu_combo = combo.get();
  Engine locked(pf::compile_or_throw(spot), gs, tables, a.o, a.threads);
  Engine plain(pf::compile_or_throw(spot), gs, tables, a.o, a.threads);
  const rules::PreflopTree& tree = locked.tree();
  const pf::ClassGame cg(tree, *tables, a.model);
  const auto& dec = tree.decision_nodes();
  int seat = tree.node(dec.front()).actor;
  if (!a.lock_seat.empty()) {
    const auto it = std::find(spot.ids.begin(), spot.ids.end(), a.lock_seat);
    if (it == spot.ids.end()) throw std::invalid_argument("--lock-seat: no seat " + a.lock_seat);
    seat = int(it - spot.ids.begin());
  }
  // Classes by heads-up strength (equity against a random hand, deal weighted), then the range by deal weight.
  const int K = tables->classes;
  std::vector<double> strength(size_t(K), 0.0), weight(size_t(K), 0.0);
  for (int i = 0; i < K; ++i)
    for (int j = 0; j < K; ++j) {
      const double w = tables->w2[size_t(i) * size_t(K) + size_t(j)];
      weight[size_t(i)] += w;
      strength[size_t(i)] += w * tables->eq2[size_t(i) * size_t(K) + size_t(j)];
    }
  std::vector<int> order(static_cast<size_t>(K));
  for (int i = 0; i < K; ++i) order[size_t(i)] = i;
  std::sort(order.begin(), order.end(), [&](int x, int y) {
    return strength[size_t(x)] / weight[size_t(x)] > strength[size_t(y)] / weight[size_t(y)];
  });
  double total = 0;
  for (double w : weight) total += w;
  std::vector<double> p_last(size_t(K), 0.0);
  double acc = 0;
  for (int c : order) {
    const double mid = 100.0 * (acc + 0.5 * weight[size_t(c)]) / total;
    p_last[size_t(c)] = mid < a.lock_pct ? 1.0 : mid < a.lock_pct + 5 ? 0.5 : 0.0;
    acc += weight[size_t(c)];
  }
  std::vector<gs::mccfr::InfosetLock> locks;
  std::vector<uint8_t> flags(dec.size() * size_t(K), 0);
  for (size_t d = 0; d < dec.size(); ++d) {
    const rules::Node& nd = tree.node(dec[d]);
    if (nd.actor != seat) continue;
    const size_t k = nd.num_edges;
    for (int c = 0; c < K; ++c) {
      std::vector<double> row(k, 0.0);
      row[k - 1] += p_last[size_t(c)];
      row[0] += 1.0 - p_last[size_t(c)];
      locks.push_back({uint32_t(dec[d]), uint32_t(c), row});
      flags[d * size_t(K) + size_t(c)] = 1;
    }
  }
  locked.set_locks(locks);
  std::printf("# lock seats=%d seat=%s lock_pct=%g locked_infosets=%llu model=%s showdown=%s mode=%s T=%llu seed=%llu "
              "threads=%d\n",
              a.seats, spot.ids[size_t(seat)].c_str(), a.lock_pct, (unsigned long long)locked.locked_infosets(),
              pf::terminal_model_name(a.model), combo ? "expected" : "dealt", gs::mccfr::mode_name(a.o.mode),
              (unsigned long long)a.o.iterations_per_round, (unsigned long long)a.o.seed, a.threads);
  std::vector<uint64_t> pts = a.report;
  if (pts.empty()) pts.push_back(a.iterations);
  double train_s = 0, worst_gain = 0, locked_gain = 0, agree_share = 1;
  for (const uint64_t target : pts) {
    const uint64_t rounds = (target + a.o.iterations_per_round - 1) / a.o.iterations_per_round;
    const double t1 = now();
    if (rounds > locked.rounds()) locked.run_rounds(rounds - locked.rounds());
    if (rounds > plain.rounds()) plain.run_rounds(rounds - plain.rounds());
    train_s += now() - t1;
    const auto prof = locked.average_profile();
    const pf::Evaluation ev = pf::evaluate_exact(cg, prof, &locked.pool(), flags);
    const pf::Evaluation ref = pf::evaluate_exact(cg, plain.average_profile(), &plain.pool());
    worst_gain = 0;
    locked_gain = ev.gain_bb[size_t(seat)];
    int decided = 0, agree = 0;
    for (size_t d = 0; d < dec.size(); ++d) {
      const rules::Node& nd = tree.node(dec[d]);
      if (nd.actor == seat) continue;
      const size_t k = nd.num_edges, base = size_t(K) * size_t(tree.action_offset(int32_t(d)));
      for (int c = 0; c < K; ++c) {
        const double* q = ev.action_value_bb.data() + base + size_t(c) * k;
        size_t best = 0, second = k > 1 ? 1 : 0;
        if (k > 1 && q[1] > q[0]) std::swap(best, second);
        for (size_t x = 2; x < k; ++x) {
          if (q[x] > q[best]) {
            second = best;
            best = x;
          } else if (q[x] > q[second]) {
            second = x;
          }
        }
        if (k < 2 || q[best] - q[second] < a.agree_margin_bb) continue;
        ++decided;
        agree += prof[base + size_t(c) * k + best] >= 0.9;
      }
    }
    agree_share = decided ? double(agree) / double(decided) : 1.0;
    std::printf("iterations %llu train_s %.2f", (unsigned long long)locked.iteration(), train_s);
    for (int s = 0; s < a.seats; ++s) {
      if (s != seat) worst_gain = std::max(worst_gain, ev.gain_bb[size_t(s)]);
      std::printf(" | %s%s value_mbb %.2f gain_mbb %.4g unlocked_value_mbb %.2f exploit_mbb %+.2f",
                  spot.ids[size_t(s)].c_str(), s == seat ? "(locked)" : "", ev.value_bb[size_t(s)] * 1000,
                  ev.gain_bb[size_t(s)] * 1000, ref.value_bb[size_t(s)] * 1000,
                  (ev.value_bb[size_t(s)] - ref.value_bb[size_t(s)]) * 1000);
    }
    std::printf(" | unlocked_nashconv_mbb %.4g best_response_agree %d/%d\n", ref.nash_conv_bb * 1000, agree, decided);
    std::fflush(stdout);
  }
  bool ok = locked_gain == 0;
  if (a.max_gain_mbb > 0) ok = ok && worst_gain * 1000 <= a.max_gain_mbb;
  if (a.min_agree > 0) ok = ok && agree_share >= a.min_agree;
  std::printf("%s: locked seat gain %.3g mbb, unlocked seats' worst gain %.4g mbb (bound %g), best-response "
              "agreement %.4f (bound %g)\n",
              ok ? "PASS" : "FAIL", locked_gain * 1000, worst_gain * 1000, a.max_gain_mbb, agree_share, a.min_agree);
  return ok ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const Args a = parse(argc, argv);
    if (a.cmd == "es") return cmd_es(a);
    if (a.cmd == "determinism") return cmd_determinism(a);
    if (a.cmd == "reduction") return cmd_reduction(a);
    if (a.cmd == "invariants") return cmd_invariants(a);
    if (a.cmd == "lock") return cmd_lock(a);
    std::fprintf(stderr, "unknown command %s\n", a.cmd.c_str());
    return 2;
  } catch (const SkipError& e) {
    std::printf("skipped: %s\n", e.what());
    return 77;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "mc6_validate: %s\n", e.what());
    return 1;
  }
}
