// Negative fixture: an "API" header that pulls in an engine header (gpusolver/ outside gpusolver/api/).
// gpusolver_api_header_check_negative_engine expects cmake/api_header_check.cmake to reject it.
#pragma once
#include "gpusolver/internal/engine_detail.hpp"
