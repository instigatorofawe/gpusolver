# gs::api facade (contract C1) and session layer (C8) (docs/design/gui.md §3.3, Revision 3).
#
# Targets:
#   gpusolver_session      src/session: JobCore worker, state table, query queue with watermark, progress board
#   gpusolver_hu           src/session/hu_*: the HU engine backend (HuBackend) for JobCore (E1, E2)
#   gpusolver_api          src/api: the noexcept facade (include/gpusolver/api/*.hpp) over the HU engine
#                          (gpusolver_hu); the W0 synthetic stub (src/api/stub) serves the test engine ids.
#   gpusolver_api_header_check (CTest)  each api header compiles alone with only std includes (+ swift bridging)
#   gpusolver_api_noexcept_check (CTest) every gs::api function and method is noexcept
#   isolver                the command-line solver (tools/isolver), over the facade only
#
# Included from the top-level CMakeLists.txt when GPUSOLVER_BUILD_API is ON.

include(GpusolverZstd)

add_library(gpusolver_session STATIC
  src/session/job_core.cpp
  src/session/progress_board.cpp
  src/session/query_queue.cpp
  src/session/uuid.cpp)
target_include_directories(gpusolver_session PUBLIC
  ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gpusolver_session PRIVATE gpusolver_options)

# E4: the spot adapter (gs.spot/1 parser, check_spot, Pio sizes / options / configuration text, estimate).
add_library(gpusolver_spot STATIC
  src/spot/canonical.cpp
  src/spot/engine.cpp
  src/spot/pio_config.cpp
  src/spot/sizes.cpp
  src/spot/spot.cpp
  $<IF:$<BOOL:${GPUSOLVER_ENABLE_METAL}>,src/spot/gpu_limits.mm,src/spot/gpu_limits_none.cpp>)
target_include_directories(gpusolver_spot PUBLIC ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/src)
target_include_directories(gpusolver_spot SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)  # vendored, MIT
target_link_libraries(gpusolver_spot PUBLIC gpusolver_core PRIVATE gpusolver_options)
if(GPUSOLVER_ENABLE_METAL)
  target_link_libraries(gpusolver_spot PRIVATE "-framework Metal" "-framework Foundation")
endif()

# E3 navigation (src/nav) and E7a gs.sol/1 reader / writer + loaded solutions (src/gsol).
add_library(gpusolver_nav STATIC
  src/nav/navigator.cpp)
target_include_directories(gpusolver_nav PUBLIC ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gpusolver_nav PUBLIC gpusolver_core PRIVATE gpusolver_options)

add_library(gpusolver_gsol STATIC
  src/gsol/gsol.cpp
  src/gsol/hu_solution.cpp
  src/gsol/hu_spot.cpp
  src/gsol/json.cpp)
target_link_libraries(gpusolver_gsol
  PUBLIC  gpusolver_nav gpusolver_session gpusolver_spot gpusolver_core
  PRIVATE gpusolver_zstd gpusolver_options)

# HU engine backend behind JobCore (E1 worker glue + E2 values; src/session/hu_*): the facade's "hu_postflop"
# engine (src/api/registry.cpp), also driven directly by tests and tools/gqos.
add_library(gpusolver_hu STATIC
  src/session/hu_backend.cpp
  src/session/hu_queries.cpp
  src/session/hu_spot.cpp)
target_link_libraries(gpusolver_hu PUBLIC gpusolver_spot gpusolver_gsol PRIVATE gpusolver_options)
if(GPUSOLVER_ENABLE_METAL)
  target_link_libraries(gpusolver_hu PUBLIC gpusolver_session gpusolver_metal)
else()
  target_link_libraries(gpusolver_hu PUBLIC gpusolver_session gpusolver_core)
endif()

