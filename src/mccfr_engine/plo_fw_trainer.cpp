// PL14: Full-width over buckets blueprint trainer for heads-up Omaha (plo_fw_trainer.hpp).
#include "mccfr_engine/plo_fw_trainer.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <numeric>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include "gpusolver/cards.hpp"
#include "gpusolver/hand_set.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/omaha_terminal.hpp"
#include "gpusolver/showdown.hpp"

namespace gs::mccfr::variant {

namespace {

using Clock = std::chrono::steady_clock;

constexpr int kAllinChunks = 16;

double seconds_since(Clock::time_point t0) { return std::chrono::duration<double>(Clock::now() - t0).count(); }

CardMask mask_of(std::span<const Card> cards) {
  CardMask m = 0;
  for (Card c : cards) m |= card_bit(c);
  return m;
}

uint64_t splitmix64_draw(uint64_t x) {
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}

// Same counter-based flop draw as OmahaTiedTrainer::Impl::pick_active so preflop terminals and every
// postflop root sample the exact same active flops per iteration when flops_per_iteration > 0.
std::vector<std::pair<int, double>> pick_active_flops(const std::vector<double>& weights, int flops_per_iter,
                                                      uint64_t seed, uint32_t iter) {
  std::vector<std::pair<int, double>> active;
  if (flops_per_iter <= 0) {
    active.reserve(weights.size());
    for (int m = 0; m < int(weights.size()); ++m) {
      if (weights[size_t(m)] > 0.0) active.push_back({m, weights[size_t(m)]});
    }
    return active;
  }
  std::vector<double> cum(weights.size());
  std::partial_sum(weights.begin(), weights.end(), cum.begin());
  std::vector<int> count(weights.size(), 0);
  for (int j = 0; j < flops_per_iter; ++j) {
    const uint64_t r = splitmix64_draw(splitmix64_draw(seed * 0x9E3779B97F4A7C15ull + uint64_t(iter)) + uint64_t(j));
    const double u = double(r >> 11) * 0x1.0p-53 * cum.back();
    int f = int(std::upper_bound(cum.begin(), cum.end(), u) - cum.begin());
    f = std::min(f, int(weights.size()) - 1);
    while (f > 0 && weights[size_t(f)] == 0.0) --f;
    ++count[size_t(f)];
  }
  for (int f = 0; f < int(weights.size()); ++f) {
    if (count[size_t(f)] > 0) active.push_back({f, double(count[size_t(f)]) / double(flops_per_iter)});
  }
  return active;
}

double compute_num_combinations(const SubsetIndex& ix, const HandSet& h0, const HandSet& h1) {
  const int M = ix.per_hand();
  const int K = h0.k;
  std::vector<double> bins(ix.num_bins(), 0.0);
  double total = 0.0;
  for (int j = 0; j < h1.size(); ++j) {
    const double w = double(h1.weights[size_t(j)]);
    total += w;
    const uint32_t* id = ix.ids(1, j);
    for (int m = 0; m < M; ++m) bins[id[m]] += w;
  }
  double ncomb = 0.0;
  for (int i = 0; i < h0.size(); ++i) {
    double acc = total;
    const uint32_t* id = ix.ids(0, i);
    for (int m = 0; m < M; ++m) acc += (std::popcount(ix.bin_mask(id[m])) & 1 ? -1.0 : 1.0) * bins[id[m]];
    const int32_t sj = ix.same_hand(0, i);
    if (sj >= 0) acc += (K & 1 ? -1.0 : 1.0) * double(h1.weights[size_t(sj)]);
    ncomb += double(h0.weights[size_t(i)]) * acc;
  }
  return ncomb;
}

}  // namespace

std::vector<std::vector<float>> dense_weights_for_classes(Variant v, std::span<const uint32_t> active_classes,
                                                          int num_seats) {
  if (num_seats <= 0) throw std::invalid_argument("dense_weights_for_classes: num_seats must be > 0");
  const PreflopClasses& pc = preflop_classes(v);
  const uint32_t total_cls = pc.count();
  std::vector<uint8_t> allowed(total_cls, 0);
  for (uint32_t c : active_classes) {
    if (c >= total_cls) throw std::invalid_argument("dense_weights_for_classes: class id out of range");
    allowed[c] = 1;
  }
  const uint32_t nh = hand_count(v);
  std::vector<float> single(nh, 0.0f);
  bool any = false;
  for (uint32_t id = 0; id < nh; ++id) {
    if (allowed[pc.of_id(id)]) {
      single[id] = 1.0f;
      any = true;
    }
  }
  if (!any) throw std::invalid_argument("dense_weights_for_classes: active_classes is empty");
  return std::vector<std::vector<float>>(size_t(num_seats), single);
}

struct PloFwTrainer::Impl {
  struct FlopData {
    std::vector<Card> board;
    CardMask mask = 0;
    std::array<HandSet, 2> hands;
    std::array<std::vector<uint32_t>, 2> local_cls;  // [seat][hand_idx] -> active class idx in [0, C)
    std::unique_ptr<SubsetIndex> subsets;
    double num_combinations = 0.0;
    // Lazy / prebuilt all-in showdown state (only populated if tree has preflop all-in / equity-leaf terminals):
    std::vector<std::array<Card, 5>> river_boards;
    size_t est_rank_bytes = 0;
    bool streaming_ranks = false;
    std::unique_ptr<OmahaRiverRanks> ranks;
    std::unique_ptr<OmahaTerminalBackend> allin_offload;
  };

  struct TermRecord {
    enum class Kind : uint8_t { kFold, kAllIn, kPostflop };
    int32_t node = -1;
    Kind kind = Kind::kFold;
    int postflop_root = -1;         // kPostflop: index into roots
    std::array<double, 2> u_fold{}; // kFold: net chips per seat
    std::array<double, 2> offset{}; // kAllIn / kPostflop: fixed[s] + 0.5 * contested_pot
    double half_pot = 0.0;          // kAllIn: 0.5 * contested_pot
  };

  struct RootData {
    int bp_root = -1;
    int32_t pre_node = -1;
    std::array<int, 2> seat{};  // engine player (0=OOP, 1=IP) -> preflop seat
    std::unique_ptr<OmahaTiedTrainer> tied;
  };

