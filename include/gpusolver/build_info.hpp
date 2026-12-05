#pragma once

#include <string>

namespace gs {

// Compile-time description of this build (version, enabled backends, flags).
std::string build_info();

}  // namespace gs
