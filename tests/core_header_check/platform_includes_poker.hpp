// Negative fixture: a gs_platform header that pulls in a gs_poker header (the layer above it).
// gs_core_header_check_negative_platform_poker expects cmake/core_header_check.cmake to reject it.
#pragma once
#include "gpusolver/platform.hpp"
#include "gpusolver/cards.hpp"
