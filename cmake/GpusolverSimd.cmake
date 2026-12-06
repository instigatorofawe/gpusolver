# SIMD lane width of the CPU kernels (docs/design/multiplatform.md §11.2, docs/design/mp_p2b.md).
#
# GPUSOLVER_SIMD_WIDTH: 0 (default) = automatic, from the compile target's widest vector unit
# (gs::platform::PlatformTraits::kSimdBytes, i.e. what -mcpu / -march=native enables when GPUSOLVER_NATIVE is
# on; src/core/simd.hpp maps it to a width). 4, 8 or 16 force that width (A/B runs). CpuSolverOptions::simd_width
# overrides the build's width per solver at run time; every width compiles on every target and gives bitwise
# identical results.
set(GPUSOLVER_SIMD_WIDTH "0" CACHE STRING "CPU kernel SIMD width in floats: 0 = automatic, or 4, 8, 16")
set_property(CACHE GPUSOLVER_SIMD_WIDTH PROPERTY STRINGS 0 4 8 16)
if(NOT GPUSOLVER_SIMD_WIDTH MATCHES "^(0|4|8|16)$")
  message(FATAL_ERROR "GPUSOLVER_SIMD_WIDTH must be 0, 4, 8 or 16 (got '${GPUSOLVER_SIMD_WIDTH}')")
endif()
target_compile_definitions(gpusolver_core PRIVATE GPUSOLVER_SIMD_WIDTH=${GPUSOLVER_SIMD_WIDTH})

# On x86-64 targets narrower than the wide widths (SSE2 / portable builds: 8 and 16; AVX2: 16), Clang warns
# for every function that passes or returns a VF<8> / VF<16> by value ("... without 'avx512f' enabled changes
# the ABI [-Wpsabi]"). It is harmless here: the kernels and helpers are internal to solver_cpu.cpp /
# terminal_eval.cpp (simd.hpp is not installed and no vector type crosses a translation unit or library
# boundary), so caller and callee always agree on the ABI. Silenced for gpusolver_core only; see simd.hpp.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(gpusolver_core PRIVATE -Wno-psabi)
endif()
