add_executable(tree_info tree_info.cpp)
target_link_libraries(tree_info PRIVATE gpusolver_core gpusolver_options)

add_executable(solve_ref solve_ref.cpp)
target_link_libraries(solve_ref PRIVATE gpusolver_core gpusolver_options)

add_executable(solve solve.cpp)
if(GPUSOLVER_ENABLE_METAL)
  target_link_libraries(solve PRIVATE gpusolver_metal gpusolver_options)  # hybrid backend
else()
  target_link_libraries(solve PRIVATE gpusolver_core gpusolver_options)
endif()

if(GPUSOLVER_ENABLE_METAL AND GPUSOLVER_ENABLE_ACCELERATE)
  add_executable(hw_probe hw_probe.mm)
  target_link_libraries(hw_probe PRIVATE gpusolver_metal gpusolver_options)

  add_executable(terminal_bench terminal_bench.mm)
  target_link_libraries(terminal_bench PRIVATE gpusolver_metal gpusolver_options)
  target_compile_definitions(terminal_bench PRIVATE GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")

  add_executable(gpu_pipeline_bench gpu_pipeline_bench.mm)
  target_link_libraries(gpu_pipeline_bench PRIVATE gpusolver_metal gpusolver_options)

  add_executable(gpu_completion_bench gpu_completion_bench.mm)
  target_link_libraries(gpu_completion_bench PRIVATE gpusolver_metal gpusolver_options)
endif()

add_executable(thread_bench thread_bench.cpp)
target_link_libraries(thread_bench PRIVATE gpusolver_core gpusolver_options)
target_compile_definitions(thread_bench PRIVATE GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
