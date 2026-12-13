// Exact 3-way NLHE postflop solver (multithreaded CPU DCFR with f32 and c16 storage).
#include "gpusolver/mw3/solver.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "core/solver_common.hpp"
#include "gpusolver/arena.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/isomorphism.hpp"
#include "gpusolver/mw3/layout.hpp"
#include "gpusolver/mw3/terminal.hpp"
#include "gpusolver/solver.hpp"
#include "gpusolver/thread_pool.hpp"

// Never fuse a * b + c so DCFR arithmetic matches RefSolver / CpuSolver rounding.
#if defined(__clang__)
#pragma clang fp contract(off)
#endif

namespace gs::mw3 {

namespace {

constexpr std::array<int, 2> opponents_of(int trav) {
  return {trav == 0 ? 1 : 0, trav == 2 ? 1 : 2};
}

CardMask validate_and_mask_board(const spot::MultiwayTree& tree, const std::vector<Card>& board) {
  const int expected = 3 + street_index(tree.config().initial_street);
  if (int(board.size()) != expected) {
    throw std::invalid_argument("Mw3Solver: board length (" + std::to_string(board.size()) +
                                ") does not match initial street (expected " + std::to_string(expected) + ")");
  }
  CardMask mask = 0;
  for (Card c : board) {
    if (c >= kNumCards) throw std::invalid_argument("Mw3Solver: invalid board card");
    const CardMask bit = card_bit(c);
    if (mask & bit) throw std::invalid_argument("Mw3Solver: duplicate card on board");
    mask |= bit;
  }
  return mask;
}

void validate_and_extract_hands(std::array<PrivateHands, kPlayers>&& in,
                                std::array<std::vector<Hole>, kPlayers>& holes,
                                std::array<std::vector<float>, kPlayers>& weights) {
  for (int p = 0; p < kPlayers; ++p) {
    auto& ph = in[size_t(p)];
    if (ph.hands.empty()) {
      throw std::invalid_argument("Mw3Solver: empty hand list for player " + std::to_string(p));
    }
    if (ph.weights.size() != ph.hands.size()) {
      throw std::invalid_argument("Mw3Solver: weights size does not match hands size for player " +
                                  std::to_string(p));
    }
    if (ph.hands.size() > size_t(kNumCombos)) {
      throw std::invalid_argument("Mw3Solver: too many hands for player " + std::to_string(p));
    }
    for (const Hole& h : ph.hands) {
      if (h.c1 >= kNumCards || h.c2 >= kNumCards || h.c1 == h.c2) {
        throw std::invalid_argument("Mw3Solver: invalid hole cards for player " + std::to_string(p));
      }
    }
    for (float w : ph.weights) {
      if (!(w > 0.f) || !std::isfinite(w)) {
        throw std::invalid_argument("Mw3Solver: weights must be finite and > 0 for player " + std::to_string(p));
      }
    }
    holes[size_t(p)] = std::move(ph.hands);
    weights[size_t(p)] = std::move(ph.weights);
  }
}

typedef float vf4 __attribute__((ext_vector_type(4)));
typedef int32_t vi4 __attribute__((ext_vector_type(4)));

inline vf4 load_vf4(const float* p) {
  vf4 v;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

inline void store_vf4(float* p, vf4 v) {
  std::memcpy(p, &v, sizeof(v));
}

inline vf4 sel_vf4(vi4 mask, vf4 a, vf4 b) {
  return (vf4)(((vi4)a & mask) | ((vi4)b & ~mask));
}

inline void normalize_rows_f32(const float* __restrict src, size_t src_stride, int k, int n, bool clamp,
                               float* __restrict dst, size_t dst_stride) {
  alignas(64) float denom[kNumCombos];
  const float uniform = 1.0f / float(k);
  const vf4 vzero = {0.f, 0.f, 0.f, 0.f};
  const vf4 vunif = {uniform, uniform, uniform, uniform};
  for (int a = 0; a < k; ++a) {
    const float* __restrict s = src + size_t(a) * src_stride;
    float* __restrict d = dst + size_t(a) * dst_stride;
    int i = 0;
    if (clamp) {
      if (a == 0) {
        for (; i + 4 <= n; i += 4) {
          const vf4 sv = load_vf4(s + i);
          const vf4 x = sel_vf4(sv > vzero, sv, vzero);
          store_vf4(d + i, x);
          store_vf4(denom + i, x);
        }
        for (; i < n; ++i) {
          const float x = s[i] > 0.f ? s[i] : 0.f;
          d[i] = x;
          denom[i] = x;
        }
      } else {
        for (; i + 4 <= n; i += 4) {
          const vf4 sv = load_vf4(s + i);
          const vf4 x = sel_vf4(sv > vzero, sv, vzero);
          store_vf4(d + i, x);
          store_vf4(denom + i, load_vf4(denom + i) + x);
        }
        for (; i < n; ++i) {
          const float x = s[i] > 0.f ? s[i] : 0.f;
          d[i] = x;
          denom[i] += x;
        }
      }
    } else {
      if (a == 0) {
        for (; i + 4 <= n; i += 4) {
          const vf4 x = load_vf4(s + i);
          store_vf4(d + i, x);
          store_vf4(denom + i, x);
        }
        for (; i < n; ++i) {
          const float x = s[i];
          d[i] = x;
          denom[i] = x;
        }
      } else {
        for (; i + 4 <= n; i += 4) {
          const vf4 x = load_vf4(s + i);
          store_vf4(d + i, x);
          store_vf4(denom + i, load_vf4(denom + i) + x);
        }
        for (; i < n; ++i) {
          const float x = s[i];
          d[i] = x;
          denom[i] += x;
        }
      }
    }
  }
  const vi4 vizero = {0, 0, 0, 0};
  for (int a = 0; a < k; ++a) {
    float* __restrict d = dst + size_t(a) * dst_stride;
    int i = 0;
    for (; i + 4 <= n; i += 4) {
      const vf4 dn = load_vf4(denom + i);
      const vi4 is_zero = ((vi4)dn == vizero);
      store_vf4(d + i, sel_vf4(is_zero, vunif, load_vf4(d + i) / dn));
    }
    for (; i < n; ++i) {
      d[i] = std::bit_cast<uint32_t>(denom[i]) == 0 ? uniform : d[i] / denom[i];
    }
  }
}

inline void normalize_rows_c16_regret(const uint8_t* __restrict block, size_t stride, int k, int n,
                                      float* __restrict out, size_t out_stride) {
  alignas(64) float denom[kNumCombos];
  const int16_t* __restrict q = reinterpret_cast<const int16_t*>(block + kC16HeaderBytes);
  const float uniform = 1.0f / float(k);
#if defined(__aarch64__)
  const int16x8_t vzero_s16 = vdupq_n_s16(0);
  for (int a = 0; a < k; ++a) {
    const int16_t* __restrict qa = q + size_t(a) * stride;
    float* __restrict d = out + size_t(a) * out_stride;
    int i = 0;
    if (a == 0) {
      for (; i + 8 <= n; i += 8) {
        const int16x8_t vp = vmaxq_s16(vld1q_s16(qa + i), vzero_s16);
        const float32x4_t f0 = vcvtq_f32_s32(vmovl_s16(vget_low_s16(vp)));
        const float32x4_t f1 = vcvtq_f32_s32(vmovl_s16(vget_high_s16(vp)));
        vst1q_f32(d + i, f0);
        vst1q_f32(d + i + 4, f1);
        vst1q_f32(denom + i, f0);
        vst1q_f32(denom + i + 4, f1);
      }
      for (; i < n; ++i) {
        const int16_t v = qa[i];
        const float x = v > 0 ? float(v) : 0.f;
        d[i] = x;
        denom[i] = x;
      }
    } else {
      for (; i + 8 <= n; i += 8) {
        const int16x8_t vp = vmaxq_s16(vld1q_s16(qa + i), vzero_s16);
        const float32x4_t f0 = vcvtq_f32_s32(vmovl_s16(vget_low_s16(vp)));
        const float32x4_t f1 = vcvtq_f32_s32(vmovl_s16(vget_high_s16(vp)));
        vst1q_f32(d + i, f0);
        vst1q_f32(d + i + 4, f1);
        vst1q_f32(denom + i, vaddq_f32(vld1q_f32(denom + i), f0));
        vst1q_f32(denom + i + 4, vaddq_f32(vld1q_f32(denom + i + 4), f1));
      }
      for (; i < n; ++i) {
        const int16_t v = qa[i];
        const float x = v > 0 ? float(v) : 0.f;
        d[i] = x;
        denom[i] += x;
      }
    }
  }
  const float32x4_t vzero_f = vdupq_n_f32(0.f);
  const float32x4_t vunif_f = vdupq_n_f32(uniform);
  for (int a = 0; a < k; ++a) {
    float* __restrict d = out + size_t(a) * out_stride;
    int i = 0;
    for (; i + 8 <= n; i += 8) {
      const float32x4_t dn0 = vld1q_f32(denom + i);
      const float32x4_t dn1 = vld1q_f32(denom + i + 4);
      vst1q_f32(d + i, vbslq_f32(vcgtq_f32(dn0, vzero_f), vdivq_f32(vld1q_f32(d + i), dn0), vunif_f));
      vst1q_f32(d + i + 4, vbslq_f32(vcgtq_f32(dn1, vzero_f), vdivq_f32(vld1q_f32(d + i + 4), dn1), vunif_f));
    }
    for (; i < n; ++i) {
      d[i] = denom[i] > 0.f ? d[i] / denom[i] : uniform;
    }
  }
#else
  for (int a = 0; a < k; ++a) {
    const int16_t* __restrict qa = q + size_t(a) * stride;
    float* __restrict d = out + size_t(a) * out_stride;
    for (int i = 0; i < n; ++i) {
      const int16_t v = qa[i];
      const float x = v > 0 ? float(v) : 0.f;
      d[i] = x;
      denom[i] = (a == 0) ? x : denom[i] + x;
    }
  }
  for (int a = 0; a < k; ++a) {
    float* __restrict d = out + size_t(a) * out_stride;
    for (int i = 0; i < n; ++i) {
      d[i] = denom[i] > 0.f ? d[i] / denom[i] : uniform;
    }
  }
#endif
}

inline void normalize_rows_c16_cum(const uint8_t* __restrict block, size_t stride, int k, int n,
                                   float* __restrict out, size_t out_stride) {
  alignas(64) float denom[kNumCombos];
  const uint16_t* __restrict q = reinterpret_cast<const uint16_t*>(block + kC16HeaderBytes);
  const float uniform = 1.0f / float(k);
#if defined(__aarch64__)
  for (int a = 0; a < k; ++a) {
    const uint16_t* __restrict qa = q + size_t(a) * stride;
    float* __restrict d = out + size_t(a) * out_stride;
    int i = 0;
    if (a == 0) {
      for (; i + 8 <= n; i += 8) {
        const uint16x8_t v = vld1q_u16(qa + i);
        const float32x4_t f0 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(v)));
        const float32x4_t f1 = vcvtq_f32_u32(vmovl_u16(vget_high_u16(v)));
        vst1q_f32(d + i, f0);
        vst1q_f32(d + i + 4, f1);
        vst1q_f32(denom + i, f0);
        vst1q_f32(denom + i + 4, f1);
      }
      for (; i < n; ++i) {
        const float x = float(qa[i]);
        d[i] = x;
        denom[i] = x;
      }
    } else {
      for (; i + 8 <= n; i += 8) {
        const uint16x8_t v = vld1q_u16(qa + i);
        const float32x4_t f0 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(v)));
        const float32x4_t f1 = vcvtq_f32_u32(vmovl_u16(vget_high_u16(v)));
        vst1q_f32(d + i, f0);
        vst1q_f32(d + i + 4, f1);
        vst1q_f32(denom + i, vaddq_f32(vld1q_f32(denom + i), f0));
        vst1q_f32(denom + i + 4, vaddq_f32(vld1q_f32(denom + i + 4), f1));
      }
      for (; i < n; ++i) {
        const float x = float(qa[i]);
        d[i] = x;
        denom[i] += x;
      }
    }
  }
  const float32x4_t vzero_f = vdupq_n_f32(0.f);
  const float32x4_t vunif_f = vdupq_n_f32(uniform);
  for (int a = 0; a < k; ++a) {
    float* __restrict d = out + size_t(a) * out_stride;
    int i = 0;
    for (; i + 8 <= n; i += 8) {
      const float32x4_t dn0 = vld1q_f32(denom + i);
      const float32x4_t dn1 = vld1q_f32(denom + i + 4);
      vst1q_f32(d + i, vbslq_f32(vcgtq_f32(dn0, vzero_f), vdivq_f32(vld1q_f32(d + i), dn0), vunif_f));
      vst1q_f32(d + i + 4, vbslq_f32(vcgtq_f32(dn1, vzero_f), vdivq_f32(vld1q_f32(d + i + 4), dn1), vunif_f));
    }
    for (; i < n; ++i) {
      d[i] = denom[i] > 0.f ? d[i] / denom[i] : uniform;
    }
  }
