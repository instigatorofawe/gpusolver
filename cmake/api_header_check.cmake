# CTest script: compiles one gs::api header alone (-fsyntax-only) and checks its include closure.
# Allowed: system / SDK headers, <swift/bridging>, and include/gpusolver/api/*. Forbidden: any other
# gpusolver header, Eigen, OMPEval, Metal, Objective-C (gui.md §3.3 rule 2).
# Usage: cmake -DCXX=<compiler> -DINCLUDE_DIR=<repo>/include -DHEADER=<header> -P api_header_check.cmake
execute_process(
  COMMAND ${CXX} -std=c++20 -x c++-header -fsyntax-only -H -Wall -Wextra -Wpedantic -Werror -I ${INCLUDE_DIR} ${HEADER}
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
  if(path MATCHES "/gpusolver/" AND NOT path MATCHES "/gpusolver/api/")
    message(FATAL_ERROR "${HEADER} includes an engine header: ${path}")
  endif()
  if(path MATCHES "[Ee]igen|omp/|OMPEval|Metal/|Foundation/|objc/")
    message(FATAL_ERROR "${HEADER} includes a forbidden header: ${path}")
  endif()
endforeach()
message(STATUS "${HEADER}: ok")
