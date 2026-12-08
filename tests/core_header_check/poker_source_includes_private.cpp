// Negative fixture, scanned and never compiled: a gs_poker source that includes a private HU engine header by
// a relative path, with a block comment after it (comments must not hide an include).
// gs_core_header_check_negative_poker_source_private expects cmake/core_header_check.cmake to reject it.
#include "gpusolver/range.hpp"
#include "../core/solver_common.hpp" /* HU engine internals */
