# CTest script: compiles one gs::api header alone (-fsyntax-only) and checks its include closure.
# Allowed: system / SDK headers, <swift/bridging>, and include/gpusolver/api/*. Forbidden: any other
# gpusolver header, Eigen, OMPEval, Metal, Objective-C (gui.md §3.3 rule 2).
# Usage: cmake -DCXX=<compiler> -DINCLUDE_DIR=<repo>/include -DHEADER=<header>
#              [-DSOURCE_DIR=<repo>] [-DEXTRA_INCLUDE_DIR=<dir>] -P api_header_check.cmake
#
# The patterns match path components of the included file, never the checkout's own location: a header inside
# the source tree (SOURCE_DIR, default INCLUDE_DIR/..) is matched on its path relative to it, so a worktree
# such as .worktrees/s1-comp/ no longer looks like OMPEval's omp/ directory. Every pattern starts at a '/'.
# CTest gpusolver_api_header_check_negative_* run this on fixtures that must fail (tests/api_header_check).
if(NOT SOURCE_DIR)
  get_filename_component(SOURCE_DIR "${INCLUDE_DIR}/.." ABSOLUTE)
endif()
set(_extra "")
if(EXTRA_INCLUDE_DIR)
  set(_extra -I ${EXTRA_INCLUDE_DIR})
endif()
execute_process(
  COMMAND ${CXX} -std=c++20 -x c++-header -fsyntax-only -H -Wall -Wextra -Wpedantic -Werror -I ${INCLUDE_DIR} ${_extra}
          ${HEADER}
  RESULT_VARIABLE rc
  OUTPUT_VARIABLE out
  ERROR_VARIABLE err)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "${HEADER} does not compile alone:\n${err}")
endif()
string(REPLACE "\n" ";" lines "${err}")
foreach(line IN LISTS lines)
  if(NOT line MATCHES "^\\.+ ")
    continue()
  endif()
  string(REGEX REPLACE "^\\.+ " "" path "${line}")
  file(TO_CMAKE_PATH "${path}" path)
  # Inside the source tree: "/" + the path relative to it (e.g. "/include/gpusolver/api/types.hpp",
  # "/build/_deps/ompeval-src/omp/HandEvaluator.h"); elsewhere (system, SDK, an outside build dir): as is.
  set(rel "${path}")
  if(IS_ABSOLUTE "${path}")
    get_filename_component(_abs "${path}" ABSOLUTE)
    file(RELATIVE_PATH _r "${SOURCE_DIR}" "${_abs}")
    if(NOT _r MATCHES "^\\.\\./" AND NOT IS_ABSOLUTE "${_r}")
      set(rel "/${_r}")
    endif()
  endif()
  if(rel MATCHES "/gpusolver/" AND NOT rel MATCHES "/gpusolver/api/")
    message(FATAL_ERROR "${HEADER} includes an engine header: ${path}")
  endif()
  if(rel MATCHES "/([Ee]igen3?|omp|[Oo][Mm][Pp][Ee]val[^/]*|Metal|Foundation|objc)/" OR rel MATCHES "/(OMPEval|HandEvaluator)\\.h$")
    message(FATAL_ERROR "${HEADER} includes a forbidden header: ${path}")
  endif()
endforeach()
message(STATUS "${HEADER}: ok")
