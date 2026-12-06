# iSolver GUI (docs/design/gui.md "Revision 3"; S0 notes in docs/design/gui_s0.md).
#
# Targets:
#   gpusolver_app        src/app: the C3' app core (JobModel, BrowserModel, hand math, palette, settings,
#                        commands, undo). Toolkit-free C++ over the gs::api facade; always built with the API,
#                        since it needs no Rust.
#   gpusolver_app_tests  its unit tests (tests/app; CTest gpusolver_app_tests) and the include-hygiene check
#                        (CTest gpusolver_app_include_check: src/app includes only std, gs::api and itself).
#   isolver_gui          the Slint application (apps/isolver): iSolver.app on macOS, isolver-gui on Linux.
#                        Only with GPUSOLVER_BUILD_GUI=ON, which fetches Slint and needs a Rust toolchain
#                        (cargo, rustc >= Slint's MSRV) and, on Linux, fontconfig and xkbcommon headers.
#
# Included from the top-level CMakeLists.txt after GpusolverAPI.

option(GPUSOLVER_BUILD_GUI "Build the Slint GUI (iSolver.app / isolver-gui); needs a Rust toolchain" OFF)

if(NOT GPUSOLVER_BUILD_API)
  if(GPUSOLVER_BUILD_GUI)
    message(FATAL_ERROR "GPUSOLVER_BUILD_GUI needs GPUSOLVER_BUILD_API=ON (the app core drives gs::api).")
  endif()
  return()
endif()

# ---------------------------------------------------------------------------------------------------------
# C3' app core
# ---------------------------------------------------------------------------------------------------------
add_library(gpusolver_app STATIC
  src/app/app_model.cpp
  src/app/browser_model.cpp
  src/app/cards.cpp
  src/app/commands.cpp
  src/app/errors.cpp
  src/app/file_io.cpp
  src/app/format.cpp
  src/app/grid_model.cpp
  src/app/hand_math.cpp
  src/app/job_model.cpp
  src/app/library.cpp
  src/app/line_view.cpp
  src/app/node_path.cpp
  src/app/palette.cpp
  src/app/paths.cpp
  src/app/pk_cards.cpp src/app/pk_combo.cpp src/app/pk_grid.cpp src/app/pk_line.cpp src/app/pk_range.cpp src/app/pk_samples.cpp  # S1 components (PokerUI port)
  src/app/query_worker.cpp
  src/app/recent_files.cpp
  src/app/settings.cpp
  src/app/solution_loader.cpp
  src/app/spot_document.cpp
  src/app/ui_state.cpp
  src/app/view_state.cpp
  src/app/workspace.cpp)
