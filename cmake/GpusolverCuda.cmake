# CUDA kernels of the hybrid backend (docs/design/multiplatform.md §5.5; P4a: standalone kernels and tests).
#
#   -DGPUSOLVER_ENABLE_CUDA=ON  builds gpusolver_cuda (src/cuda/*.cu) and, with tests, gpusolver_cuda_tests.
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
option(GPUSOLVER_ENABLE_CUDA "Build the CUDA kernels of the hybrid backend (Linux / Windows, NVIDIA)" OFF)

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
  src/cuda/river_solve.cu)
set_target_properties(gpusolver_cuda PROPERTIES
  CUDA_STANDARD 17
  CUDA_STANDARD_REQUIRED ON
  CUDA_SEPARABLE_COMPILATION OFF
  POSITION_INDEPENDENT_CODE ON)
target_include_directories(gpusolver_cuda PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
# The target has CUDA sources only, so the flags need no language guard.
target_compile_options(gpusolver_cuda PRIVATE -fmad=false -prec-div=true -prec-sqrt=true -ftz=false -Xcompiler=-Wall)
target_link_libraries(gpusolver_cuda PUBLIC CUDA::cudart)

message(STATUS "gpusolver CUDA: nvcc ${CMAKE_CUDA_COMPILER_VERSION} (${CMAKE_CUDA_COMPILER}), host "
               "${CMAKE_CUDA_HOST_COMPILER}, architectures ${CMAKE_CUDA_ARCHITECTURES}")

if(GPUSOLVER_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests/cuda)
endif()
