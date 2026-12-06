// gpusolver_cuda_tests: the CUDA kernel tests (tests/cuda). Exits with 77 (ctest: skipped) when the machine has
// no usable CUDA device, so a CUDA build on a GPU-less machine stays green.
#include <cstdio>
#include <cstring>
#include <exception>
#include <iostream>

#include "cuda/launch.h"
#include "test_framework.hpp"

int main(int argc, char** argv) {
  const int n = gs::cuda::device_count();
  gs::cuda::DeviceInfo info;
  if (n == 0 || gs::cuda::device_info(0, &info) != cudaSuccess) {
    std::cout << "no CUDA device: skipped\n";
    return 77;
  }
  std::printf("CUDA device 0: %s, compute capability %d.%d, %d SMs, %.2f of %.2f GiB free, %zu KiB shared per block\n",
              info.name, info.major, info.minor, info.multiprocessors, double(info.free_bytes) / (1 << 30),
              double(info.total_bytes) / (1 << 30), info.max_smem_per_block / 1024);
  const char* filter = argc > 1 ? argv[1] : nullptr;
  int run = 0, failed_cases = 0;
  for (const auto& c : gs::test::registry()) {
    if (filter && !std::strstr(c.name.c_str(), filter)) continue;
    ++run;
    const int before = gs::test::failures();
    try {
      c.fn();
    } catch (const std::exception& e) {
      gs::test::report(c.name.c_str(), 0, std::string("uncaught exception: ") + e.what());
    }
    const bool ok = gs::test::failures() == before;
    failed_cases += !ok;
    std::cout << (ok ? "[ OK ]   " : "[FAIL]   ") << c.name << "\n";
  }
  std::cout << run - failed_cases << "/" << run << " tests passed\n";
  return failed_cases == 0 && run > 0 ? 0 : 1;
}
