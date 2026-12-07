#include "about_info.hpp"

#include "isolver_version.hpp"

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
      {"OMPEval (fork), libdivide",
       "Hand evaluation — ISC (Copyright (c) 2016, Timo A.); libdivide: zlib (Copyright (C) 2010 ridiculous_fish)"},
      {"Eigen 5.0.1",
       "CPU vector math — MPL-2.0 (Copyright (C) 2007-2011 Benoit Jacob, 2008 Gael Guennebaud, Eigen contributors)"},
      {"Zstandard (zstd) 1.5.7",
       ".isol compression — BSD-3-Clause (Copyright (c) Meta Platforms, Inc. and affiliates)"},
      {"nlohmann/json 3.11.3",
       "JSON parsing (vendored) — MIT (Copyright (c) 2013-2023 Niels Lohmann)"},
      {"SQLite 3.54.1", "Solution library index (linked statically) — public domain"},
      {"Slint v1.19.1",
       "GUI toolkit (linked statically) — Slint Royalty-free Desktop, Mobile, and Web Applications License 2.0 "
       "(Copyright © SixtyFPS GmbH; requires the \"About Slint\" attribution above)"},
      {"CUDA runtime (cudart)",
       "Optional NVIDIA GPU backend when built with CUDA (linked dynamically, not bundled in CPU packages) — "
       "NVIDIA CUDA Toolkit EULA"},
  };
  a.credits =
      "Discounted CFR (Brown & Sandholm). Interaction model after the established desktop solvers; all code "
      "and text are our own. See Full License Texts above (and THIRD_PARTY_NOTICES.txt / "
      "THIRD_PARTY_NOTICES_RUST.txt) for verbatim license texts and Slint's transitive Rust crate notices.";
  return a;
}

}  // namespace isolver
