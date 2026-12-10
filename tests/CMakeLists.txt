set(TEST_SOURCES
  test_main.cpp
  alloc_counter.cpp
  test_action_tree.cpp
  test_hand_categories.cpp
  test_isomorphism.cpp
  test_ranges.cpp
  test_smoke.cpp
  test_solver_cpu.cpp
  test_solver_pcs.cpp
  test_solver_tied.cpp
  test_solver_ref.cpp
  test_rake.cpp
  test_terminal_eval.cpp
  test_thread_pool.cpp
  test_tree_config.cpp
  test_tree_edits.cpp
  test_tree_layout.cpp
  test_pio_tree.cpp
  test_hybrid_host.cpp
  test_hybrid_pcs.cpp
  test_canon.cpp
  test_node_lock.cpp
  test_poker_core.cpp
  test_plo_core.cpp
  test_plo_equity.cpp
  test_plo_range.cpp
  test_plo_taxonomy.cpp
  test_pot_limit.cpp)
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
  add_subdirectory(mccfr_engine)  # MC6: the nlhe_mccfr engine (docs/design/mc6.md)
endif()

add_subdirectory(mccfr_rules)  # MC3: the gs.spot/2 rule compiler (docs/design/mc3.md)

# Shared core split (docs/design/mc1.md, preflop_scope.md §7.1).
# gs_core_header_check_*: gs_platform / gs_poker headers and sources include nothing from the HU engine (or
# above their layer, or elsewhere in the checkout outside include/), and no third-party or GPU header. The
# lists come from CMakeLists.txt; the host's platform source is compiled, the other OS's is scanned as text.
list(TRANSFORM GS_PLATFORM_HEADERS REPLACE "^include/" "" OUTPUT_VARIABLE _gs_platform_h)
list(TRANSFORM GS_POKER_HEADERS REPLACE "^include/" "" OUTPUT_VARIABLE _gs_poker_h)
if(APPLE)
  set(_gs_platform_src ${GS_PLATFORM_SOURCES_COMMON} ${GS_PLATFORM_SOURCES_APPLE})
  set(_gs_platform_scan ${GS_PLATFORM_SOURCES_LINUX})
else()
  set(_gs_platform_src ${GS_PLATFORM_SOURCES_COMMON} ${GS_PLATFORM_SOURCES_LINUX})
  set(_gs_platform_scan ${GS_PLATFORM_SOURCES_APPLE})
endif()
list(TRANSFORM _gs_platform_src PREPEND "${PROJECT_SOURCE_DIR}/")
list(TRANSFORM _gs_platform_scan PREPEND "${PROJECT_SOURCE_DIR}/")
list(TRANSFORM GS_POKER_SOURCES PREPEND "${PROJECT_SOURCE_DIR}/" OUTPUT_VARIABLE _gs_poker_src)
list(JOIN _gs_platform_h "|" _gs_platform_allowed)
set(_gs_poker_allowed "${_gs_platform_allowed}")
foreach(_h IN LISTS _gs_poker_h)
  string(APPEND _gs_poker_allowed "|${_h}")
endforeach()
# gs_core_header_check(<test suffix> <library> <allowed> <headers> <sources compiled+scanned> <sources scanned>
#                      [<third-party include dirs allowed in sources>]); lists are CMake lists.
set(_gs_stub_inc ${PROJECT_SOURCE_DIR}/tests/api_header_check/include)  # stand-in omp/HandEvaluator.h
# The extra include directory is the stand-in's, unless the caller sets _gs_check_inc (gs_poker's real sources
# need the real OMPEval, mc2.md §2).
function(gs_core_header_check name lib allowed headers sources scan)
  list(JOIN headers "|" _h)
  list(JOIN sources "|" _s)
  list(JOIN scan "|" _scan)
  list(JOIN ARGN "|" _tp)
  set(_inc ${_gs_stub_inc})
  if(_gs_check_inc)
    set(_inc ${_gs_check_inc})
  endif()
  add_test(NAME gs_core_header_check_${name}
    COMMAND ${CMAKE_COMMAND}
      -DCXX=${CMAKE_CXX_COMPILER} -DINCLUDE_DIR=${PROJECT_SOURCE_DIR}/include
      -DEXTRA_INCLUDE_DIR=${_inc}
      -DLIB=${lib} -DALLOWED=${allowed} -DHEADERS=${_h} -DSOURCES=${_s} -DSCAN_SOURCES=${_scan}
      -DSOURCE_THIRD_PARTY=${_tp}
      -P ${PROJECT_SOURCE_DIR}/cmake/core_header_check.cmake)
