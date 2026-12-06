#include "gpusolver/build_info.hpp"

#include <sstream>

namespace gs {

std::string build_info() {
  std::ostringstream os;
  os << "gpusolver 0.1.0"
     << " metal=" << (GPUSOLVER_HAS_METAL ? "on" : "off")
     << " cuda=" << (GPUSOLVER_HAS_CUDA ? "on" : "off")
     << " accelerate=" << (GPUSOLVER_HAS_ACCELERATE ? "on" : "off")
#if defined(NDEBUG)
     << " build=release";
#else
     << " build=debug";
#endif
  return os.str();
}

}  // namespace gs
