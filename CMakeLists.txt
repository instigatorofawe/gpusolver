cmake_minimum_required(VERSION 3.24)

project(gpusolver
  VERSION 0.1.0
  DESCRIPTION "Heads-up NLHE postflop solver for Apple Silicon (CPU / Accelerate / Metal)"
  LANGUAGES C CXX OBJCXX)

if(NOT APPLE)
  message(FATAL_ERROR "gpusolver targets macOS on Apple Silicon only.")
endif()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
option(GPUSOLVER_ENABLE_METAL      "Build the Metal (GPU) backend"                    ON)
option(GPUSOLVER_ENABLE_ACCELERATE "Build the Accelerate (AMX/SME BLAS) code paths"   ON)
option(GPUSOLVER_BUILD_TESTS       "Build unit tests"                                 ON)
option(GPUSOLVER_BUILD_BENCH       "Build benchmarks and hardware probes"             ON)
option(GPUSOLVER_NATIVE            "Tune for the build machine's CPU (-mcpu=native)"  ON)
option(GPUSOLVER_BUILD_API         "Build the gs::api facade, session layer and xcframework (GUI)" ON)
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
if(GPUSOLVER_NATIVE)
  target_compile_options(gpusolver_options INTERFACE -mcpu=native)
endif()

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
# Core library (platform-neutral C++: cards, ranges, tree, CPU solver)
# ---------------------------------------------------------------------------
add_library(gpusolver_core STATIC
  src/core/action_tree.cpp
  src/core/arena.cpp
  src/core/build_info.cpp
  src/core/isomorphism.cpp
  src/core/node_values.cpp
  src/core/pfs_ref.cpp
  src/core/range.cpp
  src/core/solver.cpp
  src/core/solver_common.cpp
  src/core/solver_cpu.cpp
  src/core/solver_ref.cpp
  src/core/terminal_eval.cpp
  src/core/thread_pool.cpp
  src/core/tree_config.cpp
  src/core/tree_layout.cpp)
target_include_directories(gpusolver_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(gpusolver_core
  PUBLIC  ompeval Eigen3::Eigen
  PRIVATE gpusolver_options)
target_compile_definitions(gpusolver_core PUBLIC
  GPUSOLVER_HAS_METAL=$<BOOL:${GPUSOLVER_ENABLE_METAL}>
  GPUSOLVER_HAS_ACCELERATE=$<BOOL:${GPUSOLVER_ENABLE_ACCELERATE}>)

if(GPUSOLVER_ENABLE_ACCELERATE)
  find_library(ACCELERATE_FRAMEWORK Accelerate REQUIRED)
  target_link_libraries(gpusolver_core PUBLIC ${ACCELERATE_FRAMEWORK})
  target_compile_definitions(gpusolver_core PUBLIC ACCELERATE_NEW_LAPACK=1)
endif()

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
    src/metal/solver_hybrid.mm
    src/metal/terminal_pipeline.mm)
  target_include_directories(gpusolver_metal PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(gpusolver_metal
    PUBLIC  gpusolver_core gpusolver_metallib
            "-framework Metal" "-framework MetalPerformanceShaders" "-framework Foundation"
    PRIVATE gpusolver_options)
endif()

# ---------------------------------------------------------------------------
# gs::api facade + session layer + xcframework for the iSolver app (docs/design/gui.md §3.9)
# ---------------------------------------------------------------------------
if(GPUSOLVER_BUILD_API)
  include(GpusolverAPI)
endif()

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
