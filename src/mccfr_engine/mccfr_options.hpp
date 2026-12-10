// nlhe_mccfr's engine options and checkpoint state (MC6, MC10; mccfr.md §6, mc10.md §3), shared by the backends
// of preflop-rooted spots (preflop_backend.cpp) and of standalone three-way postflop spots (flop_backend.cpp, MC14).
// Internal to gpusolver_mccfr.
#pragma once

#include <array>
#include <cstdint>
#include <string>

#include <nlohmann/json.hpp>

#include "gpusolver/mccfr/trainer.hpp"
#include "gpusolver/pushfold/pushfold.hpp"

namespace gs::mccfr_engine::detail {

using nlohmann::json;
using pushfold::TerminalModel;

struct Options {
  bool pushfold = false;
  mccfr::TrainerOptions trainer;
  TerminalModel model = TerminalModel::kTrueGame;
  double checkpoint_every_s = 1800;
  std::string checkpoint_file;
  int64_t metric_deals = 1 << 16;
  // MC19: node values (nlhe_engine.hpp ValueOptions): at most value_deals deals, until every shown value's standard
  // error is under value_se_bb, within value_seconds.
  int64_t value_deals = int64_t(1) << 22;
  // value_seconds leaves room under 1 s for the rest of a query (MC19's target: a root query under 1 s).
  double value_se_bb = 0.05, value_seconds = 0.75;
  std::string tables_dir;
  bool expected_showdown = true;  // nlhe_game.hpp: heads-up showdowns in expectation
  std::string resume_file;
  pushfold::SolveOptions pf;
  json given = json::object();  // the options as given (provenance; a resume starts from them)
  // MC10: the postflop card abstraction (absent or an all-zero fingerprint: none chosen, flop roots stay
  // equity leaves) and the pruning threshold factor.
  std::string abs_fingerprint, abs_file_hint, abs_id;
  std::array<uint32_t, 3> buckets{1000, 1000, 1000};
  bool buckets_given = false;
  double prune_c = 1000;
  uint64_t prune_start_round = 100;
  bool prune_start_given = false;
};

bool zero_fingerprint(const std::string& fp);
// An abstraction is chosen: a fingerprint that is not all zeros.
bool abstraction_chosen(const Options& o);
// EngineOptions::engine_json of nlhe_mccfr (or pushfold_exact). Throws std::invalid_argument naming the bad member.
Options parse_options(const std::string& text, bool pushfold_engine, bool has_flop_roots);
// MC19: the value options of files opened from now on (value_deals, value_se_bb, value_seconds of the result;
// the defaults unless a test set them with set_open_value_options, preflop_backend.hpp).
Options open_value_options();
// set_open_value_options (preflop_backend.hpp): engine_json syntax, those three members only; empty restores the
// defaults. False, and nothing changes, for any other member or a bad value.
bool set_open_values(const std::string& json_text);
// The gs.sol/2 `state` header object of a Full save, and back.
json state_to_json(const mccfr::TrainerState& s, double prune_c);
mccfr::TrainerState state_from_json(const json& j);
// An abstraction file_hint that does not resolve from the working directory: the file of that name next to the
// solution file, if there is one (else the hint unchanged).
std::string hint_near(const std::string& hint, const std::string& solution_path);

}  // namespace gs::mccfr_engine::detail
