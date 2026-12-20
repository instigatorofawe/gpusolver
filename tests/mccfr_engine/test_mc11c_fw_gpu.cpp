// MC11c step 2, work unit U3 (docs/design/mc11c.md §10.7, §10.11): the full-width trainer's engines on a GPU
// device. The engines come from make_fw_engine (fw_engines.hpp) and are coupled the way the trainer couples
// them (§10.2, §10.3): one TiedTrainer per heads-up flop root of the blueprint, members = the game's flops,
// and per seat pass TiedTrainer::train_player(p, hooks) with hooks that set the opponent's root reach per
// hand from a class reach (TiedAccess::set_root_reach) and collect p's root values per class
// (TiedAccess::root_cfv), weighted by the member's weight: the root rows the preflop reads, up to ClassGame's
// scale. No U1 / U2 code is used.
//
//   mc11c_fw_gpu_factory              backends, errors, the device budget split over the engines
//   mc11c_fw_gpu_host_device_parity   make_solver = HybridSolver<HostDevice> / <ResidentHostDevice> (every
//                                     platform): bitwise the CPU engines' rows, values and tables
//   mc11c_fw_gpu_native_matches_cpu   the build's native device (CUDA on the box, Metal on the Mac) on game
//   (c)
//                                     K = 1: rows, values and tables within float tolerance of the CPU after
//                                     iteration 1, close after more; on CUDA the hooks ran with no shard
//                                     synced
//   mc11c_fw_gpu_native_overlap       the native device with the roots of a seat pass at once (a thread per
//   root):
//                                     bitwise the same engines run one root after the other
//   mc11c_fw_gpu_bench                (GPUSOLVER_FW_BENCH=1 only) seconds per iteration and memory, CPU vs
//   GPU
//
// Game (c) here: the HU example blueprint (lean menu as mc11c_converge --lean), flops from
// bench/canonical_flops.hpp weighted by their class sizes. Buckets: synthetic by default (a small stack, so
// the test is quick); with GPUSOLVER_FW_ABS_DIR set, the abstraction GPUSOLVER_FW_ABS (default: the mc9
// default abstraction) from that directory at 100 bb, the design's (c). Bench options (environment):
// GPUSOLVER_FW_BENCH_K (e.g. "1,4"), GPUSOLVER_FW_BENCH_BACKENDS ("cpu,hybrid"), GPUSOLVER_FW_BENCH_ITERS
// (timed iterations, default 3), GPUSOLVER_FW_BENCH_MENU (lean | full), GPUSOLVER_FW_BENCH_GB (device budget
// over all engines, default 10), GPUSOLVER_FW_BENCH_THREADS (engine and apply threads, default 0 = hardware),
// GPUSOLVER_FW_BENCH_FRACTION (gpu_fraction), GPUSOLVER_FW_BENCH_RESIDENT (engines kept built per root, 0 =
// all), GPUSOLVER_FW_BENCH_OVERLAP=1 (the roots of a seat pass at once, a thread per root; set the threads
// per engine accordingly), GPUSOLVER_FW_BENCH_SPLIT=need (the device budget split over the roots by their
// engines' size, not evenly). The parity test: GPUSOLVER_FW_GPU_ITERS (default 12), GPUSOLVER_FW_GPU_GB
// (default 8), GPUSOLVER_FW_GPU_THREADS.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "../../bench/canonical_flops.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_classes.hpp"
#include "gpusolver/mccfr/preflop_tree.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/solver_hybrid.hpp"
#include "gpusolver/solver_tied.hpp"
#include "hybrid/host_device.hpp"
#include "mccfr_engine/blueprint.hpp"
#include "mccfr_engine/buckets.hpp"
#include "mccfr_engine/fw_engines.hpp"
#include "spot/spot.hpp"
#include "test_framework.hpp"
#if GPUSOLVER_HAS_CUDA
#include "cuda/cuda_device.hpp"
#endif

namespace fs = std::filesystem;
namespace rules = gs::mccfr::rules;
namespace nlhe = gs::mccfr::nlhe;
using nlohmann::json;