#else
  for (int a = 0; a < k; ++a) {
    const uint16_t* __restrict qa = q + size_t(a) * stride;
    float* __restrict d = out + size_t(a) * out_stride;
    for (int i = 0; i < n; ++i) {
      const float x = float(qa[i]);
      d[i] = x;
      denom[i] = (a == 0) ? x : denom[i] + x;
    }
  }
  for (int a = 0; a < k; ++a) {
    float* __restrict d = out + size_t(a) * out_stride;
    for (int i = 0; i < n; ++i) {
      d[i] = denom[i] > 0.f ? d[i] / denom[i] : uniform;
    }
  }
#endif
}

inline void update_c16_regret(uint8_t* __restrict block, size_t stride, int k, int n, float alpha, float beta,
                              const float* __restrict child_buf, size_t child_stride,
                              const float* __restrict node_ev, float* __restrict tmp) {
  const float scale = *reinterpret_cast<const float*>(block);
  int16_t* __restrict q = reinterpret_cast<int16_t*>(block + kC16HeaderBytes);
  float max_abs = 0.f;
#if defined(__aarch64__)
  const float32x4_t vscale = vdupq_n_f32(scale);
  const float32x4_t va = vdupq_n_f32(alpha);
  const float32x4_t vb = vdupq_n_f32(beta);
  float32x4_t vmax0 = vdupq_n_f32(0.f);
  float32x4_t vmax1 = vdupq_n_f32(0.f);
  for (int a = 0; a < k; ++a) {
    const int16_t* __restrict qa = q + size_t(a) * stride;
    const float* __restrict cb = child_buf + size_t(a) * child_stride;
    float* __restrict ta = tmp + size_t(a) * stride;
    int i = 0;
    for (; i + 8 <= n; i += 8) {
      const int16x8_t v = vld1q_s16(qa + i);
      const float32x4_t old0 = vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(v))), vscale);
      const float32x4_t old1 = vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(v))), vscale);
      const uint32x4_t neg0 = vcltzq_s32(vreinterpretq_s32_f32(old0));
      const uint32x4_t neg1 = vcltzq_s32(vreinterpretq_s32_f32(old1));
      const float32x4_t coef0 = vbslq_f32(neg0, vb, va);
      const float32x4_t coef1 = vbslq_f32(neg1, vb, va);
      const float32x4_t nr0 = vsubq_f32(vaddq_f32(vmulq_f32(old0, coef0), vld1q_f32(cb + i)), vld1q_f32(node_ev + i));
      const float32x4_t nr1 =
          vsubq_f32(vaddq_f32(vmulq_f32(old1, coef1), vld1q_f32(cb + i + 4)), vld1q_f32(node_ev + i + 4));
      vst1q_f32(ta + i, nr0);
      vst1q_f32(ta + i + 4, nr1);
      vmax0 = vmaxq_f32(vmax0, vabsq_f32(nr0));
      vmax1 = vmaxq_f32(vmax1, vabsq_f32(nr1));
    }
    for (; i < n; ++i) {
      const float old_r = float(qa[i]) * scale;
      const float coef = std::signbit(old_r) ? beta : alpha;
      const float nr = (old_r * coef + cb[i]) - node_ev[i];
      ta[i] = nr;
      max_abs = std::max(max_abs, std::fabs(nr));
    }
  }
  max_abs = std::max(max_abs, vmaxvq_f32(vmaxq_f32(vmax0, vmax1)));
  const float inv = (max_abs > 0.f) ? (32767.0f / max_abs) : 0.f;
  if (!(max_abs > 0.f) || !std::isfinite(max_abs) || !std::isfinite(inv)) {
    *reinterpret_cast<float*>(block) = 0.f;
    for (int a = 0; a < k; ++a) {
      std::fill_n(q + size_t(a) * stride, size_t(n), int16_t(0));
    }
  } else {
    const float new_scale = max_abs / 32767.0f;
    *reinterpret_cast<float*>(block) = new_scale;
    const float32x4_t vinv = vdupq_n_f32(inv);
    const int32x4_t vlo = vdupq_n_s32(-32767);
    const int32x4_t vhi = vdupq_n_s32(32767);
    for (int a = 0; a < k; ++a) {
      int16_t* __restrict qa = q + size_t(a) * stride;
      const float* __restrict ta = tmp + size_t(a) * stride;
      int i = 0;
      for (; i + 8 <= n; i += 8) {
        const int32x4_t q0 = vminq_s32(vmaxq_s32(vcvtnq_s32_f32(vmulq_f32(vld1q_f32(ta + i), vinv)), vlo), vhi);
        const int32x4_t q1 = vminq_s32(vmaxq_s32(vcvtnq_s32_f32(vmulq_f32(vld1q_f32(ta + i + 4), vinv)), vlo), vhi);
        vst1q_s16(qa + i, vcombine_s16(vmovn_s32(q0), vmovn_s32(q1)));
      }
      for (; i < n; ++i) {
        const int v = int(std::lrintf(ta[i] * inv));
        qa[i] = int16_t(std::clamp(v, -32767, 32767));
      }
    }
  }
#else
  for (int a = 0; a < k; ++a) {
    const int16_t* __restrict qa = q + size_t(a) * stride;
    const float* __restrict cb = child_buf + size_t(a) * child_stride;
    float* __restrict ta = tmp + size_t(a) * stride;
    for (int i = 0; i < n; ++i) {
      const float old_r = float(qa[i]) * scale;
      const float coef = std::signbit(old_r) ? beta : alpha;
      const float nr = (old_r * coef + cb[i]) - node_ev[i];
      ta[i] = nr;
      max_abs = std::max(max_abs, std::fabs(nr));
    }
  }
  const float inv = (max_abs > 0.f) ? (32767.0f / max_abs) : 0.f;
  if (!(max_abs > 0.f) || !std::isfinite(max_abs) || !std::isfinite(inv)) {
    *reinterpret_cast<float*>(block) = 0.f;
    for (int a = 0; a < k; ++a) {
      std::fill_n(q + size_t(a) * stride, size_t(n), int16_t(0));
    }
  } else {
    const float new_scale = max_abs / 32767.0f;
    *reinterpret_cast<float*>(block) = new_scale;
    for (int a = 0; a < k; ++a) {
      int16_t* __restrict qa = q + size_t(a) * stride;
      const float* __restrict ta = tmp + size_t(a) * stride;
      for (int i = 0; i < n; ++i) {
        const int v = int(std::lrintf(ta[i] * inv));
        qa[i] = int16_t(std::clamp(v, -32767, 32767));
      }
    }
  }
#endif
}

