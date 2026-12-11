# gs::api / session / contract tests: added to gpusolver_tests (names start with "api_"; run
# `gpusolver_tests api_` for just these).
# Every *.cpp of tests/api (cmake/GsSources.cmake), and E9's oracle composer.
gs_glob_sources(_gs_api_test_sources tests/api)
target_sources(gpusolver_tests PRIVATE ${_gs_api_test_sources} ${PROJECT_SOURCE_DIR}/tools/dump_fixtures/compose_v02.cpp)
# PL6w: the PLO4 hand-table fixtures are regenerated and compared within a tolerance (api_pl6w_fixtures).
target_sources(gpusolver_tests PRIVATE ${PROJECT_SOURCE_DIR}/tools/dump_fixtures/plo_fixtures.cpp
  ${PROJECT_SOURCE_DIR}/tools/dump_fixtures/api_json.cpp)
target_include_directories(gpusolver_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
target_include_directories(gpusolver_tests PRIVATE ${PROJECT_SOURCE_DIR}/tools/gsol_golden)
target_include_directories(gpusolver_tests PRIVATE ${PROJECT_SOURCE_DIR}/tools/dump_fixtures)  # E9's oracle
target_link_libraries(gpusolver_tests PRIVATE gpusolver_api gpusolver_gsol gpusolver_nav gpusolver_hu gpusolver_zstd
  gpusolver_store gpusolver_sqlite)  # sqlite: test_store.cpp edits an index to check its rebuild
if(TARGET gqos_harness)
  target_link_libraries(gpusolver_tests PRIVATE gqos_harness)
endif()
