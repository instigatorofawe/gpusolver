// Terminal-evaluation study (M5): cost per showdown / fold terminal for each implementation,
// on real ranges and all river runouts of a flop.
//
// Usage: terminal_bench [ranges-file] [--terminals K] [--gemm-boards N]
//   ranges-file defaults to bench/data/srp_btn_bb_QsJh2h.txt (lines: "flop <cards>", "oop <holes...>",
//   "ip <holes...>").
#import <Accelerate/Accelerate.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#include <dispatch/dispatch.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <limits>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "gpusolver/terminal_eval.hpp"
#include "metal/context.h"
#include "metal/terminal_kernels.h"

namespace {

using Clock = std::chrono::steady_clock;
double secs_since(Clock::time_point t0) { return std::chrono::duration<double>(Clock::now() - t0).count(); }

template <class F>
double best_of(int reps, F&& f) {
  double best = 1e30;
  for (int r = 0; r < reps; ++r) {
    auto t0 = Clock::now();
    f();
    best = std::min(best, secs_since(t0));
  }
  return best;
}

struct Spot {
  std::vector<gs::Card> flop;
  std::vector<gs::Hole> oop, ip;
};

Spot load_spot(const std::string& path) {
  std::ifstream in(path);
  if (!in) throw std::runtime_error("cannot open " + path);
  Spot s;
  std::string line;
  while (std::getline(in, line)) {
    std::istringstream ls(line);
    std::string tag, tok;
    ls >> tag;
    if (tag == "flop") {
      ls >> tok;
      s.flop = *gs::parse_cards(tok);
    } else {
      auto& dst = tag == "oop" ? s.oop : s.ip;
      while (ls >> tok) {
        auto cs = gs::parse_cards(tok);
        dst.push_back({(*cs)[0], (*cs)[1]});
      }
    }
  }
  return s;
}

struct Batch {
  int K = 0, B = 0, nt = 0, no = 0;
  id<MTLBuffer> reach, out, payoff;  // shared memory: [K][B][no], [K][B][nt], [K]
  float* reach_at(int k, int b) const { return (float*)reach.contents + (size_t(k) * B + b) * no; }
  float* out_at(int k, int b) const { return (float*)out.contents + (size_t(k) * B + b) * nt; }
  const float* pay() const { return (const float*)payoff.contents; }
};

// Validates `out` for a sample of (terminal, board) items against the naive reference.
double validate(const gs::RiverTerminalIndex& ix, const Batch& bt, bool fold, int samples = 24) {
  std::mt19937 rng(3);
  std::vector<float> ref(bt.nt);
  double worst = 0;
  for (int s = 0; s < samples; ++s) {
    const int k = int(rng() % bt.K), b = int(rng() % bt.B);
    const float* r = bt.reach_at(k, b);
    if (fold) gs::fold_naive(ix, b, r, bt.pay()[k], ref.data());
    else gs::showdown_naive(ix, b, r, bt.pay()[k], ref.data());
    double scale = 0;
    for (int j = 0; j < bt.no; ++j) scale += r[j];
    scale *= std::fabs(bt.pay()[k]);
    const float* o = bt.out_at(k, b);
    for (int i = 0; i < bt.nt; ++i) worst = std::max(worst, std::fabs(double(o[i]) - ref[i]) / scale);
  }
  return worst;
}

void clear_out(const Batch& bt) { std::memset(bt.out.contents, 0xFF, bt.out.length); }  // NaN-fill

// Runs `per_board(b)` for boards [0, nb) either serially or across all cores.
void for_boards(int nb, bool parallel, const std::function<void(int)>& per_board) {
  if (!parallel) {
    for (int b = 0; b < nb; ++b) per_board(b);
    return;
  }
  dispatch_apply(size_t(nb), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
                 ^(size_t b) { per_board(int(b)); });
}

template <int W>
void run_scan(const gs::RiverTerminalIndex& ix, const Batch& bt, int b, bool fold) {
  for (int k0 = 0; k0 < bt.K; k0 += W) {
    const float* r[W];
    float* o[W];
    for (int w = 0; w < W; ++w) {
      r[w] = bt.reach_at(k0 + w, b);
      o[w] = bt.out_at(k0 + w, b);
    }
    if (fold) gs::fold_scan<W>(ix, b, r, bt.pay() + k0, o);
    else gs::showdown_scan<W>(ix, b, r, bt.pay() + k0, o);
  }
}

struct Row {
  std::string name;
  double ns_1t = NAN;    // single-thread CPU-ns per terminal
  double ns_wall = NAN;  // wall ns per terminal using the whole machine (all cores or GPU)
  double err = NAN;
};

void print_rows(const char* title, const std::vector<Row>& rows) {
  std::printf("\n  %s\n  %-40s %16s %16s %12s\n", title, "implementation", "1-thread ns/term",
              "machine ns/term", "max rel err");
  for (const auto& r : rows) {
    auto f = [](double v) {
      char buf[32];
      if (std::isnan(v)) std::snprintf(buf, sizeof buf, "%16s", "-");
      else std::snprintf(buf, sizeof buf, "%16.1f", v);
      return std::string(buf);
    };
    std::printf("  %-40s %s %s %12.1e\n", r.name.c_str(), f(r.ns_1t).c_str(), f(r.ns_wall).c_str(), r.err);
  }
}

struct Results {
  std::vector<Row> showdown, fold;
};

void bench_direction(gs::metal::Context& ctx, const char* label, std::vector<gs::Hole> trav,
                     std::vector<gs::Hole> opp, const std::vector<std::array<gs::Card, 5>>& boards, int K,
                     int gemm_boards, Results& res, bool first) {
  auto t0 = Clock::now();
  gs::RiverTerminalIndex ix(std::move(trav), std::move(opp), boards);
  const double build_s = secs_since(t0);
  const int B = ix.n_boards(), nt = ix.n_trav(), no = ix.n_opp();
  std::printf("\n== %s: traverser %d hands, opponent %d hands, %d boards x %d terminals (index build %.0f ms)\n",
              label, nt, no, B, K, build_s * 1e3);

  Batch bt;
  bt.K = K, bt.B = B, bt.nt = nt, bt.no = no;
  bt.reach = ctx.shared_buffer(size_t(K) * B * no * sizeof(float));
  bt.out = ctx.shared_buffer(size_t(K) * B * nt * sizeof(float));
  bt.payoff = ctx.shared_buffer(size_t(K) * sizeof(float));
  std::mt19937 rng(1);
  std::uniform_real_distribution<float> u(0.f, 1.f);
  for (int k = 0; k < K; ++k) {
    ((float*)bt.payoff.contents)[k] = 0.5f + 4.f * u(rng);
    for (int b = 0; b < B; ++b) {
      float* r = bt.reach_at(k, b);
      for (int j = 0; j < no; ++j) r[j] = (ix.opp_rank(b, j) == 0 || u(rng) < 0.15f) ? 0.f : u(rng);
    }
  }
  const double terms_all = double(K) * B;
  const int b1 = std::min(B, 48);  // boards used for single-thread timing
  const double terms_1t = double(K) * b1;

  // ---------------- Showdown ----------------
  auto cpu_variant = [&](std::vector<Row>& rows, const std::string& name, bool fold,
                         const std::function<void(int)>& per_board) {
    Row row{name};
    row.ns_1t = best_of(2, [&] { for_boards(b1, false, per_board); }) / terms_1t * 1e9;
    clear_out(bt);
    row.ns_wall = best_of(3, [&] { for_boards(B, true, per_board); }) / terms_all * 1e9;
    row.err = validate(ix, bt, fold);
    rows.push_back(row);
  };

  std::vector<Row> sd, fd;
  cpu_variant(sd, "CPU sweep f64 (postflop-solver style)", false, [&](int b) {
    for (int k = 0; k < K; ++k) gs::showdown_sweep_f64(ix, b, bt.reach_at(k, b), bt.pay()[k], bt.out_at(k, b));
  });
  cpu_variant(sd, "CPU scan f32, 1 terminal/pass", false, [&](int b) { run_scan<1>(ix, bt, b, false); });
  cpu_variant(sd, "CPU scan f32, 4 terminals/pass (NEON)", false, [&](int b) { run_scan<4>(ix, bt, b, false); });
  cpu_variant(sd, "CPU scan f32, 8 terminals/pass (NEON)", false, [&](int b) { run_scan<8>(ix, bt, b, false); });

  cpu_variant(fd, "CPU bins f64 (postflop-solver style)", true, [&](int b) {
    for (int k = 0; k < K; ++k) gs::fold_bins_f64(ix, b, bt.reach_at(k, b), bt.pay()[k], bt.out_at(k, b));
  });
  cpu_variant(fd, "CPU card-sum f32, 1 terminal/pass", true, [&](int b) { run_scan<1>(ix, bt, b, true); });
  cpu_variant(fd, "CPU card-sum f32, 8 terminals/pass (NEON)", true, [&](int b) { run_scan<8>(ix, bt, b, true); });

  // ---------------- GPU (custom kernels) ----------------
  id<MTLBuffer> order = ctx.shared_buffer(ix.concat_order().size() * 2);
  std::memcpy(order.contents, ix.concat_order().data(), order.length);
  id<MTLBuffer> segs = ctx.shared_buffer(ix.segments().size() * 2);
  std::memcpy(segs.contents, ix.segments().data(), segs.length);
  id<MTLBuffer> lks = ctx.shared_buffer(ix.lookups().size() * sizeof(gs::TravLookup));
  std::memcpy(lks.contents, ix.lookups().data(), lks.length);
  id<MTLBuffer> same = ctx.shared_buffer(ix.same_hand().size() * 2);
  std::memcpy(same.contents, ix.same_hand().data(), same.length);
  id<MTLBuffer> board_index = ctx.shared_buffer(size_t(B) * 2);  // identity: tables are in row order
  for (int b = 0; b < B; ++b) ((uint16_t*)board_index.contents)[b] = uint16_t(b);
  gs::metal::TerminalParams params;
  params.n_trav = params.trav_stride = uint32_t(nt);
  params.n_opp = params.opp_stride = uint32_t(no);
  params.concat_stride = uint32_t(ix.concat_stride());
  params.n_boards = uint32_t(B);
  params.n_terminals = uint32_t(K);

  // Times one GPU kernel configuration over the whole batch; returns best GPU ns per terminal.
  // tg_mem: threadgroup(0) bytes (prefix array for the showdown kernel).
  auto gpu_time = [&](const std::string& kernel, bool fold, int lanes, int tg, size_t tg_mem) {
    id<MTLComputePipelineState> pso = ctx.pipeline(kernel);
    if (NSUInteger(tg) > pso.maxTotalThreadsPerThreadgroup) return std::numeric_limits<double>::quiet_NaN();
    double best = 1e30;
    for (int rep = 0; rep < 6; ++rep) {  // first rep warms up clocks/caches
      id<MTLCommandBuffer> cb = [ctx.queue() commandBuffer];
      id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
      [enc setComputePipelineState:pso];
      [enc setBuffer:bt.reach offset:0 atIndex:0];
      [enc setBuffer:bt.out offset:0 atIndex:1];
      [enc setBuffer:bt.payoff offset:0 atIndex:2];
      [enc setBuffer:order offset:0 atIndex:3];
      [enc setBuffer:segs offset:0 atIndex:4];
      [enc setBuffer:lks offset:0 atIndex:5];
      [enc setBytes:&params length:sizeof(params) atIndex:6];
      [enc setBuffer:same offset:0 atIndex:7];
      [enc setBuffer:board_index offset:0 atIndex:gs::metal::kTermBoardIndex];
      if (tg_mem) [enc setThreadgroupMemoryLength:(tg_mem + 15) / 16 * 16 atIndex:0];
      [enc dispatchThreadgroups:MTLSizeMake(K / lanes, B, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
      [enc endEncoding];
      [cb commit];
      [cb waitUntilCompleted];
      if (cb.error) throw std::runtime_error(cb.error.localizedDescription.UTF8String);
      if (rep > 0) best = std::min(best, cb.GPUEndTime - cb.GPUStartTime);
    }
    return best / terms_all * 1e9;
  };
  auto gpu_row = [&](std::vector<Row>& rows, const std::string& label, const std::string& kernel, bool fold,
                     int lanes, int tg, size_t tg_mem) {
    clear_out(bt);
    Row row{label};
    row.ns_wall = gpu_time(kernel, fold, lanes, tg, tg_mem);
    row.err = validate(ix, bt, fold);
    rows.push_back(row);
  };
  // Sweep: lanes (terminals per threadgroup) x threadgroup size.
  for (bool fold : {false, true}) {
    std::printf("  GPU %s sweep (GPU ns/terminal):", fold ? "fold" : "showdown");
    double best = 1e30;
    int best_l = 0, best_tg = 0;
    for (int lanes : {1, 2, 4}) {
      for (int tg : {64, 128, 256, 512}) {
        const size_t mem = fold ? 0 : size_t(ix.concat_stride() + 1) * lanes * sizeof(float);
        if (mem > 32768) continue;
        const std::string k = std::string(fold ? "fold_scan_l" : "showdown_scan_l") + std::to_string(lanes);
        const double ns = gpu_time(k, fold, lanes, tg, mem);
        std::printf(" L%d/%d=%.1f", lanes, tg, ns);
        if (ns < best) best = ns, best_l = lanes, best_tg = tg;
      }
    }
    std::printf("\n");
    if (!fold) {  // ablation at the best config: where does the time go?
      const size_t m = size_t(ix.concat_stride() + 1) * best_l * sizeof(float);
      const std::string k = "showdown_scan_l" + std::to_string(best_l);
      double t[4];
      for (uint32_t mode = 0; mode < 4; ++mode) {
        params.mode = mode;
        t[mode] = gpu_time(k, false, best_l, best_tg, m);
      }
      params.mode = 0;
      std::printf("  ablation (L%d/%d): full %.1f | no outputs %.1f | no gather %.1f | scan only (no gather, no outputs) %.1f ns\n",
                  best_l, best_tg, t[0], t[1], t[2], t[3]);
    }
    const size_t mem = fold ? 0 : size_t(ix.concat_stride() + 1) * best_l * sizeof(float);
    const std::string k = std::string(fold ? "fold_scan_l" : "showdown_scan_l") + std::to_string(best_l);
    gpu_row(fold ? fd : sd,
            "GPU scan, best: " + std::to_string(best_l) + " terms/TG, " + std::to_string(best_tg) + " thr", k, fold,
            best_l, best_tg, mem);
  }

  // ---------------- Dense GEMM: V_b = S_b (nt x no) * R_b (no x K) ----------------
  const int GB = std::min(gemm_boards, B);
  {
    std::vector<float> S(size_t(GB) * nt * no), R(size_t(GB) * no * K), V(size_t(GB) * nt * K);
    const auto& T = ix.trav_holes();
    const auto& O = ix.opp_holes();
    for (int b = 0; b < GB; ++b) {
      float* s = &S[size_t(b) * nt * no];
      for (int i = 0; i < nt; ++i)
        for (int j = 0; j < no; ++j) {
          const int ri = ix.trav_rank(b, i), rj = ix.opp_rank(b, j);
          const bool ok = ri && rj && !(T[i].mask() & O[j].mask());
          s[size_t(i) * no + j] = ok ? float((ri > rj) - (ri < rj)) : 0.f;
        }
      for (int j = 0; j < no; ++j)
        for (int k = 0; k < K; ++k) R[(size_t(b) * no + j) * K + k] = bt.reach_at(k, b)[j];
    }
    auto gemm_err = [&](const float* Vp, int vstride_b) {
      // Compare V*payoff with the naive reference on a few (board, terminal) pairs.
      std::vector<float> ref(nt);
      double worst = 0;
      for (int s = 0; s < 8; ++s) {
        const int b = s * GB / 8, k = (s * 7) % K;
        gs::showdown_naive(ix, b, bt.reach_at(k, b), bt.pay()[k], ref.data());
        double scale = 0;
        for (int j = 0; j < no; ++j) scale += bt.reach_at(k, b)[j];
        scale *= bt.pay()[k];
        for (int i = 0; i < nt; ++i)
          worst = std::max(worst, std::fabs(double(Vp[size_t(b) * vstride_b + size_t(i) * K + k]) * bt.pay()[k] -
                                            ref[i]) / scale);
      }
      return worst;
    };
    const double gterms = double(GB) * K;
    {
      Row row{"Accelerate sgemm per board (BLAS threads)"};
      BLASSetThreading(BLAS_THREADING_MULTI_THREADED);
      row.ns_wall = best_of(3, [&] {
        for (int b = 0; b < GB; ++b)
          cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, nt, K, no, 1.f, &S[size_t(b) * nt * no], no,
                      &R[size_t(b) * no * K], K, 0.f, &V[size_t(b) * nt * K], K);
      }) / gterms * 1e9;
      row.err = gemm_err(V.data(), nt * K);
      sd.push_back(row);
    }
    {
      Row row{"Accelerate sgemm, 1 board/core (GCD)"};
      BLASSetThreading(BLAS_THREADING_SINGLE_THREADED);
      float* Sp = S.data();
      float* Rp = R.data();
      float* Vp = V.data();
      const size_t sstride = size_t(nt) * no, rstride = size_t(no) * K, vstride = size_t(nt) * K;
      row.ns_wall = best_of(3, [&] {
        dispatch_apply(size_t(GB), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t b) {
          cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, nt, K, no, 1.f, Sp + b * sstride, no,
                      Rp + b * rstride, K, 0.f, Vp + b * vstride, K);
        });
      }) / gterms * 1e9;
      row.err = gemm_err(V.data(), nt * K);
      BLASSetThreading(BLAS_THREADING_MULTI_THREADED);
      sd.push_back(row);
    }
    for (MPSDataType dt : {MPSDataTypeFloat32, MPSDataTypeFloat16}) {
      const size_t es = dt == MPSDataTypeFloat16 ? 2 : 4;
      id<MTLBuffer> bS = ctx.shared_buffer(S.size() * es), bR = ctx.shared_buffer(R.size() * es),
                    bV = ctx.shared_buffer(V.size() * es);
      auto fill = [&](id<MTLBuffer> buf, const std::vector<float>& src) {
        if (es == 4) std::memcpy(buf.contents, src.data(), src.size() * 4);
        else {
          auto* h = (__fp16*)buf.contents;
          for (size_t i = 0; i < src.size(); ++i) h[i] = __fp16(src[i]);
        }
      };
      fill(bS, S);
      fill(bR, R);
      auto desc = [&](int rows, int cols) {
        return [MPSMatrixDescriptor matrixDescriptorWithRows:rows
                                                     columns:cols
                                                    matrices:GB
                                                    rowBytes:cols * es
                                                 matrixBytes:size_t(rows) * cols * es
                                                    dataType:dt];
      };
      MPSMatrix* mS = [[MPSMatrix alloc] initWithBuffer:bS descriptor:desc(nt, no)];
      MPSMatrix* mR = [[MPSMatrix alloc] initWithBuffer:bR descriptor:desc(no, K)];
      MPSMatrix* mV = [[MPSMatrix alloc] initWithBuffer:bV descriptor:desc(nt, K)];
      MPSMatrixMultiplication* mm = [[MPSMatrixMultiplication alloc] initWithDevice:ctx.device()
                                                                      transposeLeft:NO
                                                                     transposeRight:NO
                                                                         resultRows:nt
                                                                      resultColumns:K
                                                                    interiorColumns:no
                                                                              alpha:1.0
                                                                               beta:0.0];
      mm.batchStart = 0;
      mm.batchSize = GB;
      double best = 1e30;
      for (int rep = 0; rep < 6; ++rep) {
        id<MTLCommandBuffer> cb = [ctx.queue() commandBuffer];
        [mm encodeToCommandBuffer:cb leftMatrix:mS rightMatrix:mR resultMatrix:mV];
        [cb commit];
        [cb waitUntilCompleted];
        if (rep > 0) best = std::min(best, cb.GPUEndTime - cb.GPUStartTime);
      }
      std::vector<float> Vf(V.size());
      if (es == 4) std::memcpy(Vf.data(), bV.contents, Vf.size() * 4);
      else {
        auto* h = (const __fp16*)bV.contents;
        for (size_t i = 0; i < Vf.size(); ++i) Vf[i] = float(h[i]);
      }
      Row row{std::string("MPS batched GEMM ") + (es == 2 ? "fp16" : "fp32")};
      row.ns_wall = best / gterms * 1e9;
      row.err = gemm_err(Vf.data(), nt * K);
      sd.push_back(row);
    }
  }