namespace {

constexpr const char* kDefaultAbs = "83302f478e69102d490a5a33c2ce6781d8d46fc83fee033336696f384409fed3";
// 57 hand classes, about 40% of the combos: the cases that run on every platform keep their engines small (the
// default ctest run's memory: a few GB at most).
constexpr const char* kNarrow = "22+,A2s+,K8s+,Q9s+,J9s+,T8s+,97s+,86s+,75s+,65s,54s,A8o+,KTo+,QTo+,JTo";
// 25 classes, 148 combos: the host-device parity (eight engines at once).
constexpr const char* kSmall = "77+,A9s+,KTs+,QTs+,JTs,AJo+,KQo";

double now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string env(const char* k, const std::string& def = {}) {
  const char* v = std::getenv(k);
  return v && *v ? std::string(v) : def;
}

std::vector<int> int_list(const std::string& s) {
  std::vector<int> out;
  std::stringstream ss(s);
  std::string x;
  while (std::getline(ss, x, ',')) out.push_back(std::stoi(x));
  return out;
}

// The HU example blueprint at `stack` chips (0: as is), the lean menu (one size a street, raise cap 1:
// mc11c_converge
// --lean) or the full one.
std::string hu_spot(int64_t stack, bool lean) {
  std::ifstream f(fs::path(GPUSOLVER_SOURCE_DIR) / "schemas" / "examples" / "v2" /
                  "hu_100bb_blueprint.ispot");
  json s = json::parse(f)["spot"];
  if (stack > 0)
    for (json& seat : s["seats"]) seat["stack"] = stack;
  if (lean)
    for (json& entry : s["tree"]["postflop"]) {
      json& e = entry["tree"];
      for (const char* st : {"flop", "turn", "river"})
        for (json& r : e["sizes"][st]) {
          r["bet"] = std::string(st) == "flop" ? "50" : "75";
          r["raise"] = "3x";
        }
      e["raise_cap"] = {1, 1, 1};
    }
  return s.dump();
}

struct Blue {
  std::unique_ptr<rules::PreflopTree> tree;
  std::shared_ptr<const nlhe::Blueprint> bp;
  explicit Blue(const std::string& spot) {
    const gs::spot::CheckResult cr = gs::spot::check_preflop(spot);
    if (const auto* e = cr.first_error()) throw std::runtime_error(e->message);
    rules::CompileResult c = rules::compile_json(cr.normalized_json);
    if (!c.ok) throw std::runtime_error("the spot does not compile");
    tree = std::make_unique<rules::PreflopTree>(std::move(c.tree));
    bp = std::make_shared<const nlhe::Blueprint>(*tree, cr.normalized_json);
  }
};

// Buckets: the game's (Bucketing), the same function the coupling uses (combo -> bucket on the board), as
// Bucketing::board_buckets gives it, for the asked hands only (board_buckets indexes all 1,326 combos on
// every board: most of an engine's build with narrow ranges).
gs::TiedBucketFn bucket_fn(std::shared_ptr<const nlhe::Bucketing> b) {
  return [b](gs::Street, std::span<const gs::Card> board, std::span<const gs::Hole> hs, uint32_t* out) {
    const int slot = int(board.size()) - 3;
    gs::CardMask bm = 0;
    for (const gs::Card c : board) bm |= gs::card_bit(c);
    for (size_t i = 0; i < hs.size(); ++i)
      out[i] = (hs[i].mask() & bm) ? gs::kNoTiedBucket : uint32_t(b->bucket(slot, hs[i], board.data()));
  };
}

std::shared_ptr<const nlhe::Bucketing> game_buckets(bool& real) {
  const std::string dir = env("GPUSOLVER_FW_ABS_DIR");
  real = !dir.empty();
  if (!real) return std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::synthetic({48, 48, 48}));
  const double t0 = now();
  auto b = std::make_shared<const nlhe::Bucketing>(
      nlhe::Bucketing::load(env("GPUSOLVER_FW_ABS", kDefaultAbs), "", dir));
  std::printf("    abstraction %s: %u / %u / %u buckets, loaded in %.1f s\n", b->fingerprint().c_str(),
              b->buckets(0), b->buckets(1), b->buckets(2), now() - t0);
  return b;
}

// A class reach in [0, 1] that varies with the seat, the class and the first iterations (the preflop's moving
// reach; fixed from the third iteration on, so T0 then converges on fixed ranges), with some classes at 0.
double class_reach(int q, int c, int t) {
  const int k = (c * 37 + q * 11 + std::min(t, 2) * 5) % 17;
  return k == 0 ? 0.0 : 0.05 + 0.95 * double(k) / 16.0;
}

// One flop root coupled as the trainer couples it: T0 over K flops, hooks per seat pass.
struct Root {
  const gs::ActionTree* tree = nullptr;
  std::vector<std::vector<gs::Card>> boards;
  std::vector<std::array<gs::PrivateHands, 2>> hands;
  std::vector<std::array<std::vector<int>, 2>> cls;  // [flop][player][hand]: hand class
  std::unique_ptr<gs::TiedTrainer> t;
  std::array<std::vector<double>, 2>
      rows;                       // [p][class]: sum_f w_f sum_{h in c} root_cfv_f(h) of the last pass
  std::array<double, 2> value{};  // sum_f w_f sum_h own reach(h) root_cfv_f(h) of the last pass
  std::array<double, 2> scale{};  // the same sum of absolute terms (the value's scale)
  int skipped = 0;

  Root(const nlhe::Blueprint& bp, int r, const std::vector<gs::bench::FlopClass>& flops,
       std::shared_ptr<const nlhe::Bucketing> buckets,
       const std::function<std::unique_ptr<gs::Solver>(const Root&, int f)>& make, const std::string& range,
       const gs::TiedOptions& topt) {
    const gs::Range rg = range.empty() ? gs::Range::full() : gs::Range::parse(range);
    tree = &bp.tree_of(r);
    std::vector<double> w;
    for (const auto& f : flops) {
      boards.emplace_back(f.cards.begin(), f.cards.end());
      const gs::CardMask m = gs::mask_of(boards.back());
      hands.push_back({gs::private_hands(rg, m), gs::private_hands(rg, m)});
      std::array<std::vector<int>, 2> c;
      for (int p = 0; p < 2; ++p)
        for (const gs::Hole h : hands.back()[size_t(p)].hands) c[size_t(p)].push_back(gs::hand_class_of(h));
      cls.push_back(std::move(c));
      w.push_back(double(f.multiplicity));
    }
    const std::array<uint32_t, gs::kNumStreets> nb{buckets->buckets(0), buckets->buckets(1),
                                                   buckets->buckets(2)};
    // The engines are built here (every member resident), after the boards and hands above.
    t = std::make_unique<gs::TiedTrainer>(
        *tree, w, [this, make](int f) { return make(*this, f); }, nb, bucket_fn(buckets), topt);
  }