# Consumers include "app/....hpp" (PUBLIC src) and "gpusolver/api/....hpp" (through gpusolver_api).
target_include_directories(gpusolver_app PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_include_directories(gpusolver_app SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)  # vendored, MIT
target_link_libraries(gpusolver_app PUBLIC gpusolver_api PRIVATE gpusolver_options)
find_package(Threads REQUIRED)
target_link_libraries(gpusolver_app PUBLIC Threads::Threads)

if(GPUSOLVER_BUILD_TESTS)
  enable_testing()  # idempotent; the top level enables it too, after this file
  add_executable(gpusolver_app_tests
    tests/test_main.cpp
    tests/app/test_app_cards.cpp
    tests/app/test_app_commands.cpp
    tests/app/test_app_format.cpp
    tests/app/test_app_grid.cpp
    tests/app/test_app_job_model.cpp
    tests/app/test_app_browser_model.cpp
    tests/app/test_app_palette.cpp
    tests/app/test_app_pk_cards.cpp tests/app/test_app_pk_combo.cpp tests/app/test_app_pk_grid.cpp tests/app/test_app_pk_line.cpp tests/app/test_app_pk_range.cpp
    tests/app/test_app_settings.cpp
    tests/app/test_app_undo.cpp
    tests/app/test_app_node_path.cpp
    tests/app/test_app_documents.cpp
    tests/app/test_app_threads.cpp
    tests/app/test_app_workspace.cpp
    tests/app/test_app_app_model.cpp
    tests/app/fixtures.cpp)
  target_include_directories(gpusolver_app_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests ${PROJECT_SOURCE_DIR}/tests/app)
  target_include_directories(gpusolver_app_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
  target_link_libraries(gpusolver_app_tests PRIVATE gpusolver_app gpusolver_options)
  target_compile_definitions(gpusolver_app_tests PRIVATE GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
  add_test(NAME gpusolver_app_tests COMMAND gpusolver_app_tests)
  set_tests_properties(gpusolver_app_tests PROPERTIES TIMEOUT 120)
  add_test(NAME gpusolver_app_include_check
    COMMAND ${CMAKE_COMMAND} -DDIR=${PROJECT_SOURCE_DIR}/src/app -P ${PROJECT_SOURCE_DIR}/cmake/app_include_check.cmake)
endif()

if(NOT GPUSOLVER_BUILD_GUI)
  return()
endif()

# ---------------------------------------------------------------------------------------------------------
# Slint (C++ API) via FetchContent, pinned to a release tag. Static library: nothing to bundle or rpath.
# ---------------------------------------------------------------------------------------------------------
set(GPUSOLVER_SLINT_TAG "v1.19.1" CACHE STRING "Slint release tag (git) used for the GUI")
include(FetchContent)
FetchContent_Declare(Slint
  GIT_REPOSITORY https://github.com/slint-ui/slint.git
  GIT_TAG        ${GPUSOLVER_SLINT_TAG}  # v1.19.1 = 5d235f5fbf237c74d18c1c6af4dd1821fe46acd0
  GIT_SHALLOW    TRUE
  SOURCE_SUBDIR  api/cpp)
# Features: winit backend with FemtoVG (OpenGL) and the software renderer as the fallback (Slint's defaults);
# accessibility stays on. Off: the run-time interpreter, the tray icon and the testing backend (unused; less
# to build and, on Linux, fewer system libraries).
set(SLINT_FEATURE_INTERPRETER OFF CACHE BOOL "" FORCE)
set(SLINT_FEATURE_SYSTEM_TRAY OFF CACHE BOOL "" FORCE)
set(SLINT_FEATURE_TESTING     OFF CACHE BOOL "" FORCE)
set(_gs_saved_shared ${BUILD_SHARED_LIBS})
set(BUILD_SHARED_LIBS OFF)  # Slint's option() honours the normal variable (CMP0077); restored below
FetchContent_MakeAvailable(Slint)
set(BUILD_SHARED_LIBS ${_gs_saved_shared})

# ---------------------------------------------------------------------------------------------------------
# isolver_gui: apps/isolver (C10' components in ui/, adapters app core <-> Slint in *.cpp)
# ---------------------------------------------------------------------------------------------------------
add_executable(isolver_gui MACOSX_BUNDLE
  apps/isolver/main.cpp
  apps/isolver/adapters.cpp
  apps/isolver/controller.cpp
  apps/isolver/frame_probe.cpp
  apps/isolver/gate.cpp
  apps/isolver/png.cpp)
slint_target_sources(isolver_gui apps/isolver/ui/app.slint EDITION 1.19)
target_include_directories(isolver_gui PRIVATE ${PROJECT_SOURCE_DIR}/apps/isolver)
target_include_directories(isolver_gui SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)  # vendored, MIT
target_link_libraries(isolver_gui PRIVATE gpusolver_app Slint::Slint)
if(APPLE)
  # Static Slint: Corrosion reports only the empty crate's native libs, and Slint's CMake adds the
  # frameworks its Rust dependencies (winit, glutin, femtovg, skia, fontique) need on iOS only.
  foreach(_fw AppKit ApplicationServices Carbon CoreFoundation CoreGraphics CoreText CoreVideo Foundation
              IOKit IOSurface ImageIO Metal OpenGL QuartzCore Security SystemConfiguration UniformTypeIdentifiers)
    target_link_libraries(isolver_gui PRIVATE "-framework ${_fw}")
  endforeach()
  target_link_libraries(isolver_gui PRIVATE objc iconv)
elseif(UNIX)
  # Static Slint on Linux: fontique links fontconfig (the X11 / Wayland / GL libraries are dlopened).
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(GS_FONTCONFIG REQUIRED IMPORTED_TARGET fontconfig)
  target_link_libraries(isolver_gui PRIVATE PkgConfig::GS_FONTCONFIG ${CMAKE_DL_LIBS})
endif()
# Not gpusolver_options: Slint's headers (and the generated app.h) are not -Wpedantic clean.
target_compile_options(isolver_gui PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_compile_definitions(isolver_gui PRIVATE
  ISOLVER_VERSION="${PROJECT_VERSION}" GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
if(APPLE)
  set_target_properties(isolver_gui PROPERTIES
    OUTPUT_NAME iSolver
    MACOSX_BUNDLE_BUNDLE_NAME iSolver
    MACOSX_BUNDLE_GUI_IDENTIFIER dev.gpusolver.isolver
    MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION}
    MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION}
    MACOSX_BUNDLE_INFO_PLIST ${PROJECT_SOURCE_DIR}/apps/isolver/Info.plist.in)
else()
  set_target_properties(isolver_gui PROPERTIES OUTPUT_NAME isolver-gui)
endif()
# The prototype solves the S3 spot of schemas/examples by default.
message(STATUS "isolver_gui: Slint ${GPUSOLVER_SLINT_TAG} (static library)")
include(${PROJECT_SOURCE_DIR}/cmake/IsolverComponents.cmake)  # S1 components: gallery + input tests
