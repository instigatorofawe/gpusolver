# CUDA kernel tests (docs/design/mp_p4a.md): built only with GPUSOLVER_ENABLE_CUDA (cmake/GpusolverCuda.cmake).
# The host code is compiled by clang and reaches the kernels through src/cuda/launch.h; the binary exits with 77
# (skipped) on a machine without a CUDA device.
add_executable(gpusolver_cuda_tests
  cuda_test_main.cpp
  test_cuda_terminal.cpp
  test_cuda_river.cpp)
target_include_directories(gpusolver_cuda_tests PRIVATE
  ${PROJECT_SOURCE_DIR}/tests
  ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gpusolver_cuda_tests PRIVATE gpusolver_cuda gpusolver_core gpusolver_options)
target_compile_definitions(gpusolver_cuda_tests PRIVATE GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")

add_test(NAME gpusolver_cuda_tests COMMAND gpusolver_cuda_tests)
set_tests_properties(gpusolver_cuda_tests PROPERTIES SKIP_RETURN_CODE 77 LABELS cuda)