  std::vector<float> reach(int f, int q, int it) const {
    const auto& c = cls[size_t(f)][size_t(q)];
    std::vector<float> out(c.size());
    for (size_t i = 0; i < c.size(); ++i) out[i] = float(class_reach(q, c[i], it));
    return out;
  }
  gs::TiedTrainer::Hooks hooks(int p, int it) {
    rows[size_t(p)].assign(169, 0.0);
    value[size_t(p)] = scale[size_t(p)] = 0;
    gs::TiedTrainer::Hooks h;
    h.before = [this, p, it](int f, gs::TiedAccess& a) {
      const auto w = reach(f, 1 - p, it);
      if (std::all_of(w.begin(), w.end(), [](float x) { return x == 0.f; })) {
        ++skipped;
        return false;
      }
      a.set_root_reach(1 - p, w);
      a.set_root_reach(p, reach(f, p, it));  // the own reach: only the value below reads it
      return true;
    };
    h.after = [this, p, it](int f, double wt, gs::TiedAccess& a) {
      const auto v = a.root_cfv(p);
      const auto& c = cls[size_t(f)][size_t(p)];
      CHECK_EQ(v.size(), c.size());
      for (size_t i = 0; i < c.size(); ++i) {
        rows[size_t(p)][size_t(c[i])] += wt * double(v[i]);
        value[size_t(p)] += wt * class_reach(p, c[i], it) * double(v[i]);
        scale[size_t(p)] += std::fabs(wt * class_reach(p, c[i], it) * double(v[i]));
      }
    };
    return h;
  }
};

// The trainer's iteration (§10.3) over several roots: begin every root, seat 0's pass of every root, seat
// 1's, end. overlap: the roots of a seat pass run at once, a thread per root (they are independent within the
// pass: §10.11 U3 (4)); the same results (each root's engines, tables and rows are its own).
void iterate(std::vector<std::unique_ptr<Root>>& roots, int it, bool overlap = false) {
  for (auto& r : roots) r->t->begin_iteration();
  for (int p = 0; p < 2; ++p) {
    if (!overlap) {
      for (auto& r : roots) r->t->train_player(p, r->hooks(p, it));
      continue;
    }
    std::vector<std::thread> th;
    for (auto& r : roots) th.emplace_back([&r, p, it] { r->t->train_player(p, r->hooks(p, it)); });
    for (auto& x : th) x.join();
  }
  for (auto& r : roots) r->t->end_iteration();
}

double rel_diff(const std::vector<double>& x, const std::vector<double>& y) {
  double d = 0, m = 0;
  for (size_t i = 0; i < x.size(); ++i) {
    d = std::max(d, std::fabs(x[i] - y[i]));
    m = std::max(m, std::fabs(y[i]));
  }
  return m > 0 ? d / m : d;
}

struct Diff {
  double rows = 0, value = 0, regrets = 0, cumulative = 0;
};
// (Only the native-device tests compare two runs; the parity test compares against the CPU run's states.)
[[maybe_unused]] Diff compare(const std::vector<std::unique_ptr<Root>>& g,
                              const std::vector<std::unique_ptr<Root>>& c) {
  Diff d;
  for (size_t r = 0; r < g.size(); ++r) {
    for (int p = 0; p < 2; ++p) {
      d.rows = std::max(d.rows, rel_diff(g[r]->rows[size_t(p)], c[r]->rows[size_t(p)]));
      d.value = std::max(d.value, std::fabs(g[r]->value[size_t(p)] - c[r]->value[size_t(p)]) /
                                      std::max(c[r]->scale[size_t(p)], 1e-300));
    }
    d.regrets = std::max(d.regrets, rel_diff(g[r]->t->regrets(), c[r]->t->regrets()));
    d.cumulative = std::max(d.cumulative, rel_diff(g[r]->t->cumulative(), c[r]->t->cumulative()));
  }
  return d;
}

bool bitwise(const std::vector<std::unique_ptr<Root>>& g, const std::vector<std::unique_ptr<Root>>& c) {
  for (size_t r = 0; r < g.size(); ++r) {
    for (int p = 0; p < 2; ++p)
      if (g[r]->rows[size_t(p)] != c[r]->rows[size_t(p)] || g[r]->value[size_t(p)] != c[r]->value[size_t(p)])
        return false;
    if (g[r]->t->regrets() != c[r]->t->regrets() || g[r]->t->cumulative() != c[r]->t->cumulative())
      return false;
  }
  return true;
}

std::vector<std::unique_ptr<Root>> build_roots(const nlhe::Blueprint& bp, const std::vector<int>& which,
                                               const std::vector<gs::bench::FlopClass>& flops,
                                               std::shared_ptr<const nlhe::Bucketing> b,
                                               const nlhe::FwEngineOptions& o, const std::string& range = {},
                                               const gs::TiedOptions& topt = {}) {
  std::vector<std::unique_ptr<Root>> out;
  const int total = int(which.size() * flops.size());  // the engines sharing the device
  for (const int r : which)
    out.push_back(std::make_unique<Root>(
        bp, r, flops, b,
        [&o, total](const Root& x, int f) {
          return nlhe::make_fw_engine(o, *x.tree, x.boards[size_t(f)], x.hands[size_t(f)], total);
        },
        range, topt));
  return out;
}

