// pl8_plo: the PLO deal-and-bucket microbenchmark and the long checks of PL8 (docs/design/pl8.md §5 G1, G9).
//
//   pl8_plo bench [--seconds S] [--threads T] [--smoke]
//       One thread unless stated, one run per configuration (box: under ~/gpusolver/.measure.lock; the load average
//       is printed first). Per row: ns per operation.
//         deal         VariantGame::deal, full ranges, HU and 6-max, hold'em (K = 2) and PLO4 / PLO5 / PLO6 (the
//                      preflop classes of every seat included: table lookups, the indexer for PLO6)
//         class        one preflop class: PLO4 table, PLO4 by RoundIndexer({4}), PLO5 table, PLO6 indexer
//         rank         one Omaha river rank, evaluate_omaha (the ES path), PLO4 / PLO5 / PLO6; OmahaBoardEval build
//         buckets      one HU deal's six postflop buckets (3 streets x 2 seats): merged index mod B (PL1m, the PL9 id
//                      space; 3 prepares + 6 lookups) and the lossless Waugh index mod B
//         deal+bucket  one HU PLO4 iteration's card work: deal, 2 Omaha ranks, 6 merged buckets (plo_scope.md §4.1.3
//                      plans 1.5 µs for it)
//         es           ES-MCCFR (Hogwild) on the HU pot-limit PLO4 tree plo_pot_2_100bb: preflop only (flop roots are
//                      dealt-board equity leaves), and as a blueprint with a pot-limit postflop (bet 50%, raise max,
//                      one raise per street) on the merged placeholder (64 / 2,000 / 2,000 buckets): µs per MCCFR
//                      iteration (two traversals) at 1 and T threads; the hold'em twin for comparison
//       --smoke: a few milliseconds per row (CTest).
//   pl8_plo classes --cards K [--threads T]
//       G1 by brute force for any K (2..6): every hand's orbit (smallest colex id over the 24 suit permutations), the
//       orbit count, the class function constant on orbits and injective, sizes summing to C(52, K). K = 6 enumerates
//       20.4M hands (about 6 s on 4 threads on the box).
// Exit 1 on a failed check.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "gpusolver/combos.hpp"
#include "gpusolver/hand_indexer.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/mccfr/trainer.hpp"
#include "gpusolver/omaha_eval.hpp"
#include "gpusolver/thread_pool.hpp"
#include "mccfr_engine/blueprint.hpp"
#include "mccfr_engine/nlhe_engine.hpp"
#include "mccfr_engine/variant_game.hpp"
#include "spot/spot.hpp"

namespace v = gs::mccfr::variant;
namespace nlhe = gs::mccfr::nlhe;
namespace rules = gs::mccfr::rules;
using gs::mccfr::RngPurpose;
using gs::mccfr::RngStream;
using nlohmann::json;
using Clock = std::chrono::steady_clock;