endfunction()
gs_core_header_check(gs_platform gs_platform "${_gs_platform_allowed}" "${_gs_platform_h}" "${_gs_platform_src}"
                     "${_gs_platform_scan}")
# gs_poker's hand_eval.cpp wraps OMPEval (mc1.md decision 4, mc2.md §2): its sources may include omp/, against
# the real OMPEval headers; its headers still may not (negative_poker_ompeval below).
set(_gs_check_inc ${ompeval_SOURCE_DIR})
gs_core_header_check(gs_poker gs_poker "${_gs_poker_allowed}" "${_gs_poker_h}" "${_gs_poker_src}" "" omp)
unset(_gs_check_inc)
# The check must reject each layering break (fixtures in tests/core_header_check); the message decides, not
# the exit code (CMake may wrap it at any blank).
set(_fx ${PROJECT_SOURCE_DIR}/tests/core_header_check)
set(_ws "[ \t\r\n]+")
set(_outside "includes${_ws}a${_ws}header${_ws}outside${_ws}")
set(_third "includes${_ws}a${_ws}third-party${_ws}or${_ws}GPU${_ws}header:${_ws}")
function(gs_core_header_check_rejects name regex)
  set_tests_properties(gs_core_header_check_${name} PROPERTIES PASS_REGULAR_EXPRESSION "${regex}")
endfunction()
# Headers (compiled, include closure).
gs_core_header_check(negative_poker_hu gs_poker "${_gs_poker_allowed}" "${_fx}/poker_includes_hu.hpp" "" "")
gs_core_header_check_rejects(negative_poker_hu
  "${_outside}gs_poker${_ws}and${_ws}its${_ws}dependencies:${_ws}gpusolver/isomorphism\\.hpp")
gs_core_header_check(negative_platform_poker gs_platform "${_gs_platform_allowed}"
                     "${_fx}/platform_includes_poker.hpp" "" "")
gs_core_header_check_rejects(negative_platform_poker
  "${_outside}gs_platform${_ws}and${_ws}its${_ws}dependencies:${_ws}gpusolver/cards\\.hpp")
gs_core_header_check(negative_poker_ompeval gs_poker "${_gs_poker_allowed}" "${_fx}/poker_includes_ompeval.hpp"
                     "" "" omp)  # SOURCE_THIRD_PARTY never covers headers
gs_core_header_check_rejects(negative_poker_ompeval "${_third}[^ \t\r\n]*/omp/HandEvaluator\\.h")
gs_core_header_check(negative_poker_private gs_poker "${_gs_poker_allowed}" "${_fx}/poker_includes_private.hpp"
                     "" "")
gs_core_header_check_rejects(negative_poker_private
  "repository${_ws}file${_ws}outside${_ws}include/:${_ws}/src/core/simd\\.hpp")
# Sources compiled (include closure) and scanned.
gs_core_header_check(negative_poker_source_closure gs_poker "${_gs_poker_allowed}" ""
                     "${_fx}/poker_source_reaches_hu.cpp" "")
gs_core_header_check_rejects(negative_poker_source_closure
  "${_outside}gs_poker${_ws}and${_ws}its${_ws}dependencies:${_ws}gpusolver/isomorphism\\.hpp")
gs_core_header_check(negative_poker_source_ompeval gs_poker "${_gs_poker_allowed}" ""
                     "${_fx}/poker_source_includes_ompeval.cpp" "")
