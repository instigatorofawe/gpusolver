// Width-generic SIMD helpers for the CPU kernels (docs/design/multiplatform.md §11.2, docs/design/mp_p2b.md).
// Internal, not installed.
//
// The hot loops of solver_cpu.cpp and terminal_eval.cpp are templates on the vector width V (4, 8 or 16
// floats) over Clang's ext_vector_type, which compiles for any target: on NEON or SSE an 8- or 16-float
// vector is lowered to 2 or 4 registers. Every kernel does the same per-element operations at every width
// (the lanes are hands or terminals, never partial sums of one value), so the results are bitwise identical
// across widths; only the speed differs.
//
// The build's width (kDefaultWidth) comes from the compile target: GPUSOLVER_SIMD_WIDTH (CMake cache
// variable, 0 = automatic) or else PlatformTraits::kSimdBytes, which reflects -march=native when
// GPUSOLVER_NATIVE is on. CpuSolverOptions::simd_width overrides it per solver (tests run every width).
//
// ABI: on x86-64 targets without AVX-512 (AVX2: VF<16>; SSE2 / portable: VF<8>, VF<16>) Clang warns with
// -Wpsabi that passing these vectors by value "changes the ABI". gpusolver_core builds with -Wno-psabi
// (cmake/GpusolverSimd.cmake): this header is internal, its types never appear in a public signature or cross
// a translation-unit boundary, so every caller and callee is compiled with the same flags. Keep it that way:
// do not expose VF / VI / VU in an exported function.
#pragma once

#include <cstdint>
#include <cstring>
#include <utility>

#include "gpusolver/platform.hpp"

namespace gs::simd {

template <int V>
using VF = float __attribute__((ext_vector_type(V)));
template <int V>
using VI = int32_t __attribute__((ext_vector_type(V)));
template <int V>
using VU = uint32_t __attribute__((ext_vector_type(V)));

constexpr bool valid_width(int w) { return w == 4 || w == 8 || w == 16; }

// Automatic choice from the target's widest vector register (bytes). Zen 5 (AVX-512, docs/design/mp_p2b.md):
// 8 and 16 were both ~5% faster per iteration than 4 in an interleaved A/B and not distinguishable from each
// other, so AVX-512 targets take the narrower one; AVX2 targets (not measured) take 8, one ymm register.
// NEON and SSE2 stay at 4 (one 128-bit register).
inline constexpr int kAutoWidthFor64 = 8;  // AVX-512 targets
inline constexpr int kAutoWidthFor32 = 8;  // AVX / AVX2 targets
constexpr int auto_width(std::size_t simd_bytes) {
  return simd_bytes >= 64 ? kAutoWidthFor64 : simd_bytes >= 32 ? kAutoWidthFor32 : 4;
}

#if defined(GPUSOLVER_SIMD_WIDTH) && GPUSOLVER_SIMD_WIDTH != 0
inline constexpr int kDefaultWidth = GPUSOLVER_SIMD_WIDTH;
#else
inline constexpr int kDefaultWidth = auto_width(platform::PlatformTraits::kSimdBytes);
#endif
static_assert(valid_width(kDefaultWidth), "GPUSOLVER_SIMD_WIDTH must be 0, 4, 8 or 16");

// 0 = the build's width; otherwise w itself (callers validate it).
constexpr int resolve(int w) { return w == 0 ? kDefaultWidth : w; }

// Unaligned loads / stores (memcpy: no alignment or aliasing assumptions).
template <int V>
inline VF<V> load(const float* p) {
  VF<V> v;
  std::memcpy(&v, p, sizeof v);
  return v;
}
template <int V>
inline void store(float* p, VF<V> v) {
  std::memcpy(p, &v, sizeof v);
}

// m ? a : b per lane (m: all ones or all zeros per lane).
template <int V>
inline VF<V> sel(VI<V> m, VF<V> a, VF<V> b) {
  return (VF<V>)(((VI<V>)a & m) | ((VI<V>)b & ~m));
}
// x > 0 ? x : +0 (NaN -> +0, -0 -> +0).
template <int V>
inline VF<V> pos(VF<V> x) {
  return (VF<V>)((VI<V>)x & (x > 0.f));
}
inline float pos(float x) { return x > 0.f ? x : 0.f; }

// Lanes 4G..4G+3 of x.
template <int G, int V>
inline VF<4> quad(VF<V> x) {
  static_assert(4 * G + 3 < V);
  return __builtin_shufflevector(x, x, 4 * G, 4 * G + 1, 4 * G + 2, 4 * G + 3);
}

// In-register 4x4 transpose (trn1/trn2 + zip1/zip2 on NEON, unpck / shuf on x86).
inline void transpose4(VF<4>& a, VF<4>& b, VF<4>& c, VF<4>& d) {
  const VF<4> t0 = __builtin_shufflevector(a, b, 0, 4, 2, 6);
  const VF<4> t1 = __builtin_shufflevector(a, b, 1, 5, 3, 7);
  const VF<4> t2 = __builtin_shufflevector(c, d, 0, 4, 2, 6);
  const VF<4> t3 = __builtin_shufflevector(c, d, 1, 5, 3, 7);
  a = __builtin_shufflevector(t0, t2, 0, 1, 4, 5);
  b = __builtin_shufflevector(t1, t3, 0, 1, 4, 5);
  c = __builtin_shufflevector(t0, t2, 2, 3, 6, 7);
  d = __builtin_shufflevector(t1, t3, 2, 3, 6, 7);
}

// Calls f.template operator()<V>() with V = the resolved width w, capped at Max (4 <= V <= Max).
template <int Max = 16, class F>
inline decltype(auto) dispatch(int w, F&& f) {
  w = resolve(w);
  if constexpr (Max >= 16)
    if (w >= 16) return f.template operator()<16>();
  if constexpr (Max >= 8)
    if (w >= 8) return f.template operator()<8>();
  return f.template operator()<4>();
}

// f.template operator()<G>() for G = 0..N-1 (compile-time indices for quad<G>).
template <int N, class F>
inline void for_each_index(F&& f) {
  [&]<int... G>(std::integer_sequence<int, G...>) { (f.template operator()<G>(), ...); }(
      std::make_integer_sequence<int, N>{});
}

}  // namespace gs::simd
