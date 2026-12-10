# Per-directory source lists (docs/design/health1.md "Conflict hotspots"). Included from the top-level
# CMakeLists.txt before any target.
#
# A target whose sources are "every file of a directory" (src/app, tests/app, apps/isolver, src/mccfr_engine,
# tests/mccfr_engine, tests, tests/api) takes them from gs_glob_sources, so a package that adds a file edits no
# shared list: the file is built because it is there. The files of the directory that belong to another target
# (or another platform) are the only names written down, as EXCLUDE entries, and each must exist: a renamed or
# deleted file whose exclusion stayed behind fails the configure step instead of being forgotten.
#
# gs_glob_sources(<out-var> <dir> [PATTERNS <glob>...] [EXCLUDE <file>...])
#   <dir>      relative to the project root
#   PATTERNS   file globs inside <dir> (default *.cpp; not recursive)
#   EXCLUDE    file names inside <dir> left out (built by another target, or by another platform)
# Sets <out-var> to the matching files as absolute paths, sorted. CONFIGURE_DEPENDS: a build re-runs the glob, so
# a new or removed file is picked up by the next `cmake --build` without re-running CMake by hand.
function(gs_glob_sources out dir)
  cmake_parse_arguments(PARSE_ARGV 2 _g "" "" "PATTERNS;EXCLUDE")
  if(_g_UNPARSED_ARGUMENTS)
    message(FATAL_ERROR "gs_glob_sources(${dir}): unexpected arguments ${_g_UNPARSED_ARGUMENTS}")
  endif()
  if(NOT _g_PATTERNS)
    set(_g_PATTERNS "*.cpp")
  endif()
  set(_root "${PROJECT_SOURCE_DIR}/${dir}")
  set(_globs)
  foreach(_p IN LISTS _g_PATTERNS)
    list(APPEND _globs "${_root}/${_p}")
  endforeach()
  file(GLOB _files CONFIGURE_DEPENDS ${_globs})
  foreach(_x IN LISTS _g_EXCLUDE)
    if(NOT EXISTS "${_root}/${_x}")
      message(FATAL_ERROR "gs_glob_sources(${dir}): EXCLUDE names ${_x}, which is not in ${dir} (renamed or "
                          "removed? drop it from the exclusions)")
    endif()
    list(REMOVE_ITEM _files "${_root}/${_x}")
  endforeach()
  if(NOT _files)
    message(FATAL_ERROR "gs_glob_sources(${dir}): no sources match ${_g_PATTERNS}")
  endif()
  list(SORT _files)
  set(${out} ${_files} PARENT_SCOPE)
endfunction()
