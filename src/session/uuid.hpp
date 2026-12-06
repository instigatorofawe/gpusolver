// UUIDv7 (RFC 9562) strings for SolutionID (gui.md §5.1): 48-bit Unix milliseconds, then random bits.
#pragma once

#include <string>

namespace gs::session {

std::string make_uuid_v7();
// True for "xxxxxxxx-xxxx-7xxx-[89ab]xxx-xxxxxxxxxxxx" (lowercase hex).
bool is_uuid_v7(const std::string& s);

}  // namespace gs::session