namespace {

double g_seconds = 1.0;
volatile uint64_t g_sink = 0;

// 1, 5 and 15 minute load averages (getloadavg: Linux and macOS).
std::string load_average() {
  double l[3];
  if (getloadavg(l, 3) != 3) return "n/a";
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.2f %.2f %.2f", l[0], l[1], l[2]);
  return buf;
}

// Runs f(i) in batches until `g_seconds` have passed; ns per call.
template <class F>
double time_ns(F&& f) {
  uint64_t n = 0, batch = 256;
  const auto t0 = Clock::now();
  double el = 0;
  do {
    for (uint64_t i = 0; i < batch; ++i) f(n + i);
    n += batch;
    batch = std::min<uint64_t>(batch * 2, 1 << 16);
    el = std::chrono::duration<double>(Clock::now() - t0).count();
  } while (el < g_seconds);
  return el * 1e9 / double(n);
}

json spot_json(const std::string& variant, int seats, bool postflop) {
  static const char* six[] = {"SB", "BB", "UTG", "HJ", "CO", "BTN"};
  json s;
  s["schema"] = "gs.spot/2";
  s["game"] = {{"variant", variant}, {"limit", "pl"}, {"chip_unit", 1}, {"bb", 100}, {"sb", 50}};
  s["seats"] = json::array();
  for (int i = 0; i < seats; ++i)
    s["seats"].push_back({{"id", seats == 2 ? (i == 0 ? "BB" : "SB") : six[i]}, {"stack", 10000}});
  s["start"] = {{"street", "preflop"}};
  s["tree"] = {{"kind", "rules"},
               {"max_postflop_players", 2},
               {"preflop", json::parse(R"([{"allow": ["fold", "check", "call", "max"]}])")}};
  if (postflop) {
    json t = {{"kind", "sizes"}, {"syntax", "engine"}};
    for (const char* st : {"flop", "turn", "river"})
      t["sizes"][st] = {{{"role", "OOP"}, {"bet", "50%"}, {"raise", "a"}}, {{"role", "IP"}, {"bet", "50%"}, {"raise", "a"}}};
    t["raise_cap"] = {1, 1, 1};
    s["tree"]["postflop"] = json::array({json{{"when", {{"players", 2}}}, {"tree", t}}});
  }
  return s;
}

struct Built {
  std::string normalized;
  std::unique_ptr<rules::PreflopTree> tree;
  std::shared_ptr<const nlhe::Blueprint> bp;
};
Built build(const json& s) {
  Built b;
  const gs::spot::CheckResult r = gs::spot::check_preflop_variant(s.dump());
  if (const auto* e = r.first_error()) throw std::runtime_error(e->pointer + ": " + e->message);
  b.normalized = r.normalized_json;
  rules::CompileResult cr = rules::compile_json(b.normalized);
  if (!cr.ok) throw std::runtime_error("compile");
  b.tree = std::make_unique<rules::PreflopTree>(std::move(cr.tree));
  if (s["tree"].contains("postflop")) b.bp = std::make_shared<const nlhe::Blueprint>(*b.tree, b.normalized);
  return b;
}

std::unique_ptr<gs::ThreadPool> pool_of(int threads) {
  gs::ThreadPoolOptions o;
  o.num_threads = threads;
  return std::make_unique<gs::ThreadPool>(o);
}

v::GameSettings settings(gs::Variant var) {
  v::GameSettings s;
  s.variant = v::GameVariant::of(var, gs::BetLimit::kPotLimit);
  return s;
}

const char* name_of(gs::Variant var) {
  return var == gs::Variant::kNlhe ? "holdem" : var == gs::Variant::kPlo4 ? "PLO4" : var == gs::Variant::kPlo5 ? "PLO5" : "PLO6";
}

// µs per MCCFR iteration of ES (Hogwild) on a game, after one warm-up round.
template <class G>
double es_us(const G& g, int threads) {
  gs::mccfr::TrainerOptions o = nlhe::default_options(true);
  o.mode = gs::mccfr::Mode::kHogwild;
  o.iterations_per_round = 4096;
  o.epoch_iterations = 16 * 4096;
  auto pool = pool_of(threads);
  gs::mccfr::Trainer<G> t(g, o, *pool);
  t.run_rounds(1);
  const uint64_t it0 = t.iteration();
  const auto t0 = Clock::now();
  double el = 0;
  do {
    t.run_rounds(4);
    el = std::chrono::duration<double>(Clock::now() - t0).count();
  } while (el < g_seconds);
  return el * 1e6 / double(t.iteration() - it0);
}

int bench(int threads) {
  std::printf("pl8_plo bench: load average %s; %.2f s per row; ns per operation unless stated\n",
              load_average().c_str(), g_seconds);
  // deal
  for (int seats : {2, 6}) {
    for (gs::Variant var : {gs::Variant::kNlhe, gs::Variant::kPlo4, gs::Variant::kPlo5, gs::Variant::kPlo6}) {
      if (seats * gs::hole_cards(var) + 5 > 52) continue;
      const Built b = build(spot_json(std::string(gs::variant_name(var)), seats, false));
      const v::VariantGame g(*b.tree, settings(var));
      v::Deal d{};
      const double ns = time_ns([&](uint64_t i) {
        RngStream rng(1, i, 0, RngPurpose::kTraversal);
        g.deal(rng, d);
        g_sink += d.cls[0];
      });
      std::printf("  deal         %-6s %d seats  %8.1f\n", name_of(var), seats, ns);
    }
  }
  // classes
  {
    std::vector<gs::HoleCards> h4(4096), h5(4096), h6(4096);
    uint64_t x = 7;
    for (size_t i = 0; i < 4096; ++i) {
      x = x * 6364136223846793005ull + 1442695040888963407ull;
      h4[i] = gs::colex_hand(uint32_t((x >> 20) % gs::binom52(52, 4)), 4);
      h5[i] = gs::colex_hand(uint32_t((x >> 20) % gs::binom52(52, 5)), 5);
      h6[i] = gs::colex_hand(uint32_t((x >> 20) % gs::binom52(52, 6)), 6);
    }
    const v::PreflopClasses& c4 = v::preflop_classes(gs::Variant::kPlo4);
    const v::PreflopClasses& c5 = v::preflop_classes(gs::Variant::kPlo5);
    const v::PreflopClasses& c6 = v::preflop_classes(gs::Variant::kPlo6);
    const gs::RoundIndexer ix4(gs::RoundSpec{4});
    std::printf("  class        PLO4 table %8.1f   PLO4 indexer %8.1f   PLO5 table %8.1f   PLO6 indexer %8.1f\n",
                time_ns([&](uint64_t i) { g_sink += c4.of(h4[i & 4095]); }),
                time_ns([&](uint64_t i) { g_sink += ix4.index(h4[i & 4095].cards()); }),
                time_ns([&](uint64_t i) { g_sink += c5.of(h5[i & 4095]); }),
                time_ns([&](uint64_t i) { g_sink += c6.of(h6[i & 4095]); }));
  }
  // ranks
  for (gs::Variant var : {gs::Variant::kPlo4, gs::Variant::kPlo5, gs::Variant::kPlo6}) {
    const Built b = build(spot_json(std::string(gs::variant_name(var)), 2, false));
    const v::VariantGame g(*b.tree, settings(var));
    std::vector<v::Deal> deals(1024);
    for (size_t i = 0; i < deals.size(); ++i) {
      RngStream rng(2, i, 0, RngPurpose::kTraversal);
      g.deal(rng, deals[i]);
    }
    const double naive = time_ns([&](uint64_t i) {
      const v::Deal& d = deals[i & 1023];
      g_sink += gs::evaluate_omaha(d.hole[i & 1].cards(), std::span<const gs::Card>(d.board));
    });
    const double table = time_ns([&](uint64_t i) {
      const gs::OmahaBoardEval e(std::span<const gs::Card>(deals[i & 1023].board));
      g_sink += e.pair_rank(0, 1);
    });
    std::printf("  rank         %-6s evaluate_omaha %8.1f   OmahaBoardEval build %8.1f\n", name_of(var), naive, table);
  }
  // buckets and deal+bucket (HU PLO4)
  const Built hu = build(spot_json("plo4", 2, false));
  const v::VariantGame g4(*hu.tree, settings(gs::Variant::kPlo4));
  std::vector<v::Deal> deals(4096);
  for (size_t i = 0; i < deals.size(); ++i) {
    RngStream rng(3, i, 0, RngPurpose::kTraversal);
    g4.deal(rng, deals[i]);
  }
  const auto merged = v::merged_mod_bucketing(4, {64, 2000, 2000});
  const auto iso = v::iso_mod_bucketing(4, {64, 2000, 2000});
  for (const auto& bk : {merged, iso}) {
    const double ns = time_ns([&](uint64_t i) {
      const v::Deal& d = deals[i & 4095];
      for (int slot = 0; slot < 3; ++slot) {
        v::CardBucketing::BoardState st;
        bk->prepare(slot, d.board.data(), st);
        g_sink += bk->bucket(slot, d.hole[0], st) + bk->bucket(slot, d.hole[1], st);
      }
    });
    std::printf("  buckets      HU PLO4 %-26s %8.1f per deal (6 buckets)\n", bk->fingerprint().c_str(), ns);
  }
  {
    v::Deal d{};
    const double ns = time_ns([&](uint64_t i) {
      RngStream rng(4, i, 0, RngPurpose::kTraversal);
      g4.deal(rng, d);
      g_sink += g4.rank_of(d, 0) + g4.rank_of(d, 1);
      for (int slot = 0; slot < 3; ++slot) {
        v::CardBucketing::BoardState st;
        merged->prepare(slot, d.board.data(), st);
        g_sink += merged->bucket(slot, d.hole[0], st) + merged->bucket(slot, d.hole[1], st);
      }
    });
    std::printf("  deal+bucket  HU PLO4: deal, 2 ranks, 6 merged buckets %8.1f (plan 1500)\n", ns);
  }
  // ES iterations
  for (bool post : {false, true}) {
    for (gs::Variant var : {gs::Variant::kNlhe, gs::Variant::kPlo4}) {
      const Built b = build(spot_json(std::string(gs::variant_name(var)), 2, post));
      v::GameSettings s = settings(var);
      if (post) {
        s.blueprint = b.bp;
        s.buckets = var == gs::Variant::kNlhe ? v::iso_mod_bucketing(2, {64, 2000, 2000}) : merged;
      }
      const v::VariantGame g(*b.tree, s);
      const double one = es_us(g, 1), many = threads > 1 ? es_us(g, threads) : one;
      std::printf("  es           HU %-6s %-22s %8.3f us/iteration (1 thread)  %8.3f (%d threads)  %llu infoset-actions\n",
                  name_of(var), post ? "blueprint, placeholder" : "preflop, equity leaves", one, many, threads,
                  (unsigned long long)gs::mccfr::StoreLayout::of(g.tree()).infoset_actions);
    }
  }
  std::printf("pl8_plo bench: done (load average %s)\n", load_average().c_str());
  return 0;
}

// G1 by brute force (see the header).
int classes(int k, int threads) {
  const gs::Variant var = k == 2 ? gs::Variant::kNlhe : k == 4 ? gs::Variant::kPlo4 : k == 5 ? gs::Variant::kPlo5 : gs::Variant::kPlo6;
  if (k != 2 && (k < 4 || k > 6)) {
    std::fprintf(stderr, "--cards must be 2, 4, 5 or 6\n");
    return 2;
  }
  const v::PreflopClasses& pc = v::preflop_classes(var);
  std::array<std::array<uint8_t, 4>, 24> perms{};
  std::array<uint8_t, 4> p{0, 1, 2, 3};
  for (int i = 0; i < 24; ++i, std::next_permutation(p.begin(), p.end())) perms[size_t(i)] = p;
  const uint32_t n = gs::binom52(52, k);
  // Pass 1: per hand its orbit representative; per class the representative seen first (atomically).
  std::vector<uint32_t> rep(n);
  std::vector<std::atomic<uint32_t>> class_rep(pc.count());
  for (auto& a : class_rep) a.store(UINT32_MAX);
  std::atomic<uint64_t> orbits{0}, bad{0};
  auto work = [&](int t) {
    uint64_t my_orbits = 0, my_bad = 0;
    for (uint32_t id = uint32_t(t); id < n; id += uint32_t(threads)) {
      const gs::HoleCards h = var == gs::Variant::kNlhe ? gs::colex_hand(id, 2) : gs::colex_hand(id, k);
      uint32_t r = id;
      for (const auto& q : perms) {
        gs::HoleCards o = h;
        for (int i = 0; i < k; ++i) o.c[size_t(i)] = gs::permute_suit(h.c[size_t(i)], q);
        std::sort(o.c.begin(), o.c.begin() + k);
        r = std::min(r, gs::colex_index(o));
      }
      rep[id] = r;
      if (r == id) {
        ++my_orbits;
        uint32_t expect = UINT32_MAX;
        if (!class_rep[pc.of(h)].compare_exchange_strong(expect, id)) ++my_bad;  // two orbits, one class
      }
    }
    orbits += my_orbits;
    bad += my_bad;
  };
  std::vector<std::thread> ts;
  for (int t = 0; t < threads; ++t) ts.emplace_back(work, t);
  for (auto& t : ts) t.join();
  // Pass 2: the class of every hand equals its representative's.
  uint64_t not_const = 0;
  for (uint32_t id = 0; id < n; ++id)
    not_const += pc.of(gs::colex_hand(id, k)) != pc.of(gs::colex_hand(rep[id], k));
  const bool ok = orbits == pc.count() && bad == 0 && not_const == 0;
  std::printf("K = %d: %u hands, %llu orbits (expected %u), %llu classes shared by two orbits, %llu hands off their "
              "orbit's class: %s\n",
              k, n, (unsigned long long)orbits.load(), pc.count(), (unsigned long long)bad.load(),
              (unsigned long long)not_const, ok ? "ok" : "FAIL");
  return ok ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: pl8_plo bench [--seconds S] [--threads T] [--smoke] | classes --cards K [--threads T]\n");
    return 2;
  }
  const std::string cmd = argv[1];
  int threads = 4, cards = 4;
  for (int i = 2; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--seconds" && i + 1 < argc) g_seconds = std::atof(argv[++i]);
    else if (a == "--threads" && i + 1 < argc) threads = std::atoi(argv[++i]);
    else if (a == "--cards" && i + 1 < argc) cards = std::atoi(argv[++i]);
    else if (a == "--smoke") g_seconds = 0.005;
    else {
      std::fprintf(stderr, "unknown argument %s\n", a.c_str());
      return 2;
    }
  }
  try {
    if (cmd == "bench") return bench(std::max(1, threads));
    if (cmd == "classes") return classes(cards, std::max(1, threads));
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
  std::fprintf(stderr, "unknown command %s\n", cmd.c_str());
  return 2;
}