# G-QoS measurement harness (tools/gqos; gui.md §3.6): library for the CLI and the test hook. macOS only:
# it measures the GUI's QoS separation.
if(APPLE)
  add_library(gqos_harness STATIC tools/gqos/gqos.cpp)
  target_include_directories(gqos_harness PUBLIC ${PROJECT_SOURCE_DIR}/tools/gqos)
  target_link_libraries(gqos_harness PUBLIC gpusolver_hu PRIVATE gpusolver_options)
  add_executable(gqos tools/gqos/main.cpp)
  target_link_libraries(gqos PRIVATE gqos_harness gpusolver_options)
  target_compile_definitions(gqos PRIVATE GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
endif()

add_library(gpusolver_api STATIC
  src/api/facade.cpp
  src/api/poker.cpp
  src/api/registry.cpp
  src/api/spot_api.cpp
  src/api/threads.cpp
  src/api/stub/stub_backend.cpp
  src/api/stub/stub_game.cpp)
target_link_libraries(gpusolver_api
  PUBLIC  gpusolver_session gpusolver_spot gpusolver_gsol gpusolver_nav gpusolver_hu gpusolver_core
  PRIVATE gpusolver_options)


# ---------------------------------------------------------------------------------------------------------
# Hygiene checks (gui.md §3.9)
# ---------------------------------------------------------------------------------------------------------
if(GPUSOLVER_BUILD_TESTS)
  foreach(_h types engine poker threads)
    add_test(NAME gpusolver_api_header_check_${_h}
      COMMAND ${CMAKE_COMMAND}
        -DCXX=${CMAKE_CXX_COMPILER} -DINCLUDE_DIR=${PROJECT_SOURCE_DIR}/include
        -DHEADER=${PROJECT_SOURCE_DIR}/include/gpusolver/api/${_h}.hpp
        -P ${PROJECT_SOURCE_DIR}/cmake/api_header_check.cmake)
  endforeach()
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_FOUND)
    add_test(NAME gpusolver_api_noexcept_check
      COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tools/api_check/check_noexcept.py
              ${PROJECT_SOURCE_DIR}/include/gpusolver/api)
    # C2: goldens validate, broken variants are rejected. Without `jsonschema` the script exits 77 and CTest
    # reports the test as Skipped (not Passed).
    add_test(NAME gpusolver_schema_validate
      COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tools/schemas/validate.py)
    set_tests_properties(gpusolver_schema_validate PROPERTIES SKIP_RETURN_CODE 77)
  endif()
endif()

# C7 fixture dumper (tools/dump_fixtures): W0 runs it on the stub, E5 on the real engine.
add_executable(dump_fixtures tools/dump_fixtures/main.cpp tools/dump_fixtures/api_json.cpp)
target_link_libraries(dump_fixtures PRIVATE gpusolver_api gpusolver_options)

# isolver, the command-line solver (tools/isolver; multiplatform.md §6): the public gs::api facade only.
add_executable(isolver
  tools/isolver/main.cpp
  tools/isolver/cli.cpp
  tools/isolver/engine_opts.cpp
  tools/isolver/cmd_check.cpp
  tools/isolver/cmd_info.cpp
  tools/isolver/cmd_pio.cpp
  tools/isolver/cmd_solve.cpp)
target_include_directories(isolver SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)  # vendored, MIT
target_link_libraries(isolver PRIVATE gpusolver_api gpusolver_options)
target_compile_definitions(isolver PRIVATE ISOLVER_VERSION="${PROJECT_VERSION}")

# C9 golden writer (tools/gsol_golden): hand-made gs.sol/1 writer over a small RefSolver river solve.
add_executable(make_gsol_golden tools/gsol_golden/main.cpp)
target_include_directories(make_gsol_golden PRIVATE ${PROJECT_SOURCE_DIR}/tools/gsol_golden)
target_link_libraries(make_gsol_golden PRIVATE gpusolver_core gpusolver_options)

# E7a turn golden (tools/gsol_golden/turn_golden.hpp): boards + zstd chunks, written by the production writer.
add_executable(make_gsol_golden_turn tools/gsol_golden/turn_main.cpp)
target_include_directories(make_gsol_golden_turn PRIVATE ${PROJECT_SOURCE_DIR}/tools/gsol_golden)
target_link_libraries(make_gsol_golden_turn PRIVATE gpusolver_gsol gpusolver_options)
