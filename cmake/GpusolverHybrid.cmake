# Hybrid backend (docs/design/multiplatform.md §5.4, §11.3): the portable orchestration
# hybrid::HybridSolver<Device> (src/hybrid/hybrid_solver_impl.hpp, header-only) and its devices. Each device's
# library instantiates the template once.
#
#   gpusolver_metal         + MetalDevice and gs::HybridSolver = HybridSolver<MetalDevice> (macOS)
#   gpusolver_cuda_hybrid   CudaDevice and gs::HybridSolver = HybridSolver<CudaDevice> (GPUSOLVER_ENABLE_CUDA;
#                           cmake/GpusolverCuda.cmake)
#   gpusolver_hybrid_host   test-only: HostDevice / ResidentHostDevice and their HybridSolver instantiations
#                           (every platform; linked by gpusolver_tests)
#   gpusolver_gpu           INTERFACE: the build's native GPU device library (gpusolver_metal or
#                           gpusolver_cuda_hybrid), or only gpusolver_core without one. Link it wherever
#                           gs::HybridSolver is used under GPUSOLVER_HAS_GPU_DEVICE (gpusolver/solver_hybrid.hpp).
#
# Included from the top-level CMakeLists.txt after the Metal backend and before the CUDA one.

if(GPUSOLVER_ENABLE_METAL)
  target_sources(gpusolver_metal PRIVATE
    ${PROJECT_SOURCE_DIR}/src/metal/metal_device.mm
    ${PROJECT_SOURCE_DIR}/src/metal/hybrid_metal.cpp)
endif()

add_library(gpusolver_gpu INTERFACE)
if(GPUSOLVER_ENABLE_METAL)
  target_link_libraries(gpusolver_gpu INTERFACE gpusolver_metal)
else()
  target_link_libraries(gpusolver_gpu INTERFACE gpusolver_core)  # GpusolverCuda.cmake adds the CUDA device
endif()

if(GPUSOLVER_BUILD_TESTS)
  add_library(gpusolver_hybrid_host STATIC ${PROJECT_SOURCE_DIR}/src/hybrid/host_device.cpp)
  target_include_directories(gpusolver_hybrid_host PUBLIC ${PROJECT_SOURCE_DIR}/src)
  target_link_libraries(gpusolver_hybrid_host PUBLIC gpusolver_core PRIVATE gpusolver_options)
endif()