gs_core_header_check_rejects(negative_poker_source_ompeval "${_third}omp/HandEvaluator\\.h")
# The relaxation MC2 needs (mc1.md decision 4): with SOURCE_THIRD_PARTY=omp the same source passes.
gs_core_header_check(poker_source_ompeval_allowed gs_poker "${_gs_poker_allowed}" ""
                     "${_fx}/poker_source_includes_ompeval.cpp" "" omp)
# Sources scanned only (text, comments removed).
gs_core_header_check(negative_poker_source gs_poker "${_gs_poker_allowed}" "" ""
                     "${_fx}/poker_source_includes_solver.cpp")
gs_core_header_check_rejects(negative_poker_source
  "${_outside}gs_poker${_ws}and${_ws}its${_ws}dependencies:${_ws}gpusolver/solver\\.hpp")
gs_core_header_check(negative_poker_source_private gs_poker "${_gs_poker_allowed}" "" ""
                     "${_fx}/poker_source_includes_private.cpp")
gs_core_header_check_rejects(negative_poker_source_private
  "${_outside}gs_poker${_ws}and${_ws}its${_ws}dependencies:${_ws}\\.\\./core/solver_common\\.hpp")

# gs_core_link_check: a program that links gs_poker (and through it gs_platform) and nothing else, so a
# shared-core source calling into the HU engine fails to link here.
add_executable(gs_core_link_check core_link_check.cpp)
target_link_libraries(gs_core_link_check PRIVATE gs_poker gpusolver_options)
add_test(NAME gs_core_link_check COMMAND gs_core_link_check)

# MCCFR core (docs/design/mc4.md): gs_mccfr_tests, gs_core_header_check_gs_mccfr.
add_subdirectory(mccfr)
add_subdirectory(mccfr_hu)  # MC15a: the HU postflop game adapter (gs_mccfr_hu)

# MC2t: exact equity tables (docs/design/mc2t.md): gs_equity_tests, gs_equity_hu_regenerate,
# gs_core_header_check_gs_equity (headers and sources include only gs_platform / gs_poker headers and their own).
add_subdirectory(equity)
list(TRANSFORM GS_EQUITY_HEADERS REPLACE "^include/" "" OUTPUT_VARIABLE _gs_equity_h)
list(TRANSFORM GS_EQUITY_SOURCES PREPEND "${PROJECT_SOURCE_DIR}/" OUTPUT_VARIABLE _gs_equity_src)
set(_gs_equity_allowed "${_gs_poker_allowed}")
foreach(_h IN LISTS _gs_equity_h)
  string(APPEND _gs_equity_allowed "|${_h}")
endforeach()
gs_core_header_check(gs_equity gs_equity "${_gs_equity_allowed}" "${_gs_equity_h}" "${_gs_equity_src}" "")

# MC5: exact push/fold references (docs/design/mc5.md): gs_pushfold_tests, the .pfref checks,
# gs_core_header_check_gs_pushfold (headers and sources include only the rule compiler's, gs_equity's,
# gs_poker's and gs_platform's headers and their own: no heads-up engine, no gs_mccfr).
add_subdirectory(pushfold)
list(TRANSFORM GS_PUSHFOLD_HEADERS REPLACE "^include/" "" OUTPUT_VARIABLE _gs_pushfold_h)
list(TRANSFORM GS_PUSHFOLD_SOURCES PREPEND "${PROJECT_SOURCE_DIR}/" OUTPUT_VARIABLE _gs_pushfold_src)
list(TRANSFORM GS_MCCFR_RULES_HEADERS REPLACE "^include/" "" OUTPUT_VARIABLE _gs_rules_h_for_pf)
set(_gs_pushfold_allowed "${_gs_equity_allowed}")
foreach(_h IN LISTS _gs_rules_h_for_pf _gs_pushfold_h)
  string(APPEND _gs_pushfold_allowed "|${_h}")
endforeach()
gs_core_header_check(gs_pushfold gs_pushfold "${_gs_pushfold_allowed}" "${_gs_pushfold_h}" "${_gs_pushfold_src}" "")

# MC9: the postflop card abstraction (docs/design/mc9.md): gs_abs_tests, gs_core_header_check_gs_abs, the
# golden subset checks.
add_subdirectory(abs)
