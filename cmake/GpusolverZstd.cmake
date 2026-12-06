# zstd (BSD) for gs.sol/1 sections (docs/design/gsol_format.md). Target: gpusolver_zstd (static).
# Uses an installed static libzstd (e.g. Homebrew) when present, otherwise fetches and builds the pinned
# release. Byte-identical gs.sol output across writers needs the same zstd release (gsol_format.md §5).
if(TARGET gpusolver_zstd)
  return()
endif()
set(GPUSOLVER_ZSTD_VERSION "1.5.7" CACHE STRING "zstd release fetched when no installed static libzstd is found")
find_path(GPUSOLVER_ZSTD_INCLUDE zstd.h HINTS /opt/homebrew/include /usr/local/include)
find_library(GPUSOLVER_ZSTD_STATIC NAMES libzstd.a HINTS /opt/homebrew/lib /usr/local/lib)
add_library(gpusolver_zstd INTERFACE)
if(GPUSOLVER_ZSTD_INCLUDE AND GPUSOLVER_ZSTD_STATIC)
  target_include_directories(gpusolver_zstd SYSTEM INTERFACE ${GPUSOLVER_ZSTD_INCLUDE})
  target_link_libraries(gpusolver_zstd INTERFACE ${GPUSOLVER_ZSTD_STATIC})
  message(STATUS "zstd: ${GPUSOLVER_ZSTD_STATIC}")
else()
  include(FetchContent)
  FetchContent_Declare(zstd
    URL https://github.com/facebook/zstd/releases/download/v${GPUSOLVER_ZSTD_VERSION}/zstd-${GPUSOLVER_ZSTD_VERSION}.tar.gz
    SOURCE_SUBDIR build/cmake)
  set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
  set(ZSTD_BUILD_SHARED OFF CACHE BOOL "" FORCE)
  set(ZSTD_BUILD_STATIC ON CACHE BOOL "" FORCE)
  set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(zstd)
  target_link_libraries(gpusolver_zstd INTERFACE libzstd_static)
  target_include_directories(gpusolver_zstd SYSTEM INTERFACE ${zstd_SOURCE_DIR}/lib)
  message(STATUS "zstd: fetched ${GPUSOLVER_ZSTD_VERSION}")
endif()
