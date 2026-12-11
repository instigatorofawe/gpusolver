# MC9 card abstraction (docs/design/mc9.md §6): gs_abs_tests, the layering check, the golden subset of a cached
# abstraction, and the opt-in full generation.
add_executable(gs_abs_tests
  ${PROJECT_SOURCE_DIR}/tests/test_main.cpp
  test_abs.cpp
  test_abs_ua7.cpp)
target_include_directories(gs_abs_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests)
target_link_libraries(gs_abs_tests PRIVATE gs_abs gpusolver_options)
add_test(NAME gs_abs_tests COMMAND gs_abs_tests)

# gs_abs headers compile alone and include only gs_platform, gs_poker, gs_equity headers and their own; its
# sources (scanned, not compiled here: they need zstd from the build tree) include no heads-up engine or
# gs_mccfr header either. The gsabs tool links gs_abs alone (the link check).
list(TRANSFORM GS_ABS_HEADERS REPLACE "^include/" "" OUTPUT_VARIABLE _gs_abs_h)
list(TRANSFORM GS_ABS_SOURCES PREPEND "${PROJECT_SOURCE_DIR}/" OUTPUT_VARIABLE _gs_abs_src)
list(TRANSFORM GS_EQUITY_HEADERS REPLACE "^include/" "" OUTPUT_VARIABLE _gs_eq_h_for_abs)
set(_gs_abs_allowed "${_gs_poker_allowed}")
foreach(_h IN LISTS _gs_eq_h_for_abs _gs_abs_h)
  string(APPEND _gs_abs_allowed "|${_h}")
endforeach()
gs_core_header_check(gs_abs gs_abs "${_gs_abs_allowed}" "${_gs_abs_h}" "" "${_gs_abs_src}")

# The golden subset of the bring-up abstraction (tests/fixtures/abs/bringup.golden) against the cached file
# named by its fingerprint ($GPUSOLVER_ABS_DIR or the per-user cache, abstraction.hpp); skipped (77) when the
# file has not been generated on this machine (gsabs build --preset bringup).
add_test(NAME gs_abs_golden_cached
  COMMAND gsabs check-golden ${PROJECT_SOURCE_DIR}/tests/fixtures/abs/bringup.golden)
set_tests_properties(gs_abs_golden_cached PROPERTIES SKIP_RETURN_CODE 77)

# Opt-in full generation (GPUSOLVER_ABS_FULL_TESTS=1; minutes of all cores, about 4 GB): the bring-up preset
# with 4 threads into a fixed path of the build tree, then the golden check of that file (bitwise equal to the
# committed hashes, which were generated with another thread count). The fixed path makes a regeneration that
# differs a failure (under its own fingerprint's name it would look like a missing file); the fixture keeps
# the golden check from running on a stale file when the generation failed.
set(GS_ABS_FULL_FILE ${CMAKE_CURRENT_BINARY_DIR}/full/bringup.gsabs)
add_test(NAME gs_abs_full_build
  COMMAND gsabs build --preset bringup --threads 4 --no-provenance --out ${GS_ABS_FULL_FILE}
          --only-if-env GPUSOLVER_ABS_FULL_TESTS)
add_test(NAME gs_abs_full_golden
  COMMAND gsabs check-golden ${PROJECT_SOURCE_DIR}/tests/fixtures/abs/bringup.golden --file ${GS_ABS_FULL_FILE}
          --only-if-env GPUSOLVER_ABS_FULL_TESTS)
set_tests_properties(gs_abs_full_build gs_abs_full_golden PROPERTIES SKIP_RETURN_CODE 77 LABELS abs_full)
set_tests_properties(gs_abs_full_build PROPERTIES RUN_SERIAL TRUE TIMEOUT 7200 FIXTURES_SETUP gs_abs_full)
set_tests_properties(gs_abs_full_golden PROPERTIES FIXTURES_REQUIRED gs_abs_full)

# PL9 Omaha card abstraction (docs/design/pl9.md §9): features against brute force, clustering, a reduced build,
# the merged-index gs.abs/1 file.
add_executable(gs_abs_omaha_tests
  ${PROJECT_SOURCE_DIR}/tests/test_main.cpp
  test_omaha_abs.cpp)
target_include_directories(gs_abs_omaha_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests)
target_link_libraries(gs_abs_omaha_tests PRIVATE gs_abs gpusolver_options)
add_test(NAME gs_abs_omaha_tests COMMAND gs_abs_omaha_tests)
# The plo-* commands end to end: a reduced build (explicit board classes) written to the build tree, then verified.
set(GS_ABS_OMAHA_SMALL ${CMAKE_CURRENT_BINARY_DIR}/omaha/small.gsabs)
add_test(NAME gs_abs_omaha_tool_build
  COMMAND gsabs plo-build --boards "100;200,201,202;300,301,302,303,304,305,306,307" --flop-runouts 32
          --buckets 8,16,16 --checks 0,1,4 --threads 2 --no-provenance --out ${GS_ABS_OMAHA_SMALL})
add_test(NAME gs_abs_omaha_tool_verify
  COMMAND gsabs plo-verify ${GS_ABS_OMAHA_SMALL} --samples 300 --feature-boards 100)
add_test(NAME gs_abs_omaha_tool_info COMMAND gsabs plo-info ${GS_ABS_OMAHA_SMALL})
set_tests_properties(gs_abs_omaha_tool_build PROPERTIES FIXTURES_SETUP gs_abs_omaha_tool)
set_tests_properties(gs_abs_omaha_tool_verify gs_abs_omaha_tool_info PROPERTIES FIXTURES_REQUIRED gs_abs_omaha_tool)
set_tests_properties(gs_abs_omaha_tool_info PROPERTIES PASS_REGULAR_EXPRESSION "\"id_space\": \"merged\"")
# A full-size PLO5 build is refused (reduced coverage only).
add_test(NAME gs_abs_omaha_tool_plo5_refused COMMAND gsabs plo-build --cards 5 --threads 1 --out ${CMAKE_CURRENT_BINARY_DIR}/omaha/plo5.gsabs)
set_tests_properties(gs_abs_omaha_tool_plo5_refused PROPERTIES PASS_REGULAR_EXPRESSION "PLO5 builds need reduced coverage"
  TIMEOUT 60)
