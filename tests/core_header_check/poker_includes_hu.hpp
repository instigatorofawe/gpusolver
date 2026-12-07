// Negative fixture: a gs_poker header that pulls in a heads-up engine header (isomorphism stays with the HU
// engine, preflop_scope.md §7.1). gs_core_header_check_negative_poker_hu expects
// cmake/core_header_check.cmake to reject it.
#pragma once
#include "gpusolver/cards.hpp"
#include "gpusolver/isomorphism.hpp"