  print_rows("Showdown", sd);
  print_rows("Fold", fd);
  // Accumulate (average over directions).
  auto acc = [&](std::vector<Row>& dst, const std::vector<Row>& src) {
    if (first) {
      dst = src;
      return;
    }
    for (size_t i = 0; i < src.size(); ++i) {
      dst[i].ns_1t = 0.5 * (dst[i].ns_1t + src[i].ns_1t);
      dst[i].ns_wall = 0.5 * (dst[i].ns_wall + src[i].ns_wall);
      dst[i].err = std::max(dst[i].err, src[i].err);
    }
  };
  acc(res.showdown, sd);
  acc(res.fold, fd);
}

}  // namespace

int main(int argc, char** argv) {
  @autoreleasepool {
    std::string path = GPUSOLVER_SOURCE_DIR "/bench/data/srp_btn_bb_QsJh2h.txt";
    int K = 64, gemm_boards = 96;
    for (int i = 1; i < argc; ++i) {
      if (!std::strcmp(argv[i], "--terminals") && i + 1 < argc) K = std::atoi(argv[++i]);
      else if (!std::strcmp(argv[i], "--gemm-boards") && i + 1 < argc) gemm_boards = std::atoi(argv[++i]);
      else path = argv[i];
    }
    K = (K + 7) / 8 * 8;  // multiple of the widest SIMD batch
    Spot spot = load_spot(path);
    std::vector<std::array<gs::Card, 5>> boards;
    const gs::CardMask fm = gs::mask_of(spot.flop);
    for (int t = 0; t < 52; ++t)
      for (int r = t + 1; r < 52; ++r)
        if (!(fm & (gs::card_bit(gs::Card(t)) | gs::card_bit(gs::Card(r)))))
          boards.push_back({spot.flop[0], spot.flop[1], spot.flop[2], gs::Card(t), gs::Card(r)});

    gs::metal::Context ctx;
    std::printf("%s\nspot %s: flop", ctx.description().c_str(), path.c_str());
    for (auto c : spot.flop) std::printf(" %s", gs::card_string(c).c_str());
    std::printf(", OOP %zu hands, IP %zu hands, %zu river boards\n", spot.oop.size(), spot.ip.size(), boards.size());

    Results res;
    bench_direction(ctx, "OOP traverses", spot.oop, spot.ip, boards, K, gemm_boards, res, true);
    bench_direction(ctx, "IP traverses", spot.ip, spot.oop, boards, K, gemm_boards, res, false);

    std::printf("\n== Average over both directions (postflop-solver measured in-solver: showdown ~1500 CPU-ns, "
                "fold ~940 CPU-ns per terminal; ~135 / ~85 wall-ns at its 11-core occupancy)\n");
    print_rows("Showdown", res.showdown);
    print_rows("Fold", res.fold);
  }
  return 0;
}
