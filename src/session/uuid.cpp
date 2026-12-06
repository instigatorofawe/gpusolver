#include "session/uuid.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <random>

namespace gs::session {

std::string make_uuid_v7() {
  static thread_local std::mt19937_64 rng{std::random_device{}()};
  const uint64_t ms = uint64_t(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
          .count());
  const uint64_t r1 = rng(), r2 = rng();
  uint8_t b[16];
  for (int i = 0; i < 6; ++i) b[i] = uint8_t(ms >> (40 - 8 * i));
  for (int i = 6; i < 16; ++i) b[i] = uint8_t((i < 11 ? r1 : r2) >> (8 * (i % 8)));
  b[6] = uint8_t(0x70 | (b[6] & 0x0F));  // version 7
  b[8] = uint8_t(0x80 | (b[8] & 0x3F));  // variant 10
  char out[37];
  std::snprintf(out, sizeof out, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[0], b[1],
                b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
  return out;
}

bool is_uuid_v7(const std::string& s) {
  if (s.size() != 36) return false;
  for (size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (c != '-') return false;
    } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
      return false;
    }
  }
  return s[14] == '7' && (s[19] == '8' || s[19] == '9' || s[19] == 'a' || s[19] == 'b');
}

}  // namespace gs::session
