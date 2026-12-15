# gs::api facade (contract C1) and session layer (C8) (docs/design/gui.md §3.3, Revision 3).
#
# Targets:
#   gpusolver_session      src/session: JobCore worker, state table, query queue with watermark, progress board
#   gpusolver_hu           src/session/hu_*: the HU engine backend (HuBackend) for JobCore (E1, E2)
#   gpusolver_api          src/api: the noexcept facade (include/gpusolver/api/*.hpp) over the HU engine
#                          (gpusolver_hu); the W0 synthetic stub (src/api/stub) serves the test engine ids.
#   gpusolver_api_header_check (CTest)  each api header compiles alone with only std includes (+ swift bridging)
#   gpusolver_api_noexcept_check (CTest) every gs::api function and method is noexcept
#   gpusolver_index_schema (CTest)  the C11 library index DDL (schemas/gs.index.v1.sql) loads and holds its rules
#   isolver                the command-line solver (tools/isolver), over the facade only
#
# Included from the top-level CMakeLists.txt when GPUSOLVER_BUILD_API is ON.

include(GpusolverZstd)

add_library(gpusolver_session STATIC
  src/session/job_core.cpp
  src/session/locks_doc.cpp
  src/session/progress_board.cpp
  src/session/query_queue.cpp
  src/session/solve_backend.cpp
  src/session/uuid.cpp
  src/api/hand_query.cpp)  # PL6/PL6x: query_hands, caches, the PLO filter (used by OmahaBackend and VariantBackend)
target_include_directories(gpusolver_session PUBLIC
  ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gpusolver_session PUBLIC gpusolver_core PRIVATE gpusolver_options)  # core: thread priorities

# E4: the spot adapter (gs.spot/2 parser, check_spot, spot key version 3, Pio sizes / options / configuration
# text, estimate). Preflop-rooted spots get the rule layer's diagnostics (gs_mccfr_rules, MC0b).
add_library(gpusolver_spot STATIC
  src/spot/canonical.cpp
  src/spot/engine.cpp
  src/spot/multiway_tree.cpp
  src/spot/omaha_engine.cpp  # PL4b: hu_postflop_omaha's registry entry, options, memory model, estimate
  src/spot/pio_config.cpp
  src/spot/rich_tree.cpp  # MC11's T2 translation, shared with MC12a's LBR
  src/spot/sizes.cpp
  src/spot/spot.cpp
  src/spot/spot_key.cpp)
target_include_directories(gpusolver_spot PUBLIC ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/src)
target_include_directories(gpusolver_spot SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)  # vendored, MIT
target_link_libraries(gpusolver_spot PUBLIC gpusolver_core PRIVATE gs_mccfr_rules gpusolver_options)
if(GPUSOLVER_ENABLE_METAL)
  target_link_libraries(gpusolver_spot PRIVATE "-framework Metal" "-framework Foundation")
endif()
include(GpusolverGpuLimits)  # src/spot's GPU limits per device, hybrid prediction, automatic backend

# E3 navigation (src/nav) and E7a gs.sol/2 (gs.sol/1 until MC0b) reader / writer + loaded solutions (src/gsol).
add_library(gpusolver_nav STATIC
  src/nav/navigator.cpp
  src/nav/outline.cpp)
target_include_directories(gpusolver_nav PUBLIC ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gpusolver_nav PUBLIC gpusolver_core PRIVATE gpusolver_options)

add_library(gpusolver_gsol STATIC
  src/gsol/gsol.cpp
  src/gsol/hu_solution.cpp
  src/gsol/hu_spot.cpp
  src/gsol/json.cpp
  src/gsol/node_fill.cpp
  src/gsol/omaha_sol.cpp  # PL5: gs.sol/2 files of hu_postflop_omaha
  src/gsol/summaries.cpp)
target_link_libraries(gpusolver_gsol
  PUBLIC  gpusolver_nav gpusolver_session gpusolver_spot gpusolver_core
  PRIVATE gpusolver_zstd gpusolver_options)

# E7b: the solution library index behind gs::api::Store (src/store; contract C11). SQLite is the pinned amalgamation
# (cmake/GpusolverSqlite.cmake). The DDL is embedded from schemas/gs.index.v1.sql at configure time (the file is
# the contract; it is never copied by hand).
include(GpusolverSqlite)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/schemas/gs.index.v1.sql)
file(READ ${PROJECT_SOURCE_DIR}/schemas/gs.index.v1.sql GPUSOLVER_INDEX_SQL)
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/generated/store/index_sql.inc
  "// Generated from schemas/gs.index.v1.sql by cmake/GpusolverAPI.cmake. Do not edit.\n"
  "static const char kIndexSql[] = R\"gsidx(${GPUSOLVER_INDEX_SQL})gsidx\";\n")
