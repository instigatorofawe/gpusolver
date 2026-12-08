# MC2t equity tables (docs/design/mc2t.md §6): gs_equity_tests and the heads-up regeneration check.
add_executable(gs_equity_tests
  ${PROJECT_SOURCE_DIR}/tests/test_main.cpp
  test_equity.cpp)
target_include_directories(gs_equity_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests)
# OMPEval's EquityCalculator is the brute-force reference (tests only; gs_equity itself does not use it).
target_link_libraries(gs_equity_tests PRIVATE gs_equity ompeval gpusolver_options)
target_compile_definitions(gs_equity_tests PRIVATE GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
add_test(NAME gs_equity_tests COMMAND gs_equity_tests)

# The heads-up sweep regenerates the committed tests/data/equity/hu_class.gseq bit for bit (and the combo
# table to its manifest hash): `generate` fails when a written file's sha256 differs from the manifest.
add_test(NAME gs_equity_hu_regenerate
  COMMAND gs_equity_tables generate --tables hu --dir ${CMAKE_CURRENT_BINARY_DIR}/hu_regen)