inline void update_c16_cum(uint8_t* __restrict block, size_t stride, int k, int n, float gamma,
                           const float* __restrict sigma, size_t sigma_stride, float* __restrict tmp) {
  const float scale = *reinterpret_cast<const float*>(block);
  uint16_t* __restrict q = reinterpret_cast<uint16_t*>(block + kC16HeaderBytes);
  float max_val = 0.f;
#if defined(__aarch64__)
  float32x4_t vmax0 = vdupq_n_f32(0.f);
  float32x4_t vmax1 = vdupq_n_f32(0.f);
  if (gamma != 0.f) {
    const float32x4_t vscale = vdupq_n_f32(scale);
    const float32x4_t vgamma = vdupq_n_f32(gamma);
    for (int a = 0; a < k; ++a) {
      const uint16_t* __restrict qa = q + size_t(a) * stride;
      const float* __restrict sga = sigma + size_t(a) * sigma_stride;
      float* __restrict ta = tmp + size_t(a) * stride;
      int i = 0;
      for (; i + 8 <= n; i += 8) {
        const uint16x8_t v = vld1q_u16(qa + i);
        const float32x4_t f0 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(v)));
        const float32x4_t f1 = vcvtq_f32_u32(vmovl_u16(vget_high_u16(v)));
        const float32x4_t nc0 = vaddq_f32(vmulq_f32(vmulq_f32(f0, vscale), vgamma), vld1q_f32(sga + i));
        const float32x4_t nc1 = vaddq_f32(vmulq_f32(vmulq_f32(f1, vscale), vgamma), vld1q_f32(sga + i + 4));
        vst1q_f32(ta + i, nc0);
        vst1q_f32(ta + i + 4, nc1);
        vmax0 = vmaxq_f32(vmax0, nc0);
        vmax1 = vmaxq_f32(vmax1, nc1);
      }
      for (; i < n; ++i) {
        const float nc = float(qa[i]) * scale * gamma + sga[i];
        ta[i] = nc;
        max_val = std::max(max_val, nc);
      }
    }
  } else {
    for (int a = 0; a < k; ++a) {
      const float* __restrict sga = sigma + size_t(a) * sigma_stride;
      float* __restrict ta = tmp + size_t(a) * stride;
      int i = 0;
      for (; i + 8 <= n; i += 8) {
        const float32x4_t nc0 = vld1q_f32(sga + i);
        const float32x4_t nc1 = vld1q_f32(sga + i + 4);
        vst1q_f32(ta + i, nc0);
        vst1q_f32(ta + i + 4, nc1);
        vmax0 = vmaxq_f32(vmax0, nc0);
        vmax1 = vmaxq_f32(vmax1, nc1);
      }
      for (; i < n; ++i) {
        const float nc = sga[i];
        ta[i] = nc;
        max_val = std::max(max_val, nc);
      }
    }
  }
  max_val = std::max(max_val, vmaxvq_f32(vmaxq_f32(vmax0, vmax1)));
  const float inv = (max_val > 0.f) ? (65535.0f / max_val) : 0.f;
  if (!(max_val > 0.f) || !std::isfinite(max_val) || !std::isfinite(inv)) {
    *reinterpret_cast<float*>(block) = 0.f;
    for (int a = 0; a < k; ++a) {
      std::fill_n(q + size_t(a) * stride, size_t(n), uint16_t(0));
    }
  } else {
    const float new_scale = max_val / 65535.0f;
    *reinterpret_cast<float*>(block) = new_scale;
    const float32x4_t vinv = vdupq_n_f32(inv);
    const float32x4_t vzero_f = vdupq_n_f32(0.f);
    const uint32x4_t vhi = vdupq_n_u32(65535u);
    for (int a = 0; a < k; ++a) {
      uint16_t* __restrict qa = q + size_t(a) * stride;
      const float* __restrict ta = tmp + size_t(a) * stride;
      int i = 0;
      for (; i + 8 <= n; i += 8) {
        const uint32x4_t q0 = vminq_u32(vcvtnq_u32_f32(vmaxq_f32(vmulq_f32(vld1q_f32(ta + i), vinv), vzero_f)), vhi);
        const uint32x4_t q1 =
            vminq_u32(vcvtnq_u32_f32(vmaxq_f32(vmulq_f32(vld1q_f32(ta + i + 4), vinv), vzero_f)), vhi);
        vst1q_u16(qa + i, vcombine_u16(vmovn_u32(q0), vmovn_u32(q1)));
      }
      for (; i < n; ++i) {
        const int v = int(std::lrintf(ta[i] * inv));
        qa[i] = uint16_t(std::clamp(v, 0, 65535));
      }
    }
  }
#else
  if (gamma != 0.f) {
    for (int a = 0; a < k; ++a) {
      const uint16_t* __restrict qa = q + size_t(a) * stride;
      const float* __restrict sga = sigma + size_t(a) * sigma_stride;
      float* __restrict ta = tmp + size_t(a) * stride;
      for (int i = 0; i < n; ++i) {
        const float nc = float(qa[i]) * scale * gamma + sga[i];
        ta[i] = nc;
        max_val = std::max(max_val, nc);
      }
    }
  } else {
    for (int a = 0; a < k; ++a) {
      const float* __restrict sga = sigma + size_t(a) * sigma_stride;
      float* __restrict ta = tmp + size_t(a) * stride;
      for (int i = 0; i < n; ++i) {
        const float nc = sga[i];
        ta[i] = nc;
        max_val = std::max(max_val, nc);
      }
    }
  }
  const float inv = (max_val > 0.f) ? (65535.0f / max_val) : 0.f;
  if (!(max_val > 0.f) || !std::isfinite(max_val) || !std::isfinite(inv)) {
    *reinterpret_cast<float*>(block) = 0.f;
    for (int a = 0; a < k; ++a) {
      std::fill_n(q + size_t(a) * stride, size_t(n), uint16_t(0));
    }
  } else {
    const float new_scale = max_val / 65535.0f;
    *reinterpret_cast<float*>(block) = new_scale;
    for (int a = 0; a < k; ++a) {
      uint16_t* __restrict qa = q + size_t(a) * stride;
      const float* __restrict ta = tmp + size_t(a) * stride;
      for (int i = 0; i < n; ++i) {
        const int v = int(std::lrintf(ta[i] * inv));
        qa[i] = uint16_t(std::clamp(v, 0, 65535));
      }
    }
  }
#endif
}

inline void add_f32_to_f64(double* __restrict acc, const float* __restrict src, int n) {
  int i = 0;
#if defined(__aarch64__)
  for (; i + 4 <= n; i += 4) {
    const float32x4_t vf = vld1q_f32(src + i);
    vst1q_f64(acc + i, vaddq_f64(vld1q_f64(acc + i), vcvt_f64_f32(vget_low_f32(vf))));
    vst1q_f64(acc + i + 2, vaddq_f64(vld1q_f64(acc + i + 2), vcvt_f64_f32(vget_high_f32(vf))));
  }
#endif
  for (; i < n; ++i) acc[i] += double(src[i]);
}

inline void scale_f64_to_f32(float* __restrict dst, const double* __restrict acc, double scale, int n) {
  int i = 0;
#if defined(__aarch64__)
  const float64x2_t vs = vdupq_n_f64(scale);
  for (; i + 4 <= n; i += 4) {
    const float32x2_t lo = vcvt_f32_f64(vmulq_f64(vld1q_f64(acc + i), vs));
    const float32x2_t hi = vcvt_f32_f64(vmulq_f64(vld1q_f64(acc + i + 2), vs));
    vst1q_f32(dst + i, vcombine_f32(lo, hi));
  }
#endif
  for (; i < n; ++i) dst[i] = float(acc[i] * scale);
}

struct alignas(kCacheLine) WorkerScratch {
  Mw3TerminalWorkspace term_ws;
  std::vector<float> sigma_tmp;         // max_actions * slot_stride
  std::vector<float> f32_tmp;           // max_actions * slot_stride (c16 dequant/requant scratch)
  std::vector<float> child_buf;         // (max_depth + 1) * max_actions * slot_stride
  std::vector<float> tmp_cfv;           // (max_depth + 1) * slot_stride
  std::vector<double> chance_acc;       // kNumStreets * slot_stride
  std::vector<uint8_t> action_nonzero;  // (max_depth + 1) * max_actions (eval zero-reach pruning)
};

}  // namespace

struct Mw3Solver::Impl {
  enum class Mode { kTrain, kAverage, kBestResponse };

  const spot::MultiwayTree* tree;
  Mw3SolverOptions opts;
  Street initial_street;
  std::array<std::vector<float>, kPlayers> weights;
  std::array<std::vector<CardMask>, kPlayers> hand_mask;
  std::array<std::vector<double>, kPlayers> compat_weight;
  double num_combinations = 0.0;

  Mw3Layout layout;
  Arena arena;
  std::vector<Mw3BoardRanks> board_ranks;
  std::array<std::vector<Mw3PotDecomp>, kPlayers> decomp;

  int max_depth = 0;
  int max_actions = 1;
  size_t slot_stride = 16;
  int par_width = 1;
  int max_par_children = 0;
  Street active_par_street = Street::kFlop;

  std::unique_ptr<ThreadPool> pool;
  std::vector<WorkerScratch> workers;
  std::vector<float> par_cfv;  // max_par_children * slot_stride (used at active_par_street chance node)
  std::array<std::vector<std::vector<int>>, kNumStreets> par_order;  // LPT child-board dispatch order per (street, board)
  std::array<std::vector<float>, kPlayers> root_cfv;

  DiscountFactors df{};
  uint32_t iteration = 0;

  void init_worker(WorkerScratch& ws) const {
    const size_t depth_count = size_t(max_depth) + 1;
    ws.term_ws.accum.assign(size_t(std::max(1, layout.max_hands())), 0.0);
    ws.sigma_tmp.assign(size_t(max_actions) * slot_stride, 0.f);
    ws.f32_tmp.assign(size_t(max_actions) * slot_stride, 0.f);
    ws.child_buf.assign(depth_count * size_t(max_actions) * slot_stride, 0.f);
    ws.tmp_cfv.assign(std::max(depth_count, size_t(kNumStreets)) * slot_stride, 0.f);
    ws.chance_acc.assign(size_t(kNumStreets) * slot_stride, 0.0);
    ws.action_nonzero.assign(depth_count * size_t(max_actions), 0);
  }

