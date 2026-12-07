// About iSolver metadata: app name, version (CMake project version + git describe when available),
// PolyForm Noncommercial 1.0.0 license with Required Notice, and third-party notices matching README.md.
// Pure C++ (part of isolver_shell), so isolver_shell_tests checks it without a window system.
#pragma once

#include <string>
#include <vector>

namespace isolver {

struct ThirdPartyNotice {
  std::string component;
  std::string detail;  // usage and license
};

struct AboutInfo {
  std::string app_name;
  std::string version;
  std::string summary;
  std::string license;
  std::vector<ThirdPartyNotice> third_party;
  std::string credits;
};

AboutInfo about_info();

}  // namespace isolver
