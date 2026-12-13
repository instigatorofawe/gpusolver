# MC6: the nlhe_mccfr engine behind gs::api (docs/design/mc6.md, mccfr.md, preflop_scope.md §7.2).
#
# Targets:
#   gpusolver_mccfr  src/mccfr_engine: the NLHE preflop game over MC3's compiled tree (true card removal, exact
#                    pots and rake), MC4's trainer behind a non-template interface, the sampled value
#                    estimators, gs.sol/2 `nlhe_preflop` solutions (writer, reader, resume), and the backends of
#                    the engines nlhe_mccfr and pushfold_exact (session::SolveBackend), with their registry entries.
#                    MC10: the blueprint's postflop (per-root heads-up ActionTrees, card buckets over MC9's gs_abs,
#                    negative-regret pruning) and gs.sol/2 `nlhe_blueprint` files. Links gs_mccfr, whose -ffp-contract=off then applies to these sources only (the facade and
#                    the heads-up engine link this library but do not compile with that flag: it is not PUBLIC
#                    here). Never compiles heads-up engine sources.
#
# Included from cmake/GpusolverAPI.cmake (needs gpusolver_session and gpusolver_gsol).
# Every *.cpp of src/mccfr_engine (cmake/GsSources.cmake): a package adds its files without editing a list here.
gs_glob_sources(_gs_mccfr_engine_sources src/mccfr_engine)
add_library(gpusolver_mccfr STATIC ${_gs_mccfr_engine_sources}
  src/api/stub/mccfr_stub_game.cpp)  # McTree: the node form of the compiled tree (stub and engines)
target_include_directories(gpusolver_mccfr PUBLIC ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/src)
target_include_directories(gpusolver_mccfr SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)  # MIT
target_link_libraries(gpusolver_mccfr
  PUBLIC  gpusolver_session gpusolver_spot gpusolver_gsol gs_pushfold gs_mccfr_rules gs_abs gs_equity gs_poker gs_platform
  PRIVATE gs_mccfr gpusolver_options
          gpusolver_gpu)  # MC11c's full-width trainer builds the HU engines (CpuSolver, HybridSolver: fw_engines.cpp)

# M1 validation (docs/design/mc6.md §5): ES on push/fold against the exact references, determinism.
add_executable(mc6_validate tools/mccfr/mc6_validate.cpp)
target_link_libraries(mc6_validate PRIVATE gpusolver_mccfr gs_mccfr gpusolver_options)

