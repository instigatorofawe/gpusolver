if(GPUSOLVER_ENABLE_METAL AND GPUSOLVER_ENABLE_ACCELERATE)
  add_executable(hw_probe hw_probe.mm)
  target_link_libraries(hw_probe PRIVATE gpusolver_metal gpusolver_options)

  add_executable(terminal_bench terminal_bench.mm)
  target_link_libraries(terminal_bench PRIVATE gpusolver_metal gpusolver_options)
  target_compile_definitions(terminal_bench PRIVATE GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
endif()