  class PolicyView final : public nlhe::PostflopPolicy {
   public:
    PolicyView(const Impl* owner, bool current) : owner_(owner), current_(current) {}
    void row(uint32_t pub_node, uint32_t bucket, double* out) const override {
      if (!owner_->bp) throw std::logic_error("PloFwTrainer::postflop_policy: blueprint has no postflop");
      const auto [r, tmpl_node] = owner_->bp->locate(pub_node);
      if (r < 0 || size_t(r) >= owner_->roots.size())
        throw std::out_of_range("PloFwTrainer::postflop_policy: node out of range");
      const OmahaTiedTrainer& tr = *owner_->roots[size_t(r)].tied;
      const TiedTables& tbl = tr.tables();
      const int k = tbl.actions[tmpl_node];
      const uint32_t nb = tbl.buckets[tmpl_node];
      if (k <= 0 || bucket >= nb) throw std::out_of_range("PloFwTrainer::postflop_policy: bucket/node invalid");
      const std::vector<double>& src = current_ ? tr.regrets() : tr.cumulative();
      const size_t off = tbl.entry(tmpl_node, bucket, 0);
      double sum = 0.0;
      for (int a = 0; a < k; ++a) {
        const double v = src[off + size_t(a)];
        if (v > 0.0) {
          out[a] = v;
          sum += v;
        } else {
          out[a] = 0.0;
        }
      }
      if (sum > 0.0) {
        for (int a = 0; a < k; ++a) out[a] /= sum;
      } else {
        for (int a = 0; a < k; ++a) out[a] = 1.0 / double(k);
      }
    }

   private:
    const Impl* owner_ = nullptr;
    bool current_ = false;
  };

  const rules::PreflopTree* tree = nullptr;
  GameSettings settings;
  PloFwOptions opts;
  bool has_offload = false;
  OmahaOffload offload_cfg;
  const nlhe::Blueprint* bp = nullptr;
  const PreflopClasses* classes = nullptr;
  int K = 4;
  bool exactly_two = true;
  double chip_unit = 1.0;
  double allin_runout_denom = 820.0;  // C(49 - 2*K, 2)

  // Active preflop class compression: active_classes[ci] in [0, total_classes).
  uint32_t total_cls = 0;
  std::vector<uint32_t> active_cls;
  std::vector<int32_t> local_of_cls;  // [total_cls] -> ci or -1
  size_t C = 0;

  // Preflop tree indexing.
  size_t num_nodes = 0;
  size_t total_edges = 0;
  size_t total_actions = 0;
  std::vector<std::array<int32_t, 2>> last_edge;  // [node][seat] -> edge idx or -1
  std::vector<TermRecord> terms;
  std::vector<int32_t> term_of_node;  // [node] -> index into terms or -1
  bool has_allin_terms = false;

  // Preflop CFR tables over active classes (decision d, class ci, action a):
  // index = action_offset(d) * C + ci * k + a.
  std::vector<double> sigma, regret, avg;
  int64_t iter = 0;

  // Flops & postflop roots.
  std::vector<FlopData> flops;
  std::vector<double> flop_w;  // normalized weights
  std::vector<RootData> roots;
  int resident_cap = 0;
  size_t per_flop_allin_rank_budget = 0;
  uint64_t allin_lru_clock = 0;
  std::vector<uint64_t> allin_last_used;
  std::unique_ptr<ThreadPool> pool;
  std::vector<TerminalScratch> wk_scratch;

  // Scratch buffers for preflop traversal & terminal coupling.
  std::vector<double> edge_reach_buf;  // total_edges * C
  std::vector<double> tcfv_buf;        // terms.size() * C
  std::vector<double> val_buf;         // num_nodes * C
  std::vector<double> br_buf;          // num_nodes * C
  std::vector<float> hand_reach_opp;
  std::vector<float> hand_reach_own;
  std::vector<float> hand_out_tmp;
  std::vector<std::vector<double>> allin_chunk_out;  // kAllinChunks x max_hands
  std::vector<double> class_acc;                     // C
  std::vector<double> compat_acc;                    // C

  PloFwStats stats;
  PolicyView avg_policy_view;
  PolicyView cur_policy_view;

