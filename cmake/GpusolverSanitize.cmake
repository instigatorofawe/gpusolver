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
# *-asan / *-tsan test presets in CMakePresets.json set them. Every ctest TIMEOUT property is multiplied by the
# sanitizer's slowdown factor at the end of the configure step (gs_sanitizer_scale_timeouts below), so a test's
# own limit, which ctest --timeout does not override, never kills a slow but correct sanitized run.

set(GPUSOLVER_SANITIZE "" CACHE STRING
  "Sanitizers to build with: '' (off), 'address,undefined', 'address', 'undefined' or 'thread'")
set_property(CACHE GPUSOLVER_SANITIZE PROPERTY STRINGS "" "address,undefined" "address" "undefined" "thread")

# gs_add_suite_test(<target> [SHARDS <n>]): the ctest entry of a self-registering test binary (tests/test_main.cpp).
# In an ASan / UBSan build, where the large binaries outgrew one entry's time limit (gpusolver_tests 5,053 s and
# gpusolver_mccfr_tests 4,640 s in the nightly full run, 2026-12-12), it is <n> entries <target>_shard<i>of<n>
# (default 4), each running every n-th case (`--shard i/n`), which ctest -j can also run side by side.
# gpusolver_mccfr_tests uses 6: its slowest of four shards reached 3,088 s of the 3,600 s limit on 2026-12-19 and
# timed out once on a slower runner.
function(gs_add_suite_test target)
  cmake_parse_arguments(PARSE_ARGV 1 _gs "" "SHARDS" "")
  if(NOT _gs_SHARDS)
    set(_gs_SHARDS 4)
  endif()
  if(GPUSOLVER_SANITIZE MATCHES "address|undefined")
    math(EXPR _last "${_gs_SHARDS} - 1")
    foreach(i RANGE 0 ${_last})
      add_test(NAME ${target}_shard${i}of${_gs_SHARDS} COMMAND ${target} --shard ${i}/${_gs_SHARDS})
    endforeach()
  else()
    add_test(NAME ${target} COMMAND ${target})
  endif()
endfunction()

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
# ctest TIMEOUT factor: the same as the test presets' GPUSOLVER_TEST_TIME_SCALE (ASan / UBSan 4, TSan 10).
if(GPUSOLVER_SANITIZE STREQUAL "thread")
  set(GPUSOLVER_SANITIZE_TIMEOUT_FACTOR 10)
else()
  set(GPUSOLVER_SANITIZE_TIMEOUT_FACTOR 4)
endif()

# Multiplies the TIMEOUT property of every test in `dir` and its subdirectories by the factor. Deferred to the end
# of the top-level directory, so it sees every test, those added later included; needs CMake 3.28 for
# get_test_property / set_tests_properties on another directory's tests (sanitizer builds only).
function(gs_sanitizer_scale_timeouts dir)
  get_property(_tests DIRECTORY "${dir}" PROPERTY TESTS)
  foreach(_t IN LISTS _tests)
    get_test_property(${_t} TIMEOUT DIRECTORY "${dir}" _limit)
    if(_limit)
      math(EXPR _scaled "${_limit} * ${GPUSOLVER_SANITIZE_TIMEOUT_FACTOR}")
      set_tests_properties(${_t} DIRECTORY "${dir}" PROPERTIES TIMEOUT ${_scaled})
    endif()
  endforeach()
  get_property(_subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
  foreach(_d IN LISTS _subdirs)
    gs_sanitizer_scale_timeouts("${_d}")
  endforeach()
endfunction()
if(CMAKE_VERSION VERSION_LESS 3.28)
  message(FATAL_ERROR "GPUSOLVER_SANITIZE needs CMake >= 3.28 (scaling the tests' TIMEOUT properties).")
endif()
cmake_language(DEFER DIRECTORY "${PROJECT_SOURCE_DIR}" CALL gs_sanitizer_scale_timeouts "${PROJECT_SOURCE_DIR}")
message(STATUS "Sanitizers: ${GPUSOLVER_SANITIZE} (test TIMEOUT properties x${GPUSOLVER_SANITIZE_TIMEOUT_FACTOR})")
