if(GPUSOLVER_ENABLE_METAL AND GPUSOLVER_ENABLE_ACCELERATE)
  add_executable(hw_probe hw_probe.mm)
  target_link_libraries(hw_probe PRIVATE gpusolver_metal gpusolver_options)
endif()