  Impl(const rules::PreflopTree& pre_tree, GameSettings gs_set, PloFwOptions o)
      : tree(&pre_tree),
        settings(std::move(gs_set)),
        opts(std::move(o)),
        avg_policy_view(this, false),
        cur_policy_view(this, true) {
    const auto t_build = Clock::now();
    auto bad = [](const std::string& msg) { throw std::invalid_argument("PloFwTrainer: " + msg); };

    if (tree->seats() != 2) bad("heads-up preflop trees only");
    const GameVariant& gv = settings.variant;
    K = gv.hole_cards;
    exactly_two = gv.exactly_two;
    if (K != gs::hole_cards(gv.variant) || gv.preflop_classes != preflop_class_count(gv.variant))
      bad("inconsistent GameVariant");
    if (tree->spot().variant != variant_name(gv.variant))
      bad("preflop tree variant does not match GameSettings::variant");
    if (settings.rake.rate > 0.0) bad("raked blueprints are not supported");
    if (bool(settings.blueprint) != bool(settings.buckets))
      bad("blueprint and buckets must either both be set or both be null");
    if (settings.flops.empty()) bad("settings.flops must be non-empty");
    if (opts.flops_per_iteration < 0 || opts.resident < 0) bad("flops_per_iteration and resident must be >= 0");
    if (opts.offload && opts.offload->terminals) {
      has_offload = true;
      offload_cfg = *opts.offload;
    }

    if (settings.blueprint && !settings.blueprint->empty()) {
      bp = settings.blueprint.get();
      if (bp->preflop_nodes() != uint32_t(tree->size())) bad("blueprint does not match preflop tree");
      if (bp->has_multiway()) bad("three-way postflop roots are not supported");
      if (settings.buckets->hole_cards() != K) bad("bucketing hole_cards mismatch");
    }

    classes = &preflop_classes(gv.variant);
    total_cls = classes->count();
    chip_unit = double(tree->spot().chip_unit);
    const int rem_cards = kNumCards - 3 - 2 * K;
    if (rem_cards < 2) bad("not enough remaining cards for turn+river runout");
    allin_runout_denom = double(rem_cards * (rem_cards - 1) / 2);

    // Validate weights if supplied.
    const uint32_t total_hands = hand_count(gv.variant);
    if (!settings.weights.empty()) {
      if (settings.weights.size() != 2) bad("weights must have 2 entries for heads-up");
      for (int s = 0; s < 2; ++s) {
        if (settings.weights[size_t(s)].size() != total_hands) bad("weights size mismatch for variant");
        for (float w : settings.weights[size_t(s)])
          if (!(w >= 0.f) || !std::isfinite(w)) bad("weights must be finite and >= 0");
      }
    }

    // Build active preflop class set.
    local_of_cls.assign(total_cls, -1);
    std::vector<uint8_t> cls_allowed(total_cls, 0);
    if (opts.active_classes.empty()) {
      if (settings.weights.empty()) {
        std::fill(cls_allowed.begin(), cls_allowed.end(), 1);
      } else {
        for (int s = 0; s < 2; ++s) {
          const auto& w = settings.weights[size_t(s)];
          for (uint32_t id = 0; id < total_hands; ++id) {
            if (w[id] > 0.f) cls_allowed[classes->of_id(id)] = 1;
          }
        }
      }
    } else {
      for (uint32_t c : opts.active_classes) {
        if (c >= total_cls) bad("active_classes contains out-of-range class id");
        cls_allowed[c] = 1;
      }
    }
    for (uint32_t c = 0; c < total_cls; ++c) {
      if (cls_allowed[c]) {
        local_of_cls[c] = int32_t(active_cls.size());
        active_cls.push_back(c);
      }
    }
    C = active_cls.size();
    if (C == 0) bad("no active preflop classes");

    // Thread pool.
    const int req_threads = opts.threads > 0 ? opts.threads : default_thread_count();
    ThreadPoolOptions po;
    po.num_threads = std::max(1, req_threads);
    po.qos = opts.qos;
    pool = std::make_unique<ThreadPool>(po);
    wk_scratch.resize(size_t(pool->num_threads()));

    // Normalize flop weights & validate flops.
    double wsum = 0.0;
    for (const auto& f : settings.flops) {
      for (Card c : f.cards)
        if (c >= kNumCards) bad("flop card out of range");
      const CardMask fm = card_bit(f.cards[0]) | card_bit(f.cards[1]) | card_bit(f.cards[2]);
      if (std::popcount(fm) != 3) bad("flop has repeated cards");
      if (!(f.weight > 0.0) || !std::isfinite(f.weight)) bad("flop weights must be positive and finite");
      wsum += f.weight;
    }
    flop_w.reserve(settings.flops.size());
    for (const auto& f : settings.flops) flop_w.push_back(f.weight / wsum);

    // Analyze preflop tree topology & terminals.
    num_nodes = tree->size();
    last_edge.assign(num_nodes, {-1, -1});
    term_of_node.assign(num_nodes, -1);
    const auto dead = tree->dead();
    total_edges = 0;
    for (int32_t id = 0; id < int32_t(num_nodes); ++id) {
      const rules::Node& nd = tree->node(id);
      if (nd.kind == rules::NodeKind::kDecision) {
        total_edges = std::max(total_edges, size_t(nd.first_edge + nd.num_edges));
        const auto edges = tree->edges(id);
        for (size_t a = 0; a < edges.size(); ++a) {
          const int32_t ch = edges[a].child;
          last_edge[size_t(ch)] = last_edge[size_t(id)];
          last_edge[size_t(ch)][size_t(nd.actor)] = int32_t(nd.first_edge + int32_t(a));
        }
        continue;
      }

      TermRecord tr;
      tr.node = id;
      const auto commit = tree->commit(id);
      const std::array<double, 2> paid = {double(commit[0] + dead[0]), double(commit[1] + dead[1])};

      if (bp && bp->root_of_pre(id) >= 0) {
        const int r_idx = bp->root_of_pre(id);
        const nlhe::PostflopRoot& pr = bp->root(r_idx);
        if (pr.players != 2) bad("non-HU postflop root");
        const ActionTree& at = bp->tree_of(r_idx);
        if (at.config().raked()) bad("raked postflop template not supported");
        const double pot = double(pr.pot);
        const double eng_pot = double(at.config().starting_pot) * chip_unit;
        if (std::fabs(eng_pot - pot) > 1e-6 * std::max(1.0, pot))
          bad("postflop template starting pot disagrees with preflop pot");
        tr.kind = TermRecord::Kind::kPostflop;
        tr.postflop_root = r_idx;
        for (int s = 0; s < 2; ++s) tr.offset[size_t(s)] = -paid[size_t(s)] + 0.5 * pot;
      } else {
        PotInput pin;
        pin.num_seats = 2;
        for (int s = 0; s < 2; ++s) {
          pin.committed[size_t(s)] = commit[size_t(s)];
          pin.dead[size_t(s)] = dead[size_t(s)];
        }
        pin.folded = SeatMask(~uint32_t(nd.live_mask) & 3u);
        pin.saw_flop = nd.kind != rules::NodeKind::kFold;
        pin.players_saw_flop = pin.saw_flop ? std::popcount(uint32_t(nd.live_mask)) : 0;
        pin.odd_chip_unit = tree->spot().chip_unit;
        const Pots pots = build_pots(pin);

        if (nd.kind == rules::NodeKind::kFold) {
          tr.kind = TermRecord::Kind::kFold;
          for (int s = 0; s < 2; ++s) {
            const bool live = ((nd.live_mask >> s) & 1) != 0;
            const double won = double(pots.returned[size_t(s)]) + (live ? double(pots.total) : 0.0);
            tr.u_fold[size_t(s)] = won - paid[size_t(s)];
          }
        } else {
          tr.kind = TermRecord::Kind::kAllIn;
          has_allin_terms = true;
          const double contested = pots.count > 0 ? double(pots.pots[0].amount) : 0.0;
          tr.half_pot = 0.5 * contested;
          for (int s = 0; s < 2; ++s) {
            tr.offset[size_t(s)] = double(pots.returned[size_t(s)]) - paid[size_t(s)] + 0.5 * contested;
          }
        }
      }
      term_of_node[size_t(id)] = int32_t(terms.size());
      terms.push_back(tr);
    }

    // Allocate preflop CFR tables.
    const auto& decs = tree->decision_nodes();
    total_actions = decs.empty() ? 0 : size_t(tree->action_offset(int32_t(decs.size())));
    const size_t prof_len = total_actions * C;
    sigma.assign(prof_len, 0.0);
    regret.assign(prof_len, 0.0);
    avg.assign(prof_len, 0.0);
    for (size_t d = 0; d < decs.size(); ++d) {
      const size_t k = tree->node(decs[d]).num_edges;
      const size_t base = size_t(tree->action_offset(int32_t(d))) * C;
      const double u = 1.0 / double(k);
      std::fill(sigma.begin() + ptrdiff_t(base), sigma.begin() + ptrdiff_t(base + C * k), u);
    }

    // Compute resident cap and per-consumer / per-flop rank & bucket budgets so multi-flop trainers stay
    // within opts.max_rank_table_bytes and opts.max_bucket_cache_bytes across all simultaneously resident flops.
    const int num_f = int(settings.flops.size());
    resident_cap = opts.resident > 0 ? std::min(opts.resident, num_f) : num_f;
    const size_t n_roots = bp ? bp->roots().size() : 0;
    const size_t rank_consumers = (has_allin_terms ? size_t(1) : size_t(0)) + n_roots;
    const size_t per_consumer_rank_budget =
        rank_consumers > 0 ? (opts.max_rank_table_bytes / rank_consumers) : opts.max_rank_table_bytes;
    per_flop_allin_rank_budget = per_consumer_rank_budget / size_t(resident_cap);
    allin_last_used.assign(size_t(num_f), 0);

    // Build per-flop HandSets, SubsetIndex, and (if needed) all-in river boards & ranks.
    const HandSpace space(K);
    flops.resize(settings.flops.size());
    size_t max_h = 0;
    for (size_t fi = 0; fi < settings.flops.size(); ++fi) {
      FlopData& fd = flops[fi];
      const auto& f = settings.flops[fi];
      fd.board.assign(f.cards.begin(), f.cards.end());
      fd.mask = mask_of(fd.board);

      for (int s = 0; s < 2; ++s) {
        std::vector<HoleCards> hcards;
        std::vector<float> hw;
        const bool has_w = !settings.weights.empty();
        space.for_each_live(fd.mask, [&](HandIndex hid, const HoleCards& hc) {
          const uint32_t cls = classes->of_id(hid);
          if (local_of_cls[cls] < 0) return;
          const float w = has_w ? settings.weights[size_t(s)][hid] : 1.0f;
          if (!(w > 0.f)) return;
          hcards.push_back(hc);
          hw.push_back(w);
        });
        if (hcards.empty()) bad("empty live hand set on flop " + std::to_string(fi));
        fd.hands[size_t(s)] = make_hand_set(K, hcards, hw);
        fd.local_cls[size_t(s)].resize(size_t(fd.hands[size_t(s)].size()));
        for (int i = 0; i < fd.hands[size_t(s)].size(); ++i) {
          fd.local_cls[size_t(s)][size_t(i)] = uint32_t(local_of_cls[classes->of_id(fd.hands[size_t(s)].ids[size_t(i)])]);
        }
        max_h = std::max(max_h, size_t(fd.hands[size_t(s)].size()));
      }

      fd.subsets = std::make_unique<SubsetIndex>(fd.hands[0], fd.hands[1], /*with_ids16=*/opts.batch_terminals);
      fd.num_combinations = compute_num_combinations(*fd.subsets, fd.hands[0], fd.hands[1]);
      if (!(fd.num_combinations > 0.0)) bad("no compatible hand pair on flop " + std::to_string(fi));

      if (has_allin_terms) {
        std::vector<Card> rest;
        rest.reserve(kNumCards - 3);
        for (Card c = 0; c < kNumCards; ++c) {
          if (!(fd.mask & card_bit(c))) rest.push_back(c);
        }
        fd.river_boards.reserve(rest.size() * (rest.size() - 1) / 2);
        for (size_t i = 0; i < rest.size(); ++i) {
          for (size_t j = i + 1; j < rest.size(); ++j) {
            fd.river_boards.push_back({f.cards[0], f.cards[1], f.cards[2], rest[i], rest[j]});
          }
        }
        const size_t per_b = size_t(fd.hands[0].size()) + size_t(fd.hands[1].size()) + 528;
        fd.est_rank_bytes = fd.river_boards.size() * per_b;
        fd.streaming_ranks = (fd.est_rank_bytes > per_flop_allin_rank_budget);
        if (opts.resident <= 0 && !fd.streaming_ranks) {
          acquire_allin(int(fi), /*count_build_time=*/false);
        }
      }
    }

    // Build postflop OmahaTiedTrainer per blueprint root.
    if (bp) {
      const std::shared_ptr<const CardBucketing> buckets_ptr = settings.buckets;
      const std::array<uint32_t, kNumStreets> nb = {buckets_ptr->buckets(0), buckets_ptr->buckets(1),
                                                    buckets_ptr->buckets(2)};
      OmahaBucketFn bfn = [buckets_ptr](Street st, std::span<const Card> b, const HandSet& hs, uint32_t* out) {
        const int slot = street_index(st);
        CardBucketing::BoardState bs;
        buckets_ptr->prepare(slot, b.data(), bs);
        const CardMask bm = mask_of(b);
        for (int i = 0; i < hs.size(); ++i) {
          out[i] = (hs.masks[size_t(i)] & bm) ? kNoTiedBucket : buckets_ptr->bucket(slot, hs.cards[size_t(i)], bs);
        }
      };

      OmahaTiedOptions to;
      to.dcfr = opts.dcfr;
      to.average_mode = opts.postflop_avg;
      to.num_threads = pool->num_threads();
      to.qos = opts.qos;
      to.batch_terminals = opts.batch_terminals;
      if (has_offload) {
        to.terminals = offload_cfg.terminals;
        to.offload_boards = offload_cfg.offload_boards;
      }
      to.max_rank_table_bytes = per_consumer_rank_budget;
      to.max_bucket_cache_bytes = n_roots > 0 ? (opts.max_bucket_cache_bytes / n_roots) : opts.max_bucket_cache_bytes;
      to.flops_per_iteration = opts.flops_per_iteration;
      to.resident = opts.resident;
      to.seed = opts.seed;

      roots.resize(bp->roots().size());
      for (size_t r = 0; r < bp->roots().size(); ++r) {
        const nlhe::PostflopRoot& pr = bp->root(int(r));
        RootData& rd = roots[r];
        rd.bp_root = int(r);
        rd.pre_node = pr.pre;
        rd.seat = {int(pr.seat[0]), int(pr.seat[1])};
        OmahaTiedTrainer::MemberFactory make_member = [this, s0 = rd.seat[0], s1 = rd.seat[1]](int m) {
          const FlopData& fd = flops[size_t(m)];
          return OmahaTiedTrainer::MemberSpec{fd.board, {fd.hands[size_t(s0)], fd.hands[size_t(s1)]}, flop_w[size_t(m)]};
        };
        rd.tied = std::make_unique<OmahaTiedTrainer>(bp->tree_of(int(r)), gv.variant, flop_w, std::move(make_member),
                                                     nb, bfn, to);
      }
    }

    // Reserve scratch buffers.
    edge_reach_buf.assign(total_edges * C, 0.0);
    tcfv_buf.assign(terms.size() * C, 0.0);
    val_buf.assign(num_nodes * C, 0.0);
    br_buf.assign(num_nodes * C, 0.0);
    hand_reach_opp.resize(max_h);
    hand_reach_own.resize(max_h);
    hand_out_tmp.resize(max_h);
    allin_chunk_out.resize(kAllinChunks);
    for (auto& v : allin_chunk_out) v.resize(max_h);
    class_acc.resize(C);
    compat_acc.resize(C);

    stats.build_s = seconds_since(t_build);
  }

