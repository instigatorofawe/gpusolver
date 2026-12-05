#include "metal/context.h"

#include <sstream>
#include <stdexcept>

extern "C" {
extern const unsigned char gpusolver_metallib_begin[];
extern const unsigned char gpusolver_metallib_end[];
extern const int gpusolver_metallib_is_source;
}

namespace gs::metal {

namespace {
std::string to_std(NSString* s) { return s ? std::string(s.UTF8String) : std::string(); }
}  // namespace

Context::Context() {
  device_ = MTLCreateSystemDefaultDevice();
  if (!device_) throw std::runtime_error("No Metal device available");
  queue_ = [device_ newCommandQueue];
  if (!queue_) throw std::runtime_error("Failed to create Metal command queue");

  const size_t len = static_cast<size_t>(gpusolver_metallib_end - gpusolver_metallib_begin);
  NSError* err = nil;
  if (gpusolver_metallib_is_source) {
    runtime_compiled_ = true;
    NSString* src = [[NSString alloc] initWithBytes:gpusolver_metallib_begin
                                             length:len
                                           encoding:NSUTF8StringEncoding];
    MTLCompileOptions* opts = [MTLCompileOptions new];
    opts.mathMode = MTLMathModeFast;
    library_ = [device_ newLibraryWithSource:src options:opts error:&err];
  } else {
    // The payload lives in the binary's __DATA,__const section for the process
    // lifetime, so no copy/free is needed.
    dispatch_data_t data = dispatch_data_create(gpusolver_metallib_begin, len, nullptr,
                                                DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    library_ = [device_ newLibraryWithData:data error:&err];
  }
  if (!library_) {
    throw std::runtime_error("Failed to load Metal library: " + to_std(err.localizedDescription));
  }
}

id<MTLComputePipelineState> Context::pipeline(const std::string& kernel_name) {
  if (auto it = pipelines_.find(kernel_name); it != pipelines_.end()) return it->second;
  id<MTLFunction> fn = [library_ newFunctionWithName:@(kernel_name.c_str())];
  if (!fn) throw std::runtime_error("Metal kernel not found: " + kernel_name);
  NSError* err = nil;
  id<MTLComputePipelineState> pso = [device_ newComputePipelineStateWithFunction:fn error:&err];
  if (!pso) {
    throw std::runtime_error("Failed to build pipeline " + kernel_name + ": " +
                             to_std(err.localizedDescription));
  }
  pipelines_.emplace(kernel_name, pso);
  return pso;
}

id<MTLBuffer> Context::shared_buffer(size_t bytes) {
  id<MTLBuffer> buf = [device_ newBufferWithLength:bytes options:MTLResourceStorageModeShared];
  if (!buf) throw std::runtime_error("Metal buffer allocation failed");
  return buf;
}

id<MTLBuffer> Context::wrap(void* ptr, size_t bytes) {
  id<MTLBuffer> buf = [device_ newBufferWithBytesNoCopy:ptr
                                                 length:bytes
                                                options:MTLResourceStorageModeShared
                                            deallocator:nil];
  if (!buf) throw std::runtime_error("Metal newBufferWithBytesNoCopy failed (alignment?)");
  return buf;
}

std::string Context::description() const {
  std::ostringstream os;
  os << to_std(device_.name)
     << " | unified_memory=" << (device_.hasUnifiedMemory ? "yes" : "no")
     << " | recommended_working_set=" << (device_.recommendedMaxWorkingSetSize >> 20) << " MiB"
     << " | max_buffer=" << (device_.maxBufferLength >> 20) << " MiB"
     << " | max_threadgroup_mem=" << device_.maxThreadgroupMemoryLength << " B"
     << " | shaders=" << (runtime_compiled_ ? "runtime-compiled" : "offline metallib");
  return os.str();
}

}  // namespace gs::metal
