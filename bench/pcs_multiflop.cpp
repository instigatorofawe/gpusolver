// pcs_multiflop: the MC15b multi-flop game (docs/design/mc15b.md §4). A root chance node deals one of K
// canonical flops (suit-isomorphism classes of the 22,100 flops), each followed by the same lean heads-up
// postflop game; full width, public chance sampling (the flop sampled too) and external sampling train it,
// and the exact exploitability is measured against training time.
//
//   pcs_multiflop --flops 16 --method fw  --threads 16 --seconds 240
//   pcs_multiflop --flops 16 --method pcs --flop-cards 2 --turn-cards 8 --river-cards 8 --seed 1 --seconds
//   240 pcs_multiflop --flops 16 --method es  --seed 1 --seconds 240
//
// The game. Flops: the 1,755 classes in a fixed shuffled order (Fisher-Yates driven by splitmix64 with key
// 1755, over the classes sorted by their smallest member), the first K. A class's weight is its multiplicity
// (4, 12 or 24 flops) times the flop's num_combinations (the ranges' non-conflicting hand pairs): the
// probability of the class given the two ranges, renormalized over the K classes. Below each flop: the spot
// of --ranges (a .pfsref header: ranges, pot, stack; default S3's) with a lean bet tree (flop bet 50%, turn
// and river bet 75%, no raises; --flop-bet / --turn-bet / --river-bet change them), no isomorphism. Nothing
// is decided above the flop, so the flops are independent subgames: the game's exploitability is the weighted
// sum of the flops' (each the engine's exact best response, pfs's definition, NashConv / 2), in % of the
// starting pot.
//
// Methods (one engine instance per flop for fw / pcs; the MC4 trainer over the whole game for es):
//   fw    every iteration trains every flop once, full width (DCFR, the engine as it ships)
//   pcs   every iteration draws --flop-cards flops (in proportion to their weights, without replacement) and
//         trains each once with public chance sampling (--turn-cards x --river-cards; 0 = all: both 0 is
//         "flops sampled, full width below", each flop's engine full width). --flop-time local (default):
//         each flop's DCFR counts its own iterations (full width within a flop is then that flop's full-width
//         solve); global: every flop runs on the game's iteration counter (advance_iterations), a flop
//         not drawn gets the missed discounts folded in when it is next drawn (mc15a.md §1.1)
//   es    external-sampling MCCFR (MC4, Hogwild) on MultiFlopGame (the flop drawn by its weight, then
//         HuPostflopGame's deal); --round, --epoch as in pcs_es_ab; checks export the average into one engine
//         instance per flop, built for the check (outside the training time)
//   --paged  (pcs with every outcome below the flop, local flop time: "flops sampled, full width below")
//         keeps no engine instance between draws: each drawn flop's engine is built, loaded with that flop's
//         saved training state (state_arena + set_iterations: the solve continues bit for bit), trained once,
//         its state saved back (arena(): a resident device copies its shards back), and destroyed. So one
//         flop is resident at a time (on the hybrid: its whole default device share), the other K - 1 flops'
//         state sits in host memory (one arena copy each). The training time includes building, loading,
//         saving and destroying; RESULT reports each part (paged_*_s). Checks build each flop trained since
//         the last check, load it and take its best response (outside the training time).
// Common: --backend cpu|hybrid (fw / pcs: CpuSolver or the build's HybridSolver per flop; --gpu-fraction,
// --gpu-budget MIB per flop), --threads N, --seconds S (training time; best responses excluded), --max-iters,
// --check-factor F (checks at iteration counts F apart; default 1.25), --label, --dcfr A,B,G,R, --dry (build,
// print the flops and the memory, no training).
// Output:
// "csv,<label>,<method>,K<flops>,<threads>,<seed>,<iter>,<flop_iters>,<train_s>,<expl_pct>,<expl_mbb>" per
// check (iter: game iterations, fw / pcs; es: MCCFR iterations; flop_iters: flop trainings so far, fw / pcs)
// and a last line "RESULT key=value ...", with train_bytes (host training state: the engine instances'
// memory_bytes, or es: the MCCFR tables and the public tree), gpu_bytes (device memory of the hybrids) and
// peak_rss_bytes.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <string>
#include <vector>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/mccfr/hu_postflop_game.hpp"
#include "gpusolver/mccfr/trainer.hpp"
#include "gpusolver/pfs_ref.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/solver_hybrid.hpp"
#include "gpusolver/thread_pool.hpp"

