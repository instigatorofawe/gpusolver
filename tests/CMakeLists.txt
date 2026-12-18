# Every *.cpp of tests/ (cmake/GsSources.cmake) but the shared-core link check's program (below); the Metal
# tests (*.mm) only with Metal.
gs_glob_sources(TEST_SOURCES tests EXCLUDE core_link_check.cpp)
if(GPUSOLVER_ENABLE_METAL)
  gs_glob_sources(_gs_metal_test_sources tests PATTERNS *.mm)
  list(APPEND TEST_SOURCES ${_gs_metal_test_sources})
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

gs_add_suite_test(gpusolver_tests)  # four shards in ASan / UBSan builds (cmake/GpusolverSanitize.cmake)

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

# ThreadSanitizer (docs/design/health1.md "Sanitizers"): in a GPUSOLVER_SANITIZE=thread build, the concurrency
# tests as their own ctest entries, label tsan (the sanitizers workflow runs ctest -L tsan). The cases are picked
# by what they exercise (the thread pool, JobCore / the session layer and the job threads, the hybrid host
# backend's shards and syncs, the MCCFR trainers in Hogwild and deterministic mode, the preflop / flop engines'
# jobs, the app's job model and query worker) and by time: TSan runs them 5-15x slower, so the long numeric
# cases (brute-force references, multi-minute solves) stay with the ASan job. The plain entries above still
# exist in the TSan build; run them with ctest -LE tsan when there is time. The slowest multi-threaded numeric
# cases have their own entry, label tsan-nightly (run on the workflow's schedule).
if(GPUSOLVER_SANITIZE STREQUAL "thread")
  add_test(NAME tsan_gpusolver_tests WORKING_DIRECTORY $<TARGET_FILE_DIR:gpusolver_tests> COMMAND gpusolver_tests
    thread_pool
    # JobCore, the query queue and progress board, the facade's jobs and live solutions, value refresh.
    api_job_ api_query_queue api_progress_board api_check_schedule api_e2b_job_core api_e2b_facade_set_value_refresh
    api_e7c_queries_during_solve_change_nothing api_e7c_job_core api_e7c_solution_save api_engine_hu_solve_save_open
    api_save_probe_open api_mccfr_stub_facade api_hu_job_lifecycle_river api_hu_stop_continue_equivalence
    api_hu_set_performance_runtime api_hu_value_refresh_while_running api_hu_hybrid_warmup api_hu_memory_reporting
    api_wave_b_auto_refresh_edited_bitwise_queries_before_check api_wave_b_query_pass_in_batch_drain_counts_elapsed
    api_values_memory_bytes_while_querying api_solver_runtime_threads_deterministic
    # The hybrid host backend (HybridSolver<HostDevice>): concurrent reads, syncs, shards, continuation.
    hybrid_host_concurrent_strategy_reads hybrid_host_reads_between_iterations_change_nothing
    hybrid_host_device_evaluation_syncs_nothing hybrid_host_half_syncs hybrid_host_partial_offload_matches_cpu
    hybrid_host_deterministic hybrid_host_resident_equals_shared hybrid_host_device_memory_is_shared
    hybrid_host_stats_and_fallbacks hybrid_host_continuation_across_backends hybrid_host_device_failure_is_fatal
    hybrid_host_memory_budget hybrid_host_state_import_syncs_once hybrid_host_pcs_deterministic
    hybrid_host_pcs_advance_iterations_is_cpu_bitwise hybrid_host_pcs_set_iterations_one_settles_once
    # PL4b: the exact PLO engine's level-synchronous river pass (hand tiles, parallel terminals), a few seconds.
    plo_engine_river_pass_bitwise
    # PL4k: batched terminals in the river pass and the river subtree passes, at several thread counts; all-in
    # runouts and thread changes (lanes re-sized per thread count).
    plo_kernels_solver_bitwise plo_kernels_runout_and_plan_memory plo_kernels_thread_change_memory)
  # The MCCFR core: every trainer case (Hogwild and deterministic, set_pool, checkpoints, locks).
  add_test(NAME tsan_gs_mccfr_tests WORKING_DIRECTORY $<TARGET_FILE_DIR:gs_mccfr_tests> COMMAND gs_mccfr_tests)
  # The nlhe_mccfr / flop engines and their jobs, without the long numeric references.
  add_test(NAME tsan_gpusolver_mccfr_tests WORKING_DIRECTORY $<TARGET_FILE_DIR:gpusolver_mccfr_tests> COMMAND gpusolver_mccfr_tests
    -mc11_evaluate_flop -mc11_project_round_trip -mc11c_es_on_flop_set -mc11c_flops_eval -mc12a_lbr
    -mc12b_mwlbr_hu_pushfold_br -mc12b_mwlbr_seat_reduction -mc12b_mwlbr_hu_blueprint_vs_mc12a
    -mc14_flop_sampled_best_response -mc14_river_exact_best_response -mc14_api_three_way_flop_solve_save_open
    -mc19_values_hu_equity_leaves_exact -mc19_values_3way_pushfold_vs_brute_force -mc8_class_game_leaves_match_es_game
    -mc18_lock_train_clear_converges_back -ua4_pot_equity3_brute_force -nlhe_game_hu_expected_showdown
    -pl8_classes_plo5_orbits  # PL8: a single-threaded brute force over 2.6M hands x 24 suit permutations
    # MC11c averaging / PL10 / PL14 / bp3 numeric cases (23-415 s each native on an M-series Mac, 2026-12-17):
    # hours under TSan, so the binary hit the 1,800 s ctest timeout; they stay with the ASan job.
    -mc11c_fw_coupling_averaging_modes -pl10_harness_pv7_blueprint_t1_t0_t3
    -pl10_harness_extract_blueprint_root_ranges_multiseat -pl14_fw_blueprint_coupled_t1_and_iter0_exact
    -pl14_fw_deterministic_threads_and_offload_parity -pl14_es_fallback_identical
    -pl14_fw_streaming_allin_ranks_and_multiflop_budget -bp3_eval_cross_check_iso_c16_and_oom
    # The nightly entry's cases (below): about 2,650 s of the binary's 2,916 s under TSan (CI, 2026-12-12).
    -chip_unit_es_evaluator_lbr_match_unit_1 -mc11c_fw_coupling_values_match_evaluator
    -mc11c_fw_coupling_flop_sampling -mc11c_fw_preflop_reaches_reference -mc11c_fw_harness_reduced_game
    -mc11c_fw_coupling_nashconv_falls -mc11c_fw_gpu_host_device_parity -pl8b_adapter_equals_street_buckets)
  # Label tsan-nightly: the multi-threaded numeric cases too slow for every push (52-853 s each under TSan); the
  # sanitizers workflow runs them on its schedule and on manual dispatch (ctest -L '^tsan-nightly$').
  add_test(NAME tsan_gpusolver_mccfr_tests_nightly WORKING_DIRECTORY $<TARGET_FILE_DIR:gpusolver_mccfr_tests>
    COMMAND gpusolver_mccfr_tests
    chip_unit_es_evaluator_lbr_match_unit_1 mc11c_fw_coupling_values_match_evaluator
    mc11c_fw_coupling_flop_sampling mc11c_fw_preflop_reaches_reference mc11c_fw_harness_reduced_game
    mc11c_fw_coupling_nashconv_falls mc11c_fw_gpu_host_device_parity pl8b_adapter_equals_street_buckets)
  set_tests_properties(tsan_gpusolver_mccfr_tests_nightly PROPERTIES LABELS tsan-nightly)
  # The app core: JobModel, the query worker, loaders, the registry, workspaces; not the real-engine exact solve.
  add_test(NAME tsan_gpusolver_app_tests WORKING_DIRECTORY $<TARGET_FILE_DIR:gpusolver_app_tests> COMMAND gpusolver_app_tests -app_ua2_real_engine)
  # The ES trainer's deterministic mode at 6 seats on several threads, against the same game relabeled.
  add_test(NAME tsan_mc6_invariants WORKING_DIRECTORY $<TARGET_FILE_DIR:mc6_validate> COMMAND mc6_validate invariants --seats 6 --stacks 10 --rounds 4)
  set_tests_properties(tsan_gpusolver_tests tsan_gs_mccfr_tests tsan_gpusolver_mccfr_tests tsan_gpusolver_app_tests
                       tsan_mc6_invariants PROPERTIES LABELS tsan)
endif()
