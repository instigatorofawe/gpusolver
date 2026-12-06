# The spot adapter's GPU side (docs/design/eng_followups.md §1, §2): GPU limits for estimate() per device
# (src/spot/gpu_limits*: Metal, CUDA, none), the resident-device prediction and the automatic backend choice
# (src/spot/hybrid_plan.cpp). Included from GpusolverAPI.cmake right after gpusolver_spot.
target_sources(gpusolver_spot PRIVATE ${PROJECT_SOURCE_DIR}/src/spot/hybrid_plan.cpp)
if(GPUSOLVER_ENABLE_METAL)
  target_sources(gpusolver_spot PRIVATE ${PROJECT_SOURCE_DIR}/src/spot/gpu_limits.mm)
elseif(GPUSOLVER_ENABLE_CUDA)
  # The CUDA runtime and CudaDevice's memory rule (cuda_device.hpp), as the hybrid itself uses them.
  target_sources(gpusolver_spot PRIVATE ${PROJECT_SOURCE_DIR}/src/spot/gpu_limits_cuda.cpp)
  target_link_libraries(gpusolver_spot PRIVATE gpusolver_cuda_hybrid)
else()
  target_sources(gpusolver_spot PRIVATE ${PROJECT_SOURCE_DIR}/src/spot/gpu_limits_none.cpp)
endif()
