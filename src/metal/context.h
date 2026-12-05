// Objective-C++ only. Owns the Metal device, command queue and the embedded
// shader library; hands out compute pipelines by kernel name.
#pragma once

#import <Metal/Metal.h>

#include <string>
#include <unordered_map>

namespace gs::metal {

class Context {
 public:
  // Throws std::runtime_error if no Metal device is available or the embedded
  // shader library fails to load/compile.
  Context();

  id<MTLDevice> device() const { return device_; }
  id<MTLCommandQueue> queue() const { return queue_; }
  id<MTLLibrary> library() const { return library_; }

  // Cached compute pipeline for `kernel_name` (throws if missing).
  id<MTLComputePipelineState> pipeline(const std::string& kernel_name);

  // Buffer in unified memory (MTLStorageModeShared): CPU and GPU see the same bytes.
  id<MTLBuffer> shared_buffer(size_t bytes);

  // Wraps existing page-aligned CPU memory without copying (length must be a
  // multiple of the page size). Caller keeps ownership of the memory.
  id<MTLBuffer> wrap(void* ptr, size_t bytes);

  // True if shaders were compiled at runtime from embedded source.
  bool runtime_compiled() const { return runtime_compiled_; }

  std::string description() const;

 private:
  id<MTLDevice> device_ = nil;
  id<MTLCommandQueue> queue_ = nil;
  id<MTLLibrary> library_ = nil;
  bool runtime_compiled_ = false;
  std::unordered_map<std::string, id<MTLComputePipelineState>> pipelines_;
};

}  // namespace gs::metal
