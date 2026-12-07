# SQLite (public domain) for the solution library index (contract C11; docs/design/gui_contracts.md §4.6).
# Target: gpusolver_sqlite (static, the amalgamation). Always the pinned release, fetched and SHA-256 checked,
# never a system libsqlite3, so every platform (Windows included) builds the same index code. Offline builds:
# -DFETCHCONTENT_SOURCE_DIR_SQLITE=<unpacked sqlite-amalgamation-3540100>.
if(TARGET gpusolver_sqlite)
  return()
endif()
set(GPUSOLVER_SQLITE_VERSION "3.54.1")
set(GPUSOLVER_SQLITE_ID "3540100")
set(GPUSOLVER_SQLITE_SHA256 "0a9c8e34352dad46006aa82836d5383bff9dc6bc9ce5a60553c05aa30e6ad1f9")
include(FetchContent)
FetchContent_Declare(sqlite
  URL https://www.sqlite.org/2026/sqlite-amalgamation-${GPUSOLVER_SQLITE_ID}.zip
  URL_HASH SHA256=${GPUSOLVER_SQLITE_SHA256}
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(sqlite)
add_library(gpusolver_sqlite STATIC ${sqlite_SOURCE_DIR}/sqlite3.c)
target_include_directories(gpusolver_sqlite SYSTEM PUBLIC ${sqlite_SOURCE_DIR})
# Serialized threading (the Store also locks), no extension loading, no deprecated APIs; the library is only
# reached through gs::api::Store.
target_compile_definitions(gpusolver_sqlite PRIVATE
  SQLITE_THREADSAFE=1 SQLITE_OMIT_LOAD_EXTENSION SQLITE_OMIT_DEPRECATED SQLITE_DQS=0
  SQLITE_DEFAULT_MEMSTATUS=0 SQLITE_LIKE_DOESNT_MATCH_BLOBS)
set_target_properties(gpusolver_sqlite PROPERTIES C_VISIBILITY_PRESET hidden POSITION_INDEPENDENT_CODE ON)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(gpusolver_sqlite PRIVATE -w)  # third-party code: no warnings
endif()
if(UNIX AND NOT APPLE)
  find_package(Threads REQUIRED)
  target_link_libraries(gpusolver_sqlite PUBLIC Threads::Threads ${CMAKE_DL_LIBS} m)
endif()
message(STATUS "sqlite: pinned ${GPUSOLVER_SQLITE_VERSION} (fetched)")