  Impl(const spot::MultiwayTree& t, std::vector<Card> root_board, std::array<std::vector<Hole>, kPlayers> holes,
       std::array<std::vector<float>, kPlayers> w, double ncomb,
       std::array<std::vector<double>, kPlayers> compat, Mw3SolverOptions o)
      : tree(&t),
        opts(o),
        initial_street(t.config().initial_street),
        weights(std::move(w)),
        compat_weight(std::move(compat)),
        num_combinations(ncomb),
        layout(t, std::move(root_board), std::move(holes), weights,
               Mw3LayoutOptions{o.use_isomorphism, o.compressed_16bit, o.browse_only}),
        arena(layout.arena_bytes()),
        active_par_street(t.config().initial_street) {
    // Per-hand masks and root cfv buffers.
    for (int p = 0; p < kPlayers; ++p) {
      const auto& hp = layout.hands()[size_t(p)];
      hand_mask[size_t(p)].resize(hp.size());
      for (size_t i = 0; i < hp.size(); ++i) hand_mask[size_t(p)][i] = hp[i].mask();
      root_cfv[size_t(p)].assign(hp.size(), 0.f);
    }

    // Tree depth and branching bounds.
    for (uint32_t i = 0; i < uint32_t(tree->size()); ++i) {
      const spot::MwNode& n = tree->node(i);
      if (int(n.depth) > max_depth) max_depth = int(n.depth);
      if (n.kind == NodeKind::kDecision && int(n.num_children) > max_actions) {
        max_actions = int(n.num_children);
      }
    }
    slot_stride = round_up(size_t(std::max(1, layout.max_hands())), 16);

    // Precompute river board hand ranks (if any unique river boards exist).
    if (!layout.unique_river_boards().empty()) {
      board_ranks = build_board_ranks(layout.hands(), layout.unique_river_boards());
    }

    // Precompute exact pot decompositions for all terminal nodes and all 3 traversers.
    for (int trav = 0; trav < kPlayers; ++trav) {
      decomp[size_t(trav)].resize(tree->size());
      for (uint32_t node = 0; node < uint32_t(tree->size()); ++node) {
        if (tree->is_terminal(node)) {
          decomp[size_t(trav)][node] =
              Mw3PotDecomp::from_terminal(*tree, node, trav, opts.rake, num_combinations, opts.odd_chip_unit);
        }
      }
    }

    // Determine thread pool size capped by maximum parallel chance width on any street < river.
    const int requested = opts.num_threads <= 0 ? default_thread_count() : opts.num_threads;
    max_par_children = 0;
    // Precompute LPT (longest processing time first) child-board dispatch order for parallel chance nodes.
    // On flop roots with suit isomorphism, turn boards that break symmetry have 48 river boards while symmetric
    // turn boards have 36; dispatching heavier boards first avoids tail stragglers at the parallel_for barrier
    // while keeping the f64 reduction order strictly canonical (bitwise identical to 1-thread execution).
    for (int s = street_index(initial_street); s < street_index(Street::kRiver); ++s) {
      const Street st = Street(s);
      const Street next_st = Street(s + 1);
      const int nb = layout.num_boards(st);
      par_order[size_t(s)].resize(size_t(nb));
      for (int b = 0; b < nb; ++b) {
        const auto [b0, b1] = layout.child_boards(st, b);
        const int m = b1 - b0;
        max_par_children = std::max(max_par_children, m);
        auto& ord = par_order[size_t(s)][size_t(b)];
        ord.resize(size_t(m));
        for (int idx = 0; idx < m; ++idx) ord[size_t(idx)] = idx;
        if (next_st < Street::kRiver && m > 1) {
          std::stable_sort(ord.begin(), ord.end(), [&](int lhs, int rhs) {
            const auto [l0, l1] = layout.child_boards(next_st, b0 + lhs);
            const auto [r0, r1] = layout.child_boards(next_st, b0 + rhs);
            return (l1 - l0) > (r1 - r0);
          });
        }
      }
    }
    par_width = std::max(1, max_par_children);
    const int nthreads = std::max(1, std::min(requested, par_width));

    ThreadPoolOptions pool_opts;
    pool_opts.num_threads = nthreads;
    pool_opts.qos = opts.qos;
    pool_opts.spin_ns = 500'000;
    pool = std::make_unique<ThreadPool>(pool_opts);

    // Preallocate per-worker scratch buffers once (zero allocations during iterate / evaluate).
    workers.resize(size_t(nthreads));
    for (WorkerScratch& ws : workers) init_worker(ws);

    if (nthreads > 1 && max_par_children > 0) {
      par_cfv.assign(size_t(max_par_children) * slot_stride, 0.f);
    }
  }

  void validate_node_board(uint32_t node, int board, const char* who) const {
    if (size_t(node) >= tree->size()) {
      throw std::invalid_argument(std::string(who) + ": node index out of range");
    }
    const spot::MwNode& n = tree->node(node);
    if (board < 0 || board >= layout.num_boards(n.street)) {
      throw std::invalid_argument(std::string(who) + ": board index out of range");
    }
  }

  void validate_decision(uint32_t node, int board, const char* who) const {
    validate_node_board(node, board, who);
    const spot::MwNode& n = tree->node(node);
    if (n.kind != NodeKind::kDecision) {
      throw std::invalid_argument(std::string(who) + ": not a decision node");
    }
  }

  uint8_t opp_symmetry_mask(Street s, int board, int seat_a, int seat_b, const float* reach_a, const float* reach_b,
                            const ChanceOutcomes& oc) const {
    uint8_t sym_mask = 0x3Fu;
    if (oc.iso.empty()) return sym_mask;
    const Mw3HandPermutations& perms = layout.hand_permutations();
    const int na = layout.num_hands(seat_a);
    const int nb = layout.num_hands(seat_b);
    const CardMask cur_bm = layout.board(s, board).mask;
    uint8_t needed = 0;
    for (const IsoChild& iso : oc.iso) needed |= uint8_t(1u << iso.perm_id);
    for (int pid = 0; pid < kNumSuitPairs; ++pid) {
      if (!(needed & uint8_t(1u << pid))) continue;
      const uint16_t* pa = perms.get(seat_a, pid);
      const uint16_t* pb = perms.get(seat_b, pid);
      bool ok = true;
      for (int j = 0; j < na; ++j) {
        if ((hand_mask[size_t(seat_a)][size_t(j)] & cur_bm) == 0 && reach_a[j] != reach_a[pa[j]]) {
          ok = false;
          break;
        }
      }
      if (ok) {
        for (int k = 0; k < nb; ++k) {
          if ((hand_mask[size_t(seat_b)][size_t(k)] & cur_bm) == 0 && reach_b[k] != reach_b[pb[k]]) {
            ok = false;
            break;
          }
        }
      }
      if (!ok) sym_mask &= uint8_t(~(1u << pid));
    }
    return sym_mask;
  }

  template <Mode M>
  void traverse(int trav) {
    active_par_street = initial_street;
    if (layout.compressed_16bit()) {
      traverse_impl<M, true>(trav);
    } else {
      traverse_impl<M, false>(trav);
    }
  }

  void walk_average_from(uint32_t node, int board, int trav, const float* reach_a, const float* reach_b, float* out) {
    if (layout.compressed_16bit()) {
      walk<Mode::kAverage, true>(node, board, trav, 0, reach_a, reach_b, out, 0);
    } else {
      walk<Mode::kAverage, false>(node, board, trav, 0, reach_a, reach_b, out, 0);
    }
  }

  template <Mode M, bool C16>
  void traverse_impl(int trav) {
    const auto opp = opponents_of(trav);
    const float* reach_a = weights[size_t(opp[0])].data();
    const float* reach_b = weights[size_t(opp[1])].data();
    walk<M, C16>(0, 0, trav, 0, reach_a, reach_b, root_cfv[size_t(trav)].data(), 0);
  }

  template <Mode M, bool C16>
  void walk(uint32_t node, int board, int trav, int worker, const float* reach_a, const float* reach_b, float* out,
            int depth) {
    switch (tree->node(node).kind) {
      case NodeKind::kDecision:
        walk_decision<M, C16>(node, board, trav, worker, reach_a, reach_b, out, depth);
        return;
      case NodeKind::kChance:
        walk_chance<M, C16>(node, board, trav, worker, reach_a, reach_b, out, depth);
        return;
      case NodeKind::kFold:
      case NodeKind::kShowdown:
        walk_terminal(node, board, trav, worker, reach_a, reach_b, out);
        return;
    }
  }