  void compute_edge_reach(const std::vector<double>& prof) {
    for (int32_t id = 0; id < int32_t(num_nodes); ++id) {
      const rules::Node& nd = tree->node(id);
      if (nd.kind != rules::NodeKind::kDecision) continue;
      const int s = nd.actor;
      const int32_t prev = last_edge[size_t(id)][size_t(s)];
      const size_t k = nd.num_edges;
      const size_t pbase = size_t(tree->action_offset(nd.decision)) * C;
      for (size_t ci = 0; ci < C; ++ci) {
        const double pr = prev < 0 ? 1.0 : edge_reach_buf[size_t(prev) * C + ci];
        const double* row = prof.data() + pbase + ci * k;
        for (size_t a = 0; a < k; ++a) {
          edge_reach_buf[size_t(nd.first_edge + int32_t(a)) * C + ci] = pr * row[a];
        }
      }
    }
  }

  // Computes weighted card-removal compatibility mass per active class for seat `s` on flop `m`:
  //   out[c] += wt * (1 / N_m) * sum_{i in c, j disjoint from i} w_s[i] * opp_reach[j]
  void add_compat_mass(const FlopData& fd, int s, const float* opp_reach_f, double wt, std::vector<double>& out_cls) {
    const int opp = 1 - s;
    const HandSet& hs = fd.hands[size_t(s)];
    const HandSet& ho = fd.hands[size_t(opp)];
    const int ns = hs.size();
    k_fold(*fd.subsets, hs, ho, s, fd.mask, opp_reach_f, 1.0 / fd.num_combinations, hand_out_tmp.data(), wk_scratch[0]);
    const auto& lcls = fd.local_cls[size_t(s)];
    for (int i = 0; i < ns; ++i) {
      out_cls[lcls[size_t(i)]] += wt * double(hs.weights[size_t(i)]) * double(hand_out_tmp[size_t(i)]);
    }
  }

