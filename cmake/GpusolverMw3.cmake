# Exact 3-way NLHE postflop solver library (feat/mw3-exact).
# Included from cmake/GpusolverAPI.cmake right before gpusolver_api so the facade can link it.
if(NOT TARGET gpusolver_spot)
  return()
endif()

add_library(gpusolver_mw3 STATIC
  src/mw3/terminal.cpp
  src/mw3/layout.cpp
  src/mw3/solver.cpp
  src/mw3/mw3_backend.cpp)
target_include_directories(gpusolver_mw3 PUBLIC
  ${PROJECT_SOURCE_DIR}/include
  ${PROJECT_SOURCE_DIR}/src)
target_include_directories(gpusolver_mw3 SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/json)
target_link_libraries(gpusolver_mw3
  PUBLIC  gpusolver_spot gpusolver_core gpusolver_session gpusolver_gsol
  PRIVATE gpusolver_options)
