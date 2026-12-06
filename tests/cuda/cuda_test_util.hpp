// Helpers of the CUDA kernel tests (tests/cuda, built only with GPUSOLVER_ENABLE_CUDA): device buffers, error
// checks. Host code compiled by clang; the kernels are reached only through cuda/launch.h.
#pragma once

#include <cuda_runtime_api.h>

#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

#include "cuda/launch.h"
#include "test_framework.hpp"

namespace gs::test {

// Throws on a CUDA error (the test harness reports the exception as a failure of the current test).
inline void cuda_ok(cudaError_t e, const char* what) {
  if (e != cudaSuccess)
    throw std::runtime_error(std::string(what) + ": " + cudaGetErrorName(e) + " (" + cudaGetErrorString(e) + ")");
}
#define CUDA_OK(expr) ::gs::test::cuda_ok((expr), #expr)

// Owning device allocation of n elements of T.
template <class T>
class DeviceBuffer {
 public:
  DeviceBuffer() = default;
  explicit DeviceBuffer(size_t n) { alloc(n); }
  explicit DeviceBuffer(const std::vector<T>& v) {
    alloc(v.size());
    upload(v);
  }
  ~DeviceBuffer() {
    if (p_) cudaFree(p_);
  }
  DeviceBuffer(const DeviceBuffer&) = delete;
  DeviceBuffer& operator=(const DeviceBuffer&) = delete;

  void alloc(size_t n) {
    if (p_) cudaFree(p_);
    p_ = nullptr;
    n_ = n;
    CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&p_), std::max<size_t>(n, 1) * sizeof(T)));
  }
  void zero() { CUDA_OK(cudaMemset(p_, 0, std::max<size_t>(n_, 1) * sizeof(T))); }
  void upload(const std::vector<T>& v) {
    if (v.size() > n_) throw std::length_error("DeviceBuffer::upload");
    if (!v.empty()) CUDA_OK(cudaMemcpy(p_, v.data(), v.size() * sizeof(T), cudaMemcpyHostToDevice));
  }
  std::vector<T> download() const {
    std::vector<T> v(n_);
    if (n_) CUDA_OK(cudaMemcpy(v.data(), p_, n_ * sizeof(T), cudaMemcpyDeviceToHost));
    return v;
  }
  T* get() const { return p_; }
  size_t size() const { return n_; }

 private:
  T* p_ = nullptr;
  size_t n_ = 0;
};

// Free device memory now (cudaMemGetInfo).
inline size_t cuda_free_bytes() {
  size_t free = 0, total = 0;
  CUDA_OK(cudaMemGetInfo(&free, &total));
  return free;
}

}  // namespace gs::test
