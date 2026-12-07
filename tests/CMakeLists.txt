set(TEST_SOURCES
  test_main.cpp
  alloc_counter.cpp
  test_action_tree.cpp
  test_hand_categories.cpp
  test_isomorphism.cpp
  test_ranges.cpp
  test_smoke.cpp
  test_solver_cpu.cpp
  test_solver_ref.cpp
  test_rake.cpp
  test_terminal_eval.cpp
  test_thread_pool.cpp
  test_tree_config.cpp
  test_tree_edits.cpp
  test_tree_layout.cpp
  test_pio_tree.cpp
  test_hybrid_host.cpp
  test_canon.cpp
  test_node_lock.cpp)
if(GPUSOLVER_ENABLE_METAL)
  list(APPEND TEST_SOURCES test_metal.mm test_solver_hybrid.mm test_rake_hybrid.mm test_terminal_pipeline.mm)
endif()

add_executable(gpusolver_tests ${TEST_SOURCES})
if(GPUSOLVER_ENABLE_METAL)
  target_link_libraries(gpusolver_tests PRIVATE gpusolver_metal gpusolver_options)  # brings gpusolver_core
else()
  target_link_libraries(gpusolver_tests PRIVATE gpusolver_core gpusolver_options)
endif()
target_link_libraries(gpusolver_tests PRIVATE gpusolver_hybrid_host)  # HybridSolver<HostDevice> (test_hybrid_host.cpp)
target_link_libraries(gpusolver_tests PRIVATE gpusolver_gpu gpusolver_canon)  # gs::HybridSolver (tests/api), E14 canon

# Lets tests read checked-in data files (e.g. bench/data/).
target_compile_definitions(gpusolver_tests PRIVATE GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")

add_test(NAME gpusolver_tests COMMAND gpusolver_tests)

# gs::api / session / contract tests (docs/design/gui.md §6.1): tests/api, compiled into gpusolver_tests (prefix api_).
if(GPUSOLVER_BUILD_API)
  add_subdirectory(api)
  add_subdirectory(cli)  # isolver (tools/isolver)
endif()
