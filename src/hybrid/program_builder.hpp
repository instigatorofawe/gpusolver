// Hybrid backend: the river training program builder (docs/design/m6.md, multiplatform.md §5.4). Device- and
// orchestration-independent: HybridSolver<Device> (hybrid_solver_impl.hpp) builds its RiverTables with it, and
// the CUDA kernel tests (tests/cuda/test_cuda_river.cpp) feed their test-only offload from it.
#pragma once

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <vector>

#include "core/cpu_engine.hpp"
#include "hybrid/gpu_device.hpp"

namespace gs::hybrid {

// Appends traverser p's program (subtree programs, decision ops, child rows, terminal lane groups of `lanes`
// terminals) for every river subtree root of the engine to T.progs[p] / decs[p] / child_rows[p] / terms[p], in
// root order (SubtreeProg index = root index). Offsets are arena bytes (river board 0, per board); max_rows
// grows to the most workspace rows a subtree needs (its rows + a zero row + a junk row).
inline void build_river_program(const gs::detail::CpuEngine& eng, int p, int lanes, RiverTables& T,
                                uint32_t& max_rows) {
  std::vector<SubtreeProg>& P = T.progs[size_t(p)];
  std::vector<DecOp>& D = T.decs[size_t(p)];
  std::vector<uint32_t>& C = T.child_rows[size_t(p)];
  std::vector<TermGroup>& TG = T.terms[size_t(p)];
  const ActionTree& tree = *eng.tree;
  const size_t n_nodes = tree.size();
  std::vector<uint32_t> own(n_nodes, UINT32_MAX), owner(n_nodes, UINT32_MAX), cfv(n_nodes, UINT32_MAX);
  std::vector<uint32_t> nodes, stack;
  for (int r = 0; r < eng.n_roots; ++r) {
    const uint32_t root = eng.all_root_node[size_t(r)];
    const int32_t parent = eng.all_root_parent[size_t(r)];
    if (parent < 0) throw std::logic_error("HybridSolver: river subtree without a parent chance node");
    nodes.clear();
    stack.assign(1, root);
    while (!stack.empty()) {
      const uint32_t n = stack.back();
      stack.pop_back();
      nodes.push_back(n);
      for (uint32_t c : tree.children(n)) stack.push_back(c);
    }
    std::sort(nodes.begin(), nodes.end());
    uint32_t rows = 0;
    for (uint32_t n : nodes) own[n] = rows++;
    // Reach rows: a child of the traverser's own decision node reads its parent's reach row.
    for (uint32_t n : nodes) {
      const TreeNode& N = tree.node(n);
      const bool alias = n != root && tree.node(uint32_t(N.parent)).kind == NodeKind::kDecision &&
                         tree.node(uint32_t(N.parent)).player == p;
      owner[n] = alias ? owner[uint32_t(N.parent)] : own[n];
    }
    // cfv rows: a fold (or, with rake, a showdown) whose reach is in its own row gets a second row (those steps
    // read the reach of the same combo while writing, so they never run in place); everything else is in its
    // own row.
    const bool raked = eng.spot.raked;
    for (uint32_t n : nodes) {
      const TreeNode& N = tree.node(n);
      const bool reads_same = N.kind == NodeKind::kFold || (raked && N.kind == NodeKind::kShowdown);
      cfv[n] = reads_same && owner[n] == own[n] ? rows++ : own[n];
    }
    const uint32_t zero = rows, junk = rows + 1;
    max_rows = std::max(max_rows, rows + 2);

    SubtreeProg pg;
    pg.root_row = own[root];
    pg.out_row = cfv[root];
    const uint32_t po = eng.owner[size_t(p)][uint32_t(parent)];
    pg.parent_off = eng.scr_off[po];
    pg.parent_bs = eng.scr_bs[po];
    pg.dec_begin = uint32_t(D.size());
    for (uint32_t n : nodes) {
      const TreeNode& N = tree.node(n);
      if (N.kind != NodeKind::kDecision) continue;
      DecOp op;
      op.opp = N.player != p;
      op.k = uint32_t(N.num_children);
      op.reach_row = owner[n];
      op.out_row = own[n];
      op.child = uint32_t(C.size() / 2);
      op.st = uint32_t(eng.layout.strategy_stride(N.player));
      op.u = 1.0f / float(N.num_children);
      op.reg_off = eng.reg_off[n];
      op.cum_off = eng.cum_off[n];
      op.bs = eng.strat_bs[n];
      op.ast = eng.opts.compact_average ? uint32_t(eng.layout.average_stride(N.player)) : 0;
      for (uint32_t c : tree.children(n)) {
        C.push_back(own[c]);
        C.push_back(cfv[c]);
      }
      D.push_back(op);
    }
    pg.dec_end = uint32_t(D.size());
    for (int kind = 0; kind < 2; ++kind) {
      const NodeKind nk = kind == 0 ? NodeKind::kShowdown : NodeKind::kFold;
      (kind == 0 ? pg.sd_begin : pg.fd_begin) = uint32_t(TG.size());
      std::vector<uint32_t> mine;
      for (uint32_t n : nodes)
        if (tree.node(n).kind == nk) mine.push_back(n);
      for (size_t i = 0; i < mine.size(); i += size_t(lanes)) {
        TermGroup g;
        for (int l = 0; l < 4; ++l) {
          const bool real = l < lanes && i + size_t(l) < mine.size();
          const uint32_t n = real ? mine[i + size_t(l)] : 0;
          g.in[l] = real ? owner[n] : zero;
          g.out[l] = real ? cfv[n] : junk;
          g.pay[l] = real ? eng.spot.payoff[size_t(p)][n] : 0.f;
          g.rk[l] = real && raked && nk == NodeKind::kShowdown ? eng.spot.rake_pay[n] : 0.f;
          if (real && (nk == NodeKind::kFold || raked) && g.in[l] == g.out[l])
            throw std::logic_error("HybridSolver: terminal row aliasing");
        }
        TG.push_back(g);
      }
      (kind == 0 ? pg.sd_end : pg.fd_end) = uint32_t(TG.size());
    }
    P.push_back(pg);
  }
}

}  // namespace gs::hybrid
