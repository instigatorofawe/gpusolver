// mc6_validate: M1 validation of the nlhe_mccfr engine on push/fold (MC6; docs/design/mc6.md §5,
// preflop_scope.md §6 V2, V5, V6).
//
//   mc6_validate es --seats N --stacks a,b,.. [--ante X] [--model true_game|independent_classes]
//                   [--iterations I] [--report i1,i2,..] [--threads t] [--mode deterministic|hogwild]
//                   [--T n] [--batch b] [--pass-every P] [--average per_node|swa|pass] [--epoch-rounds r]
//                   [--seed s] [--ref file.pfref] [--tables-dir D] [--sampled-deals n] [--profile-out f.pfref]
//       Trains ES-MCCFR to each report point and prints NashConv: exact (pushfold_exact's evaluator, 2-3 seats)
//       or sampled (evaluate_sampled: the phase-B estimate and the per-seat gain upper bounds, 4+ seats), the
//       seats' values and, with --ref, |value - v*| against the exact reference.
//   mc6_validate determinism --seats N --stacks .. [--ante X] [--rounds R] [--threads-list 1,4,12] [..es options]
//       Deterministic mode: the store hash after R rounds for each thread count, and R/2 + checkpoint + R/2.
//
// Stacks in big blinds excluding the ante (pushfold_spot's convention). Tables: --tables-dir, else the
// gs_equity cache (GPUSOLVER_EQUITY_DIR); three-way tables are never generated here.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "gpusolver/equity/tables.hpp"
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
  double max_nashconv = 0;  // > 0: exit 1 unless the last NashConv is at most this and |value - v*| <= NashConv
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
  if (argc < 2) throw std::invalid_argument("usage: mc6_validate es|determinism [options]");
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
    else if (k == "--threads-list") {
      a.threads_list.clear();
      for (double d : parse_doubles(val())) a.threads_list.push_back(int(d));
    } else throw std::invalid_argument("unknown option " + k);
  }
  if (a.stacks.size() == 1) a.stacks = std::vector<double>(size_t(a.seats), double(a.stacks[0]));
  if (!a.ref.empty() && a.stacks.empty()) a.stacks.assign(size_t(a.seats), 0.0);  // from the reference
  if (int(a.stacks.size()) != a.seats) throw std::invalid_argument("--stacks: one per seat (or one for all)");
  a.o.epoch_iterations = a.epoch_rounds > 0 ? uint64_t(a.epoch_rounds) * a.o.iterations_per_round : 0;
  if (a.threads <= 0) a.threads = gs::default_thread_count();
  return a;
}

std::shared_ptr<const pf::ClassTables> tables_for(const Args& a) {
  if (a.seats > pf::kMaxExactSeats && a.model == pf::TerminalModel::kTrueGame) return nullptr;
  if (!a.tables_dir.empty())
    return std::make_shared<pf::ClassTables>(pf::load_equity_tables_from_dir(a.seats, a.model, a.tables_dir));
  gs::equity::EnsureOptions eo;
  eo.generate = true;  // heads-up only; three-way never (generate_threeway stays false)
  return std::make_shared<pf::ClassTables>(pf::load_equity_tables(a.seats, a.model, eo));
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
  for (double s : a.stacks) std::printf("%g,", s);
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
    const bool ok = cg && last_nc <= a.max_nashconv && (!ref || last_err <= last_nc);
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

}  // namespace

int main(int argc, char** argv) {
  try {
    const Args a = parse(argc, argv);
    if (a.cmd == "es") return cmd_es(a);
    if (a.cmd == "determinism") return cmd_determinism(a);
    std::fprintf(stderr, "unknown command %s\n", a.cmd.c_str());
    return 2;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "mc6_validate: %s\n", e.what());
    return 1;
  }
}
