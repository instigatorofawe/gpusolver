# CTest script: the shared core libraries (gs_platform, gs_poker) stay independent of the heads-up engine
# (docs/design/preflop_scope.md §7.1, docs/design/mc1.md). For one library:
#   * every header in HEADERS compiles alone (-fsyntax-only) and its include closure holds only system headers
#     and the gpusolver headers in ALLOWED (the library's own and those of the libraries below it);
#   * every #include "gpusolver/..." in SOURCES names a header in ALLOWED;
#   * neither pulls in a third-party or GPU header (Eigen, OMPEval, Metal, Foundation, Objective-C, CUDA).
# ALLOWED, HEADERS and SOURCES are '|'-separated (CTest splits ';'). ALLOWED and HEADERS are paths relative
# to INCLUDE_DIR ("gpusolver/cards.hpp"); SOURCES are absolute paths.
# Usage: cmake -DCXX=<compiler> -DINCLUDE_DIR=<repo>/include -DLIB=<name> -DALLOWED=a|b -DHEADERS=a|b
#              [-DSOURCES=a|b] [-DSOURCE_DIR=<repo>] [-DEXTRA_INCLUDE_DIR=<dir>] -P core_header_check.cmake
# A header outside INCLUDE_DIR (the negative fixtures in tests/core_header_check) may be given by absolute path.
# Paths in the closure are matched relative to SOURCE_DIR (default INCLUDE_DIR/..), never on the checkout's
# own location, as in api_header_check.cmake.
cmake_minimum_required(VERSION 3.24)  # script mode: IN_LIST (CMP0057) and today's policies on any CMake
if(NOT SOURCE_DIR)
  get_filename_component(SOURCE_DIR "${INCLUDE_DIR}/.." ABSOLUTE)
endif()
get_filename_component(_inc_abs "${INCLUDE_DIR}" ABSOLUTE)
string(REPLACE "|" ";" _allowed "${ALLOWED}")
string(REPLACE "|" ";" _headers "${HEADERS}")
string(REPLACE "|" ";" _sources "${SOURCES}")
set(_extra "")
if(EXTRA_INCLUDE_DIR)
  set(_extra -I ${EXTRA_INCLUDE_DIR})
endif()
set(_third_party "/([Ee]igen3?|omp|[Oo][Mm][Pp][Ee]val[^/]*|Metal|MetalPerformanceShaders|Foundation|objc|cuda[^/]*)/")
set(_third_party_file "/(OMPEval|HandEvaluator|cuda_runtime[^/]*)\\.h$")

# "gpusolver/x.hpp" if PATH is a header under INCLUDE_DIR, else "".
function(_gs_include_name path out)
  set(${out} "" PARENT_SCOPE)
  if(NOT IS_ABSOLUTE "${path}")
    return()
  endif()
  get_filename_component(_abs "${path}" ABSOLUTE)
  file(RELATIVE_PATH _r "${_inc_abs}" "${_abs}")
  if(NOT _r MATCHES "^\\.\\./" AND NOT IS_ABSOLUTE "${_r}")
    set(${out} "${_r}" PARENT_SCOPE)
  endif()
endfunction()

set(_errors "")
foreach(_h IN LISTS _headers)
  if(IS_ABSOLUTE "${_h}")
    set(_file "${_h}")
  else()
    set(_file "${INCLUDE_DIR}/${_h}")
  endif()
  execute_process(
    COMMAND ${CXX} -std=c++20 -x c++-header -fsyntax-only -H -Wall -Wextra -Wpedantic -Werror -I ${INCLUDE_DIR}
            ${_extra} ${_file}
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err)
  # The closure first: a header that includes an engine header should be reported as such even if that
  # engine header does not compile alone.
  string(REPLACE "\n" ";" _lines "${err}")
  foreach(_line IN LISTS _lines)
    if(NOT _line MATCHES "^\\.+ ")
      continue()
    endif()
    string(REGEX REPLACE "^\\.+ " "" _path "${_line}")
    file(TO_CMAKE_PATH "${_path}" _path)
    set(_rel "${_path}")
    if(IS_ABSOLUTE "${_path}")
      get_filename_component(_abs "${_path}" ABSOLUTE)
      file(RELATIVE_PATH _r "${SOURCE_DIR}" "${_abs}")
      if(NOT _r MATCHES "^\\.\\./" AND NOT IS_ABSOLUTE "${_r}")
        set(_rel "/${_r}")
      endif()
    endif()
    if(_rel MATCHES "${_third_party}" OR _rel MATCHES "${_third_party_file}")
      list(APPEND _errors "${LIB}: ${_h} includes a third-party or GPU header: ${_path}")
      continue()
    endif()
    _gs_include_name("${_path}" _name)
    if(_name STREQUAL "" AND _rel MATCHES "/gpusolver/")
      list(APPEND _errors "${LIB}: ${_h} includes a gpusolver header outside ${INCLUDE_DIR}: ${_path}")
    elseif(NOT _name STREQUAL "" AND NOT _name IN_LIST _allowed)
      list(APPEND _errors "${LIB}: ${_h} includes a header outside ${LIB} and its dependencies: ${_name}")
    endif()
  endforeach()
  if(NOT rc EQUAL 0)
    list(APPEND _errors "${LIB}: ${_h} does not compile alone:\n${err}")
  endif()
endforeach()

foreach(_s IN LISTS _sources)
  file(STRINGS "${_s}" _incs REGEX "^[ \t]*#[ \t]*include")
  foreach(_l IN LISTS _incs)
    string(REGEX REPLACE "^[ \t]*#[ \t]*include[ \t]*" "" _inc "${_l}")
    string(REGEX REPLACE "[ \t]*//.*$" "" _inc "${_inc}")
    if(_inc MATCHES "^[\"<]gpusolver/(.+)[\">]$")
      string(REGEX REPLACE "^[\"<](.+)[\">]$" "\\1" _name "${_inc}")
      if(NOT _name IN_LIST _allowed)
        list(APPEND _errors "${LIB}: ${_s} includes a header outside ${LIB} and its dependencies: ${_name}")
      endif()
    elseif(_inc MATCHES "^[\"<]/?([Ee]igen3?|omp|Metal|MetalPerformanceShaders|Foundation|objc|cuda[^/]*)/"
           OR _inc MATCHES "^[\"<](OMPEval|HandEvaluator|cuda_runtime[^/]*)\\.h[\">]$")
      list(APPEND _errors "${LIB}: ${_s} includes a third-party or GPU header: ${_inc}")
    endif()
  endforeach()
endforeach()

if(_errors)
  list(JOIN _errors "\n" _msg)
  message(FATAL_ERROR "${_msg}")
endif()
list(LENGTH _headers _nh)
list(LENGTH _sources _ns)
message(STATUS "${LIB}: ${_nh} headers, ${_ns} sources ok")
