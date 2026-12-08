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
# Floating-point contraction off for gs_mccfr and for every target that links it (PUBLIC): the trainer is a
# header template compiled in the consumer, and the game code (utilities, leaf values, rake) feeds the same
# deterministic-mode hashes, so an a * b + c fused on one CPU and not on another would make the C7 fixtures
# differ between arm64 and x86-64. Clang contracts by default (-ffp-contract=on); GCC does not in ISO C++ mode.
# Linking gs_mccfr, even PRIVATE, turns contraction off in all of the linking target's own sources: keep MCCFR
# games in libraries of their own, not in one that also compiles HU-engine sources (whose numbers would move).
target_compile_options(gs_mccfr PUBLIC $<$<COMPILE_LANGUAGE:CXX,OBJCXX>:-ffp-contract=off>)