namespace {

using namespace gs;

double now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

[[noreturn]] void usage(const char* msg) {
  std::fprintf(stderr, "pcs_multiflop: %s (see the comment at the top of bench/pcs_multiflop.cpp)\n", msg);
  std::exit(2);
}

uint64_t splitmix64(uint64_t& s) {
  uint64_t x = (s += 0x9E3779B97F4A7C15ull);
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}

// ---- Canonical flops ----

struct FlopClass {
  std::array<Card, 3> cards;  // the class's smallest member (cards ascending)
  int multiplicity = 0;       // flops in the class
};

// The 1,755 suit-isomorphism classes, each as its smallest member (ascending card triple, lexicographic), in
// that order, then shuffled (Fisher-Yates, splitmix64 key 1755). Card = 4 * rank + suit
// (gpusolver/cards.hpp).
std::vector<FlopClass> canonical_flops() {
  static const int perms[24][4] = {{0, 1, 2, 3}, {0, 1, 3, 2}, {0, 2, 1, 3}, {0, 2, 3, 1}, {0, 3, 1, 2},
                                   {0, 3, 2, 1}, {1, 0, 2, 3}, {1, 0, 3, 2}, {1, 2, 0, 3}, {1, 2, 3, 0},
                                   {1, 3, 0, 2}, {1, 3, 2, 0}, {2, 0, 1, 3}, {2, 0, 3, 1}, {2, 1, 0, 3},
                                   {2, 1, 3, 0}, {2, 3, 0, 1}, {2, 3, 1, 0}, {3, 0, 1, 2}, {3, 0, 2, 1},
                                   {3, 1, 0, 2}, {3, 1, 2, 0}, {3, 2, 0, 1}, {3, 2, 1, 0}};
  std::vector<std::array<int, 3>> canon;
  canon.reserve(22100);
  std::vector<int> count;
  std::vector<std::array<int, 3>> reps;
  for (int a = 0; a < 52; ++a)
    for (int b = a + 1; b < 52; ++b)
      for (int c = b + 1; c < 52; ++c) {
        std::array<int, 3> best{99, 99, 99};
        for (const auto& p : perms) {
          std::array<int, 3> t{};
          const int x[3] = {a, b, c};
          for (int i = 0; i < 3; ++i) t[size_t(i)] = (x[i] / 4) * 4 + p[x[i] % 4];
          std::sort(t.begin(), t.end());
          if (t < best) best = t;
        }
        canon.push_back(best);
      }
  std::sort(canon.begin(), canon.end());
  std::vector<FlopClass> out;
  for (size_t i = 0; i < canon.size();) {
    size_t j = i;
    while (j < canon.size() && canon[j] == canon[i]) ++j;
    FlopClass f;
    for (int k = 0; k < 3; ++k) f.cards[size_t(k)] = Card(canon[i][size_t(k)]);
    f.multiplicity = int(j - i);
    out.push_back(f);
    i = j;
  }
  if (out.size() != 1755) throw std::logic_error("canonical flops: expected 1755 classes");
  uint64_t key = 1755;
  for (size_t i = out.size() - 1; i > 0; --i) std::swap(out[i], out[splitmix64(key) % (i + 1)]);
  return out;
}

// ---- The multi-flop game for the MC4 trainer ----

class MultiFlopGame {
 public:
  struct Deal {
    uint32_t flop = 0;
    mccfr::HuPostflopGame::Deal d;
  };