# MC8 (docs/design/mc8.md): EQR leaves, the heads-up leaf gate against full width and the 2-vs-3 cap ablation.
add_executable(mc8_eqr tools/mccfr/mc8_eqr.cpp)
target_include_directories(mc8_eqr SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
target_link_libraries(mc8_eqr PRIVATE gpusolver_mccfr gs_mccfr gpusolver_options)

# MC10 (docs/design/mc10.md §5): blueprint sizes, training speed and regret trends.
add_executable(mc10_blueprint tools/mccfr/mc10_blueprint.cpp)
target_include_directories(mc10_blueprint SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
target_link_libraries(mc10_blueprint PRIVATE gpusolver_mccfr gs_mccfr gpusolver_options)

# MC14 (docs/design/mc14.md §7): three-way postflop quality measures (exact river best responses, sampled
# best responses over buckets, seed stability), tree sizes, and 3-way blueprint flop root evaluation.
add_executable(mc14_threeway tools/mccfr/mc14_threeway.cpp)
target_include_directories(mc14_threeway SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
target_link_libraries(mc14_threeway PRIVATE gpusolver_api gpusolver_mccfr gs_mccfr gpusolver_options)

# PL8 (docs/design/pl8.md §5): the PLO deal-and-bucket microbenchmark and the brute-force preflop class check.
add_executable(pl8_plo tools/mccfr/pl8_plo.cpp)
target_include_directories(pl8_plo SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
target_link_libraries(pl8_plo PRIVATE gpusolver_mccfr gs_mccfr gpusolver_options)

# PL10c: streaming exact BR, Omaha T0 bucket-tied CFR, and PV5-PV7 evaluation harness.
add_executable(pl10_eval tools/mccfr/pl10_eval.cpp)
target_include_directories(pl10_eval PRIVATE ${PROJECT_SOURCE_DIR}/bench)
target_include_directories(pl10_eval SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
target_link_libraries(pl10_eval PRIVATE gpusolver_mccfr gpusolver_core gs_mccfr gpusolver_options)
add_test(NAME pl10_eval_pv5_smoke COMMAND pl10_eval pv5 --smoke --threads 4)
add_test(NAME pl10_eval_pv6_smoke COMMAND pl10_eval pv6 --smoke --threads 4)
add_test(NAME pl10_eval_pv7_smoke COMMAND pl10_eval pv7 --smoke --threads 4)
add_test(NAME pl10_eval_ab_smoke  COMMAND pl10_eval ab  --smoke --threads 4)
add_test(NAME pl10_eval_pl14_ab_smoke COMMAND pl10_eval pl14-ab --smoke --threads 4)

# MC19 (docs/design/mc19.md): per-class preflop EVs against the strategy of a live job or a saved solution.
add_executable(mc19_evlive tools/mccfr/mc19_evlive.cpp)
target_include_directories(mc19_evlive SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
target_link_libraries(mc19_evlive PRIVATE gpusolver_api gpusolver_options)

# MC12a (docs/design/mc12a.md): local best response against heads-up blueprints, at training points of a blueprint
# trained in process (train) or on a saved solution through gs::api (file).
add_executable(mc12a_lbr tools/mccfr/mc12a_lbr.cpp)
target_include_directories(mc12a_lbr SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
target_link_libraries(mc12a_lbr PRIVATE gpusolver_api gpusolver_mccfr gs_mccfr gpusolver_options)

# MC11c step 1 (docs/design/mc11c.md): convergence curves of preflop trainers at one abstraction (exact abstract-game
# measures on push/fold, HU preflop with leaves and the reduced K-flop blueprint; distances to a reference; seed spread).
add_executable(mc11c_converge tools/mccfr/mc11c_converge.cpp)
target_include_directories(mc11c_converge PRIVATE ${PROJECT_SOURCE_DIR}/bench)  # canonical_flops.hpp
target_include_directories(mc11c_converge SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
target_link_libraries(mc11c_converge PRIVATE gpusolver_mccfr gs_mccfr gpusolver_options)
# Smoke runs (the measures themselves are tested in gpusolver_mccfr_tests): push/fold against its exact reference
# with a seed pair, and a tiny reduced blueprint (5 bb, lean menu, synthetic buckets) through the flop-set evaluator.
add_test(NAME mc11c_converge_pushfold_smoke
         COMMAND mc11c_converge --game pushfold --tables-dir ${PROJECT_SOURCE_DIR}/tests/data/equity
                 --iterations 200000 --snapshots 2 --seeds 2 --threads 2)
add_test(NAME mc11c_converge_reduced_smoke
         COMMAND mc11c_converge --game reduced --spot ${PROJECT_SOURCE_DIR}/schemas/examples/v2/hu_100bb_blueprint.ispot
                 --abstraction synthetic:mod:4,4,4 --stack 5 --lean --boards Kd7h2c --iterations 50000
                 --snapshots 1 --threads 2 --eval-threads 2)
# Snapshots stand for schedule points: full-width class CFR in steps of 300 iterations on a 12-point iteration
# schedule from 50 crosses several points in its first step; the run reports the points it skipped and pairs its
# two seeds by point (deterministic: an iteration schedule).
add_test(NAME mc11c_converge_schedule_points_smoke
         COMMAND mc11c_converge --game pushfold --tables-dir ${PROJECT_SOURCE_DIR}/tests/data/equity --trainer class-cfr
                 --cfr-per-step 300 --iterations 3000 --snapshots 12 --first 50 --seeds 2 --threads 2)
set_tests_properties(mc11c_converge_schedule_points_smoke PROPERTIES
                     PASS_REGULAR_EXPRESSION "seed 2: no snapshot at schedule points 0 1 2 3 5 .*pair,run,pushfold,class-cfr,1,2,11,"
                     FAIL_REGULAR_EXPRESSION "mc11c_converge: ")
# MC11c step 2 (mc11c.md §10.11 U4): the full-width blueprint trainer, --trainer fw. Gates on (a) and (b): the last
# snapshot's exact NashConv at or below the references' 1e-6 bb (pushfold_exact's DCFR, which fw's preflop follows
# bit for bit, reaches it at 400, 14,600 and 19,000 iterations; measured at 1,000, 15,000 and 20,000: 2.5e-7,
# 8.1e-7 and 8.7e-7 bb, 0.3, 15 and 19 s on the Mac with the reference solves). Smokes of the blueprint games: the
# tiny reduced game of the smoke above, and the full deal with 2 flops drawn and 2 engines resident per root;
# --game full without them is refused.
add_test(NAME mc11c_converge_fw_pushfold_gate
         COMMAND mc11c_converge --game pushfold --tables-dir ${PROJECT_SOURCE_DIR}/tests/data/equity --trainer fw
                 --cfr-per-step 100 --iterations 1000 --snapshots 2 --threads 2 --max-nashconv-mbb 1e-3)
add_test(NAME mc11c_converge_fw_hu_leaf_eqr_gate
         COMMAND mc11c_converge --game hu-leaf --leaf eqr --spot ${PROJECT_SOURCE_DIR}/schemas/examples/v2/hu_100bb_blueprint.ispot
                 --tables-dir ${PROJECT_SOURCE_DIR}/tests/data/equity --trainer fw --cfr-per-step 1000
                 --iterations 15000 --snapshots 1 --threads 2 --max-nashconv-mbb 1e-3)
add_test(NAME mc11c_converge_fw_hu_leaf_equity_gate
         COMMAND mc11c_converge --game hu-leaf --leaf equity --spot ${PROJECT_SOURCE_DIR}/schemas/examples/v2/hu_100bb_blueprint.ispot
                 --tables-dir ${PROJECT_SOURCE_DIR}/tests/data/equity --trainer fw --cfr-per-step 1000
                 --iterations 20000 --snapshots 1 --threads 2 --max-nashconv-mbb 1e-3)
add_test(NAME mc11c_converge_fw_reduced_smoke
         COMMAND mc11c_converge --game reduced --spot ${PROJECT_SOURCE_DIR}/schemas/examples/v2/hu_100bb_blueprint.ispot
                 --abstraction synthetic:mod:4,4,4 --stack 5 --lean --boards Kd7h2c --trainer fw --cfr-per-step 4
                 --iterations 16 --snapshots 2 --first 4 --threads 2 --eval-threads 2)
set_tests_properties(mc11c_converge_fw_reduced_smoke PROPERTIES
                     PASS_REGULAR_EXPRESSION "csv,run,reduced,fw,1,1,1,[^,]*,16,"
                     FAIL_REGULAR_EXPRESSION "mc11c_converge: ")
add_test(NAME mc11c_converge_fw_full_smoke
         COMMAND mc11c_converge --game full --spot ${PROJECT_SOURCE_DIR}/schemas/examples/v2/hu_100bb_blueprint.ispot
                 --abstraction synthetic:mod:4,4,4 --stack 5 --lean --tables-dir ${PROJECT_SOURCE_DIR}/tests/data/equity
                 --trainer fw --flops-per-iter 2 --resident 2 --cfr-per-step 2 --iterations 4 --snapshots 1
                 --value-deals 4096 --threads 2 --eval-threads 2)
set_tests_properties(mc11c_converge_fw_full_smoke PROPERTIES
                     PASS_REGULAR_EXPRESSION "csv,run,full,fw,1,0,0,[^,]*,4,"
                     FAIL_REGULAR_EXPRESSION "mc11c_converge: ")
add_test(NAME mc11c_converge_fw_full_needs_sampling
         COMMAND mc11c_converge --game full --spot ${PROJECT_SOURCE_DIR}/schemas/examples/v2/hu_100bb_blueprint.ispot
                 --abstraction synthetic:mod:4,4,4 --trainer fw --iterations 4)
set_tests_properties(mc11c_converge_fw_full_needs_sampling PROPERTIES
                     PASS_REGULAR_EXPRESSION "--game full needs --flops-per-iter m and --resident R")
# 32 flops at 100 bb, full width: about 560 GB of engines, refused before any engine is built (no machine it runs on
# has that much memory).
add_test(NAME mc11c_converge_fw_memory_refusal
         COMMAND mc11c_converge --game reduced --spot ${PROJECT_SOURCE_DIR}/schemas/examples/v2/hu_100bb_blueprint.ispot
                 --abstraction synthetic:mod:4,4,4 --lean --flops 32 --trainer fw --iterations 4 --threads 2)
set_tests_properties(mc11c_converge_fw_memory_refusal PROPERTIES
                     PASS_REGULAR_EXPRESSION "the engines need about [0-9.]+ GB of host memory")
