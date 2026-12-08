# gs_mccfr_hu (MC15a, docs/design/mc15a.md): the HU engine's exact postflop game as an MCCFR Game, so the ES
# trainer of gs_mccfr trains the same game as the full-width solver. A library of its own: it links gs_mccfr,
# whose -ffp-contract=off reaches every target that links it (cmake/GsMccfr.cmake), and must not leak into
# the HU engine's own sources.
set(GS_MCCFR_HU_HEADERS include/gpusolver/mccfr/hu_postflop_game.hpp)
set(GS_MCCFR_HU_SOURCES src/mccfr/hu_postflop_game.cpp)
add_library(gs_mccfr_hu STATIC ${GS_MCCFR_HU_SOURCES} ${GS_MCCFR_HU_HEADERS})
target_include_directories(gs_mccfr_hu PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(gs_mccfr_hu PUBLIC gs_mccfr gpusolver_core PRIVATE gpusolver_options)
