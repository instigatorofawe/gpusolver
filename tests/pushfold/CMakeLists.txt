# MC5 exact push/fold references (docs/design/mc5.md §5): gs_pushfold_tests, the .pfref fixture checks and the
# sampled reduction check.
add_executable(gs_pushfold_tests
  ${PROJECT_SOURCE_DIR}/tests/test_main.cpp
  test_pushfold.cpp)
target_include_directories(gs_pushfold_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests)
# gs_mccfr: its exact evaluator walks the same trees deal by deal (the reference for the class algebra).
target_link_libraries(gs_pushfold_tests PRIVATE gs_pushfold gs_mccfr gpusolver_options)
target_compile_definitions(gs_pushfold_tests PRIVATE GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
add_test(NAME gs_pushfold_tests COMMAND gs_pushfold_tests)

set(_pfref ${PROJECT_SOURCE_DIR}/tests/data/pushfold_ref)
# Heads-up fixtures: the committed heads-up class table is all they need. `check` re-evaluates each stored
# profile exactly (NashConv, values, zero-sum, row sums, range %); `--resolve` solves again and compares
# (values within 1e-6 bb, range % within 0.05 pp, NashConv at most 1e-7).
file(GLOB _pfref_hu RELATIVE ${_pfref} CONFIGURE_DEPENDS ${_pfref}/hu_*.pfref)
list(TRANSFORM _pfref_hu PREPEND "${_pfref}/")
add_test(NAME pushfold_ref_check_hu
  COMMAND pushfold_ref check ${_pfref_hu} --tables ${PROJECT_SOURCE_DIR}/tests/data/equity --resolve
          --iterations 10000 --max-nash-conv 1e-7 --threads 2)

# Three-handed fixtures need the three-way tables (and E2 for the true game) from the gs_equity cache
# ($GPUSOLVER_EQUITY_DIR or the per-user cache, mc2t.md §5); skipped (77) when they are not there. The
# re-solve of two of them (7 minutes in all on 4 threads of a loaded Mac) is opt-in: GPUSOLVER_PUSHFOLD_FULL_TESTS=1.
file(GLOB _pfref_3 RELATIVE ${_pfref} CONFIGURE_DEPENDS ${_pfref}/3max_*.pfref)
list(TRANSFORM _pfref_3 PREPEND "${_pfref}/")
add_test(NAME pushfold_ref_check_threeway
  COMMAND pushfold_ref check ${_pfref_3} --skip-missing --max-nash-conv 1e-7 --threads 4)
add_test(NAME pushfold_ref_resolve_threeway
  COMMAND pushfold_ref check ${_pfref}/3max_true_game_10bb.pfref ${_pfref}/3max_independent_classes_8_5_3_ante.pfref
          --skip-missing --resolve --iterations 4000 --max-nash-conv 1e-7 --threads 4
          --only-if-env GPUSOLVER_PUSHFOLD_FULL_TESTS)
set_tests_properties(pushfold_ref_check_threeway pushfold_ref_resolve_threeway PROPERTIES SKIP_RETURN_CODE 77)

# The sampled N-seat evaluator on the true game, against the exact three-handed references (preflop_scope.md
# §6 V6/V8; mc5.md §3, §12). Needs no table. Each compares values (z = 4), gains (the lower estimate at most
# 4 SE above the exact gain, the exact gain under the upper bound) and every action value per (decision,
# class) with the file's `ev` rows: mean z^2 at most 1.1 over the 1,859 cells. At 2^24 deals that tells the
# true game from the independent-classes model (mean z^2 1.03 against 1.29-1.98 here), which the seat values
# alone cannot (they differ by at most 7 mbb, about 4 SE at 2^20 deals).
#  * as is: 8/5/3 + ante (a side pot with a short, live but non-eligible BB);
#  * padded with one seat that always folds before everyone (4 seats: CO folds, then BTN, SB, BB play the
#    3-handed game; the folder's cards are uniform dead cards, so everything must agree): 10/10/10;
#  * the negative control: the independent-classes 8/5/3 + ante file, whose action values are of the other
#    model, must be rejected (--expect-mismatch).
add_test(NAME pushfold_ref_sampled_threeway
  COMMAND pushfold_ref sampled ${_pfref}/3max_true_game_8_5_3_ante.pfref --select 1048576 --evaluate 16777216
          --threads 4)
add_test(NAME pushfold_ref_sampled_reduction
  COMMAND pushfold_ref sampled ${_pfref}/3max_true_game_10bb.pfref --pad 1 --select 1048576 --evaluate 16777216
          --threads 4)
add_test(NAME pushfold_ref_sampled_rejects_independent_classes
  COMMAND pushfold_ref sampled ${_pfref}/3max_independent_classes_8_5_3_ante.pfref --expect-mismatch
          --select 65536 --evaluate 16777216 --threads 4)

# The fixtures' format and invariants, independently of the C++ reader (Python 3, standard library).
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
  add_test(NAME pushfold_ref_check_pfref_py
    COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/pushfold_ref/check_pfref.py ${_pfref})
endif()
