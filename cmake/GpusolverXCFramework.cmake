# GpusolverAPI.xcframework (docs/design/gui.md §3.9): merges the facade (gpusolver_api), the session layer,
# the engine core and OMPEval into one static archive with `libtool -static`, then packages it with the
# api headers and a module map (cmake/GpusolverAPI.modulemap.in) via `xcodebuild -create-xcframework`.
# Output: GPUSOLVER_XCF_OUTPUT_DIR/GpusolverAPI.xcframework (default <source>/build/xcf, the path
# apps/mac/Packages/EngineKit/Package.swift refers to). Build: `cmake --build <dir> --target
# gpusolver_xcframework` or apps/mac/scripts/build-engine.sh. Included from GpusolverAPI.cmake.

set(GPUSOLVER_XCF_OUTPUT_DIR "${PROJECT_SOURCE_DIR}/build/xcf" CACHE PATH
    "Where gpusolver_xcframework writes GpusolverAPI.xcframework")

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
  $<TARGET_FILE:gpusolver_api> $<TARGET_FILE:gpusolver_session> $<TARGET_FILE:gpusolver_spot>
  $<TARGET_FILE:gpusolver_core>
  $<TARGET_FILE:ompeval>
  $<TARGET_FILE:gpusolver_nav> $<TARGET_FILE:gpusolver_gsol> $<TARGET_FILE:libzstd_static>)  # E3, E7a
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
  DEPENDS gpusolver_api gpusolver_session gpusolver_spot gpusolver_core ompeval gpusolver_nav gpusolver_gsol libzstd_static
          ${_xcf_headers}
          ${PROJECT_SOURCE_DIR}/cmake/GpusolverAPI.modulemap.in
  COMMENT "Packaging GpusolverAPI.xcframework -> ${_xcf_out}"
  VERBATIM)
add_custom_target(gpusolver_xcframework DEPENDS ${_xcf_out}/Info.plist)
