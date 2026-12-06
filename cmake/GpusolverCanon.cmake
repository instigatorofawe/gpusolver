# E14: Waugh-style board/hand canonicalizer, 1,755-flop multiplicity weights, board texture tags,
# spot_key v2, and the gs::api/canon.hpp facade slice.
#
# Included from the top-level CMakeLists.txt after GpusolverAPI.

add_library(gpusolver_canon STATIC
  ${PROJECT_SOURCE_DIR}/src/canon/canonicalizer.cpp
  ${PROJECT_SOURCE_DIR}/src/canon/flop_weights.cpp
  ${PROJECT_SOURCE_DIR}/src/canon/textures.cpp)
target_include_directories(gpusolver_canon PUBLIC
  ${PROJECT_SOURCE_DIR}/include
  ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gpusolver_canon
  PUBLIC  gpusolver_core
  PRIVATE gpusolver_options)
