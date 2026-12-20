# MC6: the nlhe_mccfr engine (docs/design/mc6.md §7): game, engine, solutions, backends.
# Every *.cpp of tests/mccfr_engine (cmake/GsSources.cmake): a package adds its test file without editing a list.
gs_glob_sources(_gs_mccfr_test_sources tests/mccfr_engine)
add_executable(gpusolver_mccfr_tests ${PROJECT_SOURCE_DIR}/tests/test_main.cpp ${_gs_mccfr_test_sources})
target_include_directories(gpusolver_mccfr_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests)
target_include_directories(gpusolver_mccfr_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
target_link_libraries(gpusolver_mccfr_tests PRIVATE gpusolver_api gpusolver_mccfr gs_mccfr gpusolver_options)
# MC11c U3 (test_mc11c_fw_gpu.cpp): the test devices (HybridSolver<HostDevice / ResidentHostDevice>) and the
# build's native one (gs::HybridSolver) behind the full-width trainer's engine factory.
target_link_libraries(gpusolver_mccfr_tests PRIVATE gpusolver_hybrid_host gpusolver_gpu)
target_compile_definitions(gpusolver_mccfr_tests PRIVATE GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
gs_add_suite_test(gpusolver_mccfr_tests SHARDS 6)  # six shards in ASan / UBSan builds (cmake/GpusolverSanitize.cmake)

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

# V5 ES (preflop_scope.md §6; mc6.md §5.2): three-handed push/fold in the chart convention (compat mode), 1e7
# iterations, NashConv <= 4e-4 bb against MC5's references. The three-way tables are generated only by an
# explicit command (mc2t.md §9), so these skip (77) where the gs_equity cache (or GPUSOLVER_EQUITY_DIR) lacks them.
set(_pfref ${PROJECT_SOURCE_DIR}/tests/data/pushfold_ref)
foreach(_cfg 10bb_ante 10bb 5bb_ante 8_5_3_ante 3_5_8_ante)
  add_test(NAME gpusolver_mccfr_v5_es_compat_${_cfg}
    COMMAND mc6_validate es --seats 3 --model independent_classes --skip-missing
            --ref ${_pfref}/3max_independent_classes_${_cfg}.pfref --report 1e7 --max-nashconv 4e-4)
  set_tests_properties(gpusolver_mccfr_v5_es_compat_${_cfg} PROPERTIES SKIP_RETURN_CODE 77)
endforeach()

# V6 reduction tests (mc6.md §5.4): N-seat push/fold with every seat but the reference's forced to fold, trained
# by ES on the N-seat true game (dealt boards), restricted to the live seats and evaluated exactly in the
# reference's game; also zero-sum and folded seats at exactly 0. 3e7 iterations (2-9 s on the Mac at 6
# threads). Heads-up at 3, 6 and 10 seats (the heads-up tables of the fixture above); three-handed at 6 seats
# (the BTN or, permuted, the UTG live) and 10 seats, skipped without the three-way tables.
foreach(_n 3 6 10)
  add_test(NAME gpusolver_mccfr_v6_reduction_hu_${_n}
    COMMAND mc6_validate reduction --seats ${_n} --ref ${_pfref}/hu_10bb.pfref --tables-dir ${_mc6_tables}
            --report 3e7 --max-nashconv 1.5e-3 --max-value-bb 1e-3 --max-pp 1.5)
  set_tests_properties(gpusolver_mccfr_v6_reduction_hu_${_n} PROPERTIES FIXTURES_REQUIRED mc6_hu_tables)
endforeach()
foreach(_case "6;BTN" "6;UTG" "10;CO")
  list(GET _case 0 _n)
  list(GET _case 1 _pos)
  add_test(NAME gpusolver_mccfr_v6_reduction_3way_${_n}_${_pos}
    COMMAND mc6_validate reduction --seats ${_n} --third ${_pos} --ref ${_pfref}/3max_true_game_10bb.pfref
            --skip-missing --report 3e7 --max-nashconv 2.5e-3 --max-value-bb 2e-3 --max-pp 2)
  set_tests_properties(gpusolver_mccfr_v6_reduction_3way_${_n}_${_pos} PROPERTIES SKIP_RETURN_CODE 77)
endforeach()
# Seat ids are free labels (the same spot with permuted ids trains to the same store bit for bit) and the
# game is zero-sum without rake, at 6 and 10 seats.
foreach(_n 6 10)
  add_test(NAME gpusolver_mccfr_v6_invariants_${_n}
    COMMAND mc6_validate invariants --seats ${_n} --stacks 10 --rounds 8)
endforeach()

# MC18 (docs/design/mc18.md §4): node locking against exact best responses. Heads-up push/fold 10 bb, the small
# blind (or the big blind's calls) locked to a strength range that is not an equilibrium, the true game with exact
# heads-up showdowns, 2e6 iterations: the locked seat gains nothing, the other's lock-aware gain is at most
# 1 mbb (measured 0.27 with the big blind locked) and every clearly decided class plays the exact best response.
# Three-handed in the chart convention, skipped without the three-way table.
foreach(_seat SB BB)
  add_test(NAME gpusolver_mccfr_mc18_lock_hu_${_seat}
    COMMAND mc6_validate lock --seats 2 --stacks 10 --lock-seat ${_seat} --tables-dir ${_mc6_tables} --report 2e6
            --max-gain-mbb 1 --min-agree 0.99)
  set_tests_properties(gpusolver_mccfr_mc18_lock_hu_${_seat} PROPERTIES FIXTURES_REQUIRED mc6_hu_tables)
endforeach()
add_test(NAME gpusolver_mccfr_mc18_lock_3way
  COMMAND mc6_validate lock --seats 3 --stacks 10 --model independent_classes --skip-missing --report 4e6
          --max-gain-mbb 2 --min-agree 0.98)
set_tests_properties(gpusolver_mccfr_mc18_lock_3way PROPERTIES SKIP_RETURN_CODE 77)
# MC8 (docs/design/mc8.md §4): M2's heads-up gate, "HU leaf preflop within 0.5 mbb of full width", read as the game
# value: the 6-max example's rules on two seats at 100bb with EQR leaves; pushfold_exact's class game solved to
# NashConv 1e-5 bb, then ES (deterministic, about 40 s on 4 threads) evaluated exactly at 6.4e7, 8e7, 9.6e7,
# 1.12e8 and 1.28e8 iterations. The value of a profile wanders inside its NashConv band (single points measured
# -0.51 to +0.21 mbb from 4.8e7 to 1.6e8), so the gate is on the mean signed error over the five points:
# |mean| <= 0.5 mbb (measured -0.155, window SD 0.25), and NashConv <= 3.5 mbb at 1.28e8 as a regression bound
# (measured 2.49; it is the exploitability, which reaches 0.5 mbb only near 2e9 iterations, mc8.md §8).
# Only the committed heads-up class table is needed.
add_test(NAME gpusolver_mccfr_mc8_hu_eqr_gate
  COMMAND mc8_eqr hu --spot ${PROJECT_SOURCE_DIR}/schemas/examples/v2/6max_100bb.ispot
          --tables-dir ${PROJECT_SOURCE_DIR}/tests/data/equity --report 6.4e7,8e7,9.6e7,1.12e8,1.28e8 --gate-window 5
          --fw-target 1e-5 --max-value-mbb 0.5 --max-nashconv-mbb 3.5 --threads 4)
# The 2-vs-3 cap ablation tool on a tiny budget (it runs end to end and writes its report); needs the three-way
# table in the gs_equity cache (GPUSOLVER_EQUITY_DIR), else skipped (77).
add_test(NAME gpusolver_mccfr_mc8_ablation_smoke
  COMMAND mc8_eqr ablation --spot ${PROJECT_SOURCE_DIR}/schemas/examples/v2/6max_100bb.ispot --iterations 1.5e5
          --seeds 2 --T 16384 --threads 4 --skip-missing --json ${CMAKE_CURRENT_BINARY_DIR}/mc8_ablation_smoke.json)
set_tests_properties(gpusolver_mccfr_mc8_ablation_smoke PROPERTIES SKIP_RETURN_CODE 77)
# MC19 (docs/design/mc19.md §4, §6): the 6-max smoke of trustworthy preflop EVs. A live solve of the 6-max example
# for 500 iterations on 4 threads in deterministic mode, then six nodes from the root to a 4-bet, valued without a
# time cap on at most 2^20 deals each: the result does not depend on the machine's speed or load (no wall-clock
# input). Over every class that reaches a node and plays one action at least 95% of the time, the best action's EV
# may beat the played one's by more than 3 combined standard errors + 0.02 bb in at most 3% of them (measured on
# the box: 0 of 536 at 500 iterations; 0 of 513 at 400, 0 of 569 at 700; about 35 s on 4 loaded threads, 110 s of
# CPU). Query times are printed, not gated: ctest shares the machine.
add_test(NAME gpusolver_mccfr_mc19_ev_gate_6max
  COMMAND mc19_evlive gate ${PROJECT_SOURCE_DIR}/schemas/examples/v2/6max_100bb.ispot
          [=[{"mode":"deterministic","value_seconds":0,"value_deals":1048576}]=] 500it 4 3 0 -
          F/F/F/R250 F/F/F/R250/F F/F/F/R250/F/R1000 F/F/R250 F/F/R250/F/F/R1000)
set_tests_properties(gpusolver_mccfr_mc19_ev_gate_6max PROPERTIES TIMEOUT 600)
# MC12a (docs/design/mc12a.md): the LBR tool end to end on a tiny budget: the heads-up 100bb blueprint example over
# synthetic buckets, trained in process for 1 and 4 rounds, LBR at each point: V7's headline variant (the tool's
# default: preflop local rule, calling-range equity) with extra sizes, and --paper's variant on the same strategy.
add_test(NAME gpusolver_mccfr_mc12a_lbr_smoke
  COMMAND mc12a_lbr train --spot ${PROJECT_SOURCE_DIR}/schemas/examples/v2/hu_100bb_blueprint.ispot
          --abstraction synthetic:mod:8,8,8 --threads 2 --T 1024 --report 1,4 --deals 100 --lbr-threads 2
          --tables-dir ${PROJECT_SOURCE_DIR}/tests/data/equity --extra 25,150 --paper
          --json ${CMAKE_CURRENT_BINARY_DIR}/mc12a_lbr_smoke.json)
# MC12b (docs/design/mc12b.md §5): the same tool on the 6-max blueprint example over synthetic buckets, trained for 1
# and 2 rounds: the multiway LBR (every seat and self-play, both preflop rules) and, at the second point, AIVAT
# head-to-head against the first.
add_test(NAME gpusolver_mccfr_mc12b_multiway_smoke
  COMMAND mc12a_lbr train --spot ${PROJECT_SOURCE_DIR}/schemas/examples/v2/6max_100bb_blueprint.ispot
          --abstraction synthetic:mod:8,8,8 --threads 2 --T 1024 --report 1,2 --deals 64 --lbr-threads 2 --samples 64
          --boards 8 --paper --h2h-prev --h2h-deals 200 --json ${CMAKE_CURRENT_BINARY_DIR}/mc12b_multiway_smoke.json)

# PL8 (docs/design/pl8.md §5): the deal-and-bucket microbenchmark runs (a few ms per row) and the brute-force class
# check for PLO4 (G1; PLO6 is a manual run, about 6 s on 4 threads).
add_test(NAME gpusolver_pl8_bench_smoke COMMAND pl8_plo bench --smoke --threads 2)
add_test(NAME gpusolver_pl8_classes_plo4 COMMAND pl8_plo classes --cards 4 --threads 2)
