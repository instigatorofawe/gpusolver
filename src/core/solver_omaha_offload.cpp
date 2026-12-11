// OmahaSolver with a terminal backend: the batched river pass (PL4g, docs/design/pl4g.md §3.2) and the CPU
// reference backend. The per-node arithmetic is the depth-first walk's (solver_omaha.cpp) operation for operation,
// so with make_cpu_omaha_terminals the results are bitwise those of the solver without a backend.
#include "solver_omaha_offload.hpp"

#include "omaha_normalize.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <stdexcept>
#include <string>

#include "gpusolver/thread_pool.hpp"

// As solver_omaha.cpp: no fused multiply-adds.
#pragma clang fp contract(off)

namespace gs {

OmahaTerminalBackend::~OmahaTerminalBackend() = default;

namespace {

constexpr int kTile = 2048;  // hands per phase-1 / phase-3 task (as the river pass)

using omaha_detail::normalize;  // the walk's arithmetic (omaha_normalize.hpp)

// ---------------------------------------------------------------------------
// CPU reference backend
// ---------------------------------------------------------------------------

class CpuOmahaTerminals final : public OmahaTerminalBackend {
 public:
  explicit CpuOmahaTerminals(const OmahaTerminalSetup& s) : s_(s) {
    if (!s.hands[0] || !s.hands[1] || !s.subsets || !s.pool)
      throw std::invalid_argument("make_cpu_omaha_terminals: incomplete setup");
  }
  const char* name() const override { return "cpu"; }
  float* host_rows(int which, size_t floats) override {
    auto& v = rows_[size_t(which & 1)];
    if (v.size() < floats) v.resize(floats);
    return v.data();
  }
  void set_pool(ThreadPool* pool) override { s_.pool = pool; }
  void evaluate(int trav, const float* reach, size_t, float* out, size_t,
                std::span<const OmahaTerminalTask> tasks) override {
    ThreadPool& pool = *s_.pool;
    if (scratch_.size() < size_t(pool.num_threads())) scratch_.resize(size_t(pool.num_threads()));
    const HandSet& th = *s_.hands[trav];
    const HandSet& oh = *s_.hands[1 - trav];
    pool.parallel_for(0, tasks.size(), 1, [&](size_t t, int w) {
      const OmahaTerminalTask& k = tasks[t];
      TerminalScratch& ts = scratch_[size_t(w)];
      if (k.kind == kOmahaShowdown)
        k_showdown(*s_.subsets, *s_.ranks, trav, int(k.river), reach + k.reach_off, k.payoff, k.rake_pay,
                   out + k.out_off, ts);
      else
        k_fold(*s_.subsets, th, oh, trav, k.board, reach + k.reach_off, k.payoff, out + k.out_off, ts);
    });
  }
  size_t host_bytes() const override {
    size_t b = (rows_[0].size() + rows_[1].size()) * sizeof(float);
    for (const auto& s : scratch_) b += s.bytes();
    return b;
  }
  size_t device_bytes() const override { return 0; }

