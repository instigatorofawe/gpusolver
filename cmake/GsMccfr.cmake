# gs_mccfr: the game-agnostic MCCFR core (docs/design/mc4.md, preflop_scope.md §3, mccfr.md §3-5): external
# sampling over a Game interface, dense store, epoch discounting, average strategy, Philox, Hogwild and the
# deterministic mode, checkpoint state; Kuhn and Leduc as test games with exact NashConv. It links only
# gs_platform (threads, arena): nothing poker- or seat-count-specific, guarded by gs_core_header_check_gs_mccfr.
set(GS_MCCFR_HEADERS
  include/gpusolver/mccfr/exact.hpp
  include/gpusolver/mccfr/game.hpp
  include/gpusolver/mccfr/philox.hpp
  include/gpusolver/mccfr/store.hpp
  include/gpusolver/mccfr/test_games.hpp
  include/gpusolver/mccfr/trainer.hpp)
set(GS_MCCFR_SOURCES
  src/mccfr/game.cpp
  src/mccfr/store.cpp
  src/mccfr/test_games.cpp
  src/mccfr/trainer.cpp)
add_library(gs_mccfr STATIC ${GS_MCCFR_SOURCES} ${GS_MCCFR_HEADERS})
target_include_directories(gs_mccfr PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(gs_mccfr PUBLIC gs_platform PRIVATE gpusolver_options)
