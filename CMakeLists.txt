cmake_minimum_required(VERSION 3.24)

project(gpusolver
  VERSION 0.1.0
  DESCRIPTION "Heads-up NLHE postflop solver (macOS: CPU + Metal; Linux: CPU)"
  LANGUAGES C CXX)

# Platforms and compiler: docs/design/multiplatform.md §0, §2. The hot loops use Clang vector extensions
# (ext_vector_type, __builtin_shufflevector) and the pfs bit-identity relies on `#pragma clang fp contract`.
if(NOT APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "gpusolver supports macOS and Linux only (docs/design/multiplatform.md).")
endif()
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang" OR
   (CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 17))
  message(FATAL_ERROR "gpusolver requires Clang >= 17 (found ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}); "
                      "on Linux configure with "
                      "-DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++.")
endif()
if(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 17)
  message(FATAL_ERROR "gpusolver requires Xcode 26 or later (found Apple Clang ${CMAKE_CXX_COMPILER_VERSION}; "
                      "older libc++ has no floating-point std::from_chars).")
endif()
if(APPLE)
  enable_language(OBJCXX)
endif()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(GsSources)  # gs_glob_sources: a directory's sources without a shared list

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
option(GPUSOLVER_ENABLE_METAL      "Build the Metal (GPU) backend (macOS only)"       ${APPLE})
option(GPUSOLVER_ENABLE_ACCELERATE "Build the Accelerate (AMX/SME BLAS) benchmarks (macOS only)" ${APPLE})
option(GPUSOLVER_BUILD_TESTS       "Build unit tests"                                 ON)
option(GPUSOLVER_BUILD_BENCH       "Build benchmarks and hardware probes"             ON)
option(GPUSOLVER_NATIVE            "Tune for the build machine's CPU (-mcpu / -march=native)" ON)
set(GPUSOLVER_PORTABLE_ARCH "" CACHE STRING
  "Portable CPU baseline when GPUSOLVER_NATIVE=OFF ('auto' -> x86-64-v3 / armv8.2-a / apple-m1, or explicit arch)")
option(GPUSOLVER_BUILD_API         "Build the gs::api facade and session layer" ON)
if(NOT APPLE AND (GPUSOLVER_ENABLE_METAL OR GPUSOLVER_ENABLE_ACCELERATE))
  message(FATAL_ERROR "GPUSOLVER_ENABLE_METAL and GPUSOLVER_ENABLE_ACCELERATE are macOS-only.")
