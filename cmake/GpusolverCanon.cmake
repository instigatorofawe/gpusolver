# E14: Waugh-style board/hand canonicalizer, 1,755-flop multiplicity weights, board texture tags,
# spot_key v2, and the gs::api/canon.hpp facade slice.
#
# Included from the top-level CMakeLists.txt after GpusolverAPI.

# The canonicalizer itself is gs_poker's hand_indexer since MC2 (src/canon/canonicalizer.hpp forwards).
add_library(gpusolver_canon STATIC
  ${PROJECT_SOURCE_DIR}/src/canon/flop_weights.cpp
  ${PROJECT_SOURCE_DIR}/src/canon/textures.cpp)
target_include_directories(gpusolver_canon PUBLIC
  ${PROJECT_SOURCE_DIR}/include
  ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(gpusolver_canon
  PUBLIC  gpusolver_core
  PRIVATE gpusolver_options)

if(GPUSOLVER_BUILD_API)
  add_library(gpusolver_canon_api STATIC
    ${PROJECT_SOURCE_DIR}/src/spot/spot_key_v2.cpp
    ${PROJECT_SOURCE_DIR}/src/canon/canon_api.cpp)
  target_include_directories(gpusolver_canon_api SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
  target_link_libraries(gpusolver_canon_api
    PUBLIC  gpusolver_canon gpusolver_spot
    PRIVATE gpusolver_options)
  target_link_libraries(gpusolver_api PUBLIC gpusolver_canon_api)

  if(GPUSOLVER_BUILD_TESTS)
    add_test(NAME gpusolver_api_header_check_canon
      COMMAND ${CMAKE_COMMAND}
        -DCXX=${CMAKE_CXX_COMPILER} -DINCLUDE_DIR=${PROJECT_SOURCE_DIR}/include
        -DHEADER=${PROJECT_SOURCE_DIR}/include/gpusolver/api/canon.hpp
        -P ${PROJECT_SOURCE_DIR}/cmake/api_header_check.cmake)
  endif()
endif()
