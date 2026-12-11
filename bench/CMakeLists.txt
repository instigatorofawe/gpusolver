add_executable(tree_info tree_info.cpp)
target_link_libraries(tree_info PRIVATE gpusolver_core gpusolver_options)

add_executable(solve_ref solve_ref.cpp)
target_link_libraries(solve_ref PRIVATE gpusolver_core gpusolver_options)

add_executable(solve solve.cpp)
target_link_libraries(solve PRIVATE gpusolver_gpu gpusolver_options)  # hybrid backend: the native GPU device
target_include_directories(solve PRIVATE ${PROJECT_SOURCE_DIR}/src)  # session/check_schedule.hpp (header-only)

if(GPUSOLVER_ENABLE_METAL AND GPUSOLVER_ENABLE_ACCELERATE)
  find_library(ACCELERATE_FRAMEWORK Accelerate REQUIRED)

  add_executable(hw_probe hw_probe.mm)
  target_link_libraries(hw_probe PRIVATE gpusolver_metal gpusolver_options ${ACCELERATE_FRAMEWORK})
  target_compile_definitions(hw_probe PRIVATE ACCELERATE_NEW_LAPACK=1)

  add_executable(terminal_bench terminal_bench.mm)
  target_link_libraries(terminal_bench PRIVATE gpusolver_metal gpusolver_options ${ACCELERATE_FRAMEWORK})
  target_compile_definitions(terminal_bench PRIVATE ACCELERATE_NEW_LAPACK=1)
  target_compile_definitions(terminal_bench PRIVATE GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")

  add_executable(gpu_pipeline_bench gpu_pipeline_bench.mm)
  target_link_libraries(gpu_pipeline_bench PRIVATE gpusolver_metal gpusolver_options)

  add_executable(gpu_completion_bench gpu_completion_bench.mm)
  target_link_libraries(gpu_completion_bench PRIVATE gpusolver_metal gpusolver_options)
endif()

if(APPLE)  # QoS / Mach timing experiments (docs/design/threading.md)
  add_executable(thread_bench thread_bench.cpp)
  target_link_libraries(thread_bench PRIVATE gpusolver_core gpusolver_options)
  target_compile_definitions(thread_bench PRIVATE GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
endif()

# MC2 poker core (docs/design/mc2.md §5): gs_poker alone, plus OMPEval directly for the comparison rows.
add_executable(poker_core_bench poker_core_bench.cpp)
target_link_libraries(poker_core_bench PRIVATE gs_poker ompeval gpusolver_options)

# PL1 Omaha evaluator (docs/design/pl1.md §5, §6): throughput, and the long PV0 checks (--check, --distinct)
# with the tests' independent oracle (tests/omaha_oracle.hpp).
add_executable(plo_eval_bench plo_eval_bench.cpp)
target_link_libraries(plo_eval_bench PRIVATE gs_poker gpusolver_options)
target_include_directories(plo_eval_bench PRIVATE ${PROJECT_SOURCE_DIR}/tests)
find_package(Threads REQUIRED)
target_link_libraries(plo_eval_bench PRIVATE Threads::Threads)
if(GPUSOLVER_BUILD_TESTS)
  # Smoke: a few boards and deals through the PV0 check (the full run is in pl1.md §6).
  add_test(NAME plo_eval_bench_check_smoke COMMAND plo_eval_bench --check --boards 2 --pairs 20000 --threads 2)
endif()

# PL1m flush-dead merged index (docs/design/pl1m.md §6, §8): lookup timing (the plo_scope.md §9.2 risk) and the
# long exhaustive checks (--counts brute force against tests/merged_oracle.hpp, --roundtrip).
add_executable(plo_merged_bench plo_merged_bench.cpp)
target_link_libraries(plo_merged_bench PRIVATE gs_poker gpusolver_options Threads::Threads)
target_include_directories(plo_merged_bench PRIVATE ${PROJECT_SOURCE_DIR}/tests)
if(GPUSOLVER_BUILD_TESTS)
  add_test(NAME plo_merged_bench_smoke COMMAND plo_merged_bench --smoke)
endif()

# PL9 Omaha card abstraction (docs/design/pl9.md §8): the all-hand bucket lookup per board (G1) and the ES
# traversal's lookups on a synthetic full-size PLO4 table, and the feature kernel's cost per board (--kernel).
add_executable(plo_abs_bench plo_abs_bench.cpp)
target_link_libraries(plo_abs_bench PRIVATE gs_abs gpusolver_options)
if(GPUSOLVER_BUILD_TESTS)
  add_test(NAME plo_abs_bench_smoke COMMAND plo_abs_bench --smoke)
endif()

# PL2 equity, ranges and categories (docs/design/pl2.md §5, §6): throughput report, the long PV0 equity check
# against the tests' oracle (--check), and the top-% ranking generator (--ranking, a new name only).
add_executable(plo_equity_bench plo_equity_bench.cpp)
target_link_libraries(plo_equity_bench PRIVATE gs_poker gpusolver_options Threads::Threads)
target_include_directories(plo_equity_bench PRIVATE ${PROJECT_SOURCE_DIR}/tests)
if(GPUSOLVER_BUILD_TESTS)
  add_test(NAME plo_equity_bench_smoke COMMAND plo_equity_bench --smoke)
  # --ranking refuses before any work: no name, an existing ranking name, a file that exists (pl2.md §3).
  file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/plo_ranking_exists.cpp "// plo_equity_bench_ranking_refusals: must stay\n")
  add_test(NAME plo_equity_bench_ranking_no_name COMMAND plo_equity_bench --ranking new_ranking.cpp)
  add_test(NAME plo_equity_bench_ranking_v1 COMMAND plo_equity_bench --ranking new_ranking.cpp --name plo4_eq_v1)
  add_test(NAME plo_equity_bench_ranking_bad_name COMMAND plo_equity_bench --ranking new_ranking.cpp --name V2)
  add_test(NAME plo_equity_bench_ranking_exists
           COMMAND plo_equity_bench --ranking ${CMAKE_CURRENT_BINARY_DIR}/plo_ranking_exists.cpp --name plo4_eq_v9)
  set_tests_properties(plo_equity_bench_ranking_no_name PROPERTIES PASS_REGULAR_EXPRESSION "needs --name")
  set_tests_properties(plo_equity_bench_ranking_v1 PROPERTIES PASS_REGULAR_EXPRESSION "that ranking exists")
  set_tests_properties(plo_equity_bench_ranking_bad_name PROPERTIES PASS_REGULAR_EXPRESSION "expected \\[a-z\\]")
  set_tests_properties(plo_equity_bench_ranking_exists PROPERTIES PASS_REGULAR_EXPRESSION "will not overwrite")
endif()

# ES-MCCFR throughput microbenchmark (docs/design/mc4.md §3). The NLHE benchmark game borrows the
# nlhe_mccfr_stub's preflop tree (gpusolver_api) and the HU ActionTree; the MCCFR core itself is gs_mccfr.
if(GPUSOLVER_BUILD_API)
  add_executable(mccfr_bench mccfr_bench.cpp mccfr_bench_nlhe.cpp)
  target_link_libraries(mccfr_bench PRIVATE gs_mccfr gpusolver_api gpusolver_options)
  target_include_directories(mccfr_bench PRIVATE ${PROJECT_SOURCE_DIR}/src)
  if(GPUSOLVER_BUILD_TESTS)
    # Smoke test: the benchmark game builds (its zero-sum self-check runs) and a short 3-handed run trains.
    add_test(NAME mccfr_bench_smoke
      COMMAND mccfr_bench --game nlhe --seats 3 --threads 2 --round 1024 --seconds 0.2 --warmup 0)
  endif()
endif()

# MC15a A/B harness (docs/design/mc15a.md): full width vs public chance sampling vs ES on one HU postflop spot,
# exploitability from the exact engine's best response.
add_executable(pcs_es_ab pcs_es_ab.cpp)
target_link_libraries(pcs_es_ab PRIVATE gs_mccfr_hu gpusolver_gpu gpusolver_options)  # gfw / gpcs: the GPU device
if(GPUSOLVER_BUILD_TESTS)
  add_test(NAME pcs_es_ab_smoke_pcs
    COMMAND pcs_es_ab --ref ${PROJECT_SOURCE_DIR}/tests/data/pfs_ref/R2.pfsref --method pcs --river-cards 4
            --threads 2 --max-iters 20 --seconds 5)
  if(GPUSOLVER_HAS_GPU_DEVICE)  # MC15b: PCS on the hybrid
    add_test(NAME pcs_es_ab_smoke_gpcs
      COMMAND pcs_es_ab --ref ${PROJECT_SOURCE_DIR}/tests/data/pfs_ref/S3.pfsref --method gpcs --turn-cards 2
              --river-cards 2 --threads 2 --max-iters 6 --seconds 30 --gpu-budget 1024)
    set_tests_properties(pcs_es_ab_smoke_gpcs PROPERTIES SKIP_RETURN_CODE 77)  # no GPU on the machine
  endif()
  add_test(NAME pcs_es_ab_smoke_es
    COMMAND pcs_es_ab --ref ${PROJECT_SOURCE_DIR}/tests/data/pfs_ref/S1.pfsref --method es --round 1024
            --threads 2 --max-iters 4096 --seconds 5)
endif()

# MC15b: the multi-flop game (full width / PCS with the flop sampled / ES as the number of flops grows).
add_executable(pcs_multiflop pcs_multiflop.cpp)
target_link_libraries(pcs_multiflop PRIVATE gs_mccfr_hu gpusolver_gpu gpusolver_options)
target_compile_definitions(pcs_multiflop PRIVATE GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
if(GPUSOLVER_BUILD_TESTS)
  add_test(NAME pcs_multiflop_smoke_pcs
    COMMAND pcs_multiflop --flops 3 --method pcs --flop-cards 2 --turn-cards 2 --river-cards 2 --threads 2
            --max-iters 4 --turn-bet "" --river-bet "")
  add_test(NAME pcs_multiflop_smoke_es
    COMMAND pcs_multiflop --flops 2 --method es --round 1024 --threads 2 --max-iters 2 --turn-bet "" --river-bet "")
endif()

# MC11b: the T0 bucket ladder (bucket-tied vector CFR over the exact engine, per gsabs abstraction).
add_executable(t0_ladder t0_ladder.cpp)
target_link_libraries(t0_ladder PRIVATE gs_abs gpusolver_gpu gpusolver_options)
target_compile_definitions(t0_ladder PRIVATE GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
if(GPUSOLVER_BUILD_TESTS)
  add_test(NAME t0_ladder_smoke_fw
    COMMAND t0_ladder --flops 2 --abs rank,exact --threads 2 --max-iters 2 --turn-bet "" --river-bet "")
  add_test(NAME t0_ladder_smoke_sampled
    COMMAND t0_ladder --flops 3 --abs rank --flops-per-iter 1 --resident 1 --threads 2 --max-iters 3
            --turn-bet "" --river-bet "")
endif()

# PL4 K-card exact engine (docs/design/pl4.md §8): kernel throughput and OmahaSolver runs.
add_executable(plo_solve plo_solve.cpp)
target_link_libraries(plo_solve PRIVATE gpusolver_core gpusolver_options)
if(GPUSOLVER_ENABLE_CUDA)  # PL4g: --gpu / --gpu-check (the CUDA terminal backend and its K2 bound)
  target_link_libraries(plo_solve PRIVATE gpusolver_cuda_hybrid)
endif()
if(GPUSOLVER_BUILD_TESTS)
  add_test(NAME plo_solve_smoke COMMAND plo_solve --smoke)
endif()

# PL6 query_hands latency (docs/design/pl6.md §4 G5): a synthetic PLO4 flop node, cold and warm query times.
if(GPUSOLVER_BUILD_API)
  add_executable(plo_query_bench plo_query_bench.cpp)
  target_link_libraries(plo_query_bench PRIVATE gpusolver_api gpusolver_options)
  if(GPUSOLVER_BUILD_TESTS)
    add_test(NAME plo_query_bench_smoke COMMAND plo_query_bench --smoke)
  endif()
  # PL6w (pl6.md §10.4 W6): Solution::query_hands end to end on a solved full-range PLO4 river.
  add_executable(plo_query_e2e plo_query_e2e.cpp)
  target_link_libraries(plo_query_e2e PRIVATE gpusolver_api gpusolver_options)
  if(GPUSOLVER_BUILD_TESTS)
    add_test(NAME plo_query_e2e_smoke COMMAND plo_query_e2e --smoke)
  endif()
endif()

# PL4v validation runs of the exact PLO engine (docs/design/pl4v.md §2.2): clairvoyance, sequence-form LP, full-range
# river (PV3) and turn (PV4) roots.
add_executable(plo_validate plo_validate.cpp)
target_link_libraries(plo_validate PRIVATE gpusolver_core gpusolver_options)
target_include_directories(plo_validate PRIVATE ${PROJECT_SOURCE_DIR}/tests)
if(GPUSOLVER_BUILD_TESTS)
  add_test(NAME plo_validate_smoke COMMAND plo_validate --smoke)
endif()