// A coupled run's state after a pass: each root's rows and values (the hooks') and its tables.
struct RootState {
  std::array<std::vector<double>, 2> rows;
  std::array<double, 2> value{}, scale{};
  std::vector<double> regrets, cumulative;
};
std::vector<RootState> state_of(const std::vector<std::unique_ptr<Root>>& roots) {
  std::vector<RootState> out;
  for (const auto& r : roots)
    out.push_back({r->rows, r->value, r->scale, r->t->regrets(), r->t->cumulative()});
  return out;
}
Diff compare(const std::vector<std::unique_ptr<Root>>& g, const std::vector<RootState>& c) {
  Diff d;
  for (size_t r = 0; r < g.size(); ++r) {
    for (int p = 0; p < 2; ++p) {
      d.rows = std::max(d.rows, rel_diff(g[r]->rows[size_t(p)], c[r].rows[size_t(p)]));
      d.value = std::max(d.value, std::fabs(g[r]->value[size_t(p)] - c[r].value[size_t(p)]) /
                                      std::max(c[r].scale[size_t(p)], 1e-300));
    }
    d.regrets = std::max(d.regrets, rel_diff(g[r]->t->regrets(), c[r].regrets));
    d.cumulative = std::max(d.cumulative, rel_diff(g[r]->t->cumulative(), c[r].cumulative));
  }
  return d;
}
bool bitwise(const std::vector<std::unique_ptr<Root>>& g, const std::vector<RootState>& c) {
  for (size_t r = 0; r < g.size(); ++r) {
    for (int p = 0; p < 2; ++p)
      if (g[r]->rows[size_t(p)] != c[r].rows[size_t(p)] || g[r]->value[size_t(p)] != c[r].value[size_t(p)])
        return false;
    if (g[r]->t->regrets() != c[r].regrets || g[r]->t->cumulative() != c[r].cumulative) return false;
  }
  return true;
}

std::vector<int> all_roots(const nlhe::Blueprint& bp) {
  std::vector<int> v;
  for (int r = 0; r < int(bp.roots().size()); ++r) v.push_back(r);
  return v;
}