  template <Mode M, bool C16>
  void walk_decision(uint32_t node, int board, int trav, int worker, const float* reach_a, const float* reach_b,
                     float* __restrict out, int depth) {
    const spot::MwNode& n = tree->node(node);
    const int k = int(n.num_children);
    const int actor = int(n.player);
    const int nt = layout.num_hands(trav);
    const auto kids = tree->children(node);
    WorkerScratch& ws = workers[size_t(worker)];
    float* child_buf_base = ws.child_buf.data() + size_t(depth) * size_t(max_actions) * slot_stride;

    if (actor == trav) {
      // Traverser decision: both opponent reaches pass unchanged to every child.
      for (int a = 0; a < k; ++a) {
        walk<M, C16>(kids[size_t(a)], board, trav, worker, reach_a, reach_b,
                     child_buf_base + size_t(a) * slot_stride, depth + 1);
      }

      if constexpr (M == Mode::kBestResponse) {
        const float* __restrict c0 = child_buf_base;
        std::memcpy(out, c0, size_t(nt) * sizeof(float));
        for (int a = 1; a < k; ++a) {
          const float* __restrict ca = child_buf_base + size_t(a) * slot_stride;
          int i = 0;
          for (; i + 4 <= nt; i += 4) {
            const vf4 vo = load_vf4(out + i);
            const vf4 vc = load_vf4(ca + i);
            store_vf4(out + i, sel_vf4(vo > vc, vo, vc));
          }
          for (; i < nt; ++i) out[i] = out[i] > ca[i] ? out[i] : ca[i];
        }
        return;
      } else {
        const size_t st = size_t(layout.strategy_stride(trav));
        float* sigma = ws.sigma_tmp.data();
        if constexpr (M == Mode::kTrain) {
          if constexpr (C16) {
            const uint8_t* reg = arena.at<uint8_t>(layout.regret_offset(node, board));
            normalize_rows_c16_regret(reg, st, k, nt, sigma, slot_stride);
          } else {
            const float* reg = arena.at<float>(layout.regret_offset(node, board));
            normalize_rows_f32(reg, st, k, nt, true, sigma, slot_stride);
          }
        } else {
          if constexpr (C16) {
            const uint8_t* cum = arena.at<uint8_t>(layout.cum_offset(node, board));
            normalize_rows_c16_cum(cum, st, k, nt, sigma, slot_stride);
          } else {
            const float* cum = arena.at<float>(layout.cum_offset(node, board));
            normalize_rows_f32(cum, st, k, nt, false, sigma, slot_stride);
          }
        }

        for (int a = 0; a < k; ++a) {
          const float* __restrict sg = sigma + size_t(a) * slot_stride;
          const float* __restrict q = child_buf_base + size_t(a) * slot_stride;
          int i = 0;
          if (a == 0) {
            for (; i + 4 <= nt; i += 4) {
              store_vf4(out + i, load_vf4(sg + i) * load_vf4(q + i));
            }
            for (; i < nt; ++i) out[i] = sg[i] * q[i];
          } else {
            for (; i + 4 <= nt; i += 4) {
              store_vf4(out + i, load_vf4(out + i) + load_vf4(sg + i) * load_vf4(q + i));
            }
            for (; i < nt; ++i) out[i] += sg[i] * q[i];
          }
        }

        if constexpr (M == Mode::kTrain) {
          if constexpr (C16) {
            uint8_t* cum_blk = arena.at<uint8_t>(layout.cum_offset(node, board));
            uint8_t* reg_blk = arena.at<uint8_t>(layout.regret_offset(node, board));
            float* f32_tmp = ws.f32_tmp.data();
            update_c16_cum(cum_blk, st, k, nt, df.gamma, sigma, slot_stride, f32_tmp);
            update_c16_regret(reg_blk, st, k, nt, df.alpha, df.beta, child_buf_base, slot_stride, out, f32_tmp);
          } else {
            float* cum = arena.at<float>(layout.cum_offset(node, board));
            float* reg = arena.at<float>(layout.regret_offset(node, board));
            const float alpha = df.alpha;
            const float beta = df.beta;
            const float gamma = df.gamma;
            const vf4 va = {alpha, alpha, alpha, alpha};
            const vf4 vb = {beta, beta, beta, beta};
            const vf4 vg = {gamma, gamma, gamma, gamma};
            for (int a = 0; a < k; ++a) {
              float* __restrict c = cum + size_t(a) * st;
              float* __restrict r = reg + size_t(a) * st;
              const float* __restrict sg = sigma + size_t(a) * slot_stride;
              const float* __restrict q = child_buf_base + size_t(a) * slot_stride;
              if (gamma != 0.f) {
                int i = 0;
                for (; i + 4 <= nt; i += 4) {
                  store_vf4(c + i, load_vf4(c + i) * vg + load_vf4(sg + i));
                }
                for (; i < nt; ++i) c[i] = c[i] * gamma + sg[i];
              } else {
                std::memcpy(c, sg, size_t(nt) * sizeof(float));
              }
              int i = 0;
              for (; i + 4 <= nt; i += 4) {
                const vf4 rv = load_vf4(r + i);
                const vi4 neg = (vi4)rv < 0;  // exact IEEE-754 signbit check (including -0.0f)
                const vf4 coef = sel_vf4(neg, vb, va);
                store_vf4(r + i, (rv * coef + load_vf4(q + i)) - load_vf4(out + i));
              }
              for (; i < nt; ++i) {
                const float coef = std::signbit(r[i]) ? beta : alpha;
                r[i] = (r[i] * coef + q[i]) - out[i];
              }
            }
          }
        }
        return;
      }
    } else {
      // Opponent decision: multiply only this opponent's reach by its strategy; the other passes unchanged.
      const auto opp = opponents_of(trav);
      const int opp_slot = (actor == opp[0]) ? 0 : 1;
      const int na = layout.num_hands(actor);
      const size_t st = size_t(layout.strategy_stride(actor));
      float* sigma = ws.sigma_tmp.data();
      if constexpr (M == Mode::kTrain) {
        if constexpr (C16) {
          const uint8_t* reg = arena.at<uint8_t>(layout.regret_offset(node, board));
          normalize_rows_c16_regret(reg, st, k, na, sigma, slot_stride);
        } else {
          const float* reg = arena.at<float>(layout.regret_offset(node, board));
          normalize_rows_f32(reg, st, k, na, true, sigma, slot_stride);
        }
      } else {
        if constexpr (C16) {
          const uint8_t* cum = arena.at<uint8_t>(layout.cum_offset(node, board));
          normalize_rows_c16_cum(cum, st, k, na, sigma, slot_stride);
        } else {
          const float* cum = arena.at<float>(layout.cum_offset(node, board));
          normalize_rows_f32(cum, st, k, na, false, sigma, slot_stride);
        }
      }

      const float* __restrict actor_reach = (opp_slot == 0) ? reach_a : reach_b;
      [[maybe_unused]] uint8_t* action_nz = ws.action_nonzero.data() + size_t(depth) * size_t(max_actions);
      for (int a = 0; a < k; ++a) {
        float* __restrict cr = child_buf_base + size_t(a) * slot_stride;
        const float* __restrict sg = sigma + size_t(a) * slot_stride;
        if constexpr (M == Mode::kTrain) {
          int j = 0;
          for (; j + 4 <= na; j += 4) {
            store_vf4(cr + j, load_vf4(sg + j) * load_vf4(actor_reach + j));
          }
          for (; j < na; ++j) cr[j] = sg[j] * actor_reach[j];
        } else {
          vf4 vmax = {0.f, 0.f, 0.f, 0.f};
          int j = 0;
          for (; j + 4 <= na; j += 4) {
            const vf4 v = load_vf4(sg + j) * load_vf4(actor_reach + j);
            store_vf4(cr + j, v);
            vmax = sel_vf4(v > vmax, v, vmax);
          }
          float max_r = std::max(std::max(vmax[0], vmax[1]), std::max(vmax[2], vmax[3]));
          for (; j < na; ++j) {
            const float v = sg[j] * actor_reach[j];
            cr[j] = v;
            max_r = std::max(max_r, v);
          }
          action_nz[a] = max_r > 0.f ? uint8_t(1) : uint8_t(0);
        }
      }

      float* __restrict tmp = ws.tmp_cfv.data() + size_t(depth) * slot_stride;
      for (int a = 0; a < k; ++a) {
        if constexpr (M != Mode::kTrain) {
          if (action_nz[a] == 0) {
            if (a == 0) std::fill_n(out, size_t(nt), 0.f);
            continue;
          }
        }
        const float* cr = child_buf_base + size_t(a) * slot_stride;
        const float* next_a = (opp_slot == 0) ? cr : reach_a;
        const float* next_b = (opp_slot == 1) ? cr : reach_b;
        if (a == 0) {
          walk<M, C16>(kids[0], board, trav, worker, next_a, next_b, out, depth + 1);
        } else {
          walk<M, C16>(kids[size_t(a)], board, trav, worker, next_a, next_b, tmp, depth + 1);
          int i = 0;
          for (; i + 4 <= nt; i += 4) {
            store_vf4(out + i, load_vf4(out + i) + load_vf4(tmp + i));
          }
          for (; i < nt; ++i) out[i] += tmp[i];
        }
      }
    }
  }

