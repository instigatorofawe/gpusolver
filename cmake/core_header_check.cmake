# CTest script: the shared core libraries (gs_platform, gs_poker) stay independent of the heads-up engine
# (docs/design/preflop_scope.md §7.1, docs/design/mc1.md). For one library:
#   * every header in HEADERS compiles alone (-fsyntax-only -Werror) and every source in SOURCES compiles
#     (-fsyntax-only), each once with the GPUSOLVER_HAS_* build definitions at 0 and once at 1;
#   * the include closure of each of them holds only system headers and the gpusolver headers in ALLOWED (the
#     library's own and those of the libraries below it): any other file of the checkout (an HU header, a
#     private header under src/, a test stub) and any third-party or GPU header (Eigen, OMPEval, Metal,
#     Foundation, Objective-C, CUDA, any macOS framework) is an error;
#   * the #include lines of SOURCES and SCAN_SOURCES, comments removed, are checked as text too (allowlist):
#     a quoted include must name a header in ALLOWED, an angle include must not name a gpusolver header
#     outside ALLOWED or a third-party / GPU header, a computed include is an error. SCAN_SOURCES are those
#     that do not compile on this host (the other OS's platform file); CI compiles each on its own host.
# ALLOWED, HEADERS, SOURCES, SCAN_SOURCES, SOURCE_THIRD_PARTY and EXTRA_INCLUDE_DIR are '|'-separated (CTest
# splits ';'). ALLOWED and HEADERS are paths relative to INCLUDE_DIR ("gpusolver/cards.hpp"); sources are
# absolute paths.
# SOURCE_THIRD_PARTY: top-level include directories a library's *sources* may use (e.g. "omp" once gs_poker's
# hand evaluator wraps OMPEval, mc1.md decision 4; "json", the vendored third_party/json, for MC3's rule
# compiler); headers never may. Its include directory goes in EXTRA_INCLUDE_DIR.
# Usage: cmake -DCXX=<compiler> -DINCLUDE_DIR=<repo>/include -DLIB=<name> -DALLOWED=a|b -DHEADERS=a|b
#              [-DSOURCES=a|b] [-DSCAN_SOURCES=a|b] [-DSOURCE_THIRD_PARTY=omp|...] [-DSOURCE_DIR=<repo>]
#              [-DEXTRA_INCLUDE_DIR=a|b] -P core_header_check.cmake
# A header outside INCLUDE_DIR (the negative fixtures in tests/core_header_check) may be given by absolute path.
# Paths in the closure are matched relative to SOURCE_DIR (default INCLUDE_DIR/..), never on the checkout's
# own location, as in api_header_check.cmake.
cmake_minimum_required(VERSION 3.24)  # script mode: IN_LIST (CMP0057) and today's policies on any CMake
if(NOT SOURCE_DIR)
  get_filename_component(SOURCE_DIR "${INCLUDE_DIR}/.." ABSOLUTE)
endif()
get_filename_component(_inc_abs "${INCLUDE_DIR}" ABSOLUTE)
get_filename_component(_src_abs "${SOURCE_DIR}" ABSOLUTE)
foreach(_v ALLOWED HEADERS SOURCES SCAN_SOURCES SOURCE_THIRD_PARTY EXTRA_INCLUDE_DIR)
  string(REPLACE "|" ";" _${_v} "${${_v}}")
endforeach()
set(_includes -I ${INCLUDE_DIR})
foreach(_d IN LISTS _EXTRA_INCLUDE_DIR)
  list(APPEND _includes -I ${_d})
endforeach()
# The build defines each GPUSOLVER_HAS_* to 0 or 1 (CMakeLists.txt, gs_platform); check both branches.
set(_configs "0" "1")
set(_tp_dirs "[Ee]igen3?|omp|[Oo][Mm][Pp][Ee]val[^/]*|Metal|MetalPerformanceShaders|Foundation|objc|cuda[^/]*")
set(_tp_files "OMPEval|HandEvaluator|cuda_runtime[^/]*")
set(_third_party "/(${_tp_dirs})/|\\.framework/")  # any macOS framework, by its SDK path
set(_third_party_file "/(${_tp_files})\\.h$")
set(_source_tp "")
if(_SOURCE_THIRD_PARTY)
  list(JOIN _SOURCE_THIRD_PARTY "|" _alt)
  set(_source_tp "/(${_alt})/")
endif()