endif()
set(GPUSOLVER_METAL_STD "metal3.2" CACHE STRING "Metal Shading Language standard for offline compilation")

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_OBJCXX_STANDARD 20)
set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Warnings / tuning applied to our own targets only (not third-party code).
add_library(gpusolver_options INTERFACE)
target_compile_options(gpusolver_options INTERFACE
  -Wall -Wextra -Wpedantic -Wno-unused-parameter
  $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
set(GPUSOLVER_CPU_FLAG "")
if(GPUSOLVER_NATIVE)
  if(NOT GPUSOLVER_PORTABLE_ARCH STREQUAL "")
    message(FATAL_ERROR "GPUSOLVER_PORTABLE_ARCH='${GPUSOLVER_PORTABLE_ARCH}' requires -DGPUSOLVER_NATIVE=OFF.")
  endif()
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    set(GPUSOLVER_CPU_FLAG "-march=native")
  else()
    set(GPUSOLVER_CPU_FLAG "-mcpu=native")
  endif()
elseif(NOT GPUSOLVER_PORTABLE_ARCH STREQUAL "")
  if(GPUSOLVER_PORTABLE_ARCH STREQUAL "auto")
    if(APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
      set(GPUSOLVER_CPU_FLAG "-mcpu=apple-m1")
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
      set(GPUSOLVER_CPU_FLAG "-march=x86-64-v3")
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
      set(GPUSOLVER_CPU_FLAG "-march=armv8.2-a")
    endif()
  elseif(APPLE AND (CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$" OR GPUSOLVER_PORTABLE_ARCH MATCHES "^apple-"))
    set(GPUSOLVER_CPU_FLAG "-mcpu=${GPUSOLVER_PORTABLE_ARCH}")
  else()
    set(GPUSOLVER_CPU_FLAG "-march=${GPUSOLVER_PORTABLE_ARCH}")
  endif()
endif()
if(NOT GPUSOLVER_CPU_FLAG STREQUAL "")
  target_compile_options(gpusolver_options INTERFACE ${GPUSOLVER_CPU_FLAG})
  message(STATUS "CPU target flag: ${GPUSOLVER_CPU_FLAG}")
else()
  message(STATUS "CPU target flag: (compiler default)")
endif()

include(GpusolverSanitize)  # GPUSOLVER_SANITIZE: ASan+UBSan / TSan builds (docs/design/health1.md)

# ---------------------------------------------------------------------------
# Third-party: OMPEval (hand evaluator; used to precompute river hand ranks)
# ---------------------------------------------------------------------------
include(FetchContent)
FetchContent_Declare(ompeval
  GIT_REPOSITORY https://github.com/instigatorofawe/OMPEval.git
  GIT_TAG        1c5f82495017f2503b5fa57126c54c28309c3c7f  # "Add CMake support"
  GIT_SHALLOW    FALSE)
set(OMP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(OMP_SSE4        OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(ompeval)
# Silence warnings in third-party code; expose its headers as SYSTEM.
target_compile_options(ompeval PRIVATE -w)
get_target_property(_omp_inc ompeval INTERFACE_INCLUDE_DIRECTORIES)
set_target_properties(ompeval PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_omp_inc}")

# ---------------------------------------------------------------------------
# Third-party: Eigen (header-only; CPU-side vector math, NEON-vectorized)
# Uses an installed Eigen >= 5 (e.g. Homebrew) if found, otherwise fetches 5.0.1.
# ---------------------------------------------------------------------------
find_package(Eigen3 5.0 CONFIG QUIET)
if(NOT TARGET Eigen3::Eigen)
  FetchContent_Declare(eigen
    GIT_REPOSITORY https://gitlab.com/libeigen/eigen.git
    GIT_TAG        bc3b39870ecb690a623a3f49149a358b95c5781d  # 5.0.1
    GIT_SHALLOW    FALSE)
  set(EIGEN_BUILD_TESTING   OFF CACHE BOOL "" FORCE)
  set(EIGEN_BUILD_DOC       OFF CACHE BOOL "" FORCE)
  set(EIGEN_BUILD_PKGCONFIG OFF CACHE BOOL "" FORCE)
  set(BUILD_TESTING         OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(eigen)
  message(STATUS "Eigen: fetched 5.0.1")
else()
  message(STATUS "Eigen: found ${Eigen3_VERSION} at ${Eigen3_DIR}")
endif()

# ---------------------------------------------------------------------------
# Shared core, layered gs_platform <- gs_poker <- gpusolver_core (docs/design/preflop_scope.md §7.1,
# docs/design/mc1.md). Headers stay in include/gpusolver/; the lists below say which library owns which
# header, and CTest gs_core_header_check_* keeps gs_platform / gs_poker free of heads-up engine headers.
#   gs_platform  OS services, threads, arena, build description; nothing poker-specific.
#   gs_poker     cards, combos, the 169 hand classes, ranges, hand evaluation (over OMPEval), the Waugh hand
#                indexer, N-seat pot settlement; game-agnostic (any seat count, no HU tree; mc2.md). The
#                K-card layer beside the hold'em one (PL1, docs/design/pl1.md): variants, HandSpace (colex
#                hand indices), the Omaha evaluator; PLO range expressions, top-% rankings, the hand
#                taxonomy and per-board categories, exact and Monte Carlo equity (PL2, docs/design/pl2.md).
# The preflop / multiway engines link these two without the HU engine.
# ---------------------------------------------------------------------------
set(GS_PLATFORM_HEADERS
  include/gpusolver/arena.hpp
  include/gpusolver/build_info.hpp
  include/gpusolver/platform.hpp
  include/gpusolver/thread_pool.hpp)
# Sources: the common ones, plus one OS file per host (the guard compiles the host's and scans the other).
set(GS_PLATFORM_SOURCES_COMMON
  src/core/arena.cpp
  src/core/build_info.cpp
  src/core/thread_pool.cpp)
set(GS_PLATFORM_SOURCES_APPLE src/platform/platform_apple.cpp)
set(GS_PLATFORM_SOURCES_LINUX src/platform/platform_linux.cpp)
if(APPLE)
  set(GS_PLATFORM_SOURCES ${GS_PLATFORM_SOURCES_COMMON} ${GS_PLATFORM_SOURCES_APPLE})
else()
  set(GS_PLATFORM_SOURCES ${GS_PLATFORM_SOURCES_COMMON} ${GS_PLATFORM_SOURCES_LINUX})
endif()
add_library(gs_platform STATIC ${GS_PLATFORM_SOURCES} ${GS_PLATFORM_HEADERS})
target_include_directories(gs_platform PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(gs_platform PRIVATE gpusolver_options)
# Build configuration: build_info.cpp prints it, arena.hpp sizes the GPU arena alignment from it.
target_compile_definitions(gs_platform PUBLIC
  GPUSOLVER_HAS_METAL=$<BOOL:${GPUSOLVER_ENABLE_METAL}>
  GPUSOLVER_HAS_CUDA=$<BOOL:${GPUSOLVER_ENABLE_CUDA}>
  GPUSOLVER_HAS_ACCELERATE=$<BOOL:${GPUSOLVER_ENABLE_ACCELERATE}>)

set(GS_POKER_HEADERS
  include/gpusolver/cards.hpp
  include/gpusolver/combos.hpp
  include/gpusolver/hand_classes.hpp
  include/gpusolver/hand_eval.hpp
  include/gpusolver/hand_indexer.hpp
  include/gpusolver/hand_space.hpp
  include/gpusolver/merged_index.hpp
  include/gpusolver/omaha_eval.hpp
  include/gpusolver/plo_equity.hpp
  include/gpusolver/plo_range.hpp
  include/gpusolver/plo_ranking.hpp
  include/gpusolver/plo_taxonomy.hpp
  include/gpusolver/range.hpp
  include/gpusolver/showdown.hpp
  include/gpusolver/variant.hpp)
set(GS_POKER_SOURCES
  src/core/hand_eval.cpp
  src/core/hand_indexer.cpp
  src/core/hand_space.cpp
  src/core/merged_index.cpp
  src/core/omaha_eval.cpp
  src/core/plo_equity.cpp
  src/core/plo_range.cpp
  src/core/plo_ranking.cpp
  src/core/plo_ranking_data.cpp
  src/core/plo_taxonomy.cpp
  src/core/range.cpp
  src/core/showdown.cpp)
add_library(gs_poker STATIC ${GS_POKER_SOURCES} ${GS_POKER_HEADERS})
target_include_directories(gs_poker PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
# OMPEval is private (hand_eval.cpp and omaha_eval.cpp only; gs_poker headers stay free of it, mc1.md decision 4,
# mc2.md §2).
target_link_libraries(gs_poker PUBLIC gs_platform PRIVATE ompeval gpusolver_options)

include(GsMccfr)  # gs_mccfr: the MCCFR core on gs_platform (docs/design/mc4.md)
include(GsEquity)  # gs_equity: exact preflop equity tables on gs_poker (docs/design/mc2t.md)
include(GsAbs)  # gs_abs: the postflop card abstraction and gs.abs/1 (docs/design/mc9.md)

# ---------------------------------------------------------------------------
# Heads-up postflop engine core (tree, CPU solvers, terminal evaluation, isomorphism). Links the shared core
# PUBLIC, so every consumer of gpusolver_core compiles and links unchanged.
# ---------------------------------------------------------------------------
add_library(gpusolver_core STATIC
  src/core/action_tree.cpp
  src/core/hand_categories.cpp
  src/core/hand_set.cpp
  src/core/isomorphism.cpp
  src/core/node_lock.cpp
  src/core/node_values.cpp
  src/core/omaha_streaming_br.cpp
  src/core/omaha_terminal.cpp
  src/core/omaha_tied.cpp
  src/core/pfs_ref.cpp
  src/core/solver.cpp
  src/core/solver_common.cpp
  src/core/solver_cpu.cpp
  src/core/solver_omaha.cpp
  src/core/solver_omaha_offload.cpp  # PL4g: the batched river pass for a terminal backend
  src/core/solver_ref.cpp
  src/core/solver_tied.cpp
  src/core/terminal_eval.cpp
  src/core/tree_config.cpp
  src/core/tree_layout.cpp)
target_include_directories(gpusolver_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(gpusolver_core
  PUBLIC  gs_poker gs_platform ompeval Eigen3::Eigen
  PRIVATE gpusolver_options)
include(GpusolverSimd)  # GPUSOLVER_SIMD_WIDTH (CPU kernel vector width)
include(GsMccfrRules)  # MC3: gs.spot/2 rule compiler (gs_mccfr_rules, mccfr_rules)
include(GsMccfrHu)  # MC15a: the HU postflop game for the MCCFR core (gs_mccfr_hu)
include(GsPushfold)  # MC5: exact push/fold references (gs_pushfold, pushfold_ref)

# Accelerate is used only by the Metal/AMX benchmarks (bench/hw_probe.mm, bench/terminal_bench.mm), which
# link it themselves (bench/CMakeLists.txt); the solvers do not.

# ---------------------------------------------------------------------------
# Metal backend
# ---------------------------------------------------------------------------
if(GPUSOLVER_ENABLE_METAL)
  include(GpusolverMetal)

  set(GPUSOLVER_SHADERS
    src/metal/shaders/probe.metal
    src/metal/shaders/terminal_eval.metal
    src/metal/shaders/river_solve.metal)

  gpusolver_embed_metal_library(gpusolver_metallib
    SOURCES ${GPUSOLVER_SHADERS}
    STD     ${GPUSOLVER_METAL_STD})

  add_library(gpusolver_metal STATIC
    src/metal/context.mm
    src/metal/terminal_pipeline.mm)
  target_include_directories(gpusolver_metal PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(gpusolver_metal
    PUBLIC  gpusolver_core gpusolver_metallib
            "-framework Metal" "-framework MetalPerformanceShaders" "-framework Foundation"
    PRIVATE gpusolver_options)
endif()
include(GpusolverHybrid)  # HybridSolver<Device>: Metal device sources, test-only host device

include(GpusolverCuda)  # CUDA kernels (GPUSOLVER_ENABLE_CUDA, default OFF; docs/design/mp_p4a.md)

# ---------------------------------------------------------------------------
# gs::api facade + session layer (docs/design/gui.md §3.3, Revision 3)
# ---------------------------------------------------------------------------
if(GPUSOLVER_BUILD_API)
  include(GpusolverAPI)
endif()
include(GpusolverMw3Tools)
include(GpusolverCanon)
include(GpusolverGui)  # C3' app core (src/app) + the Slint GUI behind GPUSOLVER_BUILD_GUI (docs/design/gui_s0.md)
include(GpusolverPackage)  # S3a: macOS .app signing/zip and Linux relocatable tarball via CPack

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
if(GPUSOLVER_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

# ---------------------------------------------------------------------------
# Benchmarks / probes
# ---------------------------------------------------------------------------
if(GPUSOLVER_BUILD_BENCH)
  add_subdirectory(bench)
endif()

message(STATUS "gpusolver ${PROJECT_VERSION}: build=${CMAKE_BUILD_TYPE} metal=${GPUSOLVER_ENABLE_METAL} "
               "accelerate=${GPUSOLVER_ENABLE_ACCELERATE} tests=${GPUSOLVER_BUILD_TESTS} bench=${GPUSOLVER_BUILD_BENCH}")
