# MC2t equity tables (docs/design/mc2t.md §6): gs_equity_tests and the heads-up regeneration check.
add_executable(gs_equity_tests
  ${PROJECT_SOURCE_DIR}/tests/test_main.cpp
  test_equity.cpp)
target_include_directories(gs_equity_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests)
# OMPEval's EquityCalculator is the brute-force reference (tests only; gs_equity itself does not use it).
# (It reaches the link through gs_poker; only its headers are added here.)
target_include_directories(gs_equity_tests SYSTEM PRIVATE $<TARGET_PROPERTY:ompeval,INTERFACE_INCLUDE_DIRECTORIES>)
target_link_libraries(gs_equity_tests PRIVATE gs_equity gpusolver_options)
target_compile_definitions(gs_equity_tests PRIVATE GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
add_test(NAME gs_equity_tests COMMAND gs_equity_tests)

# The heads-up sweep regenerates the committed tests/data/equity/hu_class.gseq bit for bit (and the combo
# table to its manifest hash): `generate` fails when a written file's sha256 differs from the manifest.
# 4 threads, not all cores: ctest -j runs other tests beside it.
add_test(NAME gs_equity_hu_regenerate
  COMMAND gs_equity_tables generate --tables hu --threads 4 --dir ${CMAKE_CURRENT_BINARY_DIR}/hu_regen)

# Portfolio cross-check (mc2t.md §4, §6): set GPUSOLVER_PORTFOLIO_DIR to a clone of the portfolio at the
# pinned commit e5e558b; skipped otherwise. Compares the committed heads-up class table, and the three-way
# table too when the full-table tests below have generated it.
set(GS_EQUITY_FULL_DIR ${CMAKE_CURRENT_BINARY_DIR}/full)
add_test(NAME gs_equity_portfolio_crosscheck
  COMMAND gs_equity_tables portfolio --hu-class ${PROJECT_SOURCE_DIR}/tests/data/equity/hu_class.gseq
          --dir ${GS_EQUITY_FULL_DIR})
set_tests_properties(gs_equity_portfolio_crosscheck PROPERTIES SKIP_RETURN_CODE 77)

# Full-table tests (opt-in: GPUSOLVER_EQUITY_FULL_TESTS=1; about 3 minutes of all cores on the Linux box,
# 400 MB): generate every table into the build tree (the generator's self-checks and the manifest hashes),
# then the consistency checks (deal counts, LoTE, ...) and an OMPEval brute-force sample of all three kinds.
add_test(NAME gs_equity_full_generate
  COMMAND gs_equity_tables generate --tables all --dir ${GS_EQUITY_FULL_DIR}
          --only-if-env GPUSOLVER_EQUITY_FULL_TESTS)
add_test(NAME gs_equity_full_check
  COMMAND gs_equity_tables check --dir ${GS_EQUITY_FULL_DIR} --only-if-env GPUSOLVER_EQUITY_FULL_TESTS)
add_test(NAME gs_equity_full_ompeval
  COMMAND gs_equity_tables ompeval --dir ${GS_EQUITY_FULL_DIR} --hu 200 --threeway 200 --e2 50 --threads 4
          --only-if-env GPUSOLVER_EQUITY_FULL_TESTS)
set_tests_properties(gs_equity_full_generate gs_equity_full_check gs_equity_full_ompeval
  PROPERTIES SKIP_RETURN_CODE 77 LABELS equity_full)
set_tests_properties(gs_equity_full_generate PROPERTIES RUN_SERIAL TRUE TIMEOUT 3600)
set_tests_properties(gs_equity_full_check gs_equity_full_ompeval PROPERTIES DEPENDS gs_equity_full_generate)
set_tests_properties(gs_equity_portfolio_crosscheck PROPERTIES DEPENDS gs_equity_full_generate)
