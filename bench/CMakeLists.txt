add_executable(tree_info tree_info.cpp)
target_link_libraries(tree_info PRIVATE gpusolver_core gpusolver_options)

add_executable(solve_ref solve_ref.cpp)
target_link_libraries(solve_ref PRIVATE gpusolver_core gpusolver_options)

add_executable(solve solve.cpp)
target_link_libraries(solve PRIVATE gpusolver_gpu gpusolver_options)  # hybrid backend: the native GPU device
target_include_directories(solve PRIVATE ${PROJECT_SOURCE_DIR}/src)  # session/check_schedule.hpp (header-only)

if(GPUSOLVER_ENABLE_METAL AND GPUSOLVER_ENABLE_ACCELERATE)
  find_library(ACCELERATE_FRAMEWORK Accelerate REQUIRED)

  add_executable(hw_probe hw_probe.mm)
  target_link_libraries(hw_probe PRIVATE gpusolver_metal gpusolver_options ${ACCELERATE_FRAMEWORK})
  target_compile_definitions(hw_probe PRIVATE ACCELERATE_NEW_LAPACK=1)

  add_executable(terminal_bench terminal_bench.mm)
  target_link_libraries(terminal_bench PRIVATE gpusolver_metal gpusolver_options ${ACCELERATE_FRAMEWORK})
  target_compile_definitions(terminal_bench PRIVATE ACCELERATE_NEW_LAPACK=1)
  target_compile_definitions(terminal_bench PRIVATE GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")

  add_executable(gpu_pipeline_bench gpu_pipeline_bench.mm)
  target_link_libraries(gpu_pipeline_bench PRIVATE gpusolver_metal gpusolver_options)

  add_executable(gpu_completion_bench gpu_completion_bench.mm)
  target_link_libraries(gpu_completion_bench PRIVATE gpusolver_metal gpusolver_options)
endif()

if(APPLE)  # QoS / Mach timing experiments (docs/design/threading.md)
  add_executable(thread_bench thread_bench.cpp)
  target_link_libraries(thread_bench PRIVATE gpusolver_core gpusolver_options)
  target_compile_definitions(thread_bench PRIVATE GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
endif()

# MC2 poker core (docs/design/mc2.md §5): gs_poker alone, plus OMPEval directly for the comparison rows.
add_executable(poker_core_bench poker_core_bench.cpp)
target_link_libraries(poker_core_bench PRIVATE gs_poker ompeval gpusolver_options)
