// Negative fixture, compiled: a gs_poker source whose include closure reaches an HU engine header through
// another header. gs_core_header_check_negative_poker_source_closure expects
// cmake/core_header_check.cmake to reject it.
#include "gpusolver/range.hpp"
#include "poker_includes_hu.hpp"
