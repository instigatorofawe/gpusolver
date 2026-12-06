# isolver end-to-end tests: the built binary on the tiny river spot of the gs.sol goldens (seconds).
set(_isolver_work ${CMAKE_CURRENT_BINARY_DIR}/isolver_work)
foreach(_case usage check_valid check_invalid solve_info solve_spotdoc pio includes)
  add_test(NAME isolver_${_case}
    COMMAND ${CMAKE_COMMAND}
      -DISOLVER=$<TARGET_FILE:isolver> -DSOURCE_DIR=${PROJECT_SOURCE_DIR} -DWORK_DIR=${_isolver_work}
      -DCASE=${_case} -DHAS_METAL=${GPUSOLVER_ENABLE_METAL}
      -P ${CMAKE_CURRENT_SOURCE_DIR}/isolver_test.cmake)
endforeach()
add_test(NAME isolver_sigint
  COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/isolver_sigint.sh $<TARGET_FILE:isolver>
          ${PROJECT_SOURCE_DIR}/tests/fixtures/gsol/golden_river.spot.json ${_isolver_work})
set_tests_properties(isolver_sigint PROPERTIES TIMEOUT 180)