  template <Mode M, bool C16>
  void walk_chance(uint32_t node, int board, int trav, int worker, const float* reach_a, const float* reach_b,
                   float* __restrict out, int depth) {
    const spot::MwNode& n = tree->node(node);
    const Street s = n.street;
    const uint32_t child = tree->children(node)[0];
    const int nt = layout.num_hands(trav);
    const ChanceOutcomes& oc = layout.outcomes(s, board);
    const auto [b0, b1] = layout.child_boards(s, board);
    const int m = b1 - b0;
    const Mw3HandPermutations& perms = layout.hand_permutations();

    // 3 players hold 6 cards total: 43 remaining on flop->turn, 42 on turn->river.
    const int cards_left = kNumCards - (3 + street_index(s)) - 2 * kPlayers;
    const double inv_cards = 1.0 / double(cards_left);

    WorkerScratch& ws = workers[size_t(worker)];
    double* __restrict acc = ws.chance_acc.data() + size_t(street_index(s)) * slot_stride;

    [[maybe_unused]] uint8_t sym_mask = 0x3Fu;
    if constexpr (M != Mode::kTrain) {
      const auto opp = opponents_of(trav);
      sym_mask = opp_symmetry_mask(s, board, opp[0], opp[1], reach_a, reach_b, oc);
    }

    const bool run_parallel = (s == active_par_street) && (pool->num_threads() > 1) && (m > 1);
    if (run_parallel) {
      const auto& ord = par_order[size_t(street_index(s))][size_t(board)];
      pool->parallel_for(0, size_t(m), 1, [&](size_t pos, int w) {
        const int idx = ord[pos];
        walk<M, C16>(child, b0 + idx, trav, w, reach_a, reach_b, par_cfv.data() + size_t(idx) * slot_stride,
                     depth + 1);
      });
      std::fill(acc, acc + nt, 0.0);
      for (int idx = 0; idx < m; ++idx) {
        const float* __restrict v = par_cfv.data() + size_t(idx) * slot_stride;
        add_f32_to_f64(acc, v, nt);
        for (const IsoChild& iso : oc.iso) {
          if (int(iso.rep) != idx) continue;
          const uint16_t* __restrict perm = perms.get(trav, iso.perm_id);
          if constexpr (M != Mode::kTrain) {
            if ((sym_mask & uint8_t(1u << iso.perm_id)) == 0) {
              const auto opp = opponents_of(trav);
              const int na = layout.num_hands(opp[0]);
              const int nb = layout.num_hands(opp[1]);
              const uint16_t* pa = perms.get(opp[0], iso.perm_id);
              const uint16_t* pb = perms.get(opp[1], iso.perm_id);
              std::vector<float> ra_p(static_cast<size_t>(na), 0.f);
              std::vector<float> rb_p(static_cast<size_t>(nb), 0.f);
              std::vector<float> iso_out(static_cast<size_t>(nt), 0.f);
              for (int j = 0; j < na; ++j) ra_p[size_t(j)] = reach_a[pa[j]];
              for (int k = 0; k < nb; ++k) rb_p[size_t(k)] = reach_b[pb[k]];
              walk<M, C16>(child, b0 + idx, trav, 0, ra_p.data(), rb_p.data(), iso_out.data(), depth + 1);
              for (int i = 0; i < nt; ++i) acc[i] += double(iso_out[perm[i]]);
              continue;
            }
          }
          for (int i = 0; i < nt; ++i) acc[i] += double(v[perm[i]]);
        }
      }
    } else {
      std::fill(acc, acc + nt, 0.0);
      float* __restrict child_out = ws.tmp_cfv.data() + size_t(depth) * slot_stride;
      for (int idx = 0; idx < m; ++idx) {
        walk<M, C16>(child, b0 + idx, trav, worker, reach_a, reach_b, child_out, depth + 1);
        add_f32_to_f64(acc, child_out, nt);
        for (const IsoChild& iso : oc.iso) {
          if (int(iso.rep) != idx) continue;
          const uint16_t* __restrict perm = perms.get(trav, iso.perm_id);
          if constexpr (M != Mode::kTrain) {
            if ((sym_mask & uint8_t(1u << iso.perm_id)) == 0) {
              const auto opp = opponents_of(trav);
              const int na = layout.num_hands(opp[0]);
              const int nb = layout.num_hands(opp[1]);
              const uint16_t* pa = perms.get(opp[0], iso.perm_id);
              const uint16_t* pb = perms.get(opp[1], iso.perm_id);
              std::vector<float> ra_p(static_cast<size_t>(na), 0.f);
              std::vector<float> rb_p(static_cast<size_t>(nb), 0.f);
              std::vector<float> iso_out(static_cast<size_t>(nt), 0.f);
              for (int j = 0; j < na; ++j) ra_p[size_t(j)] = reach_a[pa[j]];
              for (int k = 0; k < nb; ++k) rb_p[size_t(k)] = reach_b[pb[k]];
              walk<M, C16>(child, b0 + idx, trav, worker, ra_p.data(), rb_p.data(), iso_out.data(), depth + 1);
              for (int i = 0; i < nt; ++i) acc[i] += double(iso_out[perm[i]]);
              continue;
            }
          }
          for (int i = 0; i < nt; ++i) acc[i] += double(child_out[perm[i]]);
        }
      }
    }

    scale_f64_to_f32(out, acc, inv_cards, nt);
  }

  void eval_equity_board(Street s, int board, const Mw3PotDecomp& d, const float* reach_a, const float* reach_b,
                         float* __restrict out, int worker, Street par_street) {
    if (s == Street::kRiver) {
      const int ub = layout.river_unique_index(board);
      eval_mw3_terminal(layout.hands(), board_ranks[size_t(ub)], d, reach_a, reach_b, out,
                        workers[size_t(worker)].term_ws);
      return;
    }

    const int trav = d.trav;
    const int nt = layout.num_hands(trav);
    const ChanceOutcomes& oc = layout.outcomes(s, board);
    const auto [b0, b1] = layout.child_boards(s, board);
    const int m = b1 - b0;
    const Street next_s = Street(street_index(s) + 1);
    const Mw3HandPermutations& perms = layout.hand_permutations();

    const int cards_left = kNumCards - (3 + street_index(s)) - 2 * kPlayers;
    const double inv_cards = 1.0 / double(cards_left);

    const uint8_t sym_mask = opp_symmetry_mask(s, board, d.opp[0], d.opp[1], reach_a, reach_b, oc);

    WorkerScratch& ws = workers[size_t(worker)];
    double* __restrict acc = ws.chance_acc.data() + size_t(street_index(s)) * slot_stride;
    const bool run_parallel = (s == par_street) && (pool->num_threads() > 1) && (m > 1);

    if (run_parallel) {
      pool->parallel_for(0, size_t(m), 1, [&](size_t idx, int w) {
        eval_equity_board(next_s, b0 + int(idx), d, reach_a, reach_b, par_cfv.data() + idx * slot_stride, w,
                          par_street);
      });
      std::fill(acc, acc + nt, 0.0);
      for (int idx = 0; idx < m; ++idx) {
        const float* __restrict v = par_cfv.data() + size_t(idx) * slot_stride;
        for (int i = 0; i < nt; ++i) acc[i] += double(v[i]);
        for (const IsoChild& iso : oc.iso) {
          if (int(iso.rep) != idx) continue;
          const uint16_t* __restrict perm = perms.get(trav, iso.perm_id);
          if ((sym_mask & uint8_t(1u << iso.perm_id)) == 0) {
            const int na = layout.num_hands(d.opp[0]);
            const int nb = layout.num_hands(d.opp[1]);
            const uint16_t* pa = perms.get(d.opp[0], iso.perm_id);
            const uint16_t* pb = perms.get(d.opp[1], iso.perm_id);
            std::vector<float> ra_p(static_cast<size_t>(na), 0.f);
            std::vector<float> rb_p(static_cast<size_t>(nb), 0.f);
            std::vector<float> iso_out(static_cast<size_t>(nt), 0.f);
            for (int j = 0; j < na; ++j) ra_p[size_t(j)] = reach_a[pa[j]];
            for (int k = 0; k < nb; ++k) rb_p[size_t(k)] = reach_b[pb[k]];
            eval_equity_board(next_s, b0 + idx, d, ra_p.data(), rb_p.data(), iso_out.data(), 0, par_street);
            for (int i = 0; i < nt; ++i) acc[i] += double(iso_out[perm[i]]);
          } else {
            for (int i = 0; i < nt; ++i) acc[i] += double(v[perm[i]]);
          }
        }
      }
    } else {
      std::fill(acc, acc + nt, 0.0);
      float* __restrict child_out = ws.tmp_cfv.data() + size_t(street_index(s)) * slot_stride;
      for (int idx = 0; idx < m; ++idx) {
        eval_equity_board(next_s, b0 + idx, d, reach_a, reach_b, child_out, worker, par_street);
        for (int i = 0; i < nt; ++i) acc[i] += double(child_out[i]);
        for (const IsoChild& iso : oc.iso) {
          if (int(iso.rep) != idx) continue;
          const uint16_t* __restrict perm = perms.get(trav, iso.perm_id);
          if ((sym_mask & uint8_t(1u << iso.perm_id)) == 0) {
            const int na = layout.num_hands(d.opp[0]);
            const int nb = layout.num_hands(d.opp[1]);
            const uint16_t* pa = perms.get(d.opp[0], iso.perm_id);
            const uint16_t* pb = perms.get(d.opp[1], iso.perm_id);
            std::vector<float> ra_p(static_cast<size_t>(na), 0.f);
            std::vector<float> rb_p(static_cast<size_t>(nb), 0.f);
            std::vector<float> iso_out(static_cast<size_t>(nt), 0.f);
            for (int j = 0; j < na; ++j) ra_p[size_t(j)] = reach_a[pa[j]];
            for (int k = 0; k < nb; ++k) rb_p[size_t(k)] = reach_b[pb[k]];
            eval_equity_board(next_s, b0 + idx, d, ra_p.data(), rb_p.data(), iso_out.data(), worker, par_street);
            for (int i = 0; i < nt; ++i) acc[i] += double(iso_out[perm[i]]);
          } else {
            for (int i = 0; i < nt; ++i) acc[i] += double(child_out[perm[i]]);
          }
        }
      }
    }

    for (int i = 0; i < nt; ++i) out[i] = float(acc[i] * inv_cards);
  }

  void walk_terminal(uint32_t node, int board, int trav, int worker, const float* reach_a, const float* reach_b,
                     float* out) {
    const spot::MwNode& n = tree->node(node);
    const Mw3PotDecomp& d = decomp[size_t(trav)][node];
    Mw3TerminalWorkspace& tws = workers[size_t(worker)].term_ws;
    if (d.is_fold_only()) {
      eval_mw3_fold(layout.hands(), layout.board(n.street, board).mask, d, reach_a, reach_b, out, tws);
    } else {
      const int ub = layout.river_unique_index(board);
      eval_mw3_terminal(layout.hands(), board_ranks[size_t(ub)], d, reach_a, reach_b, out, tws);
    }
  }
};

// ---------------------------------------------------------------------------
// Mw3Solver public interface
// ---------------------------------------------------------------------------

Mw3Solver::Mw3Solver(const spot::MultiwayTree& tree, std::vector<Card> board,
                     std::array<PrivateHands, kPlayers> hands, Mw3SolverOptions opts) {
  if (tree.players() != kPlayers) {
    throw std::invalid_argument("Mw3Solver: tree must have 3 players (got " + std::to_string(tree.players()) + ")");
  }
  if (tree.size() == 0) {
    throw std::invalid_argument("Mw3Solver: tree is empty");
  }
  if (opts.odd_chip_unit < 1) {
    throw std::invalid_argument("Mw3Solver: odd_chip_unit must be >= 1");
  }
  if (const std::string rake_err = opts.rake.validate(); !rake_err.empty()) {
    throw std::invalid_argument("Mw3Solver: invalid rake rule: " + rake_err);
  }

  const CardMask root_mask = validate_and_mask_board(tree, board);
  std::array<std::vector<Hole>, kPlayers> holes;
  std::array<std::vector<float>, kPlayers> weights;
  validate_and_extract_hands(std::move(hands), holes, weights);

  const double ncomb = compute_num_combinations(holes, weights, root_mask);
  if (!(ncomb > 0.0)) {
    throw std::invalid_argument("Mw3Solver: no compatible 3-hand triples on root board");
  }
  auto compat = compute_compat_weights(holes, weights, root_mask);

  impl_ = std::make_unique<Impl>(tree, std::move(board), std::move(holes), std::move(weights), ncomb,
                                 std::move(compat), opts);
}