  void acquire_allin(int m, bool count_build_time = true) {
    FlopData& fd = flops[size_t(m)];
    if (fd.streaming_ranks) return;
    if (!fd.ranks) {
      int count = 0;
      int victim = -1;
      uint64_t oldest = UINT64_MAX;
      for (int i = 0; i < int(flops.size()); ++i) {
        if (!flops[size_t(i)].ranks) continue;
        ++count;
        if (allin_last_used[size_t(i)] < oldest) {
          oldest = allin_last_used[size_t(i)];
          victim = i;
        }
      }
      if (count >= resident_cap && victim >= 0) {
        flops[size_t(victim)].allin_offload.reset();
        flops[size_t(victim)].ranks.reset();
      }
      const auto tb = Clock::now();
      fd.ranks =
          std::make_unique<OmahaRiverRanks>(exactly_two, fd.hands[0], fd.hands[1], fd.river_boards, pool.get());
      if (has_offload) {
        OmahaTerminalSetup setup;
        setup.hands[0] = &fd.hands[0];
        setup.hands[1] = &fd.hands[1];
        setup.subsets = fd.subsets.get();
        setup.ranks = fd.ranks.get();
        setup.pool = pool.get();
        fd.allin_offload = offload_cfg.terminals(setup);
      }
      if (count_build_time) stats.build_s += seconds_since(tb);
    }
    allin_last_used[size_t(m)] = ++allin_lru_clock;
  }

