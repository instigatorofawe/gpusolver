// SolveBackend over the synthetic StubGame (W0 stub; replaced by the HU engine adapter in E1-E4/E7a).
#pragma once

#include <memory>
#include <string>

#include "session/solve_backend.hpp"

namespace gs::api::stub {

struct StubBackendOptions {
  double ms_per_iteration = 8;  // simulated work per iteration (sleep)
  bool needs_warmup = false;    // simulate the hybrid "warming GPU" phase
};

std::unique_ptr<session::SolveBackend> make_stub_backend(StubBackendOptions opts = {});

// Tests: while held, the first batch of a stub with needs_warmup (the simulated warm-up, "hu_postflop_stub_warmup")
// does not finish until the hold is released (or after 60 s), so a test sees the "warming GPU" phase for as long
// as it needs instead of sampling an 8 ms window (app_ua6_running_phases_fit_the_state_template). Default: not held.
void hold_warmup(bool hold);

// A built stub backend at a fixed iteration with values, as solution_open returns for any file. `engine_json`: the
// options it is built with (UA2: the file's provenance.derived_from as {"derived_from": {...}}).
std::unique_ptr<session::SolveBackend> make_loaded_stub_backend(const std::string& spot_json, uint32_t iteration,
                                                                bool full = false, const std::string& engine_json = "");

// Default spot of the stub (S3 QsJh2h, SRP ranges), as gs.spot/2 text.
const std::string& default_stub_spot_json();

}  // namespace gs::api::stub
