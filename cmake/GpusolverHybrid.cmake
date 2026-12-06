# Hybrid backend (docs/design/multiplatform.md §5.4, §11.3): the portable orchestration
# hybrid::HybridSolver<Device> (src/hybrid/hybrid_solver_impl.hpp, header-only) and its devices. Each device's
# library instantiates the template once.
#
#   gpusolver_metal         + MetalDevice and gs::HybridSolver = HybridSolver<MetalDevice> (macOS)
#   gpusolver_hybrid_host   test-only: HostDevice / ResidentHostDevice and their HybridSolver instantiations
#                           (every platform; linked by gpusolver_tests)
#
# Included from the top-level CMakeLists.txt after the Metal backend.

if(GPUSOLVER_ENABLE_METAL)
  target_sources(gpusolver_metal PRIVATE
    ${PROJECT_SOURCE_DIR}/src/metal/metal_device.mm
    ${PROJECT_SOURCE_DIR}/src/metal/hybrid_metal.cpp)
endif()

if(GPUSOLVER_BUILD_TESTS)
  add_library(gpusolver_hybrid_host STATIC ${PROJECT_SOURCE_DIR}/src/hybrid/host_device.cpp)
  target_include_directories(gpusolver_hybrid_host PUBLIC ${PROJECT_SOURCE_DIR}/src)
  target_link_libraries(gpusolver_hybrid_host PUBLIC gpusolver_core PRIVATE gpusolver_options)
endif()
