// Minimal PNG writer (RGBA8, stored deflate blocks: no compression library needed) for window snapshots.
#pragma once

#include <cstdint>
#include <string>

namespace isolver {

bool write_png_rgba(const std::string& path, const uint8_t* rgba, uint32_t width, uint32_t height,
                    std::string* error = nullptr);

}  // namespace isolver
