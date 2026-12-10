// C7 fixtures (tests/fixtures/api) read back into C1 structs for the app-core tests.
#pragma once

#include <functional>
#include <string>

#include "gpusolver/api/types.hpp"

namespace gs::app::test {

std::string source_path(const std::string& rel);  // GPUSOLVER_SOURCE_DIR / rel
std::string read_text(const std::string& path);
gs::api::NavResult load_nav(const std::string& name);  // "nav_root" -> tests/fixtures/api/nav_root.json

// Polls `pred` every millisecond up to `seconds` x time_scale(); true when it held.
bool wait_until(double seconds, const std::function<bool()>& pred);

// MC19: in its scope, opened nlhe_mccfr / pushfold_exact files value each node on at most 16,384 deals with
// no time cap (mccfr_engine::set_open_value_options), not the defaults (up to 0.75 s a query), as the tests'
// jobs do with value_deals. A test that browses many nodes of an opened file stays fast, on any machine.
struct SmallOpenValueBudget {
  SmallOpenValueBudget();
  ~SmallOpenValueBudget();
  SmallOpenValueBudget(const SmallOpenValueBudget&) = delete;
  SmallOpenValueBudget& operator=(const SmallOpenValueBudget&) = delete;
};

}  // namespace gs::app::test
