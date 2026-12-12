# MC3: the rule compiler (docs/design/mc3.md). Unit tests in gpusolver_tests (names start with "mccfr_rules_"),
# the compiler's golden check and property fuzz as CTests, and the node-for-node comparison with the reference
# interpreter (tools/mccfr/rules_tree.py) on random spots.
target_sources(gpusolver_tests PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/test_rule_compiler.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_pl3r.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_mc20a.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_mc21a.cpp
  ${PROJECT_SOURCE_DIR}/src/mccfr/rules_testing.cpp)
target_include_directories(gpusolver_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_include_directories(gpusolver_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
target_link_libraries(gpusolver_tests PRIVATE gs_mccfr_rules)

set(_golden ${PROJECT_SOURCE_DIR}/tests/fixtures/mccfr/tree_counts.json)
add_test(NAME gpusolver_mccfr_rules_goldens COMMAND mccfr_rules --check ${_golden})
# 5,000 random spots, 2-10 seats, caps 2-5 (the schema allows 3; the compiler any value), half with
# tree.capped_raises "rules" (MC20a; the larger trees of capped sized raises): about 7 s (M4 Pro).
add_test(NAME gpusolver_mccfr_rules_fuzz_cpp COMMAND mccfr_rules --fuzz 1 5000 10 5 0 50)
# MC21a: 5,000 more with random tree.edits in half of them (node edits, patterns, stale selectors): the properties
# on edited trees, and on the trees with stale or refused edits left out.
add_test(NAME gpusolver_mccfr_rules_fuzz_cpp_edits COMMAND mccfr_rules --fuzz 4 5000 10 5 0 50 50)
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_FOUND)
  add_test(NAME gpusolver_mccfr_compiler_diff
    COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tools/mccfr/compiler_diff.py
            --compiler $<TARGET_FILE:mccfr_rules> --seed 1 --spots 3000 --max-seats 10 --max-cap 5 --edits-pct 50)
  # Fewer spots with a larger node budget, so 7-10 seat trees are compared node by node too, and a third of
  # them from the wide generator (odd blinds, chip units and integer stacks; caps up to 10): about 4 s.
  add_test(NAME gpusolver_mccfr_compiler_diff_wide
    COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tools/mccfr/compiler_diff.py
            --compiler $<TARGET_FILE:mccfr_rules> --seed 2 --spots 600 --max-seats 10 --max-cap 5
            --max-nodes 20000 --wide-pct 34 --edits-pct 50)
endif()

# PL3r (docs/design/pl3r.md §7): the same checks with every spot pot-limit. Release on the box (Ryzen 9700X):
# about 8 s (C++ fuzz), 10-14 s (diff), 1.5 s (interpreter fuzz); under ASan+UBSan the C++ fuzz takes ~47 s and
# is left out of the sanitizer fast subset (tools/sanitizers/fast_skip.txt). MC20a: half the C++ fuzz spots
# with capped_raises "rules" (about 10 s on the M4 Pro); the diffs draw it in half their spots by default.
add_test(NAME gpusolver_mccfr_rules_fuzz_cpp_pl COMMAND mccfr_rules --fuzz 3 5000 10 5 100 50)
if(Python3_FOUND)
  add_test(NAME gpusolver_mccfr_compiler_diff_pl
    COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tools/mccfr/compiler_diff.py
            --compiler $<TARGET_FILE:mccfr_rules> --seed 3 --spots 1500 --max-seats 10 --max-cap 5
            --max-nodes 4000 --wide-pct 34 --pl-pct 100 --edits-pct 50)
  add_test(NAME gpusolver_mccfr_rules_fuzz_pl
    COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tools/mccfr/rules_tree.py --fuzz 2 3000 --pl)
endif()

# The rule compiler stays independent of the heads-up engine and of every other gpusolver library: its headers
# compile alone with the standard library only, its sources may add the vendored nlohmann JSON (third_party/json)
# and nothing else (cmake/core_header_check.cmake, as gs_core_header_check_* for gs_platform / gs_poker). The
# mccfr_rules tool links gs_mccfr_rules alone, which is the link check.
list(TRANSFORM GS_MCCFR_RULES_HEADERS REPLACE "^include/" "" OUTPUT_VARIABLE _rules_h)
list(TRANSFORM GS_MCCFR_RULES_SOURCES PREPEND "${PROJECT_SOURCE_DIR}/" OUTPUT_VARIABLE _rules_src)
list(JOIN _rules_h "|" _rules_h_bar)
list(JOIN _rules_src "|" _rules_src_bar)
add_test(NAME gs_core_header_check_gs_mccfr_rules
  COMMAND ${CMAKE_COMMAND}
    -DCXX=${CMAKE_CXX_COMPILER} -DINCLUDE_DIR=${PROJECT_SOURCE_DIR}/include
    -DEXTRA_INCLUDE_DIR=${PROJECT_SOURCE_DIR}/third_party/json
    -DLIB=gs_mccfr_rules -DALLOWED=${_rules_h_bar} -DHEADERS=${_rules_h_bar} -DSOURCES=${_rules_src_bar}
    -DSCAN_SOURCES= -DSOURCE_THIRD_PARTY=json
    -P ${PROJECT_SOURCE_DIR}/cmake/core_header_check.cmake)
# ...and rejects nlohmann in a header even with SOURCE_THIRD_PARTY=json (fixture in tests/core_header_check).
add_test(NAME gs_core_header_check_negative_rules_json
  COMMAND ${CMAKE_COMMAND}
    -DCXX=${CMAKE_CXX_COMPILER} -DINCLUDE_DIR=${PROJECT_SOURCE_DIR}/include
    -DEXTRA_INCLUDE_DIR=${PROJECT_SOURCE_DIR}/third_party/json
    -DLIB=gs_mccfr_rules -DALLOWED=${_rules_h_bar}
    -DHEADERS=${PROJECT_SOURCE_DIR}/tests/core_header_check/rules_header_includes_json.hpp
    -DSOURCES= -DSCAN_SOURCES= -DSOURCE_THIRD_PARTY=json
    -P ${PROJECT_SOURCE_DIR}/cmake/core_header_check.cmake)
set_tests_properties(gs_core_header_check_negative_rules_json PROPERTIES PASS_REGULAR_EXPRESSION
  "repository[ \t\r\n]+file[ \t\r\n]+outside[ \t\r\n]+include/:[ \t\r\n]+/third_party/json/nlohmann/json\\.hpp")
