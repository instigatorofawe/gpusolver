// gs.sol/1 compression (docs/design/gsol_format.md §4.4): the build links the pinned zstd release, never a
// system libzstd, so compressed chunks are byte-reproducible across machines.
#include <zstd.h>

#include <string>

#include "../test_framework.hpp"

TEST(api_zstd_pinned_release) {
  CHECK_EQ(ZSTD_versionNumber(), unsigned(GPUSOLVER_ZSTD_PINNED_VERSION));
  CHECK_EQ(unsigned(ZSTD_VERSION_NUMBER), unsigned(GPUSOLVER_ZSTD_PINNED_VERSION));
  std::string raw;
  for (int i = 0; i < 20000; ++i) raw.push_back(char("gs.sol/1 chunk "[i % 15] ^ (i / 997)));
  std::string z(ZSTD_compressBound(raw.size()), '\0');
  const size_t n = ZSTD_compress(z.data(), z.size(), raw.data(), raw.size(), 3);
  CHECK(!ZSTD_isError(n));
  z.resize(n);
  CHECK_EQ(ZSTD_getFrameContentSize(z.data(), z.size()), (unsigned long long)raw.size());
  std::string back(raw.size(), '\0');
  CHECK_EQ(ZSTD_decompress(back.data(), back.size(), z.data(), z.size()), raw.size());
  CHECK(back == raw);
}
