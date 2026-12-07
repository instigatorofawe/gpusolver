# MCCFR core tests (docs/design/mc4.md §5). A separate executable that links gs_mccfr alone (and through it
# gs_platform), so the core is shown to build and run without the heads-up engine or the poker core.
add_executable(gs_mccfr_tests
  ${PROJECT_SOURCE_DIR}/tests/test_main.cpp
  test_philox.cpp
  test_store.cpp
  test_games.cpp
  test_trainer.cpp)
target_include_directories(gs_mccfr_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests)
target_link_libraries(gs_mccfr_tests PRIVATE gs_mccfr gpusolver_options)
add_test(NAME gs_mccfr_tests COMMAND gs_mccfr_tests)

# gs_mccfr headers and sources include only gs_platform headers and their own (no poker, no HU engine, no
# third-party or GPU header): the core assumes no game, seat count or street.
list(TRANSFORM GS_MCCFR_HEADERS REPLACE "^include/" "" OUTPUT_VARIABLE _gs_mccfr_h)
list(TRANSFORM GS_MCCFR_SOURCES PREPEND "${PROJECT_SOURCE_DIR}/" OUTPUT_VARIABLE _gs_mccfr_src)
set(_gs_mccfr_allowed "${_gs_platform_allowed}")
foreach(_h IN LISTS _gs_mccfr_h)
  string(APPEND _gs_mccfr_allowed "|${_h}")
endforeach()
gs_core_header_check(gs_mccfr gs_mccfr "${_gs_mccfr_allowed}" "${_gs_mccfr_h}" "${_gs_mccfr_src}" "")