std::vector<gs::bench::FlopClass> first_flops(int k) {
  const auto all = gs::bench::canonical_flops();
  return {all.begin(), all.begin() + k};
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------

TEST(mc11c_fw_gpu_factory) {
  CHECK(nlhe::fw_backend_available("cpu"));
  CHECK_EQ(nlhe::fw_backend_available("hybrid"), gs::kHasGpuDevice);
  CHECK(!nlhe::fw_backend_available("metal"));
  const Blue blue(hu_spot(2000, true));
  const gs::ActionTree& tree = blue.bp->tree_of(0);
  const std::vector<gs::Card> board = *gs::parse_cards("Kd7h2c");
  const gs::CardMask m = gs::mask_of(board);
  const gs::Range narrow = gs::Range::parse(kNarrow);
  const std::array<gs::PrivateHands, 2> hands{gs::private_hands(narrow, m), gs::private_hands(narrow, m)};
  nlhe::FwEngineOptions o;
  o.threads = 2;
  auto cpu = nlhe::make_fw_engine(o, tree, board, hands, 1);
  CHECK(std::string(cpu->backend()) == "cpu");
  CHECK(cpu->tied_access() != nullptr);
  o.backend = "gpu";
  bool threw = false;
  try {
    (void)nlhe::make_fw_engine(o, tree, board, hands, 1);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
  // make_solver wins over the backend.
  int calls = 0;
  o.make_solver = [&](const gs::ActionTree& t, std::vector<gs::Card> b, std::array<gs::PrivateHands, 2> h) {
    ++calls;
    gs::HybridSolverOptions ho;
    ho.num_threads = 2;
    ho.gpu_fraction = 0.5;
    return std::make_unique<gs::hybrid::HybridSolver<gs::hybrid::ResidentHostDevice>>(t, std::move(b),
                                                                                      std::move(h), ho);
  };
  auto host = nlhe::make_fw_engine(o, tree, board, hands, 1);
  CHECK_EQ(calls, 1);
  CHECK(std::string(host->backend()) == "hybrid");
  o.make_solver = nullptr;
  o.backend = "hybrid";
  if (!gs::kHasGpuDevice) {
    threw = false;
    try {
      (void)nlhe::make_fw_engine(o, tree, board, hands, 1);
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    CHECK(threw);
    return;
  }
#if GPUSOLVER_HAS_GPU_DEVICE
  // The device budget over the engines: 1 GiB over 4 engines is 256 MiB each (CUDA; Metal ignores the
  // budget).
  o.gpu_memory_gb = 1.0;
  std::unique_ptr<gs::Solver> g;
  try {
    g = nlhe::make_fw_engine(o, tree, board, hands, 4);
  } catch (const std::runtime_error& e) {
    std::printf("    no GPU device (%s): the device half skipped\n", e.what());
    return;
  }
  auto* h = dynamic_cast<gs::HybridSolver*>(g.get());
  CHECK(h != nullptr);
  if (h) {
    std::printf("    %s: gpu_fraction %.3f, device buffers %.1f MiB, host %.1f MiB\n",
                h->gpu_device().c_str(), h->gpu_fraction(), double(h->gpu_buffer_bytes()) / double(1 << 20),
                double(h->memory_bytes()) / double(1 << 20));
#if GPUSOLVER_HAS_CUDA
    CHECK(h->gpu_buffer_bytes() <= (size_t(1) << 30) / 4);
#endif
  }
#endif
}

// make_solver = the test devices (every platform): HostDevice (zero-copy, Metal's model) and
// ResidentHostDevice (resident shards, CUDA's model, without the tied hooks: the regret half is synced around
// the host operations). Both run CpuSolver's arithmetic, so the coupled iterations equal the CPU engines' bit
// for bit: the root reach written by the hook reaches the device's boards through the traversal, and the root
// values come back. Two roots (the first and the last), two flops, much narrower ranges than the trainer's
// (kSmall: the test's time and memory), 6 bb. The CPU engines run once: each device configuration matches
// their state after every iteration and after the evaluation. The device roots' seat passes run at once
// (overlap: a thread per root), the CPU's one after the other.
TEST(mc11c_fw_gpu_host_device_parity) {
  const Blue blue(hu_spot(600, true));
  const auto b = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::synthetic({32, 32, 32}));
  const auto flops = first_flops(2);
  const std::vector<int> which{0, int(blue.bp->roots().size()) - 1};
  const std::string range = kSmall;
  gs::TiedOptions topt;
  topt.num_threads = 4;
  nlhe::FwEngineOptions co;
  co.threads = 4;
  constexpr int kIters = 3;
  std::vector<std::vector<RootState>> ref_it;  // after each iteration
  std::vector<RootState> ref_eval;              // after the evaluation below
  {
    auto ref = build_roots(*blue.bp, which, flops, b, co, range, topt);
    for (int it = 0; it < kIters; ++it) {
      iterate(ref, it);
      ref_it.push_back(state_of(ref));
    }
    // The values of the current profile without an update (the trainer's evaluation).
    for (auto& r : ref)
      for (int p = 0; p < 2; ++p) r->t->evaluate_player(p, r->hooks(p, 7));
    ref_eval = state_of(ref);
    int nonzero = 0;
    for (const double x : ref[0]->rows[0]) nonzero += x != 0;
    CHECK(nonzero > 20);  // of kSmall's 25 classes (class_reach is 0 for about 1 in 17)
  }
  for (const double fraction : {0.5, 1.0}) {
    for (const bool resident : {false, true}) {
      if (fraction == 1.0 && !resident) continue;  // zero-copy at 0.5 covers it (the test's time)
      nlhe::FwEngineOptions ho;
      ho.make_solver = [&](const gs::ActionTree& t, std::vector<gs::Card> bd,
                           std::array<gs::PrivateHands, 2> h) -> std::unique_ptr<gs::Solver> {
        gs::HybridSolverOptions o;
        o.num_threads = 4;
        o.gpu_fraction = fraction;
        if (resident)
          return std::make_unique<gs::hybrid::HybridSolver<gs::hybrid::ResidentHostDevice>>(t, std::move(bd),
                                                                                            std::move(h), o);
        return std::make_unique<gs::hybrid::HybridSolver<gs::hybrid::HostDevice>>(t, std::move(bd),
                                                                                  std::move(h), o);
      };
      auto dev = build_roots(*blue.bp, which, flops, b, ho, range, topt);
      const int64_t s0 = gs::hybrid::ResidentHostDevice::shard_syncs_to_device.load();
      for (int it = 0; it < kIters; ++it) {
        iterate(dev, it, /*overlap=*/true);  // the device roots' passes at once: the same results
        const Diff d = compare(dev, ref_it[size_t(it)]);
        const bool same = bitwise(dev, ref_it[size_t(it)]);
        std::printf(
            "    %s gpu_fraction %.1f iteration %d: bitwise %s (rows %.3g, values %.3g, regrets %.3g, "
            "cumulative %.3g)\n",
            resident ? "ResidentHostDevice" : "HostDevice", fraction, it + 1, same ? "yes" : "NO", d.rows,
            d.value, d.regrets, d.cumulative);
        CHECK(same);
      }
      if (resident)
        CHECK(gs::hybrid::ResidentHostDevice::shard_syncs_to_device.load() > s0);  // the generic path
      // The evaluation: the same values, tables unchanged.
      for (auto& r : dev)
        for (int p = 0; p < 2; ++p) r->t->evaluate_player(p, r->hooks(p, 7));
      CHECK(bitwise(dev, ref_eval));
    }
  }
}

// The build's native device (CUDA on the box, Metal on the Mac) against the CPU on game (c) K = 1, every
// root. The roots are independent here (no preflop between them), so they are run one at a time (CPU and
// device engines of one root at once: the host memory of the largest root twice, not of every root); the
// device budget is split as the trainer splits it, over every root's engine.
TEST(mc11c_fw_gpu_native_matches_cpu) {
#if !GPUSOLVER_HAS_GPU_DEVICE
  std::printf("    no GPU device in this build: skipped\n");
#else
  bool real = false;
  const auto b = game_buckets(real);
  const Blue blue(hu_spot(real ? 0 : 2000, true));
  const std::string range = real ? std::string() : std::string(kNarrow);  // synthetic: small engines
  const auto flops = first_flops(1);
  const auto which = all_roots(*blue.bp);
  const int n = std::max(4, std::atoi(env("GPUSOLVER_FW_GPU_ITERS", "12").c_str()));
  nlhe::FwEngineOptions co, go;
  go.backend = "hybrid";
  go.gpu_memory_gb = std::atof(env("GPUSOLVER_FW_GPU_GB", "8").c_str());
  co.threads = go.threads =
      std::atoi(env("GPUSOLVER_FW_GPU_THREADS", "0").c_str());  // 0: the hardware threads
  gs::TiedOptions topt;
  topt.num_threads = co.threads;  // the apply step's pool
  std::printf("    game (c) K = 1 (%s%s%s), %s buckets, %zu roots, device budget %.1f GiB over the roots\n",
              gs::card_string(flops[0].cards[0]).c_str(), gs::card_string(flops[0].cards[1]).c_str(),
              gs::card_string(flops[0].cards[2]).c_str(), real ? "abstraction" : "synthetic", which.size(),
              go.gpu_memory_gb);
#if GPUSOLVER_HAS_CUDA
  using Dev = gs::cuda::CudaDevice;
  int64_t syncs = 0;
  const int64_t w0 = Dev::tied_writes.load(), c0 = Dev::tied_contracts.load();
#endif
  // Exploitability of the abstract average in each root's real subgame at the last pass's root reach (fixed
  // from the third iteration on), summed over the roots: the later iterations are compared by convergence
  // (DCFR amplifies last-bit differences: regret-matched buckets near zero regret flip, as MC11b measured),
  // not entry by entry.
  double tg = 0, tc = 0, eg3 = 0, ec3 = 0, eg = 0, ec = 0;
  std::vector<Diff> diffs(static_cast<size_t>(n));
  for (const int r : which) {
    std::vector<std::unique_ptr<Root>> gpu, cpu;
    const int total = int(which.size());  // the trainer's split: every root's engine shares the device
    auto make_root = [&](const nlhe::FwEngineOptions& o) {
      return std::make_unique<Root>(
          *blue.bp, r, flops, b,
          [&o, total](const Root& x, int f) {
            return nlhe::make_fw_engine(o, *x.tree, x.boards[size_t(f)], x.hands[size_t(f)], total);
          },
          range, topt);
    };
    try {
      gpu.push_back(make_root(go));
    } catch (const std::runtime_error& e) {
      std::printf("    no GPU device (%s): skipped\n", e.what());
      return;
    }
    cpu.push_back(make_root(co));
    auto* h = dynamic_cast<gs::HybridSolver*>(&gpu[0]->t->solver(0));
    CHECK(h != nullptr);
    if (h)
      std::printf(
          "      root %d: %s gpu_fraction %.3f, device %.1f MiB, host %.1f MiB (CPU engine %.1f MiB)\n", r,
          h->gpu_device().c_str(), h->gpu_fraction(), double(h->gpu_buffer_bytes()) / double(1 << 20),
          double(h->memory_bytes()) / double(1 << 20),
          double(cpu[0]->t->solver(0).memory_bytes()) / double(1 << 20));
#if GPUSOLVER_HAS_CUDA
    const int64_t s0 = Dev::shard_syncs_to_device.load() + Dev::shard_syncs_to_host.load();
#endif
    for (int it = 0; it < n; ++it) {
      double t0 = now();
      iterate(cpu, it);
      tc += now() - t0;
      t0 = now();
      iterate(gpu, it);
      tg += now() - t0;
      const Diff d = compare(gpu, cpu);
      Diff& m = diffs[size_t(it)];
      m.rows = std::max(m.rows, d.rows), m.value = std::max(m.value, d.value);
      m.regrets = std::max(m.regrets, d.regrets), m.cumulative = std::max(m.cumulative, d.cumulative);
      if (it == 2) {
        ec3 += cpu[0]->t->exploitability();
        eg3 += gpu[0]->t->exploitability();
      }
    }
#if GPUSOLVER_HAS_CUDA
    syncs += Dev::shard_syncs_to_device.load() + Dev::shard_syncs_to_host.load() - s0;  // training: none
#endif
    ec += cpu[0]->t->exploitability();
    eg += gpu[0]->t->exploitability();
  }
  for (int it = 0; it < n; ++it) {
    const Diff& d = diffs[size_t(it)];
    std::printf(
        "    iteration %d: rows %.3g, values %.3g, regrets %.3g, cumulative %.3g (max over roots, "
        "relative)\n",
        it + 1, d.rows, d.value, d.regrets, d.cumulative);
  }
  CHECK(diffs[0].rows < 2e-6);
  CHECK(diffs[0].value < 2e-6);
  CHECK(diffs[0].regrets < 1e-5);
  CHECK(diffs[0].cumulative == 0);  // sigma of iteration 1 is uniform for every bucket on both
  // sigma of iteration 2 is regret matching on iteration 1's regrets (within 1e-5): a bucket whose regrets
  // are near zero can flip (the abstraction's buckets: 2.8e-4 on Metal), so only a loose bound.
  CHECK(diffs[1].cumulative < 2e-3);
  std::printf(
      "    exploitability (chips, summed over the roots): iteration 3 CPU %.4f, device %.4f; iteration %d "
      "CPU "
      "%.4f, device %.4f\n",
      ec3, eg3, n, ec, eg);
  CHECK_NEAR(eg3, ec3, 0.02 * ec3);
  CHECK(eg < 1.5 * ec);
  CHECK(eg < 0.75 * eg3);
  CHECK(ec < 0.75 * ec3);
  std::printf("    %d iterations: CPU %.2f s, native device %.2f s (incl. first-iteration setup)\n", n, tc,
              tg);
#if GPUSOLVER_HAS_CUDA
  std::printf("    CUDA: tied writes %lld, contracts %lld, shard syncs in training %lld\n",
              (long long)(Dev::tied_writes.load() - w0), (long long)(Dev::tied_contracts.load() - c0),
              (long long)syncs);
  CHECK(Dev::tied_writes.load() > w0);
  CHECK(Dev::tied_contracts.load() > c0);
  CHECK_EQ(syncs, int64_t(0));
#endif
#endif  // GPUSOLVER_HAS_GPU_DEVICE
}

// The native device with the roots' seat passes at once (a thread per root, as the bench's overlap option):
// equal to the same device engines run one root after the other, bit for bit (each HybridSolver has its own
// streams and buffers; the device's results do not depend on what else runs), and on CUDA still no shard
// synced.
TEST(mc11c_fw_gpu_native_overlap) {
  if (!gs::kHasGpuDevice) {
    std::printf("    no GPU device in this build: skipped\n");
    return;
  }
  const Blue blue(hu_spot(2000, true));
  const auto b = std::make_shared<const nlhe::Bucketing>(nlhe::Bucketing::synthetic({32, 32, 32}));
  const auto flops = first_flops(1);
  const std::vector<int> which{0, 1, int(blue.bp->roots().size()) - 1};
  const std::string range = kNarrow;
  nlhe::FwEngineOptions go;
  go.backend = "hybrid";
  go.threads = 2;
  go.gpu_fraction = 0.6;
  gs::TiedOptions topt;
  topt.num_threads = 2;
  std::vector<std::unique_ptr<Root>> seq, ovl;
  try {
    seq = build_roots(*blue.bp, which, flops, b, go, range, topt);
    ovl = build_roots(*blue.bp, which, flops, b, go, range, topt);
  } catch (const std::runtime_error& e) {
    std::printf("    no GPU device (%s): skipped\n", e.what());
    return;
  }
#if GPUSOLVER_HAS_CUDA
  using Dev = gs::cuda::CudaDevice;
  const int64_t s0 = Dev::shard_syncs_to_device.load() + Dev::shard_syncs_to_host.load();
#endif
  for (int it = 0; it < 4; ++it) {
    iterate(seq, it);
    iterate(ovl, it, /*overlap=*/true);
    const bool same = bitwise(ovl, seq);
    std::printf("    %zu roots, iteration %d: overlap bitwise %s\n", which.size(), it + 1,
                same ? "yes" : "NO");
    CHECK(same);
  }
#if GPUSOLVER_HAS_CUDA
  CHECK_EQ(Dev::shard_syncs_to_device.load() + Dev::shard_syncs_to_host.load() - s0, int64_t(0));
#endif
}

// GPUSOLVER_FW_BENCH=1: seconds per iteration of the coupled roots (every root of the blueprint, K flops
// each), per backend, and the memory: what U3 reports in mc11c.md §10.9.3. One run per configuration.
TEST(mc11c_fw_gpu_bench) {
  if (env("GPUSOLVER_FW_BENCH") != "1") return;
  bool real = false;
  const auto b = game_buckets(real);
  const bool lean = env("GPUSOLVER_FW_BENCH_MENU", "lean") == "lean";
  const Blue blue(hu_spot(std::atoll(env("GPUSOLVER_FW_BENCH_STACK", real ? "0" : "3000").c_str()), lean));
  const auto which = all_roots(*blue.bp);
  const int iters = std::atoi(env("GPUSOLVER_FW_BENCH_ITERS", "3").c_str());
  const bool overlap = env("GPUSOLVER_FW_BENCH_OVERLAP") == "1";
  if (env("GPUSOLVER_FW_BENCH_MEMORY") == "1") {
    // One engine at a time per root on the first flop: the host engine (CPU), and on a device the device's
    // need for every river board (gpu_fraction 1 under GPUSOLVER_FW_BENCH_GB) and the share it got.
    const auto flops = first_flops(1);
    const std::vector<gs::Card> board(flops[0].cards.begin(), flops[0].cards.end());
    const gs::CardMask m = gs::mask_of(board);
    const std::array<gs::PrivateHands, 2> hands{gs::private_hands(gs::Range::full(), m),
                                                gs::private_hands(gs::Range::full(), m)};
    for (const int r : which) {
      const gs::ActionTree& tree = blue.bp->tree_of(r);
      const auto& R = blue.bp->root(r);
      nlhe::FwEngineOptions o;
      o.threads = 2;
      const double t0 = now();
      size_t cpu_bytes = 0, arena = 0;
      {
        auto e = nlhe::make_fw_engine(o, tree, board, hands, 1);
        cpu_bytes = e->memory_bytes();
        arena = e->arena_bytes();
      }
      const double tb = now() - t0;
      std::printf(
          "memory,%s,root %d,pot %lld,eff %lld,tree nodes %u,cpu engine %.1f MiB (arena %.1f MiB),build %.1f "
          "s",
          lean ? "lean" : "full", r, (long long)R.pot, (long long)R.eff, unsigned(tree.size()),
          double(cpu_bytes) / double(1 << 20), double(arena) / double(1 << 20), tb);
#if GPUSOLVER_HAS_CUDA
      o.backend = "hybrid";
      o.gpu_fraction = 1.0;
      o.gpu_memory_gb = std::atof(env("GPUSOLVER_FW_BENCH_GB", "10").c_str());
      try {
        auto e = nlhe::make_fw_engine(o, tree, board, hands, 1);
        auto* h = dynamic_cast<gs::HybridSolver*>(e.get());
        std::printf(",device at fraction 1 (budget %.1f GiB): fraction %.3f, %.1f MiB, host %.1f MiB",
                    o.gpu_memory_gb, h->gpu_fraction(), double(h->gpu_buffer_bytes()) / double(1 << 20),
                    double(h->memory_bytes()) / double(1 << 20));
      } catch (const std::exception& e) {
        std::printf(",device: %s", e.what());
      }
#endif
      std::printf("\n");
      std::fflush(stdout);
    }
    return;
  }
  for (const int K : int_list(env("GPUSOLVER_FW_BENCH_K", "1"))) {
    const auto flops = first_flops(K);
    std::stringstream bs(env("GPUSOLVER_FW_BENCH_BACKENDS", gs::kHasGpuDevice ? "cpu,hybrid" : "cpu"));
    std::string backend;
    while (std::getline(bs, backend, ',')) {
      nlhe::FwEngineOptions o;
      o.backend = backend;
      o.threads = std::atoi(env("GPUSOLVER_FW_BENCH_THREADS", "0").c_str());
      o.gpu_memory_gb = std::atof(env("GPUSOLVER_FW_BENCH_GB", "10").c_str());
      o.gpu_fraction = std::atof(env("GPUSOLVER_FW_BENCH_FRACTION", "-1").c_str());
      double t0 = now();
      std::vector<std::unique_ptr<Root>> roots;
      gs::TiedOptions topt;
      topt.num_threads = o.threads;
      topt.resident = std::atoi(env("GPUSOLVER_FW_BENCH_RESIDENT", "0").c_str());
      // Under a resident cap solver(f) would build the member: the device statistics are read only without
      // one.
      const bool all_built = topt.resident <= 0 || topt.resident >= K;
      (void)all_built;  // read by the device statistics only (GPU builds)
      // GPUSOLVER_FW_BENCH_SPLIT=need: the device budget split over the roots in proportion to their engines'
      // size (a CPU engine's arena on the first flop, built and released here; the device need at
      // gpu_fraction 1 is within 2% of it) instead of evenly over every engine; each root's share evenly over
      // its resident engines.
      const bool by_need = backend == "hybrid" && env("GPUSOLVER_FW_BENCH_SPLIT") == "need";
      try {
        if (!by_need) {
          roots = build_roots(*blue.bp, which, flops, b, o, {}, topt);
        } else {
          std::vector<double> need;
          const std::vector<gs::Card> bd(flops[0].cards.begin(), flops[0].cards.end());
          const gs::CardMask m = gs::mask_of(bd);
          const std::array<gs::PrivateHands, 2> hs{gs::private_hands(gs::Range::full(), m),
                                                   gs::private_hands(gs::Range::full(), m)};
          nlhe::FwEngineOptions c;
          c.threads = 2;
          for (const int r : which)
            need.push_back(double(nlhe::make_fw_engine(c, blue.bp->tree_of(r), bd, hs, 1)->arena_bytes()));
          double sum = 0;
          for (const double x : need) sum += x;
          const int per_root = topt.resident > 0 ? std::min(topt.resident, K) : K;
          for (size_t i = 0; i < which.size(); ++i) {
            nlhe::FwEngineOptions oi = o;
            oi.gpu_memory_gb = o.gpu_memory_gb * need[i] / sum;
            roots.push_back(std::make_unique<Root>(
                *blue.bp, which[i], flops, b,
                [oi, per_root](const Root& x, int f) {
                  return nlhe::make_fw_engine(oi, *x.tree, x.boards[size_t(f)], x.hands[size_t(f)], per_root);
                },
                std::string(), topt));
          }
        }
      } catch (const std::exception& e) {
        std::printf("bench,%s,K%d,%s,build failed: %s\n", lean ? "lean" : "full", K, backend.c_str(),
                    e.what());
        continue;
      }
      const double build = now() - t0;
      size_t host = 0, dev = 0, tables = 0;
      double frac_min = 1, frac_max = 0;
      for (auto& r : roots) {
        host += r->t->memory_bytes();
        tables += 3 * r->t->tables().size * sizeof(double);
#if GPUSOLVER_HAS_GPU_DEVICE
        for (int f = 0; all_built && f < r->t->num_members(); ++f)
          if (auto* h = dynamic_cast<gs::HybridSolver*>(&r->t->solver(f))) {
            dev += h->gpu_buffer_bytes();
            frac_min = std::min(frac_min, h->gpu_fraction());
            frac_max = std::max(frac_max, h->gpu_fraction());
          }
#endif
      }
      t0 = now();
      iterate(roots, 0, overlap);  // the first iteration: expansions of every row, device programs, caches
      const double first = now() - t0;
      gs::TiedStats s0{};
      for (auto& r : roots) {
        const auto& s = r->t->stats();
        s0.expand_s += s.expand_s, s0.traverse_s += s.traverse_s, s0.contract_s += s.contract_s,
            s0.apply_s += s.apply_s;
        s0.build_s += s.build_s;
      }
      gs::HybridStats hs0{};
      auto hybrid_stats = [&] {
        gs::HybridStats a{};
#if GPUSOLVER_HAS_GPU_DEVICE
        for (auto& r : roots)
          for (int f = 0; all_built && f < r->t->num_members(); ++f)
            if (auto* h = dynamic_cast<gs::HybridSolver*>(&r->t->solver(f))) {
              const auto s = h->stats();
              a.gpu_busy_s += s.gpu_busy_s;
              a.river_wall_s += s.river_wall_s;
              a.cpu_wait_s += s.cpu_wait_s;
              a.traversals += s.traversals;
            }
#endif
        return a;
      };
      hs0 = hybrid_stats();
      t0 = now();
      for (int it = 1; it <= iters; ++it) iterate(roots, it, overlap);
      const double per = (now() - t0) / double(iters);
      gs::TiedStats s1{};
      for (auto& r : roots) {
        const auto& s = r->t->stats();
        s1.expand_s += s.expand_s, s1.traverse_s += s.traverse_s, s1.contract_s += s.contract_s,
            s1.apply_s += s.apply_s;
        s1.build_s += s.build_s;
      }
      const gs::HybridStats hs1 = hybrid_stats();
      const double n = double(iters);
      std::printf(
          "bench,%s,K%d,%s%s%s,roots %zu,engines %zu,resident %d,threads %d,build %.1f s,first %.2f "
          "s,per_iter %.3f s "
          "(builds %.3f expand %.3f traverse %.3f contract %.3f apply %.3f),gpu_busy %.3f s/iter,river_wall "
          "%.3f s/iter,host %.1f MiB (tables %.1f MiB),"
          "device %.1f MiB,gpu_fraction %.2f-%.2f\n",
          lean ? "lean" : "full", K, backend.c_str(), overlap ? " overlap" : "",
          by_need ? " split-by-need" : "", roots.size(), roots.size() * flops.size(), topt.resident,
          o.threads, build, first, per, (s1.build_s - s0.build_s) / n, (s1.expand_s - s0.expand_s) / n,
          (s1.traverse_s - s0.traverse_s) / n, (s1.contract_s - s0.contract_s) / n,
          (s1.apply_s - s0.apply_s) / n, (hs1.gpu_busy_s - hs0.gpu_busy_s) / n,
          (hs1.river_wall_s - hs0.river_wall_s) / n, double(host) / double(1 << 20),
          double(tables) / double(1 << 20), double(dev) / double(1 << 20), dev ? frac_min : 0.0,
          dev ? frac_max : 0.0);
      std::fflush(stdout);
    }
  }
}