Mw3Solver::~Mw3Solver() = default;

void Mw3Solver::iterate(int n) {
  if (impl_->layout.options().browse_only) {
    throw std::logic_error("Mw3Solver::iterate: browse-only solver cannot iterate");
  }
  for (int k = 0; k < n; ++k) {
    impl_->df = discount_factors(impl_->opts.dcfr, impl_->iteration);
    for (int p = 0; p < kPlayers; ++p) {
      impl_->traverse<Impl::Mode::kTrain>(p);
    }
    ++impl_->iteration;
  }
}

uint32_t Mw3Solver::iterations() const { return impl_->iteration; }

int Mw3Solver::num_threads() const { return impl_->pool->num_threads(); }

void Mw3Solver::set_num_threads(int threads, ThreadQos qos) {
  const int requested = threads <= 0 ? default_thread_count() : threads;
  const int nthreads = std::max(1, std::min(requested, impl_->par_width));
  if (nthreads != impl_->pool->num_threads()) {
    impl_->pool.reset();
    ThreadPoolOptions pool_opts;
    pool_opts.num_threads = nthreads;
    pool_opts.qos = qos;
    pool_opts.spin_ns = 500'000;
    impl_->pool = std::make_unique<ThreadPool>(pool_opts);

    const size_t old_size = impl_->workers.size();
    impl_->workers.resize(size_t(nthreads));
    for (size_t w = old_size; w < size_t(nthreads); ++w) {
      impl_->init_worker(impl_->workers[w]);
    }
    if (nthreads > 1 && impl_->max_par_children > 0) {
      impl_->par_cfv.assign(size_t(impl_->max_par_children) * impl_->slot_stride, 0.f);
    }
  } else {
    impl_->pool->set_qos(qos);
  }
  impl_->opts.num_threads = threads;
  impl_->opts.qos = qos;
}

bool Mw3Solver::compressed_16bit() const { return impl_->layout.compressed_16bit(); }

std::array<double, kPlayers> Mw3Solver::current_values() {
  std::array<double, kPlayers> vals{};
  for (int p = 0; p < kPlayers; ++p) {
    impl_->traverse<Impl::Mode::kAverage>(p);
    const auto& w = impl_->weights[size_t(p)];
    const auto& cfv = impl_->root_cfv[size_t(p)];
    double sum = 0.0;
    for (size_t i = 0; i < w.size(); ++i) sum += double(w[i]) * double(cfv[i]);
    vals[size_t(p)] = sum;
  }
  return vals;
}

std::array<double, kPlayers> Mw3Solver::best_response_values() {
  std::array<double, kPlayers> vals{};
  for (int p = 0; p < kPlayers; ++p) {
    impl_->traverse<Impl::Mode::kBestResponse>(p);
    const auto& w = impl_->weights[size_t(p)];
    const auto& cfv = impl_->root_cfv[size_t(p)];
    double sum = 0.0;
    for (size_t i = 0; i < w.size(); ++i) sum += double(w[i]) * double(cfv[i]);
    vals[size_t(p)] = sum;
  }
  return vals;
}

Mw3EvalResult Mw3Solver::evaluate() {
  Mw3EvalResult res;
  res.current_values = current_values();
  res.best_response_values = best_response_values();
  double nc = 0.0;
  for (int p = 0; p < kPlayers; ++p) {
    res.gains[size_t(p)] = res.best_response_values[size_t(p)] - res.current_values[size_t(p)];
    nc += res.gains[size_t(p)];
  }
  res.nash_conv = nc;
  const double pot = double(impl_->tree->config().starting_pot);
  res.nash_conv_pct = 100.0 * nc / pot;
  res.mean_gain_pct = 100.0 * (nc / double(kPlayers)) / pot;
  return res;
}

Mw3RootValues Mw3Solver::root_values() {
  Mw3RootValues rv;
  for (int p = 0; p < kPlayers; ++p) {
    impl_->traverse<Impl::Mode::kAverage>(p);
    const auto& w = impl_->weights[size_t(p)];
    const auto& cfv = impl_->root_cfv[size_t(p)];
    const auto& cw = impl_->compat_weight[size_t(p)];
    rv.ev[size_t(p)].resize(w.size());
    double gv = 0.0;
    for (size_t i = 0; i < w.size(); ++i) {
      rv.ev[size_t(p)][i] = cw[i] > 0.0 ? float(double(cfv[i]) * impl_->num_combinations / cw[i]) : 0.f;
      gv += double(w[i]) * double(cfv[i]);
    }
    rv.game_value[size_t(p)] = gv;
  }
  return rv;
}

Mw3NodeValues Mw3Solver::node_values(uint32_t node, int board,
                                     const std::array<std::vector<float>, kPlayers>& reach) {
  impl_->validate_node_board(node, board, "Mw3Solver::node_values");
  for (int p = 0; p < kPlayers; ++p) {
    if (reach[size_t(p)].size() != size_t(impl_->layout.num_hands(p))) {
      throw std::invalid_argument("Mw3Solver::node_values: reach size mismatch for player " + std::to_string(p));
    }
  }

  const spot::MwNode& n = impl_->tree->node(node);
  const CardMask bm = impl_->layout.board(n.street, board).mask;
  const double N = impl_->num_combinations;
  const bool is_dec = (n.kind == NodeKind::kDecision);

  Mw3NodeValues out;
  out.actor = is_dec ? int(n.player) : -1;
  out.num_actions = is_dec ? int(n.num_children) : 0;

  impl_->active_par_street = n.street;
  struct RestoreParStreet {
    Street& cur;
    Street saved;
    ~RestoreParStreet() { cur = saved; }
  } restore_par{impl_->active_par_street, impl_->initial_street};

  for (int s = 0; s < kPlayers; ++s) {
    const size_t ss = size_t(s);
    const int ns = impl_->layout.num_hands(s);
    const auto opp = opponents_of(s);
    out.matchups[ss].assign(size_t(ns), 0.0);
    eval_mw3_matchups_f64(impl_->layout.hands(), bm, s, reach[size_t(opp[0])].data(), reach[size_t(opp[1])].data(),
                          out.matchups[ss].data(), impl_->workers[0].term_ws);
    out.ev[ss].assign(size_t(ns), 0.f);

    if (((n.folded >> s) & 1u) != 0) {
      out.seat_ev[ss] = 0.0;
      continue;
    }

    const double commit_s = double(n.commit[ss]);
    if (is_dec && s == out.actor) {
      const int A = out.num_actions;
      const auto kids = impl_->tree->children(node);
      const std::vector<float> sigma = average_strategy(node, board);
      out.action_ev.assign(size_t(A) * size_t(ns), 0.f);
      out.action_ev_avg.assign(size_t(A), 0.0);

      std::vector<float> child_cfv(size_t(ns), 0.f);
      std::vector<double> ev_acc(size_t(ns), 0.0);

      for (int a = 0; a < A; ++a) {
        const uint32_t kid = kids[size_t(a)];
        const bool fold_action = ((impl_->tree->node(kid).folded >> s) & 1u) != 0;
        if (!fold_action) {
          impl_->walk_average_from(kid, board, s, reach[size_t(opp[0])].data(), reach[size_t(opp[1])].data(),
                                   child_cfv.data());
        }
        double act_num = 0.0;
        double act_den = 0.0;
        for (int i = 0; i < ns; ++i) {
          const double m_i = out.matchups[ss][size_t(i)];
          if (!(m_i > 0.0)) continue;
          const double aev_d = fold_action ? 0.0 : (double(child_cfv[size_t(i)]) * N / m_i + commit_s);
          out.action_ev[size_t(a) * size_t(ns) + size_t(i)] = float(aev_d);
          const double sg = double(sigma[size_t(a) * size_t(ns) + size_t(i)]);
          ev_acc[size_t(i)] += sg * aev_d;
          const double w_ai = double(reach[ss][size_t(i)]) * m_i * sg;
          act_num += w_ai * aev_d;
          act_den += w_ai;
        }
        out.action_ev_avg[size_t(a)] = act_den > 0.0 ? (act_num / act_den) : 0.0;
      }

      double seat_num = 0.0;
      double seat_den = 0.0;
      for (int i = 0; i < ns; ++i) {
        const double m_i = out.matchups[ss][size_t(i)];
        if (!(m_i > 0.0)) continue;
        out.ev[ss][size_t(i)] = float(ev_acc[size_t(i)]);
        const double w_i = double(reach[ss][size_t(i)]) * m_i;
        seat_num += w_i * ev_acc[size_t(i)];
        seat_den += w_i;
      }
      out.seat_ev[ss] = seat_den > 0.0 ? (seat_num / seat_den) : 0.0;
    } else {
      std::vector<float> cfv(size_t(ns), 0.f);
      impl_->walk_average_from(node, board, s, reach[size_t(opp[0])].data(), reach[size_t(opp[1])].data(), cfv.data());
      double seat_num = 0.0;
      double seat_den = 0.0;
      for (int i = 0; i < ns; ++i) {
        const double m_i = out.matchups[ss][size_t(i)];
        if (!(m_i > 0.0)) continue;
        const double ev_d = double(cfv[size_t(i)]) * N / m_i + commit_s;
        out.ev[ss][size_t(i)] = float(ev_d);
        const double w_i = double(reach[ss][size_t(i)]) * m_i;
        seat_num += w_i * ev_d;
        seat_den += w_i;
      }
      out.seat_ev[ss] = seat_den > 0.0 ? (seat_num / seat_den) : 0.0;
    }
  }
  return out;
}

