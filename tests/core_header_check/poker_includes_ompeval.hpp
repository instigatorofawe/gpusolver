// Negative fixture: a gs_poker header that pulls in OMPEval (a 7-card evaluator keeps it in its .cpp).
// gs_core_header_check_negative_poker_ompeval expects cmake/core_header_check.cmake to reject it.
#pragma once
#include "omp/HandEvaluator.h"
