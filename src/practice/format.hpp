// TR1 (docs/design/trainer.md §7.1, §8, Decision 5): JSON hand record and generic text hand history export.
#pragma once

#include <string>

#include "gpusolver/api/practice.hpp"

namespace gs::practice {

// Complete canonical JSON hand record (schema "gs.hand/1"), replayable from seed + start_path.
std::string record_to_json(const api::PracticeHandRecord& rec);

// Generic online-poker plain-text hand history export (no third-party product names).
std::string record_to_text_hh(const api::PracticeHandRecord& rec);

}  // namespace gs::practice