Mw3NodeEquity Mw3Solver::node_equity(uint32_t node, int board,
                                     const std::array<std::vector<float>, kPlayers>& reach,
                                     const std::array<bool, kPlayers>& live, bool with_equity) {
  impl_->validate_node_board(node, board, "Mw3Solver::node_equity");
  for (int p = 0; p < kPlayers; ++p) {
    if (reach[size_t(p)].size() != size_t(impl_->layout.num_hands(p))) {
      throw std::invalid_argument("Mw3Solver::node_equity: reach size mismatch for player " + std::to_string(p));
    }
  }
  const int live_count = int(live[0]) + int(live[1]) + int(live[2]);
  if (live_count < 2) {
    throw std::invalid_argument("Mw3Solver::node_equity: at least 2 live seats required");
  }

  const spot::MwNode& n = impl_->tree->node(node);
  const Street st = n.street;
  const CardMask bm = impl_->layout.board(st, board).mask;

  Mw3NodeEquity out;
  for (int s = 0; s < kPlayers; ++s) {
    const size_t ss = size_t(s);
    if (!live[ss]) continue;

    const int ns = impl_->layout.num_hands(s);
    const auto opp = opponents_of(s);
    out.matchups[ss].assign(size_t(ns), 0.0);
    eval_mw3_matchups_f64(impl_->layout.hands(), bm, s, reach[size_t(opp[0])].data(), reach[size_t(opp[1])].data(),
                          out.matchups[ss].data(), impl_->workers[0].term_ws);

    if (!with_equity) continue;

    Mw3PotDecomp d;
    d.trav = s;
    d.opp = opp;
    d.const_pay = 0.0;
    if (live_count == 3) {
      d.has_three_way = true;
      d.main_win = 1.0;
      d.main_tie_a = 0.5;
      d.main_tie_b = 0.5;
      d.main_tie_all = 1.0 / 3.0;
    } else {
      d.has_two_way = true;
      d.two_way_opp_slot = live[size_t(opp[0])] ? 0 : 1;
      d.two_way_win = 1.0;
      d.two_way_tie = 0.5;
    }

    std::vector<float> share(size_t(ns), 0.f);
    impl_->eval_equity_board(st, board, d, reach[size_t(opp[0])].data(), reach[size_t(opp[1])].data(), share.data(), 0,
                             st);

    out.equity[ss].assign(size_t(ns), 0.f);
    for (int i = 0; i < ns; ++i) {
      const double m_i = out.matchups[ss][size_t(i)];
      if (m_i > 0.0) {
        out.equity[ss][size_t(i)] = float(std::clamp(double(share[size_t(i)]) / m_i, 0.0, 1.0));
      }
    }
  }
  return out;
}

const Arena& Mw3Solver::state_arena() const { return impl_->arena; }

Arena& Mw3Solver::state_arena() { return impl_->arena; }

void Mw3Solver::set_iterations(uint32_t it) { impl_->iteration = it; }

const DcfrParams& Mw3Solver::dcfr_params() const { return impl_->opts.dcfr; }

void Mw3Solver::average_strategy(uint32_t node, int board, float* out) const {
  impl_->validate_decision(node, board, "Mw3Solver::average_strategy");
  if (!out) throw std::invalid_argument("Mw3Solver::average_strategy: null output pointer");
  const spot::MwNode& n = impl_->tree->node(node);
  const int actor = int(n.player);
  const int nh = impl_->layout.num_hands(actor);
  const size_t st = size_t(impl_->layout.strategy_stride(actor));
  if (impl_->layout.compressed_16bit()) {
    const uint8_t* src = impl_->arena.at<uint8_t>(impl_->layout.cum_offset(node, board));
    normalize_rows_c16_cum(src, st, int(n.num_children), nh, out, size_t(nh));
  } else {
    const float* src = impl_->arena.at<float>(impl_->layout.cum_offset(node, board));
    gs::detail::normalize_rows(src, st, int(n.num_children), nh, false, out, size_t(nh));
  }
}

std::vector<float> Mw3Solver::average_strategy(uint32_t node, int board) const {
  impl_->validate_decision(node, board, "Mw3Solver::average_strategy");
  const spot::MwNode& n = impl_->tree->node(node);
  const int actor = int(n.player);
  std::vector<float> out(size_t(n.num_children) * size_t(impl_->layout.num_hands(actor)));
  average_strategy(node, board, out.data());
  return out;
}

void Mw3Solver::current_strategy(uint32_t node, int board, float* out) const {
  if (impl_->layout.options().browse_only) {
    throw std::logic_error("Mw3Solver::current_strategy: browse-only solver has no regrets");
  }
  impl_->validate_decision(node, board, "Mw3Solver::current_strategy");
  if (!out) throw std::invalid_argument("Mw3Solver::current_strategy: null output pointer");
  const spot::MwNode& n = impl_->tree->node(node);
  const int actor = int(n.player);
  const int nh = impl_->layout.num_hands(actor);
  const size_t st = size_t(impl_->layout.strategy_stride(actor));
  if (impl_->layout.compressed_16bit()) {
    const uint8_t* src = impl_->arena.at<uint8_t>(impl_->layout.regret_offset(node, board));
    normalize_rows_c16_regret(src, st, int(n.num_children), nh, out, size_t(nh));
  } else {
    const float* src = impl_->arena.at<float>(impl_->layout.regret_offset(node, board));
    gs::detail::normalize_rows(src, st, int(n.num_children), nh, true, out, size_t(nh));
  }
}

void Mw3Solver::set_average_strategy(uint32_t node, int board, const float* strategy) {
  impl_->validate_decision(node, board, "Mw3Solver::set_average_strategy");
  if (!strategy) throw std::invalid_argument("Mw3Solver::set_average_strategy: null strategy pointer");
  const spot::MwNode& n = impl_->tree->node(node);
  const int actor = int(n.player);
  const int k = int(n.num_children);
  const int nh = impl_->layout.num_hands(actor);
  const size_t st = size_t(impl_->layout.strategy_stride(actor));
  const CardMask bm = impl_->layout.board(n.street, board).mask;
  const auto& hm = impl_->hand_mask[size_t(actor)];
  const float uniform = 1.0f / float(k);
  if (impl_->layout.compressed_16bit()) {
    uint8_t* block = impl_->arena.at<uint8_t>(impl_->layout.cum_offset(node, board));
    *reinterpret_cast<float*>(block) = 1.0f / 65535.0f;
    uint16_t* q = reinterpret_cast<uint16_t*>(block + kC16HeaderBytes);
    for (int i = 0; i < nh; ++i) {
      const bool blocked = (hm[size_t(i)] & bm) != 0;
      for (int a = 0; a < k; ++a) {
        const float p = blocked ? uniform : strategy[size_t(a) * size_t(nh) + size_t(i)];
        const int v = int(std::lrintf(std::clamp(p, 0.f, 1.f) * 65535.0f));
        q[size_t(a) * st + size_t(i)] = uint16_t(std::clamp(v, 0, 65535));
      }
    }
  } else {
    float* dst = impl_->arena.at<float>(impl_->layout.cum_offset(node, board));
    for (int i = 0; i < nh; ++i) {
      const bool blocked = (hm[size_t(i)] & bm) != 0;
      for (int a = 0; a < k; ++a) {
        dst[size_t(a) * st + size_t(i)] = blocked ? uniform : strategy[size_t(a) * size_t(nh) + size_t(i)];
      }
    }
  }
}

const spot::MultiwayTree& Mw3Solver::tree() const { return *impl_->tree; }

const Mw3Layout& Mw3Solver::layout() const { return impl_->layout; }

const std::vector<Hole>& Mw3Solver::hands(int p) const {
  if (p < 0 || p >= kPlayers) throw std::out_of_range("Mw3Solver::hands: player index out of range");
  return impl_->layout.hands()[size_t(p)];
}

const std::vector<float>& Mw3Solver::initial_weights(int p) const {
  if (p < 0 || p >= kPlayers) throw std::out_of_range("Mw3Solver::initial_weights: player index out of range");
  return impl_->weights[size_t(p)];
}

double Mw3Solver::num_combinations() const { return impl_->num_combinations; }

size_t Mw3Solver::arena_bytes() const { return impl_->arena.size(); }

size_t Mw3Solver::memory_bytes() const {
  size_t b = impl_->arena.size();
  b += impl_->board_ranks.size() * sizeof(Mw3BoardRanks);
  for (const Mw3BoardRanks& br : impl_->board_ranks) {
    for (int p = 0; p < kPlayers; ++p) {
      b += br.rank[size_t(p)].size() * sizeof(HandRank);
      b += br.sorted[size_t(p)].size() * sizeof(uint16_t);
      b += br.sorted_hands[size_t(p)].size() * sizeof(Mw3SortedHand);
    }
  }
  for (int p = 0; p < kPlayers; ++p) {
    b += impl_->decomp[size_t(p)].size() * sizeof(Mw3PotDecomp);
    b += impl_->weights[size_t(p)].size() * sizeof(float);
    b += impl_->hand_mask[size_t(p)].size() * sizeof(CardMask);
    b += impl_->compat_weight[size_t(p)].size() * sizeof(double);
    b += impl_->root_cfv[size_t(p)].size() * sizeof(float);
  }
  b += impl_->workers.size() * sizeof(WorkerScratch);
  for (const WorkerScratch& ws : impl_->workers) {
    b += ws.term_ws.accum.size() * sizeof(double);
    b += ws.sigma_tmp.size() * sizeof(float);
    b += ws.f32_tmp.size() * sizeof(float);
    b += ws.child_buf.size() * sizeof(float);
    b += ws.tmp_cfv.size() * sizeof(float);
    b += ws.chance_acc.size() * sizeof(double);
    b += ws.action_nonzero.size() * sizeof(uint8_t);
  }
  b += impl_->par_cfv.size() * sizeof(float);
  return b;
}

}  // namespace gs::mw3
