// Expected sha256 of each equity table file as gs_equity_tables writes it (docs/design/mc2t.md §5). The
// tables are exact, so these never change unless the file format or the table definition does; a change is
// a format change and goes with a version bump in tables.cpp.
#include "gpusolver/equity/tables.hpp"

namespace gs::equity {

std::string_view expected_sha256(TableKind kind) {
  switch (kind) {
    case TableKind::kHuClass:
      return "e3ed895af24f9d45882e090709ee27a160cb141dca177d40ab74b2c2e3cf4a50";
    case TableKind::kHuCombo:
      return "4e699a4ea6040ea60cae5394065402f05adc7d053eb087cddc06d9fbed315446";
    case TableKind::kThreeway:
      return "524b6dd0cba6bb4432516699b5ba06886f287e31026c25db7cbb32c4cb94dfd8";
    case TableKind::kDeadClass:
      return "fe282eea843d2ce06444618899a79aa04ec004526ddce7c044888fde51c52e0f";
  }
  return "";
}

}  // namespace gs::equity