add_library(gpusolver_store STATIC
  src/store/library.cpp
  src/store/search.cpp)
target_include_directories(gpusolver_store PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_link_libraries(gpusolver_store PUBLIC gpusolver_gsol gpusolver_spot gpusolver_core
  PRIVATE gpusolver_sqlite gpusolver_options)

# HU engine backend behind JobCore (E1 worker glue + E2 values; src/session/hu_*): the facade's "hu_postflop"
# engine (src/api/registry.cpp), also driven directly by tests and tools/gqos.
add_library(gpusolver_hu STATIC
  src/session/hu_backend.cpp
  src/session/hu_locks.cpp
  src/session/hu_queries.cpp
  src/session/hu_spot.cpp
  src/session/omaha_backend.cpp  # PL4b: hu_postflop_omaha (OmahaSolver behind JobCore)
  src/session/omaha_resolve.cpp)  # PL5: river re-solves of No rivers files
target_link_libraries(gpusolver_hu PUBLIC gpusolver_spot gpusolver_gsol PRIVATE gpusolver_options)
target_link_libraries(gpusolver_hu PUBLIC gpusolver_session gpusolver_gpu)  # hybrid: the native GPU device

# G-QoS measurement harness (tools/gqos; gui.md §3.6): library for the CLI and the test hook. macOS and
# Linux (QoS classes there are nice values); it measures the GUI's QoS separation.
if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_library(gqos_harness STATIC tools/gqos/gqos.cpp)
  target_include_directories(gqos_harness PUBLIC ${PROJECT_SOURCE_DIR}/tools/gqos)
  target_link_libraries(gqos_harness PUBLIC gpusolver_hu PRIVATE gpusolver_options)
  add_executable(gqos tools/gqos/main.cpp)
  target_link_libraries(gqos PRIVATE gqos_harness gpusolver_options)
  target_compile_definitions(gqos PRIVATE GPUSOLVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
endif()

# MC6: the nlhe_mccfr and pushfold_exact engines (gpusolver_mccfr).
include(GpusolverMccfr)
# Exact 3-way postflop NLHE engine (gpusolver_mw3).
include(GpusolverMw3)

# TR1 + TR2 + TR3 + TR5: gs::practice trainer engine (dealer, sources, table state, lean reader, prefetcher,
# AIVAT scoring, HH formatters, and trainer.sqlite persistence).
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/schemas/gs.trainer.v1.sql)
file(READ ${PROJECT_SOURCE_DIR}/schemas/gs.trainer.v1.sql GPUSOLVER_TRAINER_SQL)
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/generated/practice/trainer_sql.inc
  "// Generated from schemas/gs.trainer.v1.sql by cmake/GpusolverAPI.cmake. Do not edit.\n"
  "static const char kTrainerSql[] = R\"gstr(${GPUSOLVER_TRAINER_SQL})gstr\";\n")
add_library(gpusolver_practice STATIC
  src/practice/dealer.cpp
  src/practice/flop_subsets.cpp
  src/practice/format.cpp
  src/practice/lean_reader.cpp
  src/practice/prefetch.cpp
  src/practice/scoring.cpp
  src/practice/source.cpp
  src/practice/table.cpp
  src/practice/trainer_store.cpp)
