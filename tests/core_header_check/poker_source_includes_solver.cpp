// Negative fixture, scanned and never compiled: a gs_poker source that includes the HU solver, with a block
// comment after the include (which once hid it from the scan).
// gs_core_header_check_negative_poker_source expects cmake/core_header_check.cmake to reject it.
#include "gpusolver/range.hpp"
/* a comment before */ #include "gpusolver/solver.hpp" /* HU */
