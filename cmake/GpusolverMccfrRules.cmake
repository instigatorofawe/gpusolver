# MC3: the gs.spot/2 rule layer and the rule compiler (docs/design/mc3.md, preflop_scope.md §7.1, §7.3).
#
# Targets:
#   gpusolver_mccfr_rules  include/gpusolver/mccfr/{rules,preflop_tree}.hpp, src/mccfr/{rules,rule_compiler,
#                          preflop_tree}.cpp: a preflop-rooted gs.spot/2 rules tree -> the N-seat public preflop
#                          tree. Standard library only in its headers, nlohmann (vendored) privately in the JSON
#                          front end; no link dependency at all, so the MCCFR engine (MC4, MC6), the stub and the
#                          tools use it without the heads-up engine.
#   mccfr_rules            tools/mccfr/rules_compile.cpp: the compiler on the command line (counts, path vectors,
#                          golden check, batch mode for tools/mccfr/compiler_diff.py, property fuzz, timing).
set(GS_MCCFR_RULES_HEADERS
  include/gpusolver/mccfr/preflop_tree.hpp
  include/gpusolver/mccfr/rules.hpp)
set(GS_MCCFR_RULES_SOURCES
  src/mccfr/preflop_tree.cpp
  src/mccfr/rule_compiler.cpp
  src/mccfr/rules.cpp)
add_library(gpusolver_mccfr_rules STATIC ${GS_MCCFR_RULES_SOURCES} ${GS_MCCFR_RULES_HEADERS})
target_include_directories(gpusolver_mccfr_rules PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_include_directories(gpusolver_mccfr_rules SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)  # MIT
target_link_libraries(gpusolver_mccfr_rules PRIVATE gpusolver_options)

add_executable(mccfr_rules tools/mccfr/rules_compile.cpp src/mccfr/rules_testing.cpp)
target_include_directories(mccfr_rules PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_include_directories(mccfr_rules SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
target_link_libraries(mccfr_rules PRIVATE gpusolver_mccfr_rules gpusolver_options)
