// pushfold_exact: class-level game, exact evaluation and vector CFR for 2 and 3 seats (MC5; pushfold.hpp,
// docs/design/mc5.md).
#include "gpusolver/pushfold/pushfold.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <sstream>
#include <stdexcept>

#include "gpusolver/equity/tables.hpp"
#include "gpusolver/thread_pool.hpp"

namespace gs::pushfold {

const char* terminal_model_name(TerminalModel m) {
  return m == TerminalModel::kTrueGame ? "true_game" : "independent_classes";
}

bool parse_terminal_model(std::string_view text, TerminalModel& out) {
  if (text == "true_game" || text == "true") {
    out = TerminalModel::kTrueGame;
    return true;
  }
  if (text == "independent_classes" || text == "compat") {
    out = TerminalModel::kIndependentClasses;
    return true;
  }
  return false;
}

const char* algorithm_name(Algorithm a) { return a == Algorithm::kDcfr ? "dcfr" : "cfr+"; }

// ---------------------------------------------------------------------------------------------------------
// Tables

ClassTables tables_from_equity(const equity::HuClassTable& hu, const equity::ThreewayTable* three,
                               const equity::DeadClassTable* dead, std::string provenance) {
  constexpr int K = kClasses;
  ClassTables t;
  t.classes = K;
  t.provenance = std::move(provenance);
  t.w2.resize(size_t(K) * K);
  t.eq2.resize(size_t(K) * K);
  for (int i = 0; i < K; ++i)
    for (int j = 0; j < K; ++j) {
      t.w2[size_t(i) * K + size_t(j)] = double(hu.deals_of(i, j));
      t.eq2[size_t(i) * K + size_t(j)] = hu.equity(i, j);
    }
  if (three) {
    const size_t K3 = size_t(K) * K * K;
    t.w3.assign(K3, 0.0);
    t.s3.assign(K3, 0.0);
    // Slots in colex order: high outer, low inner (colex.hpp); shares[slot] in ascending class order.
    uint32_t slot = 0;
    for (int hi = 0; hi < K; ++hi)
      for (int mid = 0; mid <= hi; ++mid)
        for (int lo = 0; lo <= mid; ++lo, ++slot) {
          const double w = double(three->deals[slot]);
          const std::array<int, 3> c{lo, mid, hi};
          const std::array<double, 3>& sh = three->shares[slot];
          static constexpr int kPerm[6][3] = {{0, 1, 2}, {0, 2, 1}, {1, 0, 2},
                                              {1, 2, 0}, {2, 0, 1}, {2, 1, 0}};
          for (const auto& p : kPerm) {
            const size_t idx =
                (size_t(c[size_t(p[0])]) * K + size_t(c[size_t(p[1])])) * K + size_t(c[size_t(p[2])]);
            t.w3[idx] = w;
            t.s3[idx] = w * sh[size_t(p[0])];
          }
        }
    if (slot != three->deals.size()) throw std::logic_error("three-way slot count");
    if (dead) {
      t.d3.assign(K3, 0.0);
      for (int a = 0; a < K; ++a)
        for (int b = 0; b < K; ++b)
          for (int c = 0; c < K; ++c) {
            const size_t idx = (size_t(a) * K + size_t(b)) * K + size_t(c);
            if (t.w3[idx] != 0) t.d3[idx] = t.w3[idx] * dead->equity(a, b, c);
          }
    }
  }
  return t;
}

namespace {

std::vector<equity::TableKind> kinds_for(int seats, TerminalModel model) {
  std::vector<equity::TableKind> k{equity::TableKind::kHuClass};
  if (seats >= 3) {
    k.push_back(equity::TableKind::kThreeway);
    if (model == TerminalModel::kTrueGame) k.push_back(equity::TableKind::kDeadClass);
  }
  return k;
}

ClassTables load_from_paths(int seats, TerminalModel model, const std::vector<std::filesystem::path>& paths) {
  std::string prov;
  for (size_t i = 0; i < paths.size(); ++i) {
    const auto kind = kinds_for(seats, model)[i];
    if (!prov.empty()) prov += ' ';
    prov += std::string(equity::table_file_name(kind)) + "=" + std::string(equity::expected_sha256(kind));
  }
  const equity::HuClassTable hu = equity::read_hu_class(paths[0]);
  if (seats < 3) return tables_from_equity(hu, nullptr, nullptr, prov);
  const equity::ThreewayTable three = equity::read_threeway(paths[1]);
  if (model != TerminalModel::kTrueGame) return tables_from_equity(hu, &three, nullptr, prov);
  const equity::DeadClassTable dead = equity::read_dead_class(paths[2]);
  return tables_from_equity(hu, &three, &dead, prov);
}

}  // namespace

ClassTables load_equity_tables(int seats, TerminalModel model, const equity::EnsureOptions& opt) {
  std::vector<std::filesystem::path> paths;
  for (const auto kind : kinds_for(seats, model)) paths.push_back(equity::ensure_table(kind, opt));
  return load_from_paths(seats, model, paths);
}

ClassTables load_equity_tables_from_dir(int seats, TerminalModel model, const std::filesystem::path& dir) {
  std::vector<std::filesystem::path> paths;
  for (const auto kind : kinds_for(seats, model)) {
    const auto p = dir / std::string(equity::table_file_name(kind));
    if (!std::filesystem::exists(p)) throw std::runtime_error("missing table " + p.string());
    const std::string sha = equity::sha256_file(p);
    if (sha != equity::expected_sha256(kind))
      throw std::runtime_error("table " + p.string() + " has sha256 " + sha + ", expected " +
                               std::string(equity::expected_sha256(kind)));
    paths.push_back(p);
  }
  return load_from_paths(seats, model, paths);
}

// ---------------------------------------------------------------------------------------------------------
// Terminals

std::vector<TerminalInfo> terminal_infos(const rules::PreflopTree& tree, bool flop_roots) {
  const int n = tree.seats();
  std::vector<TerminalInfo> out;
  for (int32_t id = 0; id < int32_t(tree.size()); ++id) {
    const rules::Node& nd = tree.node(id);
    if (nd.kind == rules::NodeKind::kDecision) continue;
    if (nd.kind == rules::NodeKind::kFlopRoot && !flop_roots)
      throw std::invalid_argument(
          "node " + tree.path(id) +
          " is a flop root: pushfold_exact needs a tree whose terminals are all folds and "
          "all-in showdowns");
    PotInput in;
    in.num_seats = n;
    const auto commit = tree.commit(id);
    const auto dead = tree.dead();
    for (int s = 0; s < n; ++s) {
      in.committed[size_t(s)] = commit[size_t(s)];
      in.dead[size_t(s)] = dead[size_t(s)];
    }
    in.folded = SeatMask(~uint32_t(nd.live_mask)) & ((SeatMask(1) << n) - 1);
    in.saw_flop = nd.kind != rules::NodeKind::kFold;
    const Pots pots = build_pots(in);
    TerminalInfo t;
    t.node = id;
    t.showdown = nd.kind != rules::NodeKind::kFold;
    t.live = nd.live_mask;
    if (nd.kind == rules::NodeKind::kFlopRoot) {
      t.flop = true;
      t.eqr = tree.spot().leaf.kind == rules::LeafKind::kEqr;
      if (t.eqr) t.factor = rules::eqr_factors_at(tree, id);
    }
    for (int s = 0; s < n; ++s)
      t.fixed[size_t(s)] =
          double(pots.returned[size_t(s)]) - double(commit[size_t(s)]) - double(dead[size_t(s)]);
    for (int p = 0; p < pots.count; ++p) {
      const Pot& pot = pots.pots[size_t(p)];
      if (pot.amount == 0) continue;
      if (std::popcount(pot.eligible) == 1) {
        t.fixed[size_t(std::countr_zero(pot.eligible))] += double(pot.amount);
      } else {
        t.contested.push_back({double(pot.amount), pot.eligible});
      }
    }
    out.push_back(std::move(t));
  }
  return out;
}

double terminal_utility(const TerminalInfo& t, int seat, std::span<const uint16_t> ranks) {
  double u = t.fixed[size_t(seat)];
  for (const ContestedPot& p : t.contested) {
    if (!((p.eligible >> seat) & 1)) continue;
    uint16_t best = 0;
    int winners = 0;
    for (SeatMask m = p.eligible; m; m &= m - 1) {
      const uint16_t r = ranks[size_t(std::countr_zero(m))];
      if (r > best) {
        best = r;
        winners = 1;
      } else if (r == best) {
        ++winners;
      }
    }
    if (ranks[size_t(seat)] == best) u += p.amount / double(winners);
  }
  return u;
}

double leaf_utility(const TerminalInfo& t, int seat, std::span<const int> classes, const LeafEquities& le) {
  double u = t.fixed[size_t(seat)];
  for (const ContestedPot& p : t.contested) {
    if (!((p.eligible >> seat) & 1)) continue;
    int el[rules::kEqrMaxPlayers], k = 0, me = 0;
    for (SeatMask m = p.eligible; m && k < rules::kEqrMaxPlayers; m &= m - 1) {
      if (std::countr_zero(m) == seat) me = k;
      el[k++] = std::countr_zero(m);
    }
    double f[rules::kEqrMaxPlayers], e[rules::kEqrMaxPlayers], sh[rules::kEqrMaxPlayers];
    for (int j = 0; j < k; ++j) f[j] = t.factor[size_t(el[j])];
    const int c0 = classes[size_t(el[0])], c1 = classes[size_t(el[1])];
    if (k == 2) {
      e[0] = le.eq2[size_t(c0) * kClasses + size_t(c1)];
      e[1] = 1.0 - e[0];
    } else {
      const int c2 = classes[size_t(el[2])];
      e[0] = le.share3(c0, c1, c2);
      e[1] = le.share3(c1, c0, c2);
      e[2] = le.share3(c2, c0, c1);
    }
    rules::eqr_split(k, f, e, sh);
    u += p.amount * sh[me];
  }
  return u;
}

// ---------------------------------------------------------------------------------------------------------
// Game

ClassGame::ClassGame(const rules::PreflopTree& tree, const ClassTables& tables, TerminalModel model)
    : tree_(&tree), tables_(&tables), model_(model), n_(tree.seats()), K_(tables.classes) {
  if (n_ < 2 || n_ > kMaxExactSeats)
    throw std::invalid_argument("pushfold_exact solves 2 or 3 seats exactly, not " + std::to_string(n_));
  const size_t K = size_t(K_);
  if (K_ <= 0 || tables.w2.size() != K * K || tables.eq2.size() != K * K)
    throw std::invalid_argument("class tables: heads-up tables missing or of the wrong size");
  if (n_ == 3) {
    if (!tables.has_threeway() || tables.w3.size() != K * K * K)
      throw std::invalid_argument("class tables: three seats need the three-way tables");
    if (model == TerminalModel::kTrueGame && tables.d3.size() != K * K * K)
      throw std::invalid_argument(
          "class tables: the true game with three seats needs E2[i, j | k] (dead_class)");
  }
  if (n_ > 2 && tree.counts().flop_roots > 0)
    throw std::invalid_argument("pushfold_exact: flop roots (leaves) are supported heads-up only, not with " +
                                std::to_string(n_) + " seats");
  terminals_ = terminal_infos(tree, n_ == 2);
  // MC8: heads-up EQR leaves. Seat s's share against the other seat o, with the shares of a pot computed in
  // seat order exactly as nlhe_game.cpp does (so the two games agree to the last bit of the split).
  leaf_table_.assign(terminals_.size(), {-1, -1});
  {
    std::vector<std::array<double, 2>> keys;  // the factor pairs (seat 0, seat 1) of the tables built so far
    for (size_t t = 0; t < terminals_.size(); ++t) {
      const TerminalInfo& ti = terminals_[t];
      if (!ti.eqr) continue;
      const std::array<double, 2> f{ti.factor[0], ti.factor[1]};
      size_t k = 0;
      while (k < keys.size() && keys[k] != f) ++k;
      if (k == keys.size()) {
        keys.push_back(f);
        std::vector<double> s0(K * K), s1(K * K);
        for (size_t a = 0; a < K; ++a)
          for (size_t b = 0; b < K; ++b) {  // seat 0 holds a, seat 1 holds b
            const double e[2] = {tables.eq2[a * K + b], 1.0 - tables.eq2[a * K + b]};
            double sh[2];
            rules::eqr_split(2, f.data(), e, sh);
            s0[a * K + b] = sh[0];
            s1[b * K + a] = sh[1];
          }
        leaf_share_.push_back(std::move(s0));
        leaf_share_.push_back(std::move(s1));
      }
      leaf_table_[t] = {int32_t(2 * k), int32_t(2 * k + 1)};
    }
  }
  terminal_of_node_.assign(tree.size(), -1);
  for (size_t t = 0; t < terminals_.size(); ++t) terminal_of_node_[size_t(terminals_[t].node)] = int32_t(t);
  // The tree's edge array is contiguous per decision; its size is the sum over decisions.
  for (const int32_t d : tree.decision_nodes()) {
    const rules::Node& nd = tree.node(d);
    num_edges_ = std::max(num_edges_, size_t(nd.first_edge) + nd.num_edges);
  }
  const auto& dec = tree.decision_nodes();
  profile_size_ = dec.empty() ? 0 : size_t(tree.action_offset(int32_t(dec.size()))) * K;
  last_edge_.assign(tree.size() * size_t(n_), -1);
  for (int32_t id = 0; id < int32_t(tree.size()); ++id) {
    const rules::Node& nd = tree.node(id);
    if (nd.kind != rules::NodeKind::kDecision) continue;
    const auto edges = tree.edges(id);
    for (size_t a = 0; a < edges.size(); ++a) {
      const int32_t ch = edges[a].child;
      for (int s = 0; s < n_; ++s)
        last_edge_[size_t(ch) * size_t(n_) + size_t(s)] = last_edge_[size_t(id) * size_t(n_) + size_t(s)];
      last_edge_[size_t(ch) * size_t(n_) + size_t(nd.actor)] = int32_t(nd.first_edge + int32_t(a));
    }
  }
  class_weight_.assign(K, 0.0);
  if (n_ == 2) {
    for (size_t i = 0; i < K; ++i)
      for (size_t j = 0; j < K; ++j) class_weight_[i] += tables.w2[i * K + j];
  } else {
    for (size_t i = 0; i < K; ++i)
      for (size_t j = 0; j < K * K; ++j) class_weight_[i] += tables.w3[i * K * K + j];
  }
  for (const double w : class_weight_) total_ += w;
}

void ClassGame::edge_reach(std::span<const double> profile, std::vector<double>& out) const {
  const size_t K = size_t(K_);
  out.assign(num_edges_ * K, 0.0);
  const auto& dec = tree_->decision_nodes();
  for (size_t d = 0; d < dec.size(); ++d) {  // decisions in node-id order: parents first
    const int32_t id = dec[d];
    const rules::Node& nd = tree_->node(id);
    const int32_t prev = last_edge(id, nd.actor);
    const size_t k = nd.num_edges;
    const double* row = profile.data() + size_t(tree_->action_offset(int32_t(d))) * K;
    for (size_t a = 0; a < k; ++a) {
      double* r = out.data() + (size_t(nd.first_edge) + a) * K;
      for (size_t c = 0; c < K; ++c) {
        const double before = prev < 0 ? 1.0 : out[size_t(prev) * K + c];
        r[c] = before * row[c * k + a];
      }
    }
  }
}

namespace {

bool all_zero(const double* v, size_t n) {
  for (size_t i = 0; i < n; ++i)
    if (v[i] != 0) return false;
  return true;
}

template <class F>
void for_rows(ThreadPool* pool, size_t n, F&& f) {
  if (pool && pool->num_threads() > 1) {
    pool->parallel_for(0, n, 1, [&](size_t i, int) { f(i); });
  } else {
    for (size_t i = 0; i < n; ++i) f(i);
  }
}

}  // namespace

void ClassGame::terminal_cfv(int seat, std::span<const double> reach, std::vector<double>& out,
                             ThreadPool* pool) const {
  const size_t K = size_t(K_);
  const size_t T = terminals_.size();
  out.assign(T * K, 0.0);
  std::vector<double> ones(K, 1.0);
  auto vec = [&](int32_t e) -> const double* { return e < 0 ? ones.data() : reach.data() + size_t(e) * K; };
  const ClassTables& tb = *tables_;

  if (n_ == 2) {
    const int opp = 1 - seat;
    for (size_t t = 0; t < T; ++t) {
      const TerminalInfo& ti = terminals_[t];
      const double* r = vec(last_edge(ti.node, opp));
      if (all_zero(r, K)) continue;
      double pot = 0;  // contested chips: with two seats every contested pot has both eligible
      for (const ContestedPot& p : ti.contested) pot += p.amount;
      const double fixed = ti.fixed[size_t(seat)];
      double* o = out.data() + t * K;
      const int32_t lt = leaf_table_[t][size_t(seat)];  // MC8: an EQR leaf's split instead of the equity
      const double* share = lt < 0 ? tb.eq2.data() : leaf_share_[size_t(lt)].data();
      for (size_t c = 0; c < K; ++c) {
        const double* w = tb.w2.data() + c * K;
        const double* e = share + c * K;
        double sw = 0, se = 0;
        for (size_t j = 0; j < K; ++j) {
          const double x = w[j] * r[j];
          sw += x;
          se += x * e[j];
        }
        o[c] = fixed * sw + pot * se;
      }
    }
    return;
  }

  // Three seats. M_T[v][o][i] = sum_j T[o][i][j] v[j]: the tensor contracted over its last axis with one
  // seat's reach vector; cached per (tensor, edge key) for this call.
  int o1 = -1, o2 = -1;
  for (int s = 0; s < 3; ++s)
    if (s != seat) (o1 < 0 ? o1 : o2) = s;
  enum Tensor { kW = 0, kS = 1, kD = 2 };
  struct Entry {
    int tensor;
    int32_t key;
    std::vector<double> m;
  };
  std::vector<Entry> cache;
  auto contracted = [&](int tensor, int32_t key) -> const double* {
    for (const Entry& e : cache)
      if (e.tensor == tensor && e.key == key) return e.m.data();
    const std::vector<double>& T3 = tensor == kW ? tb.w3 : tensor == kS ? tb.s3 : tb.d3;
    const double* v = vec(key);
    Entry e{tensor, key, std::vector<double>(K * K)};
    double* m = e.m.data();
    for_rows(pool, K, [&](size_t o) {
      const double* slab = T3.data() + o * K * K;
      for (size_t i = 0; i < K; ++i) {
        const double* row = slab + i * K;
        double s = 0;
        for (size_t j = 0; j < K; ++j) s += row[j] * v[j];
        m[o * K + i] = s;
      }
    });
    cache.push_back(std::move(e));
    return cache.back().m.data();
  };

  for (size_t t = 0; t < T; ++t) {
    const TerminalInfo& ti = terminals_[t];
    const int32_t k1 = last_edge(ti.node, o1), k2 = last_edge(ti.node, o2);
    const double* r1 = vec(k1);
    const double* r2 = vec(k2);
    if (all_zero(r1, K) || all_zero(r2, K)) continue;
    double* o = out.data() + t * K;
    // Fixed chips: fixed x sum_{i,j} W[o][i][j] r1[i] r2[j].
    {
      const double fixed = ti.fixed[size_t(seat)];
      const double* m = contracted(kW, k2);
      for (size_t c = 0; c < K; ++c) {
        double s = 0;
        for (size_t i = 0; i < K; ++i) s += m[c * K + i] * r1[i];
        o[c] += fixed * s;
      }
    }
    for (const ContestedPot& p : ti.contested) {
      if (!((p.eligible >> seat) & 1)) continue;
      const int cnt = std::popcount(p.eligible);
      if (cnt == 3) {
        const double* m = contracted(kS, k2);
        for (size_t c = 0; c < K; ++c) {
          double s = 0;
          for (size_t i = 0; i < K; ++i) s += m[c * K + i] * r1[i];
          o[c] += p.amount * s;
        }
        continue;
      }
      // Two eligible: the seat and a partner; the third hand is out of this pot.
      const int partner = std::countr_zero(p.eligible & ~(SeatMask(1) << seat));
      const int third = partner == o1 ? o2 : o1;
      const double* rp = partner == o1 ? r1 : r2;
      const int32_t kt = third == o1 ? k1 : k2;
      if (model_ == TerminalModel::kTrueGame) {
        const double* m = contracted(kD, kt);  // D[o][partner][third] contracted over the third
        for (size_t c = 0; c < K; ++c) {
          double s = 0;
          for (size_t i = 0; i < K; ++i) s += m[c * K + i] * rp[i];
          o[c] += p.amount * s;
        }
      } else {
        const double* m = contracted(kW, kt);  // W[o][partner][third] contracted over the third
        for (size_t c = 0; c < K; ++c) {
          const double* e = tb.eq2.data() + c * K;
          double s = 0;
          for (size_t i = 0; i < K; ++i) s += m[c * K + i] * e[i] * rp[i];
          o[c] += p.amount * s;
        }
      }
    }
  }
}

// ---------------------------------------------------------------------------------------------------------
// Evaluation

std::vector<double> uniform_profile(const rules::PreflopTree& tree, int classes) {
  const auto& dec = tree.decision_nodes();
  const size_t K = size_t(classes);
  std::vector<double> p(dec.empty() ? 0 : size_t(tree.action_offset(int32_t(dec.size()))) * K);
  for (size_t d = 0; d < dec.size(); ++d) {
    const size_t k = tree.node(dec[d]).num_edges;
    double* row = p.data() + size_t(tree.action_offset(int32_t(d))) * K;
    for (size_t i = 0; i < K * k; ++i) row[i] = 1.0 / double(k);
  }
  return p;
}

namespace {

// Bottom-up pass for one seat: values under the profile (val) and, if br != nullptr, best-response values.
// q (optional, profile layout): the counterfactual value of each action at the seat's decisions.
void seat_pass(const ClassGame& g, int seat, std::span<const double> profile, const std::vector<double>& tcfv,
               std::vector<double>& val, std::vector<double>* br, std::vector<double>* q,
               std::span<const uint8_t> locked = {}) {
  const rules::PreflopTree& tree = g.tree();
  const size_t K = size_t(g.classes());
  val.assign(tree.size() * K, 0.0);
  if (br) br->assign(tree.size() * K, 0.0);
  size_t t = g.terminals().size();
  for (int32_t id = int32_t(tree.size()) - 1; id >= 0; --id) {
    const rules::Node& nd = tree.node(id);
    double* v = val.data() + size_t(id) * K;
    double* b = br ? br->data() + size_t(id) * K : nullptr;
    if (nd.kind != rules::NodeKind::kDecision) {
      --t;  // terminals in node-id order
      const double* x = tcfv.data() + t * K;
      std::copy(x, x + K, v);
      if (b) std::copy(x, x + K, b);
      continue;
    }
    const auto edges = tree.edges(id);
    const size_t k = edges.size();
    if (nd.actor == seat) {
      const double* row = profile.data() + size_t(tree.action_offset(nd.decision)) * K;
      double* qrow = q ? q->data() + size_t(tree.action_offset(nd.decision)) * K : nullptr;
      const uint8_t* lk = locked.empty() ? nullptr : locked.data() + size_t(nd.decision) * K;
      for (size_t c = 0; c < K; ++c) {
        double s = 0, best = -INFINITY, follow = 0;
        for (size_t a = 0; a < k; ++a) {
          const double cv = val[size_t(edges[a].child) * K + c];
          s += row[c * k + a] * cv;
          if (qrow) qrow[c * k + a] = cv;
          if (b) {
            const double cb = (*br)[size_t(edges[a].child) * K + c];
            best = std::max(best, cb);
            follow += row[c * k + a] * cb;
          }
        }
        v[c] = s;
        if (b) b[c] = lk && lk[c] ? follow : best;  // a locked infoset plays its lock in the best response too
      }
    } else {
      for (size_t a = 0; a < k; ++a) {
        const double* cv = val.data() + size_t(edges[a].child) * K;
        for (size_t c = 0; c < K; ++c) v[c] += cv[c];
        if (b) {
          const double* cb = br->data() + size_t(edges[a].child) * K;
          for (size_t c = 0; c < K; ++c) b[c] += cb[c];
        }
      }
    }
  }
}

}  // namespace

Evaluation evaluate_exact(const ClassGame& g, std::span<const double> profile, ThreadPool* pool,
                          std::span<const uint8_t> locked) {
  if (profile.size() != g.profile_size()) throw std::invalid_argument("profile size does not match the tree");
  if (!locked.empty() && locked.size() != g.tree().decision_nodes().size() * size_t(g.classes()))
    throw std::invalid_argument("locked flags: one per decision and class");
  const size_t K = size_t(g.classes());
  const int n = g.seats();
  const double scale = 1.0 / (g.total_weight() * double(g.tree().spot().bb));
  std::vector<double> reach, tcfv, val, br;
  g.edge_reach(profile, reach);
  Evaluation ev;
  ev.value_bb.assign(size_t(n), 0.0);
  ev.best_response_bb.assign(size_t(n), 0.0);
  ev.gain_bb.assign(size_t(n), 0.0);
  ev.action_value_bb.assign(g.profile_size(), 0.0);
  for (int s = 0; s < n; ++s) {
    g.terminal_cfv(s, reach, tcfv, pool);
    seat_pass(g, s, profile, tcfv, val, &br, &ev.action_value_bb, locked);
    double v = 0, b = 0;
    for (size_t c = 0; c < K; ++c) {
      v += val[c];
      b += br[c];
    }
    ev.value_bb[size_t(s)] = v * scale;
    ev.best_response_bb[size_t(s)] = b * scale;
    ev.gain_bb[size_t(s)] = (b - v) * scale;
    ev.nash_conv_bb += ev.gain_bb[size_t(s)];
  }
  // Action values per dealt hand of the class.
  const rules::PreflopTree& tree = g.tree();
  const auto cw = g.class_weight();
  const double bb = double(tree.spot().bb);
  for (size_t d = 0; d < tree.decision_nodes().size(); ++d) {
    const size_t k = tree.node(tree.decision_nodes()[d]).num_edges;
    double* row = ev.action_value_bb.data() + size_t(tree.action_offset(int32_t(d))) * K;
    for (size_t c = 0; c < K; ++c)
      for (size_t a = 0; a < k; ++a) row[c * k + a] = cw[c] > 0 ? row[c * k + a] / (cw[c] * bb) : 0.0;
  }
  return ev;
}

// ---------------------------------------------------------------------------------------------------------
// Solver

namespace {

void normalize_average(const rules::PreflopTree& tree, size_t K, const std::vector<double>& sum,
                       std::vector<double>& out) {
  out.assign(sum.size(), 0.0);
  const auto& dec = tree.decision_nodes();
  for (size_t d = 0; d < dec.size(); ++d) {
    const size_t k = tree.node(dec[d]).num_edges;
    const size_t base = size_t(tree.action_offset(int32_t(d))) * K;
    for (size_t c = 0; c < K; ++c) {
      double s = 0;
      for (size_t a = 0; a < k; ++a) s += sum[base + c * k + a];
      for (size_t a = 0; a < k; ++a)
        out[base + c * k + a] = s > 0 ? sum[base + c * k + a] / s : 1.0 / double(k);
    }
  }
}

}  // namespace

Solver::Solver(const ClassGame& g, const SolveOptions& opt) : g_(&g), opt_(opt) {
  sigma_ = uniform_profile(g.tree(), g.classes());
  regret_.assign(g.profile_size(), 0.0);
  avg_.assign(g.profile_size(), 0.0);
}

void Solver::step(int64_t n) {
  const ClassGame& g = *g_;
  const SolveOptions& opt = opt_;
  const rules::PreflopTree& tree = g.tree();
  const size_t K = size_t(g.classes());
  const int seats = g.seats();
  const auto& dec = tree.decision_nodes();
  for (int64_t step = 0; step < n; ++step) {
    const int64_t it = ++it_;
    const double t = double(it);
    double pos_disc = 1, neg_disc = 1, avg_w = t;
    if (opt.algorithm == Algorithm::kDcfr) {
      const double ta = std::pow(t, opt.alpha), tb = std::pow(t, opt.beta);
      pos_disc = ta / (ta + 1);
      neg_disc = tb / (tb + 1);
      avg_w = std::pow(t, opt.gamma);
    }
    for (int s = 0; s < seats; ++s) {
      g.edge_reach(sigma_, reach_);
      g.terminal_cfv(s, reach_, tcfv_, opt.pool);
      seat_pass(g, s, sigma_, tcfv_, val_, nullptr, nullptr);
      for (size_t d = 0; d < dec.size(); ++d) {
        const int32_t id = dec[d];
        const rules::Node& nd = tree.node(id);
        if (nd.actor != s) continue;
        const auto edges = tree.edges(id);
        const size_t k = edges.size();
        const size_t base = size_t(tree.action_offset(int32_t(d))) * K;
        const int32_t prev = g.last_edge(id, s);
        for (size_t c = 0; c < K; ++c) {
          const double own = prev < 0 ? 1.0 : reach_[size_t(prev) * K + c];
          const double vn = val_[size_t(id) * K + c];
          double* r = regret_.data() + base + c * k;
          double* sg = sigma_.data() + base + c * k;
          double* av = avg_.data() + base + c * k;
          double pos = 0;
          for (size_t a = 0; a < k; ++a) {
            av[a] += avg_w * own * sg[a];
            const double inst = val_[size_t(edges[a].child) * K + c] - vn;
            if (opt.algorithm == Algorithm::kDcfr) {
              r[a] += inst;
              r[a] *= r[a] > 0 ? pos_disc : neg_disc;
            } else {
              r[a] = std::max(r[a] + inst, 0.0);
            }
            pos += std::max(r[a], 0.0);
          }
          for (size_t a = 0; a < k; ++a) sg[a] = pos > 0 ? std::max(r[a], 0.0) / pos : 1.0 / double(k);
        }
      }
    }
  }
}

std::vector<double> Solver::average() const {
  std::vector<double> out;
  normalize_average(g_->tree(), size_t(g_->classes()), avg_, out);
  return out;
}

void Solver::set_state(int64_t iterations, std::vector<double> regret, std::vector<double> sigma,
                       std::vector<double> avg) {
  if (regret.size() != g_->profile_size() || sigma.size() != g_->profile_size() || avg.size() != g_->profile_size())
    throw std::invalid_argument("pushfold_exact: state of the wrong size");
  it_ = iterations;
  regret_ = std::move(regret);
  sigma_ = std::move(sigma);
  avg_ = std::move(avg);
}

SolveResult solve(const ClassGame& g, const SolveOptions& opt) {
  const auto t0 = std::chrono::steady_clock::now();
  Solver solver(g, opt);
  SolveResult res;
  auto check = [&](int64_t it) {
    res.profile = solver.average();
    res.eval = evaluate_exact(g, res.profile, opt.pool);
    res.trace.emplace_back(it, res.eval.nash_conv_bb);
    if (opt.on_check) opt.on_check(it, res.eval.nash_conv_bb);
    return opt.target_nash_conv_bb > 0 && res.eval.nash_conv_bb <= opt.target_nash_conv_bb;
  };
  bool done = false;
  while (solver.iterations() < opt.max_iterations && !done) {
    solver.step(1);
    const int64_t it = solver.iterations();
    if (opt.check_every > 0 && it % opt.check_every == 0) done = check(it);
  }
  const int64_t it = solver.iterations();
  if (res.trace.empty() || res.trace.back().first != it) check(it);
  res.iterations = it;
  res.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  return res;
}

// ---------------------------------------------------------------------------------------------------------
// Spots

rules::RulesSpot pushfold_spot(int seats, std::span<const double> stacks_bb, double ante_bb, int64_t bb_chips,
                               double sb_bb) {
  if (seats < rules::kMinSeats || seats > rules::kMaxSeats)
    throw std::invalid_argument("push/fold spot: seats must be 2..10");
  if (stacks_bb.size() != size_t(seats)) throw std::invalid_argument("push/fold spot: one stack per seat");
  auto chips = [&](double bb, const char* what) {
    const double x = bb * double(bb_chips);
    const double r = std::round(x);
    if (std::fabs(x - r) > 1e-9 * std::max(1.0, std::fabs(x)))
      throw std::invalid_argument(std::string("push/fold spot: ") + what +
                                  " is not a whole number of chips at " + std::to_string(bb_chips) +
                                  " chips per bb");
    return int64_t(r);
  };
  rules::RulesSpot s;
  s.chip_unit = 1;
  s.bb = bb_chips;
  s.sb = chips(sb_bb, "the small blind");
  s.ante = chips(ante_bb, "the ante");
  s.ante_mode = s.ante > 0 ? rules::AnteMode::kEach : rules::AnteMode::kNone;
  s.ids = rules::position_names(seats);
  for (int i = 0; i < seats; ++i) s.stacks.push_back(chips(stacks_bb[size_t(i)] + ante_bb, "a stack"));
  rules::PreflopRule r;
  r.allow = rules::kAllowFold | rules::kAllowAllIn;
  s.preflop.push_back(r);
  return s;
}

std::string pushfold_spot_json(const rules::RulesSpot& s) {
  for (const rules::PreflopRule& r : s.preflop)
    if (!r.when.always() || !r.raise.empty() || (r.allow & ~uint8_t(rules::kAllowFold | rules::kAllowAllIn)))
      throw std::invalid_argument("pushfold_spot_json: only fold / all-in rules without `when`");
  std::string j = R"({"schema":"gs.spot/2","game":{"variant":"nlhe","chip_unit":)" + std::to_string(s.chip_unit) +
                  R"(,"bb":)" + std::to_string(s.bb) + R"(,"sb":)" + std::to_string(s.sb) + R"(,"ante":)";
  j += s.ante_mode == rules::AnteMode::kNone
           ? std::string(R"({"mode":"none"})")
           : std::string(R"({"mode":")") + (s.ante_mode == rules::AnteMode::kEach ? "each" : "bb") +
                 R"(","amount":)" + std::to_string(s.ante) + "}";
  j += R"(},"seats":[)";
  for (int i = 0; i < s.seats(); ++i) {
    if (i) j += ",";
    j += R"({"id":")" + s.ids[size_t(i)] + R"(","stack":)" + std::to_string(s.stacks[size_t(i)]) + "}";
  }
  j += R"(],"start":{"street":"preflop"},"tree":{"kind":"rules","max_postflop_players":)" +
       std::to_string(s.max_postflop_players) + R"(,"open_limps":)" + (s.open_limps ? "true" : "false") +
       R"(,"preflop":[)";
  for (size_t i = 0; i < s.preflop.size(); ++i) {
    if (i) j += ",";
    const uint8_t a = s.preflop[i].allow;
    std::string allow;
    if (a & rules::kAllowFold) allow += R"("fold")";
    if (a & rules::kAllowAllIn) allow += std::string(allow.empty() ? "" : ",") + R"("allin")";
    j += R"({"allow":[)" + allow + "]}";
  }
  return j + "]}}";
}

rules::PreflopTree compile_or_throw(const rules::RulesSpot& spot) {
  rules::CompileResult r = rules::compile(spot);
  if (!r.ok) {
    std::ostringstream os;
    os << "rules spot does not compile:";
    for (const auto& d : r.diagnostics) os << " [" << d.pointer << "] " << d.message << ';';
    throw std::invalid_argument(os.str());
  }
  return std::move(r.tree);
}

}  // namespace gs::pushfold
