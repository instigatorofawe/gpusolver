#include "about_info.hpp"

#ifndef ISOLVER_VERSION
#define ISOLVER_VERSION "0.1.0"
#endif

#ifndef ISOLVER_VERSION_DISPLAY
#define ISOLVER_VERSION_DISPLAY ISOLVER_VERSION
#endif

namespace isolver {

AboutInfo about_info() {
  AboutInfo a;
  a.app_name = "iSolver";
  a.version = ISOLVER_VERSION_DISPLAY;
  a.summary =
      "A heads-up no-limit hold'em postflop solver: vector-form Discounted CFR over the public tree, "
      "on the CPU and the GPU.";
  a.license =
      "Licensed under the PolyForm Noncommercial License 1.0.0 (noncommercial use only).\n"
      "Required Notice: Copyright 2026 Ran Liu (https://github.com/instigatorofawe/gpusolver)";
  a.third_party = {
      {"OMPEval (fork), libdivide", "Hand evaluation — ISC; libdivide: zlib"},
      {"Eigen", "CPU vector math — MPL-2.0"},
      {"zstd", ".isol compression — BSD-3-Clause"},
      {"nlohmann/json", "JSON parsing (vendored) — MIT"},
      {"Slint",
       "GUI toolkit (linked statically) — Slint Royalty-free Desktop, Mobile, and Web Applications License 2.0 "
       "(requires the \"About Slint\" attribution above)"},
      {"CUDA runtime (cudart)",
       "Optional NVIDIA GPU backend when built with CUDA (linked, not bundled) — NVIDIA CUDA Toolkit EULA"},
  };
  a.credits =
      "Discounted CFR (Brown & Sandholm). Interaction model after PioSOLVER; all code and text are our own. "
      "Slint is built from source with Cargo, so the GUI binary also includes the Rust crates Slint depends on "
      "under their respective licenses.";
  return a;
}

}  // namespace isolver
