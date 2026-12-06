// Negative fixture: an "API" header that pulls in OMPEval. gpusolver_api_header_check_negative_ompeval expects
// cmake/api_header_check.cmake to reject it.
#pragma once
#include "omp/HandEvaluator.h"
