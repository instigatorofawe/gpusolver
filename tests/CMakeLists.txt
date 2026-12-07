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

# Shared core split (docs/design/mc1.md, preflop_scope.md §7.1).
# gs_core_header_check_*: gs_platform / gs_poker headers and sources include nothing from the HU engine (or
# above their layer), and no third-party or GPU header. Both platform sources are scanned on every host.
list(TRANSFORM GS_PLATFORM_HEADERS REPLACE "^include/" "" OUTPUT_VARIABLE _gs_platform_h)
list(TRANSFORM GS_POKER_HEADERS REPLACE "^include/" "" OUTPUT_VARIABLE _gs_poker_h)
set(_gs_platform_src
  ${PROJECT_SOURCE_DIR}/src/core/arena.cpp ${PROJECT_SOURCE_DIR}/src/core/build_info.cpp
  ${PROJECT_SOURCE_DIR}/src/core/thread_pool.cpp
  ${PROJECT_SOURCE_DIR}/src/platform/platform_apple.cpp ${PROJECT_SOURCE_DIR}/src/platform/platform_linux.cpp)
list(TRANSFORM GS_POKER_SOURCES PREPEND "${PROJECT_SOURCE_DIR}/" OUTPUT_VARIABLE _gs_poker_src)
list(JOIN _gs_platform_h "|" _gs_platform_allowed)
set(_gs_poker_allowed "${_gs_platform_allowed}")
foreach(_h IN LISTS _gs_poker_h)
  string(APPEND _gs_poker_allowed "|${_h}")
endforeach()
# The script's arguments: library, allowed headers, headers to compile, sources to scan.
function(gs_core_header_check name lib allowed headers sources)
  list(JOIN headers "|" _h)
  list(JOIN sources "|" _s)
  add_test(NAME gs_core_header_check_${name}
    COMMAND ${CMAKE_COMMAND}
      -DCXX=${CMAKE_CXX_COMPILER} -DINCLUDE_DIR=${PROJECT_SOURCE_DIR}/include
      -DEXTRA_INCLUDE_DIR=${PROJECT_SOURCE_DIR}/tests/api_header_check/include
      -DLIB=${lib} -DALLOWED=${allowed} -DHEADERS=${_h} -DSOURCES=${_s}
      -P ${PROJECT_SOURCE_DIR}/cmake/core_header_check.cmake)
endfunction()
gs_core_header_check(gs_platform gs_platform "${_gs_platform_allowed}" "${_gs_platform_h}" "${_gs_platform_src}")
gs_core_header_check(gs_poker gs_poker "${_gs_poker_allowed}" "${_gs_poker_h}" "${_gs_poker_src}")
# The check must reject each layering break (fixtures in tests/core_header_check); the message decides, not
# the exit code (CMake may wrap it at any blank).
set(_fx ${PROJECT_SOURCE_DIR}/tests/core_header_check)
set(_ws "[ \t\r\n]+")
gs_core_header_check(negative_poker_hu gs_poker "${_gs_poker_allowed}" "${_fx}/poker_includes_hu.hpp" "")
gs_core_header_check(negative_platform_poker gs_platform "${_gs_platform_allowed}" "${_fx}/platform_includes_poker.hpp" "")
gs_core_header_check(negative_poker_ompeval gs_poker "${_gs_poker_allowed}" "${_fx}/poker_includes_ompeval.hpp" "")
gs_core_header_check(negative_poker_source gs_poker "${_gs_poker_allowed}" "" "${_fx}/poker_source_includes_solver.cpp")
set(_outside "includes${_ws}a${_ws}header${_ws}outside${_ws}")
set_tests_properties(gs_core_header_check_negative_poker_hu PROPERTIES
  PASS_REGULAR_EXPRESSION "${_outside}gs_poker${_ws}and${_ws}its${_ws}dependencies:${_ws}gpusolver/isomorphism\\.hpp")
set_tests_properties(gs_core_header_check_negative_platform_poker PROPERTIES
  PASS_REGULAR_EXPRESSION "${_outside}gs_platform${_ws}and${_ws}its${_ws}dependencies:${_ws}gpusolver/cards\\.hpp")
set_tests_properties(gs_core_header_check_negative_poker_ompeval PROPERTIES
  PASS_REGULAR_EXPRESSION "includes${_ws}a${_ws}third-party${_ws}or${_ws}GPU${_ws}header:${_ws}[^ \t\r\n]*/omp/HandEvaluator\\.h")
set_tests_properties(gs_core_header_check_negative_poker_source PROPERTIES
  PASS_REGULAR_EXPRESSION "${_outside}gs_poker${_ws}and${_ws}its${_ws}dependencies:${_ws}gpusolver/solver\\.hpp")

# gs_core_link_check: a program that links gs_poker (and through it gs_platform) and nothing else, so a
# shared-core source calling into the HU engine fails to link here.
add_executable(gs_core_link_check core_link_check.cpp)
target_link_libraries(gs_core_link_check PRIVATE gs_poker gpusolver_options)
add_test(NAME gs_core_link_check COMMAND gs_core_link_check)
