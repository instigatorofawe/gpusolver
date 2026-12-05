#include <cstring>
#include <exception>

#include "test_framework.hpp"

int main(int argc, char** argv) {
  const char* filter = argc > 1 ? argv[1] : nullptr;
  int run = 0, failed_cases = 0;
  for (const auto& c : gs::test::registry()) {
    if (filter && !std::strstr(c.name.c_str(), filter)) continue;
    ++run;
    const int before = gs::test::failures();
    try {
      c.fn();
    } catch (const std::exception& e) {
      gs::test::report(c.name.c_str(), 0, std::string("uncaught exception: ") + e.what());
    }
    const bool ok = gs::test::failures() == before;
    failed_cases += !ok;
    std::cout << (ok ? "[ OK ]   " : "[FAIL]   ") << c.name << "\n";
  }
  std::cout << run - failed_cases << "/" << run << " tests passed\n";
  return failed_cases == 0 && run > 0 ? 0 : 1;
}
