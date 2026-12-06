# gs::api facade (contract C1), session layer (C8) and the xcframework for Swift (docs/design/gui.md §3.9).
#
# Targets:
#   gpusolver_session      src/session: JobCore worker, state table, query queue with watermark, progress board
#   gpusolver_api          src/api: the noexcept facade (include/gpusolver/api/*.hpp). W0: synthetic stub
#                          backend (src/api/stub); E5 wires the HU engine adapter.
#   gpusolver_xcframework  merges api + session + core (+ ompeval) into one static archive and packages it
#                          with the api headers and a module map as GpusolverAPI.xcframework in
#                          GPUSOLVER_XCF_OUTPUT_DIR (default <source>/build/xcf, the path SolverKit's
#                          Package.swift refers to).
#   gpusolver_api_header_check (CTest)  each api header compiles alone with only std includes (+ swift bridging)
#   gpusolver_api_noexcept_check (CTest) every gs::api function and method is noexcept
#
# Included from the top-level CMakeLists.txt when GPUSOLVER_BUILD_API is ON.

set(GPUSOLVER_XCF_OUTPUT_DIR "${PROJECT_SOURCE_DIR}/build/xcf" CACHE PATH
    "Where gpusolver_xcframework writes GpusolverAPI.xcframework")

include(GpusolverZstd)

add_library(gpusolver_session STATIC
  src/session/job_core.cpp
  src/session/progress_board.cpp
  src/session/query_queue.cpp
  src/session/uuid.cpp)
target_include_directories(gpusolver_session PUBLIC
  ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gpusolver_session PRIVATE gpusolver_options)

add_library(gpusolver_api STATIC
  src/api/facade.cpp
  src/api/poker.cpp
  src/api/registry.cpp
  src/api/stub/stub_backend.cpp
  src/api/stub/stub_game.cpp)
target_link_libraries(gpusolver_api
  PUBLIC  gpusolver_session gpusolver_core
  PRIVATE gpusolver_options)

# ---------------------------------------------------------------------------------------------------------
# xcframework (static, macOS arm64)
# ---------------------------------------------------------------------------------------------------------
set(_xcf_work "${CMAKE_CURRENT_BINARY_DIR}/xcf_work")
set(_xcf_out "${GPUSOLVER_XCF_OUTPUT_DIR}/GpusolverAPI.xcframework")
set(_xcf_headers
  ${PROJECT_SOURCE_DIR}/include/gpusolver/api/types.hpp
  ${PROJECT_SOURCE_DIR}/include/gpusolver/api/engine.hpp
  ${PROJECT_SOURCE_DIR}/include/gpusolver/api/poker.hpp)
set(_xcf_libs
  $<TARGET_FILE:gpusolver_api> $<TARGET_FILE:gpusolver_session> $<TARGET_FILE:gpusolver_core>
  $<TARGET_FILE:ompeval>)
configure_file(${PROJECT_SOURCE_DIR}/cmake/GpusolverAPI.modulemap.in ${_xcf_work}/module.modulemap @ONLY)

add_custom_command(
  OUTPUT ${_xcf_out}/Info.plist
  COMMAND ${CMAKE_COMMAND} -E rm -rf ${_xcf_work}/Headers ${_xcf_out}
  COMMAND ${CMAKE_COMMAND} -E make_directory ${_xcf_work}/Headers/gpusolver/api ${GPUSOLVER_XCF_OUTPUT_DIR}
  COMMAND ${CMAKE_COMMAND} -E copy ${_xcf_headers} ${_xcf_work}/Headers/gpusolver/api/
  COMMAND ${CMAKE_COMMAND} -E copy ${_xcf_work}/module.modulemap ${_xcf_work}/Headers/module.modulemap
  COMMAND libtool -static -no_warning_for_no_symbols -o ${_xcf_work}/libGpusolverAPI.a ${_xcf_libs}
  COMMAND xcodebuild -create-xcframework -library ${_xcf_work}/libGpusolverAPI.a
          -headers ${_xcf_work}/Headers -output ${_xcf_out} > ${_xcf_work}/xcodebuild.log 2>&1
  DEPENDS gpusolver_api gpusolver_session gpusolver_core ompeval ${_xcf_headers}
          ${PROJECT_SOURCE_DIR}/cmake/GpusolverAPI.modulemap.in
  COMMENT "Packaging GpusolverAPI.xcframework -> ${_xcf_out}"
  VERBATIM)
add_custom_target(gpusolver_xcframework DEPENDS ${_xcf_out}/Info.plist)

# ---------------------------------------------------------------------------------------------------------
# Hygiene checks (gui.md §3.9)
# ---------------------------------------------------------------------------------------------------------
if(GPUSOLVER_BUILD_TESTS)
  foreach(_h types engine poker)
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
  endif()
endif()

# C7 fixture dumper (tools/dump_fixtures): W0 runs it on the stub, E5 on the real engine.
add_executable(dump_fixtures tools/dump_fixtures/main.cpp tools/dump_fixtures/api_json.cpp)
target_link_libraries(dump_fixtures PRIVATE gpusolver_api gpusolver_options)

# C9 golden writer (tools/gsol_golden): hand-made gs.sol/1 writer over a small RefSolver river solve.
add_executable(make_gsol_golden tools/gsol_golden/main.cpp)
target_include_directories(make_gsol_golden PRIVATE ${PROJECT_SOURCE_DIR}/tools/gsol_golden)
target_link_libraries(make_gsol_golden PRIVATE gpusolver_core gpusolver_options)
