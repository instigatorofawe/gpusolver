// Spot fixtures shared by the api tests (E4).
#pragma once

#include <fstream>
#include <sstream>
#include <string>

namespace gs::test_spot {

inline std::string read_file(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}
inline std::string source_path(const std::string& rel) {
  return std::string(GPUSOLVER_SOURCE_DIR) + "/" + rel;
}
// The S3 golden's gs.spotdoc/2 document (schemas/examples/S3_QsJh2h.ispot); check_spot accepts it whole.
inline std::string s3_spot_json() { return read_file(source_path("schemas/examples/S3_QsJh2h.ispot")); }

}  // namespace gs::test_spot
