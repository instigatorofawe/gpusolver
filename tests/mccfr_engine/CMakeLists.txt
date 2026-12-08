# MC6: the nlhe_mccfr engine (docs/design/mc6.md §7): game, engine, solutions, backends.
add_executable(gpusolver_mccfr_tests
  ${PROJECT_SOURCE_DIR}/tests/test_main.cpp
  test_nlhe_game.cpp
  test_preflop_api.cpp)
target_include_directories(gpusolver_mccfr_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests)
target_include_directories(gpusolver_mccfr_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
target_link_libraries(gpusolver_mccfr_tests PRIVATE gpusolver_api gpusolver_mccfr gs_mccfr gpusolver_options)
target_compile_definitions(gpusolver_mccfr_tests PRIVATE GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
add_test(NAME gpusolver_mccfr_tests COMMAND gpusolver_mccfr_tests)