  MultiFlopGame(std::vector<std::unique_ptr<mccfr::HuPostflopGame>> games, std::vector<double> weights)
      : games_(std::move(games)) {
    double sum = 0;
    for (double w : weights) cum_.push_back(sum += w);
    for (double& c : cum_) c /= sum;
    // Node 0: the flop chance node; then each flop's tree, its ids shifted by offset_[f].
    mccfr::PublicNode root;
    root.kind = mccfr::NodeKind::kChance;
    root.num_children = uint32_t(games_.size());
    tree_.add(root);
    game_of_.push_back(UINT32_MAX);
    for (uint32_t f = 0; f < games_.size(); ++f) {
      const mccfr::PublicTree& t = games_[f]->tree();
      const uint32_t off = uint32_t(tree_.size());
      offset_.push_back(off);
      for (uint32_t i = 0; i < t.size(); ++i) {
        tree_.add(t.node(i));
        game_of_.push_back(f);
      }
      for (uint32_t i = 0; i < t.size(); ++i)
        for (uint32_t a = 0; a < t.node(i).num_children; ++a)
          tree_.set_child(off + i, a, off + t.child(i, a));
      tree_.set_child(0, f, off);
    }
    tree_.validate(2);
  }

  int num_players() const { return 2; }
  const mccfr::PublicTree& tree() const { return tree_; }
  void deal(mccfr::RngStream& rng, Deal& d) const {
    const double u = rng.uniform();
    d.flop = uint32_t(std::upper_bound(cum_.begin(), cum_.end(), u) - cum_.begin());
    if (d.flop >= games_.size()) d.flop = uint32_t(games_.size() - 1);
    games_[d.flop]->deal(rng, d.d);
  }
  uint32_t infoset_class(uint32_t node, Deal& d) const {
    return games_[game_of_[node]]->infoset_class(node - offset_[game_of_[node]], d.d);
  }
  uint32_t chance_child(uint32_t node, Deal& d) const {
    if (node == 0) return d.flop;
    return games_[game_of_[node]]->chance_child(node - offset_[game_of_[node]], d.d);
  }
  double utility(uint32_t node, int player, Deal& d) const {
    return games_[game_of_[node]]->utility(node - offset_[game_of_[node]], player, d.d);
  }

  const mccfr::HuPostflopGame& game(uint32_t f) const { return *games_[f]; }
  uint32_t offset(uint32_t f) const { return offset_[f]; }

 private:
  std::vector<std::unique_ptr<mccfr::HuPostflopGame>> games_;
  std::vector<double> cum_;
  mccfr::PublicTree tree_;
  std::vector<uint32_t> game_of_, offset_;
};

struct Args {
  std::string method = "fw", backend = "cpu", label = "-", ranges, flop_time = "local";
  std::string flop_bet = "50%", turn_bet = "75%", river_bet = "75%";
  int flops = 1, pot = 0, stack = 0, threads = 0, flop_cards = 1, turn_cards = 0, river_cards = 0;
  uint64_t seed = 1, round = 16384, epoch = 0, max_iters = UINT64_MAX;
  double seconds = 60, check_factor = 1.25, bb = 10, gpu_fraction = -1, gpu_budget_mib = 0;
  bool dry = false, paged = false;
  DcfrParams dcfr;
};

}  // namespace

