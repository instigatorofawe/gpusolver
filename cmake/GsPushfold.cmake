# MC5: exact push/fold references (docs/design/mc5.md, preflop_scope.md §6 V1/V5, mccfr.md §1).
#
# Targets:
#   gs_pushfold     include/gpusolver/pushfold/{pushfold,sampled,pfref}.hpp, src/pushfold/*.cpp: pushfold_exact
#                   (full-width vector CFR over the 169 classes for 2 and 3 seats on a compiled rules tree, true
#                   game and independent_classes), the exact evaluator (values, best responses, NashConv), the
#                   sampled N-seat NashConv evaluator (2-10 seats, true game) and the .pfref text fixtures. Links
#                   gs_mccfr_rules (the tree), gs_equity (the class tables) and gs_poker (pots, hand ranks); no
#                   heads-up engine, no gs_mccfr. The engine registration (`pushfold_exact` in gs::api) is MC6's.
#   pushfold_ref    tools/pushfold_ref/main.cpp: solve, charts, check, sampled evaluation, portfolio import and
#                   comparison (tools/pushfold_ref/README.md).
set(GS_PUSHFOLD_HEADERS
  include/gpusolver/pushfold/pfref.hpp
  include/gpusolver/pushfold/pushfold.hpp
  include/gpusolver/pushfold/sampled.hpp)
set(GS_PUSHFOLD_SOURCES
  src/pushfold/pfref.cpp
  src/pushfold/pushfold.cpp
  src/pushfold/sampled.cpp)
add_library(gs_pushfold STATIC ${GS_PUSHFOLD_SOURCES} ${GS_PUSHFOLD_HEADERS})
target_include_directories(gs_pushfold PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(gs_pushfold PUBLIC gs_mccfr_rules gs_equity gs_poker gs_platform PRIVATE gpusolver_options)

add_executable(pushfold_ref tools/pushfold_ref/main.cpp)
target_link_libraries(pushfold_ref PRIVATE gs_pushfold gpusolver_options)
