#include "gpusolver/mccfr/trainer.hpp"

namespace gs::mccfr {

const char* mode_name(Mode m) { return m == Mode::kDeterministic ? "deterministic" : "hogwild"; }

void TrainerOptions::validate() const {
  const auto bad = [](const std::string& msg) { throw std::invalid_argument("mccfr option " + msg); };
  if (iterations_per_round == 0) bad("traversals_per_iteration: must be at least 1");
  if (epoch_iterations % iterations_per_round)
    bad("discount.epoch_iterations: " + std::to_string(epoch_iterations) +
        " is not a multiple of traversals_per_iteration (" + std::to_string(iterations_per_round) + ")");
  if (pruning.enabled && !(pruning.probability >= 0 && pruning.probability <= 1))
    bad("pruning.probability: must be from 0 to 1");
  if (mode == Mode::kDeterministic) {
    if (batch == 0) bad("batch: must be at least 1");
    if (iterations_per_round % batch)
      bad("traversals_per_iteration: " + std::to_string(iterations_per_round) + " is not a multiple of batch (" +
          std::to_string(batch) + ")");
  }
}

}  // namespace gs::mccfr
