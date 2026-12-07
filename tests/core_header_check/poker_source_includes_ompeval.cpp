// Fixture, compiled: a gs_poker source that uses OMPEval (the stand-in in tests/api_header_check/include).
// Rejected by default (gs_core_header_check_negative_poker_source_ompeval); accepted when the library's
// sources may use "omp" (gs_core_header_check_poker_source_ompeval_allowed, the relaxation MC2 makes).
#include "gpusolver/range.hpp"
#include <omp/HandEvaluator.h>
