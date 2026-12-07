// Negative fixture: a gs_poker header that reaches a private HU engine header under src/ by a relative path
// (outside include/, so no "gpusolver/" name to match). gs_core_header_check_negative_poker_private expects
// cmake/core_header_check.cmake to reject it.
#pragma once
#include "gpusolver/cards.hpp"
#include "../../src/core/simd.hpp"