  // Evaluates exact all-in showdown difference (win - lose) * half_pot averaged over all 1,176 river boards
  // on flop `fd` for seat `s`. Uses fixed 16-chunk reduction (bitwise thread-count deterministic) or PL4g offload.
  void add_allin_showdown(const FlopData& fd, int s, const float* opp_reach_f, double half_pot, double wt,
                          std::vector<double>& out_cls) {
    const auto t0 = Clock::now();
    const int opp = 1 - s;
    const HandSet& hs = fd.hands[size_t(s)];
    const HandSet& ho = fd.hands[size_t(opp)];
    const int ns = hs.size();
    const int no = ho.size();
    const int nb = int(fd.river_boards.size());
    const double payoff_per_board = half_pot / (fd.num_combinations * allin_runout_denom);

    if (fd.allin_offload) {
      const int batch_b = std::max(1, offload_cfg.offload_boards);
      float* R = fd.allin_offload->host_rows(0, size_t(no));
      std::copy_n(opp_reach_f, size_t(no), R);
      float* T = fd.allin_offload->host_rows(1, size_t(batch_b) * size_t(ns));
      std::vector<OmahaTerminalTask> tasks;
      tasks.reserve(size_t(batch_b));
      std::vector<double> sum_h(size_t(ns), 0.0);
      for (int b0 = 0; b0 < nb; b0 += batch_b) {
        const int b1 = std::min(nb, b0 + batch_b);
        tasks.clear();
        for (int b = b0; b < b1; ++b) {
          OmahaTerminalTask tk;
          tk.reach_off = 0;
          tk.out_off = uint64_t(b - b0) * uint64_t(ns);
          tk.board = fd.ranks->board_mask(b);
          tk.payoff = payoff_per_board;
          tk.rake_pay = 0.0;
          tk.kind = kOmahaShowdown;
          tk.river = uint32_t(b);
          tasks.push_back(tk);
        }
        fd.allin_offload->evaluate(s, R, size_t(no), T, size_t(b1 - b0) * size_t(ns), tasks);
        ++stats.offload_calls;
        for (int b = 0; b < b1 - b0; ++b) {
          const float* row = T + size_t(b) * size_t(ns);
          for (int i = 0; i < ns; ++i) sum_h[size_t(i)] += double(row[i]);
        }
      }
      const auto& lcls = fd.local_cls[size_t(s)];
      for (int i = 0; i < ns; ++i) {
        out_cls[lcls[size_t(i)]] += wt * double(hs.weights[size_t(i)]) * sum_h[size_t(i)];
      }
      stats.allin_s += seconds_since(t0);
      return;
    }

    // CPU fixed 16-chunk deterministic reduction across the 1,176 river boards.
    const int nchunks = std::min(kAllinChunks, nb);
    auto run_chunk = [&](size_t ci, int wi) {
      auto& acc = allin_chunk_out[ci];
      std::fill_n(acc.data(), size_t(ns), 0.0);
      const int b0 = int((ci * size_t(nb)) / size_t(nchunks));
      const int b1 = int(((ci + 1) * size_t(nb)) / size_t(nchunks));
      std::vector<float> tmp(size_t(ns), 0.f);
      TerminalScratch& scr = wk_scratch[size_t(wi)];
      std::unique_ptr<OmahaRiverRanks> local_rk;
      if (fd.streaming_ranks && b0 < b1) {
        local_rk = std::make_unique<OmahaRiverRanks>(exactly_two, fd.hands[0], fd.hands[1],
                                                     std::vector<std::array<Card, 5>>{fd.river_boards[size_t(b0)]},
                                                     nullptr);
      }
      for (int b = b0; b < b1; ++b) {
        if (fd.streaming_ranks) {
          if (b > b0) local_rk->reset_board(0, exactly_two, fd.hands[0], fd.hands[1], fd.river_boards[size_t(b)]);
          k_showdown(*fd.subsets, *local_rk, s, 0, opp_reach_f, payoff_per_board, 0.0, tmp.data(), scr);
        } else {
          k_showdown(*fd.subsets, *fd.ranks, s, b, opp_reach_f, payoff_per_board, 0.0, tmp.data(), scr);
        }
        for (int i = 0; i < ns; ++i) acc[size_t(i)] += double(tmp[size_t(i)]);
      }
    };

    if (pool->num_threads() > 1 && nchunks > 1) {
      pool->parallel_for(0, size_t(nchunks), 1, run_chunk);
    } else {
      for (size_t ci = 0; ci < size_t(nchunks); ++ci) run_chunk(ci, 0);
    }

    const auto& lcls = fd.local_cls[size_t(s)];
    for (int i = 0; i < ns; ++i) {
      double s_i = 0.0;
      for (int ci = 0; ci < nchunks; ++ci) s_i += allin_chunk_out[size_t(ci)][size_t(i)];
      out_cls[lcls[size_t(i)]] += wt * double(hs.weights[size_t(i)]) * s_i;
    }
    stats.allin_s += seconds_since(t0);
  }

  void fill_hand_reach(const FlopData& fd, int seat, const double* cls_reach, std::vector<float>& out,
                       bool& any_positive) {
    const HandSet& h = fd.hands[size_t(seat)];
    const auto& lcls = fd.local_cls[size_t(seat)];
    const int n = h.size();
    out.resize(size_t(n));
    any_positive = false;
    if (cls_reach) {
      for (int i = 0; i < n; ++i) {
        const float v = float(double(h.weights[size_t(i)]) * cls_reach[lcls[size_t(i)]]);
        out[size_t(i)] = v;
        if (v > 0.f) any_positive = true;
      }
    } else {
      for (int i = 0; i < n; ++i) {
        const float v = h.weights[size_t(i)];
        out[size_t(i)] = v;
        if (v > 0.f) any_positive = true;
      }
    }
  }

