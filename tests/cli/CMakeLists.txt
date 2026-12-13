# isolver end-to-end tests: the built binary on the tiny river spot of the gs.sol goldens (seconds).
set(_isolver_work ${CMAKE_CURRENT_BINARY_DIR}/isolver_work)
foreach(_case usage check_valid check_invalid solve_info solve_raked solve_spotdoc pio preflop threeway eval bp3_eval plo includes)
  add_test(NAME isolver_${_case}
    COMMAND ${CMAKE_COMMAND}
      -DISOLVER=$<TARGET_FILE:isolver> -DMC14_THREEWAY=$<TARGET_FILE:mc14_threeway>
      -DSOURCE_DIR=${PROJECT_SOURCE_DIR} -DWORK_DIR=${_isolver_work}
      -DCASE=${_case} -DHAS_GPU_DEVICE=${GPUSOLVER_HAS_GPU_DEVICE}
      -P ${CMAKE_CURRENT_SOURCE_DIR}/isolver_test.cmake)
endforeach()
# POSIX shell scripts (signals, a directory removed during the solve); Windows gets its own with P5.
foreach(_case sigint rescue)
  add_test(NAME isolver_${_case}
    COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/isolver_${_case}.sh $<TARGET_FILE:isolver>
            ${PROJECT_SOURCE_DIR}/tests/fixtures/gsol/golden_river.spot.json ${_isolver_work})
  set_tests_properties(isolver_${_case} PROPERTIES TIMEOUT 180)
endforeach()
