# gs::api / session / contract tests: added to gpusolver_tests (names start with "api_"; run
# `gpusolver_tests api_` for just these).
target_sources(gpusolver_tests PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/test_api_facade.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_api_v02.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_api_e6.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_api_e8.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_api_e9.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_api_e10.cpp
  ${PROJECT_SOURCE_DIR}/tools/dump_fixtures/compose_v02.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_session.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_paths.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_gsol.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_zstd.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_spot.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_spot_pl3.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_nav.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_gsol_e7a.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_node_values.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_hu_backend.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_hu_nav.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_gsol_e7b.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_store.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_api_wave_a.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_api_e7c.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_canon_api.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_api_e2b.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_api_wave_b.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_api_e10_integration.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_mccfr_stub.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_api_ua1.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/test_api_plo.cpp)
target_include_directories(gpusolver_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
target_include_directories(gpusolver_tests PRIVATE ${PROJECT_SOURCE_DIR}/tools/gsol_golden)
target_include_directories(gpusolver_tests PRIVATE ${PROJECT_SOURCE_DIR}/tools/dump_fixtures)  # E9's oracle
target_link_libraries(gpusolver_tests PRIVATE gpusolver_api gpusolver_gsol gpusolver_nav gpusolver_hu gpusolver_zstd
  gpusolver_store gpusolver_sqlite)  # sqlite: test_store.cpp edits an index to check its rebuild
if(TARGET gqos_harness)
  target_link_libraries(gpusolver_tests PRIVATE gqos_harness)
endif()
