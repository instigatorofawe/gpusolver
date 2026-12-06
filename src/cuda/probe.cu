// Device queries, completion polling, the vec_add smoke kernel (probe.metal) and shared launch helpers.
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>

#include "cuda/common.cuh"
#include "cuda/launch.h"

namespace gs::cuda {

namespace {

__global__ void vec_add_kernel(const float* a, const float* b, float* c, uint32_t n) {
  const uint32_t i = blockIdx.x * blockDim.x + threadIdx.x;
  if (i < n) c[i] = a[i] + b[i];
}

}  // namespace

int device_count() {
  int n = 0;
  if (cudaGetDeviceCount(&n) != cudaSuccess) {
    (void)cudaGetLastError();  // clear the (non-sticky) initialization error
    return 0;
  }
  return n;
}

cudaError_t device_info(int dev, DeviceInfo* out) {
  if (!out) return cudaErrorInvalidValue;
  *out = DeviceInfo{};
  cudaError_t e = cudaSetDevice(dev);
  if (e != cudaSuccess) return e;
  cudaDeviceProp p;
  if ((e = cudaGetDeviceProperties(&p, dev)) != cudaSuccess) return e;
  std::memcpy(out->name, p.name, sizeof(out->name) - 1);  // both 256 bytes; the last stays 0
  out->major = p.major;
  out->minor = p.minor;
  out->multiprocessors = p.multiProcessorCount;
  out->max_smem_per_block = p.sharedMemPerBlockOptin;
  return cudaMemGetInfo(&out->free_bytes, &out->total_bytes);
}

cudaError_t launch_vec_add(const float* a, const float* b, float* c, uint32_t n, cudaStream_t stream) {
  if (n == 0) return cudaSuccess;
  constexpr uint32_t kThreads = 256;
  vec_add_kernel<<<(n + kThreads - 1) / kThreads, kThreads, 0, stream>>>(a, b, c, n);
  return cudaGetLastError();
}

cudaError_t poll_event(cudaEvent_t event) { return cudaEventQuery(event); }

cudaError_t wait_event(cudaEvent_t event, double spin_us) {
  using clock = std::chrono::steady_clock;
  const auto spin_end = clock::now() + std::chrono::nanoseconds(int64_t(spin_us * 1e3));
  for (;;) {
    const cudaError_t e = cudaEventQuery(event);
    if (e != cudaErrorNotReady) return e;
    if (clock::now() >= spin_end) std::this_thread::sleep_for(std::chrono::microseconds(20));
  }
}

namespace detail {

cudaError_t allow_dynamic_smem(const void* kernel, size_t bytes, std::atomic<size_t>* limit) {
  // The default limit is 48 KiB for static + dynamic shared memory together, so the dynamic share depends on
  // the kernel's static arrays: read it from the kernel itself (cudaFuncGetAttributes) on first use instead of
  // assuming 48 KiB. *limit is 0 until then.
  if (bytes <= limit->load(std::memory_order_acquire)) return cudaSuccess;
  // Serialized, so the attribute only ever grows (two racing launches must not lower it).
  static std::mutex mu;
  const std::lock_guard<std::mutex> lock(mu);
  size_t cur = limit->load(std::memory_order_relaxed);
  if (cur == 0) {
    cudaFuncAttributes attr;
    if (const cudaError_t e = cudaFuncGetAttributes(&attr, kernel)) return e;
    cur = size_t(attr.maxDynamicSharedSizeBytes);
    limit->store(cur, std::memory_order_release);
  }
  if (bytes <= cur) return cudaSuccess;
  const cudaError_t e = cudaFuncSetAttribute(kernel, cudaFuncAttributeMaxDynamicSharedMemorySize, int(bytes));
  if (e != cudaSuccess) return e;
  limit->store(bytes, std::memory_order_release);
  return cudaSuccess;
}

}  // namespace detail

}  // namespace gs::cuda
