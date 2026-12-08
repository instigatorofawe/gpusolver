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

# V2 (preflop_scope.md §6; mc6.md §5): ES-MCCFR on heads-up push/fold 10 bb, 1e7 iterations, NashConv
# <= 5e-4 bb with |value - v*| <= NashConv; deterministic mode bitwise the same at 1, 4 and 12 threads and
# across a checkpoint. The heads-up equity tables (both, about 7 s on 4 cores) are generated into the build
# tree first: the exact heads-up showdowns need hu_combo.gseq, which is not committed (3.5 MB).
set(_mc6_tables ${CMAKE_CURRENT_BINARY_DIR}/mc6_equity)
add_test(NAME gpusolver_mccfr_v2_tables
  COMMAND gs_equity_tables generate --tables hu --dir ${_mc6_tables} --threads 4)
set_tests_properties(gpusolver_mccfr_v2_tables PROPERTIES FIXTURES_SETUP mc6_hu_tables)
add_test(NAME gpusolver_mccfr_v2_es_hu
  COMMAND mc6_validate es --seats 2 --tables-dir ${_mc6_tables}
          --ref ${PROJECT_SOURCE_DIR}/tests/data/pushfold_ref/hu_10bb.pfref --report 1e7 --max-nashconv 5e-4)
set_tests_properties(gpusolver_mccfr_v2_es_hu PROPERTIES FIXTURES_REQUIRED mc6_hu_tables)
add_test(NAME gpusolver_mccfr_v2_determinism
  COMMAND mc6_validate determinism --seats 2 --stacks 10 --tables-dir ${_mc6_tables} --rounds 16
          --threads-list 1,4,12)
set_tests_properties(gpusolver_mccfr_v2_determinism PROPERTIES FIXTURES_REQUIRED mc6_hu_tables)
