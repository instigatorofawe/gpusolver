# CUDA hybrid backend (docs/design/multiplatform.md §5.2, §5.5; P4a: kernels, P4b: CudaDevice).
#
#   -DGPUSOLVER_ENABLE_CUDA=ON  builds gpusolver_cuda (src/cuda/*.cu: kernels and their launch API),
#   gpusolver_cuda_hybrid (CudaDevice and HybridSolver<CudaDevice>, host C++ compiled by clang; the build's
#   native GPU device, linked through gpusolver_gpu) and, with tests, gpusolver_cuda_tests.
#
# Sets GPUSOLVER_HAS_GPU_DEVICE (ON with Metal or CUDA) for the CMake code after it (tests/cli).
#
# Toolchain choices (docs/design/mp_p4a.md):
# * nvcc: CMAKE_CUDA_COMPILER, else /usr/local/cuda/bin/nvcc when it exists (the Linux box has no nvcc on PATH),
#   else CMake's own search.
# * Host compiler: the project's C++ compiler (Clang >= 17, CMakeLists.txt) unless CMAKE_CUDA_HOST_COMPILER is
#   given. CUDA 13.0 accepts clang 18 as host compiler, so .cu and .cpp objects share one compiler and one
#   standard library. The .cu files include only cuda/kernels.h and cuda/launch.h, never the Clang-only core
#   headers, so a gcc host compiler (-DCMAKE_CUDA_HOST_COMPILER=g++) works as well; Windows will use MSVC (P5).
# * Arithmetic: -fmad=false (no FMA contraction), IEEE division and square root, no denormal flushing, no fast
#   math: the m6 "operation for operation" contract (results reproducible per configuration).
# * Architectures: sm_80 / 86 / 89 / 90 (A100, Ampere and Ada consumer parts, H100) and sm_120 (Blackwell
#   consumer: the RTX 5070), SASS for each plus PTX of the newest for forward compatibility.
option(GPUSOLVER_ENABLE_CUDA "Build the CUDA hybrid backend (Linux / Windows, NVIDIA)" OFF)
if(GPUSOLVER_ENABLE_METAL OR GPUSOLVER_ENABLE_CUDA)
  set(GPUSOLVER_HAS_GPU_DEVICE ON)
else()
  set(GPUSOLVER_HAS_GPU_DEVICE OFF)
endif()

if(NOT GPUSOLVER_ENABLE_CUDA)
  return()
endif()
if(APPLE)
  message(FATAL_ERROR "GPUSOLVER_ENABLE_CUDA is not supported on macOS.")
endif()

if(NOT CMAKE_CUDA_COMPILER AND NOT DEFINED ENV{CUDACXX} AND EXISTS "/usr/local/cuda/bin/nvcc")
  set(CMAKE_CUDA_COMPILER "/usr/local/cuda/bin/nvcc" CACHE FILEPATH "CUDA compiler")
endif()
if(NOT CMAKE_CUDA_HOST_COMPILER AND NOT DEFINED ENV{CUDAHOSTCXX})
  set(CMAKE_CUDA_HOST_COMPILER "${CMAKE_CXX_COMPILER}" CACHE FILEPATH "Host compiler of nvcc")
endif()
if(NOT DEFINED CMAKE_CUDA_ARCHITECTURES)
  set(CMAKE_CUDA_ARCHITECTURES "80-real;86-real;89-real;90-real;120" CACHE STRING "CUDA architectures")
endif()
enable_language(CUDA)
find_package(CUDAToolkit REQUIRED)
if(CMAKE_CUDA_COMPILER_VERSION VERSION_LESS 12.8)
  message(FATAL_ERROR "GPUSOLVER_ENABLE_CUDA needs CUDA >= 12.8 (sm_120); found ${CMAKE_CUDA_COMPILER_VERSION}.")
endif()

add_library(gpusolver_cuda STATIC
  src/cuda/probe.cu
  src/cuda/terminal_eval.cu
  src/cuda/river_solve.cu
  src/cuda/tied.cu
  src/cuda/resident.cu
  src/cuda/omaha_terminal.cu)  # PL4g: the Omaha terminal kernel
set_target_properties(gpusolver_cuda PROPERTIES
  CUDA_STANDARD 17
  CUDA_STANDARD_REQUIRED ON
  CUDA_SEPARABLE_COMPILATION OFF
  POSITION_INDEPENDENT_CODE ON)
target_include_directories(gpusolver_cuda PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
# The target has CUDA sources only, so the flags need no language guard.
target_compile_options(gpusolver_cuda PRIVATE -fmad=false -prec-div=true -prec-sqrt=true -ftz=false -Xcompiler=-Wall)
target_link_libraries(gpusolver_cuda PUBLIC CUDA::cudart)

# CudaDevice and HybridSolver<CudaDevice>: plain C++ over the CUDA runtime API and cuda/launch.h (clang, like
# the rest of the host code; the template never reaches nvcc).
add_library(gpusolver_cuda_hybrid STATIC
  src/cuda/cuda_device.cpp
  src/cuda/hybrid_cuda.cpp
  src/cuda/resident_solver.cpp
  src/cuda/omaha_backend.cpp)  # PL4g: the exact PLO engine's CUDA terminal backend
target_include_directories(gpusolver_cuda_hybrid PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gpusolver_cuda_hybrid PUBLIC gpusolver_cuda gpusolver_core PRIVATE gpusolver_options)
target_link_libraries(gpusolver_gpu INTERFACE gpusolver_cuda_hybrid)

message(STATUS "gpusolver CUDA: nvcc ${CMAKE_CUDA_COMPILER_VERSION} (${CMAKE_CUDA_COMPILER}), host "
               "${CMAKE_CUDA_HOST_COMPILER}, architectures ${CMAKE_CUDA_ARCHITECTURES}")

if(GPUSOLVER_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests/cuda)
endif()
