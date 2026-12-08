# MC15a (docs/design/mc15a.md): the HU engine's postflop game as an MCCFR Game (gs_mccfr_hu). An executable of
# its own: gs_mccfr turns floating-point contraction off in every target that links it.
add_executable(gs_mccfr_hu_tests
  ${PROJECT_SOURCE_DIR}/tests/test_main.cpp
  test_hu_postflop_game.cpp)
target_include_directories(gs_mccfr_hu_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests)
target_link_libraries(gs_mccfr_hu_tests PRIVATE gs_mccfr_hu gpusolver_options)
add_test(NAME gs_mccfr_hu_tests COMMAND gs_mccfr_hu_tests)
target_compile_definitions(gs_mccfr_hu_tests PRIVATE GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
