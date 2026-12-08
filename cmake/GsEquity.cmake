# MC2t: exact preflop equity tables over the 169 hand classes (docs/design/mc2t.md, preflop_scope.md §4.2).
#
# Targets:
#   gs_equity         include/gpusolver/equity/{colex,tables,generate}.hpp, src/equity/*.cpp: deal counts, the
#                     heads-up class and combo tables, the three-way shares and E2[i,j|k] (board-major
#                     generators), table files with sha256, the on-demand cache. Links gs_poker (BoardEval, the
#                     Waugh board indexer) and gs_platform (threads); no OMPEval, no heads-up engine.
#   gs_equity_tables  tools/equity_tables/main.cpp: generate / check / compare with the portfolio tables /
#                     brute-force sample against OMPEval's EquityCalculator / golden subsets.
set(GS_EQUITY_HEADERS
  include/gpusolver/equity/colex.hpp
  include/gpusolver/equity/generate.hpp
  include/gpusolver/equity/tables.hpp)
set(GS_EQUITY_SOURCES
  src/equity/generate.cpp
  src/equity/manifest.cpp
  src/equity/tables.cpp)
add_library(gs_equity STATIC ${GS_EQUITY_SOURCES} ${GS_EQUITY_HEADERS})
target_include_directories(gs_equity PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(gs_equity PUBLIC gs_poker gs_platform PRIVATE gpusolver_options)

add_executable(gs_equity_tables tools/equity_tables/main.cpp)
# OMPEval comes in through gs_poker's link interface already; only its headers are added (linking it again
# would list the archive twice).
target_include_directories(gs_equity_tables SYSTEM PRIVATE $<TARGET_PROPERTY:ompeval,INTERFACE_INCLUDE_DIRECTORIES>)
target_link_libraries(gs_equity_tables PRIVATE gs_equity gpusolver_options)
