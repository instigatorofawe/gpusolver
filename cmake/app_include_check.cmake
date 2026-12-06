# CTest gpusolver_app_include_check: the C3' app core (src/app) is toolkit-free C++ over the gs::api facade
# (docs/design/gui.md R3.3). Every #include in src/app must be a standard header (<...> without a slash or
# extension, or <c...>), "gpusolver/api/..." or "app/...". The vendored JSON reader is allowed in .cpp files
# only (never in a header). Usage: cmake -DDIR=<src/app> -P app_include_check.cmake
file(GLOB _files "${DIR}/*.hpp" "${DIR}/*.cpp")
set(_bad "")
foreach(_f IN LISTS _files)
  file(STRINGS "${_f}" _lines REGEX "^[ \t]*#[ \t]*include")
  foreach(_l IN LISTS _lines)
    string(REGEX REPLACE "^[ \t]*#[ \t]*include[ \t]*" "" _inc "${_l}")
    string(REGEX REPLACE "[ \t]*//.*$" "" _inc "${_inc}")
    if(_inc MATCHES "^\"gpusolver/api/[a-z_]+\\.hpp\"$" OR _inc MATCHES "^\"app/[a-z_]+\\.hpp\"$")
      continue()
    endif()
    if(_inc MATCHES "^<[a-z_0-9]+>$")  # <vector>, <cstdint>, <mutex>, ...
      continue()
    endif()
    if(_inc STREQUAL "<nlohmann/json.hpp>" AND _f MATCHES "\\.cpp$")
      continue()
    endif()
    list(APPEND _bad "${_f}: ${_inc}")
  endforeach()
endforeach()
if(_bad)
  list(JOIN _bad "\n  " _msg)
  message(FATAL_ERROR "src/app includes outside std / gs::api / app:\n  ${_msg}")
endif()
list(LENGTH _files _n)
message(STATUS "src/app include check: ${_n} files OK")
