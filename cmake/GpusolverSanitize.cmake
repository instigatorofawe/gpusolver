# Sanitizer builds (docs/design/health1.md "Sanitizers").
#
#   -DGPUSOLVER_SANITIZE=address,undefined   AddressSanitizer + UndefinedBehaviorSanitizer
#   -DGPUSOLVER_SANITIZE=thread              ThreadSanitizer
#   (also: address, undefined alone; empty = off, the default)
#
# The flags go on every C, C++ and Objective-C++ compile and link of the build, third-party code included
# (OMPEval, zstd, SQLite, Eigen): ASan's container-overflow checks and TSan's happens-before tracking need the
# whole program instrumented, or they report false positives across the boundary. What is not instrumented:
#   - CUDA device and host code (nvcc; CMAKE_CUDA_FLAGS is untouched). GPUSOLVER_ENABLE_CUDA is refused.
#   - Metal shaders (compiled by `xcrun metal`, not through these flags). The .mm host code is instrumented.
#   - The Slint GUI (GPUSOLVER_BUILD_GUI is refused): its Rust crates would need a nightly -Zsanitizer build;
#     the app core it drives (src/app, gpusolver_app_tests) is instrumented and tested without it.
# Runtime options (halt on the first UBSan report, TSan suppressions) come from the environment; the
# *-asan / *-tsan test presets in CMakePresets.json set them.

set(GPUSOLVER_SANITIZE "" CACHE STRING
  "Sanitizers to build with: '' (off), 'address,undefined', 'address', 'undefined' or 'thread'")
set_property(CACHE GPUSOLVER_SANITIZE PROPERTY STRINGS "" "address,undefined" "address" "undefined" "thread")

if(GPUSOLVER_SANITIZE STREQUAL "")
  return()
endif()

set(_gs_san_known "address,undefined" "undefined,address" "address" "undefined" "thread")
if(NOT GPUSOLVER_SANITIZE IN_LIST _gs_san_known)
  message(FATAL_ERROR "GPUSOLVER_SANITIZE='${GPUSOLVER_SANITIZE}': expected one of "
                      "'address,undefined', 'address', 'undefined', 'thread' (TSan cannot be combined with ASan).")
endif()
if(GPUSOLVER_ENABLE_CUDA)
  message(FATAL_ERROR "GPUSOLVER_SANITIZE does not support GPUSOLVER_ENABLE_CUDA (nvcc-compiled code is not "
                      "instrumented; docs/design/health1.md).")
endif()
if(GPUSOLVER_BUILD_GUI)
  message(FATAL_ERROR "GPUSOLVER_SANITIZE does not support GPUSOLVER_BUILD_GUI (the Slint Rust crates are not "
                      "instrumented; the app core is tested without the GUI; docs/design/health1.md).")
endif()

set(_gs_san_flags -fsanitize=${GPUSOLVER_SANITIZE} -fno-omit-frame-pointer -g)
if(GPUSOLVER_SANITIZE MATCHES "undefined")
  # A UBSan report fails the test: the process aborts at the first one, whatever UBSAN_OPTIONS says.
  list(APPEND _gs_san_flags -fno-sanitize-recover=undefined)
endif()

add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX,OBJCXX>:${_gs_san_flags}>")
add_link_options(-fsanitize=${GPUSOLVER_SANITIZE})
if(GPUSOLVER_SANITIZE STREQUAL "thread" AND NOT APPLE)
  # The test binaries replace operator new / delete (tests/alloc_counter.cpp). Clang links the static TSan
  # runtime as a whole archive, whose own operators then clash with them ("multiple definition"); the shared
  # runtime is interposed instead, like the macOS one. Its directory goes into the binaries' run path.
  execute_process(COMMAND ${CMAKE_CXX_COMPILER} --print-runtime-dir
                  OUTPUT_VARIABLE _gs_san_rt_dir OUTPUT_STRIP_TRAILING_WHITESPACE)
  add_link_options(-shared-libsan "-Wl,-rpath,${_gs_san_rt_dir}")
endif()
message(STATUS "Sanitizers: ${GPUSOLVER_SANITIZE}")