# The path relative to DIR ("x/y.hpp") if PATH lies inside DIR, else "".
function(_gs_relative_inside path dir out)
  set(${out} "" PARENT_SCOPE)
  if(NOT IS_ABSOLUTE "${path}")
    return()
  endif()
  get_filename_component(_abs "${path}" ABSOLUTE)  # collapses ".." lexically
  file(RELATIVE_PATH _r "${dir}" "${_abs}")
  if(NOT _r STREQUAL "" AND NOT _r MATCHES "^\\.\\./" AND NOT IS_ABSOLUTE "${_r}")
    set(${out} "${_r}" PARENT_SCOPE)
  endif()
endfunction()

set(_errors "")

# Compile FILE (KIND: header or source) once per configuration and check its include closure (-H).
function(_gs_check_closure file what kind)
  set(_errs "")
  foreach(_cfg IN LISTS _configs)
    set(_defs -DGPUSOLVER_HAS_METAL=${_cfg} -DGPUSOLVER_HAS_CUDA=${_cfg} -DGPUSOLVER_HAS_ACCELERATE=${_cfg})
    if(kind STREQUAL "header")
      set(_flags -x c++-header -Wall -Wextra -Wpedantic -Werror)
    else()
      set(_flags -x c++)  # warnings are the real build's business; here only the closure counts
    endif()
    execute_process(
      COMMAND ${CXX} -std=c++20 ${_flags} -fsyntax-only -H ${_defs} ${_includes} ${file}
      RESULT_VARIABLE rc
      OUTPUT_VARIABLE out
      ERROR_VARIABLE err)
    # The closure first: a file that includes an engine header should be reported as such even if that
    # engine header does not compile alone.
    string(REPLACE "\n" ";" _lines "${err}")
    foreach(_line IN LISTS _lines)
      if(NOT _line MATCHES "^\\.+ ")
        continue()
      endif()
      string(REGEX REPLACE "^\\.+ " "" _path "${_line}")
      file(TO_CMAKE_PATH "${_path}" _path)
      _gs_relative_inside("${_path}" "${_src_abs}" _in_repo)
      set(_rel "${_path}")
      if(NOT _in_repo STREQUAL "")
        set(_rel "/${_in_repo}")
      endif()
      if(_rel MATCHES "${_third_party}" OR _rel MATCHES "${_third_party_file}")
        if(kind STREQUAL "source" AND NOT _source_tp STREQUAL "" AND _rel MATCHES "${_source_tp}")
          continue()  # allowed in this library's sources (SOURCE_THIRD_PARTY), with its own closure
        endif()
        list(APPEND _errs "${LIB}: ${what} includes a third-party or GPU header: ${_path}")
        continue()
      endif()
      _gs_relative_inside("${_path}" "${_inc_abs}" _name)
      if(NOT _name STREQUAL "")
        if(NOT _name IN_LIST _ALLOWED)
          list(APPEND _errs "${LIB}: ${what} includes a header outside ${LIB} and its dependencies: ${_name}")
        endif()
      elseif(kind STREQUAL "source" AND NOT _source_tp STREQUAL "" AND _rel MATCHES "^/third_party/[^/]+/"
             AND _rel MATCHES "${_source_tp}")
        # A library vendored under third_party/ (e.g. json for nlohmann) that SOURCE_THIRD_PARTY allows in this
        # library's sources (MC3's JSON front end); never in headers.
      elseif(NOT _in_repo STREQUAL "")
        list(APPEND _errs "${LIB}: ${what} includes a repository file outside include/: ${_rel}")
      elseif(_rel MATCHES "/gpusolver/")
        list(APPEND _errs "${LIB}: ${what} includes a gpusolver header outside ${INCLUDE_DIR}: ${_path}")
      endif()
    endforeach()
    if(NOT rc EQUAL 0)
      list(APPEND _errs "${LIB}: ${what} does not compile (GPUSOLVER_HAS_*=${_cfg}):\n${err}")
    endif()
  endforeach()
  list(REMOVE_DUPLICATES _errs)
  set(_errors ${_errors} ${_errs} PARENT_SCOPE)
endfunction()

