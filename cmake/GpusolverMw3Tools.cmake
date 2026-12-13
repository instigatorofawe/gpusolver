# Exact 3-way NLHE postflop CLI benchmark driver and unit tests (feat/mw3-exact).
# Included after GpusolverAPI so mw3_solve and gpusolver_mw3_tests can link gpusolver_api and gpusolver_mccfr.
if(NOT TARGET gpusolver_mw3)
  return()
endif()

if(GPUSOLVER_BUILD_BENCH)
  add_executable(mw3_solve bench/mw3_solve.cpp)
  target_include_directories(mw3_solve SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
  target_link_libraries(mw3_solve PRIVATE gpusolver_mw3 gpusolver_api gpusolver_mccfr gs_mccfr gpusolver_options)
endif()

if(GPUSOLVER_BUILD_TESTS)
  add_executable(gpusolver_mw3_tests
    tests/test_main.cpp
    tests/mw3/test_mw3.cpp
    tests/mw3/test_mw3_api.cpp)
  target_include_directories(gpusolver_mw3_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests)
  target_include_directories(gpusolver_mw3_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
  target_link_libraries(gpusolver_mw3_tests
    PRIVATE gpusolver_mw3 gpusolver_api gpusolver_mccfr gs_mccfr gpusolver_options)
  add_test(NAME gpusolver_mw3_tests COMMAND gpusolver_mw3_tests)
endif()