 private:
  OmahaTerminalSetup s_;
  std::array<std::vector<float>, 2> rows_;
  std::vector<TerminalScratch> scratch_;
};

}  // namespace

std::unique_ptr<OmahaTerminalBackend> make_cpu_omaha_terminals(const OmahaTerminalSetup& setup) {
  return std::make_unique<CpuOmahaTerminals>(setup);
}

// ---------------------------------------------------------------------------
// Plans
// ---------------------------------------------------------------------------

void OmahaSolver::make_offload_plans(const ActionTree& tree, std::vector<OffloadPlan>& plans,
                                     std::vector<int32_t>& plan_of) {
  // One subtree's plan: pre-order, terminal rows (showdowns first), decision rows, reach rows per traverser.
  auto build_plan = [&](uint32_t root, OffloadPlan& p) {
    p.root = root;
    std::vector<uint32_t> stack{root};
    while (!stack.empty()) {
      const uint32_t n = stack.back();
      stack.pop_back();
      p.order.push_back(n);
      if (tree.node(n).kind == NodeKind::kChance) throw std::logic_error("OmahaSolver: chance node in a river subtree");
      const auto kids = tree.children(n);
      for (size_t a = kids.size(); a-- > 0;) stack.push_back(kids[a]);
    }
    p.out.assign(tree.size(), -1);
    for (NodeKind kind : {NodeKind::kShowdown, NodeKind::kFold})
      for (uint32_t n : p.order)
        if (tree.node(n).kind == kind) {
          p.out[n] = int32_t(p.terminals.size());
          p.terminals.push_back(n);
        }
    p.terms = int(p.terminals.size());
    for (uint32_t n : p.order)
      if (tree.node(n).kind == NodeKind::kDecision) {
        p.out[n] = p.decs++;
        p.max_k = std::max(p.max_k, int(tree.node(n).num_children));
      }
    p.reach_rows = 1;
    for (int trav = 0; trav < 2; ++trav) {
      auto& r = p.reach[size_t(trav)];
      r.assign(tree.size(), -1);
      r[root] = 0;
      int next = 1;
      for (uint32_t n : p.order) {
        const TreeNode& nd = tree.node(n);
        if (nd.kind != NodeKind::kDecision) continue;
        const auto kids = tree.children(n);
        for (size_t a = 0; a < kids.size(); ++a) r[kids[a]] = nd.player == trav ? r[n] : next + int(a);  // consecutive
        if (nd.player != trav) next += int(kids.size());
      }
      p.reach_rows = std::max(p.reach_rows, next);
    }
  };
  plans.clear();
  plan_of.assign(tree.size(), -1);
  if (tree.config().initial_street == Street::kRiver) {
    plans.emplace_back();
    build_plan(0, plans.back());
    plan_of[0] = 0;
    return;
  }
  for (uint32_t n = 0; n < tree.size(); ++n) {
    if (tree.node(n).kind != NodeKind::kChance) continue;
    plan_of[n] = int32_t(plans.size());
    plans.emplace_back();
    build_plan(tree.children(n)[0], plans.back());
  }
}

OmahaSolver::OffloadRows OmahaSolver::offload_rows(const std::vector<OffloadPlan>& plans, bool river_root, size_t row,
                                                   int batch) {
  // offload_batch's blocks at its largest batch (a turn board has kNumCards - 4 river boards), and
  // offload_terminal's single rows (turn-street folds).
  const size_t nb = river_root ? 1 : size_t(std::min(std::max(batch, 1), kNumCards - 4));
  OffloadRows r;
  r.reach = r.out = row;
  r.tasks = 1;
  for (const OffloadPlan& p : plans) {
    r.reach = std::max(r.reach, nb * size_t(p.reach_rows) * row);
    r.out = std::max(r.out, nb * size_t(std::max(p.terms, 1)) * row);
    r.dec = std::max(r.dec, nb * size_t(std::max(p.decs, 1)) * row);
    r.sigma = std::max(r.sigma, nb * size_t(p.max_k) * row);
    r.denom = std::max(r.denom, nb * row);
    r.tasks = std::max(r.tasks, nb * size_t(p.terms));
  }
  return r;
}

void OmahaSolver::make_offload() {
  const Street s0 = tree_->config().initial_street;
  if (s0 != Street::kRiver && s0 != Street::kTurn) return;  // flop roots: the CPU path (pl4g.md §1)
  OmahaTerminalSetup setup;
  setup.hands[0] = &hands_[0];
  setup.hands[1] = &hands_[1];
  setup.subsets = subsets_.get();
  setup.ranks = ranks_.get();
  setup.pool = pool_.get();
  offload_ = opts_.terminals(setup);
  if (!offload_) return;
  ofs_ = std::make_unique<OffloadState>();
  make_offload_plans(*tree_, ofs_->plans, ofs_->plan_of);
  ofs_->batch = s0 == Street::kRiver ? 1 : std::max(1, opts_.offload_boards);
  // Every host row at its largest now (the pass never grows them; estimate_offload_memory counts the same).
  const OffloadRows r = offload_rows(ofs_->plans, s0 == Street::kRiver, size_t(row_), ofs_->batch);
  ofs_->dec.resize(r.dec);
  ofs_->sigma.resize(r.sigma);
  ofs_->denom.resize(r.denom);
  ofs_->tasks.reserve(r.tasks);
  offload_->host_rows(0, r.reach);
  offload_->host_rows(1, r.out);
}

size_t OmahaSolver::offload_bytes() const {
  if (!offload_) return 0;
  return (ofs_->dec.capacity() + ofs_->sigma.capacity() + ofs_->denom.capacity()) * sizeof(float) +
         ofs_->tasks.capacity() * sizeof(OmahaTerminalTask) + offload_->host_bytes();
}

// ---------------------------------------------------------------------------
// The batched pass
// ---------------------------------------------------------------------------

template <OmahaSolver::Mode M>
void OmahaSolver::offload_batch(const OffloadPlan& plan, int trav, int b0, int nb, const float* root_reach) {
  const size_t row = size_t(row_);
  const int nt = num_hands(trav), no = num_hands(1 - trav);
  OffloadState& st = *ofs_;
  const size_t rblock = size_t(plan.reach_rows) * row, tblock = size_t(std::max(plan.terms, 1)) * row;
  const size_t dblock = size_t(std::max(plan.decs, 1)) * row, sblock = size_t(plan.max_k) * row;
  float* R = offload_->host_rows(0, size_t(nb) * rblock);
  float* T = offload_->host_rows(1, size_t(nb) * tblock);
  if (st.dec.size() < size_t(nb) * dblock) st.dec.resize(size_t(nb) * dblock);
  if (st.sigma.size() < size_t(nb) * sblock) st.sigma.resize(size_t(nb) * sblock);
  if (st.denom.size() < size_t(nb) * row) st.denom.resize(size_t(nb) * row);
  float* D = st.dec.data();
  const std::vector<int32_t>& rslot = plan.reach[size_t(trav)];
  auto reach_of = [&](int b, uint32_t n) { return R + size_t(b) * rblock + size_t(rslot[n]) * row; };
  auto out_of = [&](int b, uint32_t n) {
    return tree_->node(n).kind == NodeKind::kDecision ? D + size_t(b) * dblock + size_t(plan.out[n]) * row
                                                      : T + size_t(b) * tblock + size_t(plan.out[n]) * row;
  };
  const size_t otiles = size_t((no + kTile - 1) / kTile), ttiles = size_t((nt + kTile - 1) / kTile);

  // 1. Opponent reach, top-down (run_river_pass's phase 1 per board).
  pool_->parallel_for(0, size_t(nb) * otiles, 1, [&](size_t item, int) {
    const int b = int(item / otiles), j0 = int(item % otiles) * kTile, n = std::min(kTile, no - j0);
    const int board = b0 + b;
    float* denom = st.denom.data() + size_t(b) * row;
    std::copy(root_reach + j0, root_reach + j0 + n, reach_of(b, plan.root) + j0);
    for (uint32_t node : plan.order) {
      const TreeNode& nd = tree_->node(node);
      if (nd.kind != NodeKind::kDecision || nd.player == trav) continue;
      const int k = nd.num_children;
      const size_t sst = size_t(stride_[nd.player]);
      const size_t off = offset(node, board) + size_t(j0);
      float* dst = reach_of(b, tree_->children(node)[0]);
      if constexpr (M == Mode::kTrain)
        normalize(regret_.data() + off, sst, k, n, true, dst + j0, row, denom + j0);
      else
        normalize(cum_.data() + off, sst, k, n, false, dst + j0, row, denom + j0);
      const float* __restrict r = reach_of(b, node);
      for (int a = 0; a < k; ++a) {
        float* __restrict c = dst + size_t(a) * row;
        for (int j = j0; j < j0 + n; ++j) c[j] = c[j] * r[j];
      }
    }
  });

  // 2. Terminals: every (board, terminal) of the batch in one backend call.
  if (plan.terms > 0) {
    st.tasks.clear();
    for (int b = 0; b < nb; ++b) {
      const int board = b0 + b;
      const CardMask bm = board_mask(Street::kRiver, board);
      for (int t = 0; t < plan.terms; ++t) {
        const uint32_t node = plan.terminals[size_t(t)];
        OmahaTerminalTask k;
        k.reach_off = uint64_t(size_t(b) * rblock + size_t(rslot[node]) * row);
        k.out_off = uint64_t(size_t(b) * tblock + size_t(t) * row);
        k.board = bm;
        k.payoff = payoff_[size_t(trav)][node];
        if (tree_->node(node).kind == NodeKind::kShowdown) {
          k.kind = kOmahaShowdown;
          k.river = uint32_t(river_unique_[size_t(board)]);
          k.rake_pay = rake_pay_[node];
        }
        st.tasks.push_back(k);
      }
    }
    offload_->evaluate(trav, R, size_t(nb) * rblock, T, size_t(nb) * tblock, st.tasks);
  }

  // 3. Values bottom-up with the traverser's updates (run_river_pass's phase 3 per board).
  pool_->parallel_for(0, size_t(nb) * ttiles, 1, [&](size_t item, int) {
    const int b = int(item / ttiles), i0 = int(item % ttiles) * kTile, i1 = std::min(nt, i0 + kTile);
    const int board = b0 + b;
    float* sigma = st.sigma.data() + size_t(b) * sblock;
    float* denom = st.denom.data() + size_t(b) * row;
    for (auto it = plan.order.rbegin(); it != plan.order.rend(); ++it) {
      const uint32_t node = *it;
      const TreeNode& nd = tree_->node(node);
      if (nd.kind != NodeKind::kDecision) continue;
      const int k = nd.num_children;
      const auto kids = tree_->children(node);
      float* __restrict out = out_of(b, node);
      if (nd.player != trav) {
        const float* __restrict c0 = out_of(b, kids[0]);
        for (int i = i0; i < i1; ++i) out[i] = c0[i];
        for (int a = 1; a < k; ++a) {
          const float* __restrict c = out_of(b, kids[size_t(a)]);
          for (int i = i0; i < i1; ++i) out[i] += c[i];
        }
        continue;
      }
      if constexpr (M == Mode::kBestResponse) {
        const float* __restrict c0 = out_of(b, kids[0]);
        for (int i = i0; i < i1; ++i) out[i] = c0[i];
        for (int a = 1; a < k; ++a) {
          const float* __restrict c = out_of(b, kids[size_t(a)]);
          for (int i = i0; i < i1; ++i) out[i] = out[i] > c[i] ? out[i] : c[i];
        }
      } else {
        const size_t sst = size_t(stride_[nd.player]);
        const size_t off = offset(node, board);
        if constexpr (M == Mode::kTrain)
          normalize(regret_.data() + off + size_t(i0), sst, k, i1 - i0, true, sigma + i0, row, denom + i0);
        else
          normalize(cum_.data() + off + size_t(i0), sst, k, i1 - i0, false, sigma + i0, row, denom + i0);
        for (int a = 0; a < k; ++a) {
          const float* __restrict sg = sigma + size_t(a) * row;
          const float* __restrict c = out_of(b, kids[size_t(a)]);
          if (a == 0) {
            for (int i = i0; i < i1; ++i) out[i] = sg[i] * c[i];
          } else {
            for (int i = i0; i < i1; ++i) out[i] += sg[i] * c[i];
          }
        }
        if constexpr (M == Mode::kTrain) {
          float* cum = cum_.data() + off;
          float* reg = regret_.data() + off;
          const float alpha = df_.alpha, beta = df_.beta, gamma = df_.gamma;
          for (int a = 0; a < k; ++a) {
            float* __restrict c = cum + size_t(a) * sst;
            float* __restrict r = reg + size_t(a) * sst;
            const float* __restrict sg = sigma + size_t(a) * row;
            const float* __restrict q = out_of(b, kids[size_t(a)]);
            for (int i = i0; i < i1; ++i) {
              c[i] = c[i] * gamma + sg[i];
              const float coef = std::signbit(r[i]) ? beta : alpha;
              r[i] = r[i] * coef + q[i];
              r[i] -= out[i];
            }
          }
        }
      }
    }
  });
}

template <OmahaSolver::Mode M>
void OmahaSolver::offload_river_root(int trav) {
  const OffloadPlan& plan = ofs_->plans[0];
  const HandSet& o = hands_[1 - trav];
  offload_batch<M>(plan, trav, 0, 1, o.weights.data());
  // The root's row: a decision row or (a tree that is a single showdown) a terminal row.
  const size_t row = size_t(row_);
  const bool dec = tree_->node(plan.root).kind == NodeKind::kDecision;
  const float* v = dec ? ofs_->dec.data() + size_t(plan.out[plan.root]) * row
                       : offload_->host_rows(1, size_t(std::max(plan.terms, 1)) * row) + size_t(plan.out[plan.root]) * row;
  std::copy(v, v + num_hands(trav), root_cfv_[size_t(trav)].begin());
}

template <OmahaSolver::Mode M>
void OmahaSolver::offload_chance(uint32_t node, int board, int trav, const float* cr, double* acc) {
  const OffloadPlan& plan = ofs_->plans[size_t(ofs_->plan_of[node])];
  const auto [b0, b1] = child_boards(tree_->node(node).street, board);
  const int nt = num_hands(trav);
  const size_t row = size_t(row_);
  const bool dec = tree_->node(plan.root).kind == NodeKind::kDecision;
  const size_t dblock = size_t(std::max(plan.decs, 1)) * row, tblock = size_t(std::max(plan.terms, 1)) * row;
  for (int c0 = b0; c0 < b1; c0 += ofs_->batch) {
    const int nb = std::min(ofs_->batch, b1 - c0);
    offload_batch<M>(plan, trav, c0, nb, cr);
    const float* T = offload_->host_rows(1, size_t(nb) * tblock);
    for (int b = 0; b < nb; ++b) {  // child order, as the walk's chance sum
      const float* v = dec ? ofs_->dec.data() + size_t(b) * dblock + size_t(plan.out[plan.root]) * row
                           : T + size_t(b) * tblock + size_t(plan.out[plan.root]) * row;
      for (int i = 0; i < nt; ++i) acc[i] += double(v[i]);
    }
  }
}

void OmahaSolver::offload_terminal(uint32_t node, int board, int trav, const float* reach, float* out) {
  const TreeNode& n = tree_->node(node);
  const size_t no = size_t(num_hands(1 - trav)), nt = size_t(num_hands(trav));
  float* R = offload_->host_rows(0, no);
  std::copy(reach, reach + no, R);
  float* T = offload_->host_rows(1, nt);
  OmahaTerminalTask k;
  k.board = board_mask(n.street, board);
  k.payoff = payoff_[size_t(trav)][node];
  if (n.kind == NodeKind::kShowdown) {
    k.kind = kOmahaShowdown;
    k.river = uint32_t(river_unique_[size_t(board)]);
    k.rake_pay = rake_pay_[node];
  }
  ofs_->tasks.assign(1, k);
  offload_->evaluate(trav, R, no, T, nt, ofs_->tasks);
  std::copy(T, T + nt, out);
}

#define GS_OFFLOAD_INSTANTIATE(M)                                                                       \
  template void OmahaSolver::offload_river_root<OmahaSolver::Mode::M>(int);                             \
  template void OmahaSolver::offload_chance<OmahaSolver::Mode::M>(uint32_t, int, int, const float*, double*);
GS_OFFLOAD_INSTANTIATE(kTrain)
GS_OFFLOAD_INSTANTIATE(kAverage)
GS_OFFLOAD_INSTANTIATE(kBestResponse)
#undef GS_OFFLOAD_INSTANTIATE

}  // namespace gs