# Remove // and /* */ comments from TEXT (string and character literals are not parsed: good enough for
# #include lines, and every scanned source is also compiled on its own host).
function(_gs_strip_comments text out)
  set(_rest "${text}")
  set(_kept "")
  while(TRUE)
    string(FIND "${_rest}" "//" _p1)
    string(FIND "${_rest}" "/*" _p2)
    if(_p1 EQUAL -1 AND _p2 EQUAL -1)
      string(APPEND _kept "${_rest}")
      break()
    endif()
    if(_p2 EQUAL -1 OR (NOT _p1 EQUAL -1 AND _p1 LESS _p2))
      string(SUBSTRING "${_rest}" 0 ${_p1} _head)
      string(APPEND _kept "${_head}")
      string(SUBSTRING "${_rest}" ${_p1} -1 _rest)
      string(FIND "${_rest}" "\n" _nl)
      if(_nl EQUAL -1)
        break()
      endif()
      string(SUBSTRING "${_rest}" ${_nl} -1 _rest)  # keep the newline
    else()
      string(SUBSTRING "${_rest}" 0 ${_p2} _head)
      string(APPEND _kept "${_head} ")
      math(EXPR _after "${_p2} + 2")
      string(SUBSTRING "${_rest}" ${_after} -1 _rest)
      string(FIND "${_rest}" "*/" _end)
      if(_end EQUAL -1)
        break()  # unterminated comment: the compiler rejects the file anyway
      endif()
      math(EXPR _after "${_end} + 2")
      string(SUBSTRING "${_rest}" ${_after} -1 _rest)
    endif()
  endwhile()
  set(${out} "${_kept}" PARENT_SCOPE)
endfunction()

# Text scan of a source's #include lines (allowlist).
function(_gs_scan_source file)
  set(_errs "")
  file(READ "${file}" _text)
  _gs_strip_comments("${_text}" _text)
  # One list element per line; ';', '[' and ']' would confuse CMake's list handling, and no include needs them.
  string(REGEX REPLACE "[];[]" " " _text "${_text}")
  string(REPLACE "\n" ";" _lines "${_text}")
  foreach(_l IN LISTS _lines)
    if(NOT _l MATCHES "^[ \t]*#[ \t]*include")
      continue()
    endif()
    string(REGEX REPLACE "^[ \t]*#[ \t]*include[ \t]*" "" _inc "${_l}")
    string(STRIP "${_inc}" _inc)
    if(_inc MATCHES "^\"([^\"]+)\"$")
      set(_name "${CMAKE_MATCH_1}")
      set(_quoted TRUE)
    elseif(_inc MATCHES "^<([^>]+)>$")
      set(_name "${CMAKE_MATCH_1}")
      set(_quoted FALSE)
    else()
      list(APPEND _errs "${LIB}: ${file} has an include the check cannot read: ${_inc}")
      continue()
    endif()
    if(_name IN_LIST _ALLOWED)
      continue()
    endif()
    if("/${_name}" MATCHES "^/(${_tp_dirs})/" OR "/${_name}" MATCHES "^/(${_tp_files})\\.h$")
      if(NOT _source_tp STREQUAL "" AND "/${_name}" MATCHES "^${_source_tp}")
        continue()
      endif()
      list(APPEND _errs "${LIB}: ${file} includes a third-party or GPU header: ${_name}")
    elseif(_quoted OR _name MATCHES "^gpusolver/")
      list(APPEND _errs "${LIB}: ${file} includes a header outside ${LIB} and its dependencies: ${_name}")
    endif()
    # Any other <...> include is a system header; the compiled closure confirms it on the host.
  endforeach()
  set(_errors ${_errors} ${_errs} PARENT_SCOPE)
endfunction()

foreach(_h IN LISTS _HEADERS)
  if(IS_ABSOLUTE "${_h}")
    set(_file "${_h}")
  else()
    set(_file "${INCLUDE_DIR}/${_h}")
  endif()
  _gs_check_closure("${_file}" "${_h}" header)
endforeach()
foreach(_s IN LISTS _SOURCES)
  _gs_scan_source("${_s}")
  _gs_check_closure("${_s}" "${_s}" source)
endforeach()
foreach(_s IN LISTS _SCAN_SOURCES)
  _gs_scan_source("${_s}")
endforeach()

if(_errors)
  list(JOIN _errors "\n" _msg)
  message(FATAL_ERROR "${_msg}")
endif()
list(LENGTH _HEADERS _nh)
list(LENGTH _SOURCES _ns)
list(LENGTH _SCAN_SOURCES _nscan)
message(STATUS "${LIB}: ${_nh} headers and ${_ns} sources compiled, ${_nscan} more sources scanned: ok")
