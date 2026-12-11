# MC9: the postflop card abstraction (docs/design/mc9.md, docs/design/gsabs_format.md, preflop_scope.md §5).
#
# Targets:
#   gs_abs   include/gpusolver/abs/{kmeans,features,abstraction,build}.hpp, src/abs/*.cpp: features per street
#            over the Waugh hand indexer, deterministic k-means, the bucket tables and their lookups (the API
#            MC10's traversal uses), the gs.abs/1 file. Links gs_poker (indexer, evaluator), gs_equity (sha256)
#            and gs_platform (threads); zstd and nlohmann privately. No heads-up engine, no gs_mccfr.
#   gsabs    tools/gsabs/main.cpp: build / info / verify / lookup / golden on the command line.
set(GS_ABS_HEADERS
  include/gpusolver/abs/abstraction.hpp
  include/gpusolver/abs/build.hpp
  include/gpusolver/abs/control.hpp
  include/gpusolver/abs/features.hpp
  include/gpusolver/abs/kmeans.hpp)
set(GS_ABS_SOURCES
  src/abs/abstraction.cpp
  src/abs/build.cpp
  src/abs/control.cpp
  src/abs/features.cpp
  src/abs/kmeans.cpp)
# PL9 (docs/design/pl9.md): the Omaha abstraction on PL1m's merged index (features, clustering, tables).
list(APPEND GS_ABS_HEADERS
  include/gpusolver/abs/omaha_abstraction.hpp
  include/gpusolver/abs/omaha_build.hpp
  include/gpusolver/abs/omaha_features.hpp)
list(APPEND GS_ABS_SOURCES
  src/abs/omaha_abstraction.cpp
  src/abs/omaha_build.cpp
  src/abs/omaha_features.cpp)
include(GpusolverZstd)
add_library(gs_abs STATIC ${GS_ABS_SOURCES} ${GS_ABS_HEADERS})
target_include_directories(gs_abs PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_include_directories(gs_abs SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)  # MIT
target_link_libraries(gs_abs PUBLIC gs_equity gs_poker gs_platform PRIVATE gpusolver_zstd gpusolver_options)

add_executable(gsabs tools/gsabs/main.cpp tools/gsabs/plo.cpp)
target_include_directories(gsabs SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
target_link_libraries(gsabs PRIVATE gs_abs gpusolver_options)
# The default `--git` of gsabs build: `git describe` of this source tree at run time (provenance only).
target_compile_definitions(gsabs PRIVATE GS_ABS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
