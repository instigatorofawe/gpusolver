set(TEST_SOURCES
  test_main.cpp
  test_action_tree.cpp
  test_smoke.cpp
  test_terminal_eval.cpp
  test_tree_config.cpp
  test_tree_layout.cpp)
if(GPUSOLVER_ENABLE_METAL)
  list(APPEND TEST_SOURCES test_metal.mm)
endif()

add_executable(gpusolver_tests ${TEST_SOURCES})
if(GPUSOLVER_ENABLE_METAL)
  target_link_libraries(gpusolver_tests PRIVATE gpusolver_metal gpusolver_options)  # brings gpusolver_core
else()
  target_link_libraries(gpusolver_tests PRIVATE gpusolver_core gpusolver_options)
endif()

add_test(NAME gpusolver_tests COMMAND gpusolver_tests)
