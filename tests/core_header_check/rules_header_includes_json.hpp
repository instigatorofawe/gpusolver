// Negative fixture: a gpusolver_mccfr_rules header that pulls in the vendored nlohmann JSON (the rule compiler
// keeps it in its .cpp files). gs_core_header_check_negative_rules_json expects cmake/core_header_check.cmake to
// reject it even with SOURCE_THIRD_PARTY=json, which covers sources only.
#pragma once
#include <nlohmann/json.hpp>
