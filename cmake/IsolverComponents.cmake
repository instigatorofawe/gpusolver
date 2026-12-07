# S1 components (docs/design/gui_s1_components.md): the C10' component gallery and the components'
# input-path tests. Included from GpusolverGui.cmake after isolver_gui (needs Slint).
#
# Target isolver_components (isolver-components): compiles apps/isolver/ui/gallery.slint on its own
# (gallery.h: Gallery, ComponentTestbed and the component-only structs) with the component adapters.
#   isolver-components --gallery DIR    one PNG per gallery page, rendered offscreen (no display needed)
#   isolver-components --window S [DIR] the gallery in a real window for S seconds, then quits
#   isolver-components --test           input-path tests (CTest isolver_components_input; headless)
#   isolver-components --gridbench S    full redraws of the strategy grid (S3b; needs a display, not in CTest)
add_executable(isolver_components
  apps/isolver/component_gallery.cpp
  apps/isolver/component_adapters.cpp
  apps/isolver/frame_probe.cpp
  apps/isolver/png.cpp
  tests/app/fixtures.cpp)
slint_target_sources(isolver_components apps/isolver/ui/gallery.slint EDITION 1.19)
target_include_directories(isolver_components PRIVATE
  ${PROJECT_SOURCE_DIR}/apps/isolver ${PROJECT_SOURCE_DIR}/tests ${PROJECT_SOURCE_DIR}/tests/app)
target_include_directories(isolver_components SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
target_link_libraries(isolver_components PRIVATE gpusolver_app Slint::Slint)
target_compile_definitions(isolver_components PRIVATE
  ISOLVER_UI_HEADER="gallery.h" GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
target_compile_options(isolver_components PRIVATE -Wall -Wextra -Wno-unused-parameter)
set_target_properties(isolver_components PROPERTIES OUTPUT_NAME isolver-components)
if(APPLE)
  foreach(_fw AppKit ApplicationServices Carbon CoreFoundation CoreGraphics CoreText CoreVideo Foundation
              IOKit IOSurface ImageIO Metal OpenGL QuartzCore Security SystemConfiguration UniformTypeIdentifiers)
    target_link_libraries(isolver_components PRIVATE "-framework ${_fw}")
  endforeach()
  target_link_libraries(isolver_components PRIVATE objc iconv)
elseif(UNIX)
  target_link_libraries(isolver_components PRIVATE PkgConfig::GS_FONTCONFIG ${CMAKE_DL_LIBS})
endif()
if(GPUSOLVER_BUILD_TESTS)
  # Not matching "gpusolver_app": CI's GUI job runs `ctest -R gpusolver_app` after building only isolver_gui
  # and gpusolver_app_tests.
  add_test(NAME isolver_components_input COMMAND isolver_components --test)
  add_test(NAME isolver_components_gallery
    COMMAND isolver_components --gallery ${CMAKE_CURRENT_BINARY_DIR}/component_gallery)
  set_tests_properties(isolver_components_input isolver_components_gallery PROPERTIES TIMEOUT 60)
endif()