  void compute_terminal_rows(int s, const std::vector<double>& prof, bool train, bool use_average_postflop,
                             const std::vector<std::pair<int, double>>& active_flops) {
    const auto t_pre = Clock::now();
    compute_edge_reach(prof);
    std::fill(tcfv_buf.begin(), tcfv_buf.end(), 0.0);
    const int opp = 1 - s;
    stats.preflop_s += seconds_since(t_pre);

    for (size_t ti = 0; ti < terms.size(); ++ti) {
      const TermRecord& tr = terms[ti];
      const int32_t e_opp = last_edge[size_t(tr.node)][size_t(opp)];
      const int32_t e_own = last_edge[size_t(tr.node)][size_t(s)];
      const double* opp_cls = e_opp < 0 ? nullptr : edge_reach_buf.data() + size_t(e_opp) * C;
      const double* own_cls = e_own < 0 ? nullptr : edge_reach_buf.data() + size_t(e_own) * C;
      double* dst = tcfv_buf.data() + ti * C;

      // Check if opponent reach is entirely zero.
      bool any_opp_cls = (opp_cls == nullptr);
      if (opp_cls) {
        for (size_t ci = 0; ci < C; ++ci) {
          if (opp_cls[ci] > 0.0) {
            any_opp_cls = true;
            break;
          }
        }
      }

      if (tr.kind == TermRecord::Kind::kFold) {
        if (!any_opp_cls) continue;
        const auto tf0 = Clock::now();
        std::fill(compat_acc.begin(), compat_acc.end(), 0.0);
        for (const auto& [m, wt] : active_flops) {
          const FlopData& fd = flops[size_t(m)];
          bool any_h = false;
          fill_hand_reach(fd, opp, opp_cls, hand_reach_opp, any_h);
          if (!any_h) continue;
          add_compat_mass(fd, s, hand_reach_opp.data(), wt, compat_acc);
        }
        const double u = tr.u_fold[size_t(s)];
        for (size_t ci = 0; ci < C; ++ci) dst[ci] = u * compat_acc[ci];
        stats.preflop_s += seconds_since(tf0);
      } else if (tr.kind == TermRecord::Kind::kAllIn) {
        if (!any_opp_cls) continue;
        std::fill(compat_acc.begin(), compat_acc.end(), 0.0);
        std::fill(class_acc.begin(), class_acc.end(), 0.0);
        for (const auto& [m, wt] : active_flops) {
          const FlopData& fd = flops[size_t(m)];
          bool any_h = false;
          fill_hand_reach(fd, opp, opp_cls, hand_reach_opp, any_h);
          if (!any_h) continue;
          add_compat_mass(fd, s, hand_reach_opp.data(), wt, compat_acc);
          if (tr.half_pot != 0.0) {
            acquire_allin(m);
            add_allin_showdown(fd, s, hand_reach_opp.data(), tr.half_pot, wt, class_acc);
          }
        }
        const double off = tr.offset[size_t(s)];
        for (size_t ci = 0; ci < C; ++ci) dst[ci] = class_acc[ci] + off * compat_acc[ci];
      } else {
        // Postflop root coupled to OmahaTiedTrainer.
        const auto tp0 = Clock::now();
        RootData& rd = roots[size_t(tr.postflop_root)];
        const int eng_p = (rd.seat[0] == s) ? 0 : 1;
        const int eng_q = 1 - eng_p;

        std::fill(class_acc.begin(), class_acc.end(), 0.0);
        std::fill(compat_acc.begin(), compat_acc.end(), 0.0);
        const double off = tr.offset[size_t(s)];

        OmahaTiedTrainer::Hooks hooks;
        if (!any_opp_cls) {
          hooks.skip = [this](int) {
            ++stats.skipped_roots;
            return true;
          };
        }
        hooks.before = [this, s, opp, eng_p, eng_q, opp_cls, own_cls, off](
                           int m, std::function<void(int, std::span<const float>)> set_reach) {
          const FlopData& fd = flops[size_t(m)];
          bool any_h = false;
          fill_hand_reach(fd, opp, opp_cls, hand_reach_opp, any_h);
          if (!any_h) {
            ++stats.skipped_roots;
            return false;
          }
          set_reach(eng_q, hand_reach_opp);
          if (opts.postflop_avg == TiedAverageMode::kReachWeighted) {
            bool dummy = false;
            fill_hand_reach(fd, s, own_cls, hand_reach_own, dummy);
            set_reach(eng_p, hand_reach_own);
          }
          (void)off;
          return true;
        };
        hooks.after = [this, s, off](int m, double wt, std::span<const float> cfv) {
          const FlopData& fd = flops[size_t(m)];
          const HandSet& hs = fd.hands[size_t(s)];
          const auto& lcls = fd.local_cls[size_t(s)];
          for (int i = 0; i < hs.size(); ++i) {
            class_acc[lcls[size_t(i)]] += wt * chip_unit * double(hs.weights[size_t(i)]) * double(cfv[size_t(i)]);
          }
          if (off != 0.0) add_compat_mass(fd, s, hand_reach_opp.data(), wt, compat_acc);
        };

        if (train) {
          rd.tied->train_player(eng_p, hooks);
        } else {
          rd.tied->evaluate_player(eng_p, hooks, use_average_postflop);
        }
        for (size_t ci = 0; ci < C; ++ci) dst[ci] = class_acc[ci] + off * compat_acc[ci];
        stats.postflop_s += seconds_since(tp0);
      }
    }
  }

  void seat_values(int s, const std::vector<double>& prof, bool compute_br) {
    std::fill(val_buf.begin(), val_buf.end(), 0.0);
    if (compute_br) std::fill(br_buf.begin(), br_buf.end(), 0.0);

    for (int32_t id = int32_t(num_nodes) - 1; id >= 0; --id) {
      const rules::Node& nd = tree->node(id);
      double* v = val_buf.data() + size_t(id) * C;
      double* b = compute_br ? (br_buf.data() + size_t(id) * C) : nullptr;
      if (nd.kind != rules::NodeKind::kDecision) {
        const double* src = tcfv_buf.data() + size_t(term_of_node[size_t(id)]) * C;
        std::copy_n(src, C, v);
        if (b) std::copy_n(src, C, b);
        continue;
      }
      const auto edges = tree->edges(id);
      const size_t k = edges.size();
      if (nd.actor == s) {
        const double* row = prof.data() + size_t(tree->action_offset(nd.decision)) * C;
        for (size_t ci = 0; ci < C; ++ci) {
          double sum = 0.0;
          double best = -1e300;
          for (size_t a = 0; a < k; ++a) {
            const double cv = val_buf[size_t(edges[a].child) * C + ci];
            sum += row[ci * k + a] * cv;
            if (b) {
              const double cb = br_buf[size_t(edges[a].child) * C + ci];
              if (cb > best) best = cb;
            }
          }
          v[ci] = sum;
          if (b) b[ci] = best;
        }
      } else {
        for (size_t a = 0; a < k; ++a) {
          const double* cv = val_buf.data() + size_t(edges[a].child) * C;
          for (size_t ci = 0; ci < C; ++ci) v[ci] += cv[ci];
          if (b) {
            const double* cb = br_buf.data() + size_t(edges[a].child) * C;
            for (size_t ci = 0; ci < C; ++ci) b[ci] += cb[ci];
          }
        }
      }
    }
  }

  void step() {
    const auto t_step = Clock::now();
    const uint32_t it_idx = uint32_t(iter);
    const double t = double(iter + 1);
    const double ta = std::pow(t, opts.dcfr.alpha);
    const double tb = std::pow(t, opts.dcfr.beta);
    const double pos_disc = ta / (ta + 1.0);
    const double neg_disc = tb / (tb + 1.0);
    const double avg_w = opts.postflop_avg == TiedAverageMode::kLinear
                             ? t
                             : (opts.postflop_avg == TiedAverageMode::kLegacyUnweighted ? 1.0
                                                                                        : std::pow(t, opts.dcfr.gamma));

    const auto active_flops = pick_active_flops(flop_w, opts.flops_per_iteration, opts.seed, it_idx);
    for (auto& rd : roots) rd.tied->begin_iteration();

    const auto& decs = tree->decision_nodes();
    for (int s = 0; s < 2; ++s) {
      compute_terminal_rows(s, sigma, /*train=*/true, /*use_average_postflop=*/false, active_flops);
      const auto t_upd = Clock::now();
      seat_values(s, sigma, /*compute_br=*/false);
      for (size_t d = 0; d < decs.size(); ++d) {
        const int32_t id = decs[d];
        const rules::Node& nd = tree->node(id);
        if (nd.actor != s) continue;
        const auto edges = tree->edges(id);
        const size_t k = edges.size();
        const size_t base = size_t(tree->action_offset(int32_t(d))) * C;
        const int32_t prev = last_edge[size_t(id)][size_t(s)];
        for (size_t ci = 0; ci < C; ++ci) {
          const double own = prev < 0 ? 1.0 : edge_reach_buf[size_t(prev) * C + ci];
          const double vn = val_buf[size_t(id) * C + ci];
          double* r = regret.data() + base + ci * k;
          double* sg = sigma.data() + base + ci * k;
          double* av = avg.data() + base + ci * k;
          double pos = 0.0;
          for (size_t a = 0; a < k; ++a) {
            av[a] += avg_w * own * sg[a];
            const double inst = val_buf[size_t(edges[a].child) * C + ci] - vn;
            r[a] += inst;
            r[a] *= (r[a] > 0.0 ? pos_disc : neg_disc);
            if (r[a] > 0.0) pos += r[a];
          }
          for (size_t a = 0; a < k; ++a) sg[a] = pos > 0.0 ? std::max(r[a], 0.0) / pos : 1.0 / double(k);
        }
      }
      stats.preflop_s += seconds_since(t_upd);
    }

    for (auto& rd : roots) rd.tied->end_iteration();
    ++iter;
    stats.total_s += seconds_since(t_step);
    uint64_t mtrav = 0;
    for (const auto& rd : roots) mtrav += rd.tied->stats().member_traversals;
    stats.member_traversals = mtrav;
  }