target_include_directories(gpusolver_practice PUBLIC ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/src)
target_include_directories(gpusolver_practice PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_include_directories(gpusolver_practice SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
target_link_libraries(gpusolver_practice
  PUBLIC  gpusolver_session gpusolver_spot gpusolver_gsol gpusolver_nav gpusolver_hu gpusolver_core
  PRIVATE gs_mccfr_rules gs_abs gs_equity gs_pushfold gpusolver_mccfr gpusolver_mw3 gpusolver_zstd
          gpusolver_sqlite gpusolver_options)

add_library(gpusolver_api STATIC
  src/api/abstraction_build.cpp  # UA7: abstraction builds, files, import, delete
  src/api/abstraction_cache.cpp  # UA3: abstraction presets and their cache state
  src/api/bridge.cpp
  src/api/categories.cpp
  src/api/facade.cpp
  src/api/flop_eval.cpp
  src/api/flop_eval3.cpp
  src/api/flopset_api.cpp  # TR4: resumable flop-set batch solving (first slice of Job Queue)
  src/api/live_seats.cpp
  src/api/lock_adjust.cpp
  src/api/plo_poker.cpp
  src/api/poker.cpp
  src/api/practice_api.cpp  # TR1 + TR3: gs::api::PracticeTable facade
  src/api/preflop_describe.cpp  # MC21a: describe_tree / spot_outline of preflop-rooted spots
  src/api/registry.cpp
  src/api/spot_api.cpp
  src/api/store_api.cpp
  src/api/threads.cpp
  src/api/v02_queries.cpp
  src/api/stub/stub_backend.cpp
  src/api/stub/stub_game.cpp
  src/api/stub/mccfr_stub_backend.cpp
  src/api/stub/omaha_stub.cpp)
target_include_directories(gpusolver_api SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)  # MC0 stub, MIT
target_link_libraries(gpusolver_api
  PUBLIC  gpusolver_session gpusolver_spot gpusolver_gsol gpusolver_nav gpusolver_hu gpusolver_store gpusolver_core
  PRIVATE gs_mccfr_rules gpusolver_options gpusolver_mccfr gpusolver_mw3 gpusolver_practice)  # MC3: the stub's tree comes from the rule compiler; MC6 + mw3 + practice engines


# ---------------------------------------------------------------------------------------------------------
# Hygiene checks (gui.md §3.9)
# ---------------------------------------------------------------------------------------------------------
if(GPUSOLVER_BUILD_TESTS)
  foreach(_h types engine poker threads abstractions hand_query practice)
    add_test(NAME gpusolver_api_header_check_${_h}
      COMMAND ${CMAKE_COMMAND}
        -DCXX=${CMAKE_CXX_COMPILER} -DINCLUDE_DIR=${PROJECT_SOURCE_DIR}/include
        -DHEADER=${PROJECT_SOURCE_DIR}/include/gpusolver/api/${_h}.hpp
        -P ${PROJECT_SOURCE_DIR}/cmake/api_header_check.cmake)
  endforeach()
  # The check must still reject OMPEval and engine headers (fixtures in tests/api_header_check).
  foreach(_bad ompeval engine)
    add_test(NAME gpusolver_api_header_check_negative_${_bad}
      COMMAND ${CMAKE_COMMAND}
        -DCXX=${CMAKE_CXX_COMPILER} -DINCLUDE_DIR=${PROJECT_SOURCE_DIR}/include
        -DEXTRA_INCLUDE_DIR=${PROJECT_SOURCE_DIR}/tests/api_header_check/include
        -DHEADER=${PROJECT_SOURCE_DIR}/tests/api_header_check/includes_${_bad}.hpp
        -P ${PROJECT_SOURCE_DIR}/cmake/api_header_check.cmake)
  endforeach()
  # Each fails for its own reason (not e.g. a missing file): the message decides, not the exit code.
  # CMake wraps the error text at word boundaries depending on the path's length, so any run of blanks and
  # newlines may separate the words.
  set(_ws "[ \t\r\n]+")
  set_tests_properties(gpusolver_api_header_check_negative_ompeval PROPERTIES
    PASS_REGULAR_EXPRESSION "includes${_ws}a${_ws}forbidden${_ws}header:${_ws}[^ \t\r\n]*/omp/HandEvaluator\\.h")
  set_tests_properties(gpusolver_api_header_check_negative_engine PROPERTIES
    PASS_REGULAR_EXPRESSION
      "includes${_ws}an${_ws}engine${_ws}header:${_ws}[^ \t\r\n]*/gpusolver/internal/engine_detail\\.hpp")
  # ...and must not reject a checkout whose path looks like a forbidden directory (a worktree named s1-comp
  # once matched "omp/"): the same check through a symlink to the source tree named s1-comp.
  set(_alias ${CMAKE_CURRENT_BINARY_DIR}/api_header_check_alias/s1-comp)
  if(NOT EXISTS ${_alias})
    get_filename_component(_alias_dir ${_alias} DIRECTORY)
    file(MAKE_DIRECTORY ${_alias_dir})
    file(CREATE_LINK ${PROJECT_SOURCE_DIR} ${_alias} SYMBOLIC RESULT _alias_rc)
  endif()
  if(EXISTS ${_alias}/include/gpusolver/api/engine.hpp)
    add_test(NAME gpusolver_api_header_check_worktree_path
      COMMAND ${CMAKE_COMMAND}
        -DCXX=${CMAKE_CXX_COMPILER} -DINCLUDE_DIR=${_alias}/include
        -DHEADER=${_alias}/include/gpusolver/api/engine.hpp
        -P ${PROJECT_SOURCE_DIR}/cmake/api_header_check.cmake)
  endif()
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_FOUND)
    add_test(NAME gpusolver_api_noexcept_check
      COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tools/api_check/check_noexcept.py
              ${PROJECT_SOURCE_DIR}/include/gpusolver/api)
    # C2 / MC0b (docs/design/spot_v2.md): the gs.spot/2 templates and goldens validate, broken variants are
    # rejected, and the Store, locks and tree provenance documents validate. Without `jsonschema` the script
    # exits 77 and CTest reports the test as Skipped (not Passed). The reference rule interpreter reproduces
    # the tree-count goldens of preflop_scope.md §2.3 and the preflop path vectors are current (stdlib only).
    add_test(NAME gpusolver_schema_validate
      COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tools/schemas/validate.py)
    set_tests_properties(gpusolver_schema_validate PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME gpusolver_mccfr_tree_counts
      COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tools/mccfr/rules_tree.py
              --check ${PROJECT_SOURCE_DIR}/tests/fixtures/mccfr/tree_counts.json)
    add_test(NAME gpusolver_mccfr_path_vectors
      COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tools/mccfr/rules_tree.py
              --check-paths ${PROJECT_SOURCE_DIR}/tests/fixtures/path/preflop
              ${PROJECT_SOURCE_DIR}/tests/fixtures/mccfr/tree_counts.json)
    # MC0 review: random profiles, stacks, blinds and antes never produce a multiway flop root or an empty
    # decision (spot_v2.md §5.5); a fixed seed, about 2 s.
    add_test(NAME gpusolver_mccfr_rules_fuzz
      COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tools/mccfr/rules_tree.py --fuzz 1 5000)
    # C11: the library index DDL (schemas/gs.index.v1.sql) loads and keeps its relational rules (stdlib sqlite3).
    add_test(NAME gpusolver_index_schema
      COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tools/schemas/check_index.py)
    set_tests_properties(gpusolver_index_schema PROPERTIES SKIP_RETURN_CODE 77)
  endif()
endif()

# C7 fixture dumper (tools/dump_fixtures): W0 runs it on the stub, E5 on the real engine.
add_executable(dump_fixtures tools/dump_fixtures/main.cpp tools/dump_fixtures/api_json.cpp
  tools/dump_fixtures/compose_v02.cpp tools/dump_fixtures/plo_fixtures.cpp)  # PL6w: --plo
target_link_libraries(dump_fixtures PRIVATE gpusolver_api gpusolver_options)
if(GPUSOLVER_BUILD_TESTS)
  # MC0: the nlhe_mccfr_stub seeds (tests/fixtures/mccfr/api) are byte-reproducible: dump into the build tree
  # and compare (CI's "C7 fixtures reproduce" step covers tests/fixtures/api only).
  add_test(NAME gpusolver_mccfr_fixtures_reproduce
    COMMAND ${CMAKE_COMMAND} -DDUMP=$<TARGET_FILE:dump_fixtures> -DOUT=${CMAKE_CURRENT_BINARY_DIR}/mccfr_fixtures
            -DREF=${PROJECT_SOURCE_DIR}/tests/fixtures/mccfr/api -P ${PROJECT_SOURCE_DIR}/cmake/mccfr_fixtures_check.cmake)
endif()

# isolver, the command-line solver (tools/isolver; multiplatform.md §6): the public gs::api facade only.
add_executable(isolver
  tools/isolver/main.cpp
  tools/isolver/cli.cpp
  tools/isolver/engine_opts.cpp
  tools/isolver/cmd_batch.cpp
  tools/isolver/cmd_chart.cpp
  tools/isolver/cmd_check.cpp
  tools/isolver/cmd_equity.cpp
  tools/isolver/cmd_eval.cpp
  tools/isolver/cmd_info.cpp
  tools/isolver/cmd_pio.cpp
  tools/isolver/cmd_practice.cpp
  tools/isolver/cmd_range.cpp
  tools/isolver/cmd_solve.cpp)
target_include_directories(isolver SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)  # vendored, MIT
target_link_libraries(isolver PRIVATE gpusolver_api gpusolver_options)
target_compile_definitions(isolver PRIVATE ISOLVER_VERSION="${PROJECT_VERSION}")

# C9 golden writer (tools/gsol_golden): hand-made gs.sol/2 writer over a small RefSolver river solve.
add_executable(make_gsol_golden tools/gsol_golden/main.cpp)
target_include_directories(make_gsol_golden PRIVATE ${PROJECT_SOURCE_DIR}/tools/gsol_golden)
target_link_libraries(make_gsol_golden PRIVATE gpusolver_core gpusolver_options)

# E7a turn golden (tools/gsol_golden/turn_golden.hpp): boards + zstd chunks, written by the production writer.
add_executable(make_gsol_golden_turn tools/gsol_golden/turn_main.cpp)
target_include_directories(make_gsol_golden_turn PRIVATE ${PROJECT_SOURCE_DIR}/tools/gsol_golden)
target_link_libraries(make_gsol_golden_turn PRIVATE gpusolver_gsol gpusolver_options)