int main(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    const std::string k = argv[i];
    auto val = [&]() -> std::string {
      if (i + 1 >= argc) usage(("missing value for " + k).c_str());
      return argv[++i];
    };
    if (k == "--flops")
      a.flops = std::atoi(val().c_str());
    else if (k == "--method")
      a.method = val();
    else if (k == "--backend")
      a.backend = val();
    else if (k == "--label")
      a.label = val();
    else if (k == "--ranges")
      a.ranges = val();
    else if (k == "--pot")
      a.pot = std::atoi(val().c_str());
    else if (k == "--stack")
      a.stack = std::atoi(val().c_str());
    else if (k == "--flop-time")
      a.flop_time = val();
    else if (k == "--flop-bet")
      a.flop_bet = val();
    else if (k == "--turn-bet")
      a.turn_bet = val();
    else if (k == "--river-bet")
      a.river_bet = val();
    else if (k == "--threads")
      a.threads = std::atoi(val().c_str());
    else if (k == "--flop-cards")
      a.flop_cards = std::atoi(val().c_str());
    else if (k == "--turn-cards")
      a.turn_cards = std::atoi(val().c_str());
    else if (k == "--river-cards")
      a.river_cards = std::atoi(val().c_str());
    else if (k == "--seed")
      a.seed = std::strtoull(val().c_str(), nullptr, 10);
    else if (k == "--round")
      a.round = std::strtoull(val().c_str(), nullptr, 10);
    else if (k == "--epoch")
      a.epoch = std::strtoull(val().c_str(), nullptr, 10);
    else if (k == "--max-iters")
      a.max_iters = std::strtoull(val().c_str(), nullptr, 10);
    else if (k == "--seconds")
      a.seconds = std::atof(val().c_str());
    else if (k == "--check-factor")
      a.check_factor = std::atof(val().c_str());
    else if (k == "--bb")
      a.bb = std::atof(val().c_str());
    else if (k == "--gpu-fraction")
      a.gpu_fraction = std::atof(val().c_str());
    else if (k == "--gpu-budget")
      a.gpu_budget_mib = std::atof(val().c_str());
    else if (k == "--dry")
      a.dry = true;
    else if (k == "--paged")
      a.paged = true;
    else if (k == "--dcfr") {
      double al, be, ga;
      int r;
      if (std::sscanf(val().c_str(), "%lf,%lf,%lf,%d", &al, &be, &ga, &r) != 4) usage("bad --dcfr");
      a.dcfr = {al, be, ga, r != 0};
    } else
      usage(("unknown option " + k).c_str());
  }
  if (a.method != "fw" && a.method != "pcs" && a.method != "es") usage("--method fw|pcs|es");
  if (a.backend != "cpu" && a.backend != "hybrid") usage("--backend cpu|hybrid");
  if (a.backend == "hybrid" && (!kHasGpuDevice || a.method == "es"))
    usage("--backend hybrid: fw / pcs, GPU build");
  if (a.flops < 1 || a.flops > 1755) usage("--flops must be in [1, 1755]");
  if (a.flop_cards < 1) usage("--flop-cards must be >= 1");
  if (a.flop_time != "local" && a.flop_time != "global") usage("--flop-time local|global");
  if (a.method == "pcs" && a.flop_time == "global" && a.turn_cards == 0 && a.river_cards == 0)
    usage("--flop-time global needs a sampled level below the flop (--turn-cards or --river-cards)");
  if (a.paged && (a.method != "pcs" || a.turn_cards != 0 || a.river_cards != 0 || a.flop_time != "local"))
    usage(
        "--paged: --method pcs with every outcome below the flop (no --turn-cards / --river-cards), local "
        "time");
  if (!(a.check_factor > 1)) usage("--check-factor must be > 1");
  if (a.epoch == 0) a.epoch = a.round;
  if (a.ranges.empty()) a.ranges = std::string(GPUSOLVER_SOURCE_DIR) + "/tests/data/pfs_ref/S3.pfsref";

  try {
    const double t_build = now();
    const PfsRef ref = read_pfsref(a.ranges, /*with_nodes=*/false);
    TreeConfig cfg;
    cfg.initial_street = Street::kFlop;
    cfg.starting_pot = a.pot > 0 ? a.pot : ref.pot;
    cfg.effective_stack = a.stack > 0 ? a.stack : ref.stack;
    cfg.set_sizes(Street::kFlop, BetSizeOptions::parse(a.flop_bet, ""));
    cfg.set_sizes(Street::kTurn, BetSizeOptions::parse(a.turn_bet, ""));
    cfg.set_sizes(Street::kRiver, BetSizeOptions::parse(a.river_bet, ""));
    const double pot = cfg.starting_pot;
    const ActionTree tree(cfg);
    const std::vector<FlopClass> all = canonical_flops();
    const int K = a.flops;
    const Range r0 = Range::parse(ref.range[0]), r1 = Range::parse(ref.range[1]);

    CpuSolverOptions co;
    co.use_isomorphism = false;
    co.num_threads = a.threads;
    co.dcfr = a.dcfr;
    if (a.method == "pcs") {
      // turn / river 0 = all. Both 0 ("flops sampled, full width below"): every outcome below the flop is drawn,
      // so each flop's engine is the full-width one (MC15a's fix round); with local flop time each flop's
      // DCFR counts its own iterations and owes no catch-up (global time is refused for it, below).
      co.sampling.turn_cards = a.turn_cards > 0 ? a.turn_cards : 1 << 20;
      co.sampling.river_cards = a.river_cards > 0 ? a.river_cards : 1 << 20;
    }
    auto make = [&](int f) -> std::unique_ptr<Solver> {
      const FlopClass& fc = all[size_t(f)];
      const std::vector<Card> board(fc.cards.begin(), fc.cards.end());
      std::array<PrivateHands, 2> hands{private_hands(r0, mask_of(board)), private_hands(r1, mask_of(board))};
      CpuSolverOptions o = co;
      o.sampling.seed = a.seed * 0x9E3779B97F4A7C15ull + uint64_t(f);
#if GPUSOLVER_HAS_GPU_DEVICE
      if (a.backend == "hybrid") {
        HybridSolverOptions h;
        h.use_isomorphism = false;
        h.num_threads = a.threads;
        h.dcfr = a.dcfr;
        h.sampling = o.sampling;
        h.gpu_fraction = a.gpu_fraction;
        h.gpu_memory_budget = size_t(a.gpu_budget_mib * double(1 << 20));
        return std::make_unique<HybridSolver>(tree, board, hands, h);
      }
#endif
      return std::make_unique<CpuSolver>(tree, board, hands, o);
    };

    // Flops and weights (multiplicity x num_combinations, renormalized), and the engine instances (fw / pcs).
    std::vector<std::unique_ptr<Solver>> solvers;
    std::vector<std::unique_ptr<mccfr::HuPostflopGame>> games;
    std::vector<double> weight(static_cast<size_t>(K));
    size_t train_bytes = 0, gpu_bytes = 0;
    double gpu_share = 0;
    // --paged: per flop its saved arena (empty until first trained), its iterations, its last exploitability
    // (chips) and whether it trained since that was taken.
    std::vector<std::unique_ptr<std::byte[]>> saved(a.paged ? size_t(K) : 0);
    std::vector<uint32_t> flop_t(size_t(K), 0);
    std::vector<double> flop_expl(size_t(K), 0);
    std::vector<uint8_t> dirty(size_t(K), 0);
    std::vector<size_t> arena_size(size_t(K), 0);
    for (int f = 0; f < K; ++f) {
      std::unique_ptr<Solver> s = make(f);
      weight[size_t(f)] = double(all[size_t(f)].multiplicity) * s->num_combinations();
      if (a.paged) {
        // One flop resident at a time: the state of every flop is its arena copy (memory_bytes() less the
        // engine's tables and workspaces, which the next build recreates).
        arena_size[size_t(f)] = s->arena_bytes();
        train_bytes += arena_size[size_t(f)];
        flop_expl[size_t(f)] = s->exploitability();
#if GPUSOLVER_HAS_GPU_DEVICE
        if (auto* h = dynamic_cast<HybridSolver*>(s.get())) {
          gpu_bytes = std::max(gpu_bytes, h->gpu_buffer_bytes());
          gpu_share += h->gpu_fraction() / K;
        }
#endif
      } else if (a.method == "es") {
        games.push_back(std::make_unique<mccfr::HuPostflopGame>(*s));
      } else {
        train_bytes += s->memory_bytes();
#if GPUSOLVER_HAS_GPU_DEVICE
        if (auto* h = dynamic_cast<HybridSolver*>(s.get())) {
          gpu_bytes += h->gpu_buffer_bytes();
          gpu_share += h->gpu_fraction() / K;
        }
#endif
        solvers.push_back(std::move(s));
      }
    }
    const double wsum = std::accumulate(weight.begin(), weight.end(), 0.0);
    for (double& w : weight) w /= wsum;
    std::printf(
        "multiflop K %d method %s backend %s lean tree flop %s turn %s river %s pot %d stack %d (%s)\n", K,
        a.method.c_str(), a.backend.c_str(), a.flop_bet.c_str(), a.turn_bet.c_str(), a.river_bet.c_str(),
        cfg.starting_pot, cfg.effective_stack, ref.spot.c_str());
    for (int f = 0; f < std::min(K, 16); ++f)
      std::printf("  flop %d %s%s%s mult %d weight %.5f\n", f, card_string(all[size_t(f)].cards[0]).c_str(),
                  card_string(all[size_t(f)].cards[1]).c_str(), card_string(all[size_t(f)].cards[2]).c_str(),
                  all[size_t(f)].multiplicity, weight[size_t(f)]);

    std::printf("csv,label,method,spot,threads,seed,iter,flop_iters,train_s,expl_pct,expl_mbb\n");
    double train = 0, br_time = 0, last_pct = 0;
    double pg_build = 0, pg_load = 0, pg_iter = 0, pg_save = 0,
           pg_free = 0;  // --paged: the parts of training
    uint64_t iters = 0, flop_iters = 0;
    int threads_eff = solvers.empty() ? 0 : solvers[0]->num_threads();
    if (a.paged) threads_eff = a.threads > 0 ? a.threads : default_thread_count();
    const std::string spot = "K" + std::to_string(K);
    auto check = [&](double expl_chips) {
      last_pct = 100.0 * expl_chips / pot;
      std::printf("csv,%s,%s,%s,%d,%llu,%llu,%llu,%.6f,%.6g,%.6g\n", a.label.c_str(),
                  (a.backend == "hybrid" ? "g" + a.method : a.method).c_str(), spot.c_str(), threads_eff,
                  (unsigned long long)(a.method == "fw" ? 0 : a.seed), (unsigned long long)iters,
                  (unsigned long long)flop_iters, train, last_pct, 1000.0 * expl_chips / a.bb);
      std::fflush(stdout);
    };
    auto done = [&] { return train >= a.seconds || iters >= a.max_iters; };
    double build_s = 0;

    if (a.method != "es") {
      build_s = now() - t_build;
      std::printf("train_bytes %zu (%.3f GiB, %.1f MiB per flop) gpu_bytes %zu gpu_share %.3f build %.1f s\n",
                  train_bytes, double(train_bytes) / double(1u << 30),
                  double(train_bytes) / K / double(1 << 20), gpu_bytes, gpu_share, build_s);
      if (a.dry) return 0;
      // --paged: a freshly built engine for flop f takes the flop's saved state (if it was trained).
      auto restore = [&](int f, Solver* s) {
        if (!saved[size_t(f)]) return;
        Arena* ar = nullptr;
        if (auto* c = dynamic_cast<CpuSolver*>(s)) ar = &c->state_arena();
#if GPUSOLVER_HAS_GPU_DEVICE
        if (auto* h = dynamic_cast<HybridSolver*>(s))
          ar = &h->state_arena();  // sent before the next traversal
#endif
        if (!ar || ar->size() != arena_size[size_t(f)]) throw std::logic_error("--paged: arena size changed");
        std::memcpy(ar->data(), saved[size_t(f)].get(), arena_size[size_t(f)]);
        if (auto* c = dynamic_cast<CpuSolver*>(s)) c->set_iterations(flop_t[size_t(f)]);
#if GPUSOLVER_HAS_GPU_DEVICE
        if (auto* h = dynamic_cast<HybridSolver*>(s)) h->set_iterations(flop_t[size_t(f)]);
#endif
      };
      auto save = [&](int f, Solver* s) {
        const Arena* ar = nullptr;
        if (auto* c = dynamic_cast<CpuSolver*>(s)) ar = &c->arena();
#if GPUSOLVER_HAS_GPU_DEVICE
        if (auto* h = dynamic_cast<HybridSolver*>(s)) ar = &h->arena();  // a resident device syncs back
#endif
        if (!ar || ar->size() != arena_size[size_t(f)]) throw std::logic_error("--paged: arena size changed");
        if (!saved[size_t(f)]) saved[size_t(f)].reset(new std::byte[arena_size[size_t(f)]]);
        std::memcpy(saved[size_t(f)].get(), ar->data(), arena_size[size_t(f)]);
      };
      auto expl = [&] {
        double e = 0;
        for (int f = 0; f < K; ++f) {
          if (a.paged) {
            if (dirty[size_t(f)]) {
              std::unique_ptr<Solver> s = make(f);
              restore(f, s.get());
              flop_expl[size_t(f)] = s->exploitability();
            }
            dirty[size_t(f)] = 0;
            e += weight[size_t(f)] * flop_expl[size_t(f)];
          } else {
            e += weight[size_t(f)] * solvers[size_t(f)]->exploitability();
          }
        }
        return e;
      };
      // PCS draws: the flops of game iteration t, in proportion to their weights, without replacement (a
      // counter-based stream of (seed, t)).
      const int kf = std::min(a.flop_cards, K);
      std::vector<int> drawn;
      std::vector<double> w_left;
      auto draw = [&](uint64_t t) {
        drawn.clear();
        if (kf >= K) {
          for (int f = 0; f < K; ++f) drawn.push_back(f);
          return;
        }
        uint64_t key = a.seed ^ (t * 0xD1B54A32D192ED03ull);
        w_left = weight;
        double left = 1.0;
        for (int j = 0; j < kf; ++j) {
          const double u = double(splitmix64(key) >> 11) * 0x1.0p-53 * left;
          double c = 0;
          int pick = -1;
          for (int f = 0; f < K; ++f) {
            if (w_left[size_t(f)] <= 0) continue;
            pick = f;
            c += w_left[size_t(f)];
            if (u < c) break;
          }
          drawn.push_back(pick);
          left -= w_left[size_t(pick)];
          w_left[size_t(pick)] = 0;
        }
      };
      const bool global = a.method == "pcs" && a.flop_time == "global";
      double next = 1;
      while (!done()) {
        const uint64_t want = std::max<uint64_t>(iters + 1, uint64_t(std::llround(next)));
        const uint64_t n = std::min(want, a.max_iters) - iters;
        const double t0 = now();
        for (uint64_t k = 0; k < n; ++k) {
          if (a.method == "fw") {
            for (auto& s : solvers) s->iterate(1);
            flop_iters += uint64_t(K);
          } else {
            draw(iters + k);
            if (a.paged) {
              for (const int f : drawn) {
                double t = now();
                std::unique_ptr<Solver> s = make(f);
                pg_build += now() - t;
                t = now();
                restore(f, s.get());
                pg_load += now() - t;
                t = now();
                s->iterate(1);
                pg_iter += now() - t;
                t = now();
                save(f, s.get());
                pg_save += now() - t;
                t = now();
                s.reset();
                pg_free += now() - t;
                ++flop_t[size_t(f)];
                dirty[size_t(f)] = 1;
              }
              flop_iters += drawn.size();
              continue;
            }
            for (const int f : drawn) {
              Solver* s = solvers[size_t(f)].get();
              if (global) {
                if (auto* c = dynamic_cast<CpuSolver*>(s)) c->advance_iterations(uint32_t(iters + k));
#if GPUSOLVER_HAS_GPU_DEVICE
                if (auto* h = dynamic_cast<HybridSolver*>(s)) h->advance_iterations(uint32_t(iters + k));
#endif
              }
              s->iterate(1);
            }
            flop_iters += drawn.size();
          }
        }
        train += now() - t0;
        iters += n;
        next = std::max(next * a.check_factor, double(iters + 1));
        const double t1 = now();
        const double e = expl();
        br_time += now() - t1;
        check(e);
      }
    } else {
      const MultiFlopGame game(std::move(games), weight);
      ThreadPoolOptions po;
      po.num_threads = a.threads > 0 ? a.threads : default_thread_count();
      ThreadPool pool(po);
      threads_eff = pool.num_threads();
      mccfr::TrainerOptions to;
      to.mode = mccfr::Mode::kHogwild;
      to.seed = a.seed;
      to.iterations_per_round = a.round;
      to.epoch_iterations = a.epoch;
      to.batch = uint32_t(std::min<uint64_t>(a.round, 1024));
      to.pass_every = 0;  // heads-up: SWA at every node is exact
      mccfr::Trainer<MultiFlopGame> tr(game, to, pool);
      build_s = now() - t_build;
      train_bytes = tr.store().layout().bytes + game.tree().nodes.size() * sizeof(mccfr::PublicNode) +
                    game.tree().children.size() * sizeof(uint32_t);
      std::printf("es: %zu public nodes, tables %.3f GiB (%.1f MiB per flop), build %.1f s\n",
                  game.tree().size(), double(tr.store().layout().bytes) / double(1u << 30),
                  double(tr.store().layout().bytes) / K / double(1 << 20), build_s);
      if (a.dry) return 0;
      // A check: every flop's average strategy into a fresh engine instance (built here, outside the training
      // time), its exact best response.
      auto expl = [&] {
        double e = 0;
        std::vector<float> buf;
        double sigma[mccfr::kMaxActions];
        for (int f = 0; f < K; ++f) {
          std::unique_ptr<Solver> s = make(f);
          const mccfr::HuPostflopGame& g = game.game(uint32_t(f));
          const uint32_t off = game.offset(uint32_t(f));
          for (const uint32_t node : g.decision_nodes()) {
            const mccfr::PublicNode& n = g.tree().node(node);
            const uint32_t k = n.num_children, nh = n.num_classes;
            buf.assign(size_t(k) * nh, 0.f);
            for (uint32_t c = 0; c < nh; ++c) {
              tr.average_strategy(off + node, c, sigma);
              for (uint32_t x = 0; x < k; ++x) buf[size_t(x) * nh + c] = float(sigma[x]);
            }
            s->set_average_strategy(g.node_ref(node), buf.data());
          }
          e += weight[size_t(f)] * s->exploitability();
        }
        return e;
      };
      double next = 1;  // rounds
      uint64_t rounds = 0;
      while (!done()) {
        const uint64_t want = std::max<uint64_t>(rounds + 1, uint64_t(std::llround(next)));
        const uint64_t n = want - rounds;
        const double t0 = now();
        tr.run_rounds(n);
        train += now() - t0;
        rounds += n;
        iters = tr.iteration();
        next = std::max(next * a.check_factor, double(rounds + 1));
        const double t1 = now();
        const double e = expl();
        br_time += now() - t1;
        check(e);
      }
    }
    std::printf(
        "RESULT spot=%s method=%s backend=%s label=%s flops=%d threads=%d seed=%llu flop_cards=%d "
        "turn_cards=%d "
        "river_cards=%d flop_time=%s iters=%llu flop_iters=%llu train_s=%.3f br_s=%.3f build_s=%.3f "
        "final_pct=%.6g final_mbb=%.6g train_bytes=%zu gpu_bytes=%zu gpu_share=%.4f peak_rss_bytes=%llu "
        "paged=%d "
        "paged_build_s=%.3f paged_load_s=%.3f paged_iterate_s=%.3f paged_save_s=%.3f paged_free_s=%.3f\n",
        spot.c_str(), a.method.c_str(), a.backend.c_str(), a.label.c_str(), K, threads_eff,
        (unsigned long long)a.seed, a.flop_cards, a.turn_cards, a.river_cards, a.flop_time.c_str(),
        (unsigned long long)iters, (unsigned long long)flop_iters, train, br_time, build_s, last_pct,
        10.0 * last_pct * pot / a.bb, train_bytes, gpu_bytes, gpu_share,
        (unsigned long long)platform::peak_rss_bytes(), int(a.paged), pg_build, pg_load, pg_iter, pg_save,
        pg_free);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "pcs_multiflop: %s\n", e.what());
    return 1;
  }
  return 0;
}