  std::vector<double> normalized_active_average() const {
    std::vector<double> out(avg.size(), 0.0);
    const auto& decs = tree->decision_nodes();
    for (size_t d = 0; d < decs.size(); ++d) {
      const size_t k = tree->node(decs[d]).num_edges;
      const size_t base = size_t(tree->action_offset(int32_t(d))) * C;
      for (size_t ci = 0; ci < C; ++ci) {
        double sum = 0.0;
        for (size_t a = 0; a < k; ++a) sum += avg[base + ci * k + a];
        for (size_t a = 0; a < k; ++a) {
          out[base + ci * k + a] = sum > 0.0 ? (avg[base + ci * k + a] / sum) : (1.0 / double(k));
        }
      }
    }
    return out;
  }

  Profile expand_to_full_profile(const std::vector<double>& active_prof) const {
    const auto& decs = tree->decision_nodes();
    Profile full(total_actions * size_t(total_cls), 0.0);
    for (size_t d = 0; d < decs.size(); ++d) {
      const size_t k = tree->node(decs[d]).num_edges;
      const size_t fbase = size_t(tree->action_offset(int32_t(d))) * size_t(total_cls);
      const size_t abase = size_t(tree->action_offset(int32_t(d))) * C;
      const double u = 1.0 / double(k);
      std::fill(full.begin() + ptrdiff_t(fbase), full.begin() + ptrdiff_t(fbase + size_t(total_cls) * k), u);
      for (size_t ci = 0; ci < C; ++ci) {
        const size_t gc = size_t(active_cls[ci]);
        std::copy_n(active_prof.data() + abase + ci * k, k, full.data() + fbase + gc * k);
      }
    }
    return full;
  }

  PloFwEvalResult evaluate_impl(bool use_average) {
    const std::vector<double> prof = use_average ? normalized_active_average() : sigma;
    // Full-width evaluation over all flops in the flop set.
    const auto all_flops = pick_active_flops(flop_w, /*flops_per_iter=*/0, opts.seed, 0);
    PloFwEvalResult res;
    for (int s = 0; s < 2; ++s) {
      compute_terminal_rows(s, prof, /*train=*/false, use_average, all_flops);
      seat_values(s, prof, /*compute_br=*/true);
      double ev_sum = 0.0;
      double br_sum = 0.0;
      for (size_t ci = 0; ci < C; ++ci) {
        ev_sum += val_buf[ci];
        br_sum += br_buf[ci];
      }
      res.ev[size_t(s)] = ev_sum;
      res.br[size_t(s)] = br_sum;
    }
    res.preflop_expl = 0.5 * (res.br[0] + res.br[1]);
    return res;
  }

  size_t memory_bytes() const {
    size_t b = (sigma.size() + regret.size() + avg.size() + edge_reach_buf.size() + tcfv_buf.size() + val_buf.size() +
                br_buf.size()) *
               sizeof(double);
    for (const auto& fd : flops) {
      if (fd.ranks) b += fd.ranks->memory_bytes();
      if (fd.allin_offload) b += fd.allin_offload->host_bytes();
    }
    for (const auto& rd : roots) {
      if (rd.tied) b += rd.tied->memory_bytes();
    }
    return b;
  }
};

PloFwTrainer::PloFwTrainer(const rules::PreflopTree& tree, GameSettings settings, PloFwOptions opts)
    : impl_(std::make_unique<Impl>(tree, std::move(settings), std::move(opts))) {}

PloFwTrainer::~PloFwTrainer() = default;

void PloFwTrainer::iterate(int64_t n) {
  for (int64_t i = 0; i < n; ++i) impl_->step();
}

int64_t PloFwTrainer::iterations() const { return impl_->iter; }

Profile PloFwTrainer::average_profile() const {
  return impl_->expand_to_full_profile(impl_->normalized_active_average());
}

Profile PloFwTrainer::current_profile() const { return impl_->expand_to_full_profile(impl_->sigma); }

const nlhe::PostflopPolicy& PloFwTrainer::postflop_policy() const { return impl_->avg_policy_view; }

const nlhe::PostflopPolicy& PloFwTrainer::current_postflop_policy() const { return impl_->cur_policy_view; }

std::array<double, 2> PloFwTrainer::current_values() { return impl_->evaluate_impl(/*use_average=*/false).ev; }

PloFwEvalResult PloFwTrainer::evaluate_average() { return impl_->evaluate_impl(/*use_average=*/true); }

PloFwEvalResult PloFwTrainer::evaluate_current() { return impl_->evaluate_impl(/*use_average=*/false); }

uint32_t PloFwTrainer::total_classes() const { return impl_->total_cls; }

uint32_t PloFwTrainer::active_class_count() const { return uint32_t(impl_->C); }

const std::vector<uint32_t>& PloFwTrainer::active_classes() const { return impl_->active_cls; }

int PloFwTrainer::num_roots() const { return int(impl_->roots.size()); }

int PloFwTrainer::num_flops() const { return int(impl_->flops.size()); }

const OmahaTiedTrainer& PloFwTrainer::root_trainer(int root_idx) const {
  return *impl_->roots.at(size_t(root_idx)).tied;
}

const PloFwStats& PloFwTrainer::stats() const { return impl_->stats; }

size_t PloFwTrainer::memory_bytes() const { return impl_->memory_bytes(); }

}  // namespace gs::mccfr::variant
