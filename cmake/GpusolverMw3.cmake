# Exact 3-way NLHE postflop solver library, tests, and benchmark driver (feat/mw3-exact).
if(NOT TARGET gpusolver_spot)
  return()
endif()

add_library(gpusolver_mw3 STATIC
  src/mw3/terminal.cpp
  src/mw3/layout.cpp
  src/mw3/solver.cpp)
target_include_directories(gpusolver_mw3 PUBLIC
  ${PROJECT_SOURCE_DIR}/include
  ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gpusolver_mw3
  PUBLIC  gpusolver_spot gpusolver_core
  PRIVATE gpusolver_options)

if(GPUSOLVER_BUILD_BENCH)
  add_executable(mw3_solve bench/mw3_solve.cpp)
  target_link_libraries(mw3_solve PRIVATE gpusolver_mw3 gpusolver_options)
endif()

if(GPUSOLVER_BUILD_TESTS)
  add_executable(gpusolver_mw3_tests
    tests/test_main.cpp
    tests/mw3/test_mw3.cpp)
  target_include_directories(gpusolver_mw3_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests)
  target_link_libraries(gpusolver_mw3_tests PRIVATE gpusolver_mw3 gpusolver_options)
  add_test(NAME gpusolver_mw3_tests COMMAND gpusolver_mw3_tests)
endif()
