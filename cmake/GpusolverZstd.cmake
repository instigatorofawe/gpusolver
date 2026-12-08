# zstd (BSD) for gs.sol/2 sections (docs/design/gsol_format.md §4.4). Target: gpusolver_zstd (static).
# Always the pinned release, fetched and SHA-256 checked, never a system libzstd: compressed gs.sol chunks are
# byte-identical only with the same zstd release, and the byte-for-byte writer tests (E7a's zstd golden) must
# not depend on the developer's Homebrew version. Upgrading zstd is a deliberate change that regenerates the
# compressed goldens. Offline builds: -DFETCHCONTENT_SOURCE_DIR_ZSTD=<unpacked zstd-1.5.7 source>.
# The library is EXCLUDE_FROM_ALL: it is built only when a target links gpusolver_zstd.
if(TARGET gpusolver_zstd)
  return()
endif()
set(GPUSOLVER_ZSTD_VERSION "1.5.7")
set(GPUSOLVER_ZSTD_SHA256 "eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3")
include(FetchContent)
FetchContent_Declare(zstd
  URL https://github.com/facebook/zstd/releases/download/v${GPUSOLVER_ZSTD_VERSION}/zstd-${GPUSOLVER_ZSTD_VERSION}.tar.gz
  URL_HASH SHA256=${GPUSOLVER_ZSTD_SHA256}
  SOURCE_SUBDIR build/cmake
  EXCLUDE_FROM_ALL)
set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ZSTD_LEGACY_SUPPORT OFF CACHE BOOL "" FORCE)
set(ZSTD_MULTITHREAD_SUPPORT OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(zstd)
add_library(gpusolver_zstd INTERFACE)
target_link_libraries(gpusolver_zstd INTERFACE libzstd_static)
target_include_directories(gpusolver_zstd SYSTEM INTERFACE ${zstd_SOURCE_DIR}/lib)
target_compile_definitions(gpusolver_zstd INTERFACE GPUSOLVER_ZSTD_PINNED_VERSION=10507)
message(STATUS "zstd: pinned ${GPUSOLVER_ZSTD_VERSION} (fetched)")
