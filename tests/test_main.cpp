#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <exception>
#include <string>
#include <vector>

#include "test_framework.hpp"

// Usage: <tests> [filter...]. A case runs when its name contains any plain filter (all cases when there is none)
// and none of the "-"-prefixed ones: `gpusolver_tests session thread_pool -slow` runs the cases naming
// session or thread_pool, except those naming slow. `--list` prints the selected names instead of running them.
// `--shard i/n` keeps every n-th selected case, starting at the i-th (0-based): the sanitizer builds split the
// large binaries into n ctest entries this way (cmake/GpusolverSanitize.cmake, gs_add_suite_test).
// Environment: GPUSOLVER_TEST_SKIP=a,b,... adds exclusions (the sanitizer CI's fast subset,
// tools/sanitizers/fast_skip.txt); GPUSOLVER_TEST_TIMES=1 also prints "[ RUN ] name" before each case and appends
// each case's wall time. Output is flushed after every case, so a run that ctest kills at its timeout still shows
// the cases that finished (and, with GPUSOLVER_TEST_TIMES, the one that was running).
int main(int argc, char** argv) {
  std::vector<std::string> include, exclude;
  bool list = false;
  int shard = 0, shards = 1;  // --shard i/n: only every n-th selected case, starting at the i-th (0-based)
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--list") == 0) list = true;
    else if (std::strcmp(argv[i], "--shard") == 0) {
      if (i + 1 >= argc || std::sscanf(argv[i + 1], "%d/%d", &shard, &shards) != 2 || shards < 1 || shard < 0 ||
          shard >= shards) {
        std::cerr << "--shard: expected i/n with 0 <= i < n\n";
        return 2;
      }
      ++i;
    } else if (argv[i][0] == '-' && argv[i][1] != '\0') exclude.emplace_back(argv[i] + 1);
    else include.emplace_back(argv[i]);
  }
  if (const char* skip = std::getenv("GPUSOLVER_TEST_SKIP")) {
    for (const char* p = skip; *p;) {
      const char* e = std::strchr(p, ',');
      const std::string f(p, e ? e : p + std::strlen(p));
      if (!f.empty()) exclude.push_back(f);
      p = e ? e + 1 : p + f.size();
    }
  }
  auto selected = [&](const std::string& name) {
    for (const auto& f : exclude)
      if (name.find(f) != std::string::npos) return false;
    if (include.empty()) return true;
    for (const auto& f : include)
      if (name.find(f) != std::string::npos) return true;
    return false;
  };
  const bool times = std::getenv("GPUSOLVER_TEST_TIMES") != nullptr;
  int run = 0, failed_cases = 0;
  int nth = -1;
  for (const auto& c : gs::test::registry()) {
    if (!selected(c.name)) continue;
    if (++nth % shards != shard) continue;
    if (list) {
      std::cout << c.name << "\n";
      continue;
    }
    ++run;
    if (times) {
      std::cout << "[ RUN ]  " << c.name << "\n";
      std::cout.flush();
      std::fflush(stdout);
    }
    const int before = gs::test::failures();
    const auto t0 = std::chrono::steady_clock::now();
    try {
      c.fn();
    } catch (const std::exception& e) {
      gs::test::report(c.name.c_str(), 0, std::string("uncaught exception: ") + e.what());
    }
    const bool ok = gs::test::failures() == before;
    failed_cases += !ok;
    std::cout << (ok ? "[ OK ]   " : "[FAIL]   ") << c.name;
    if (times)
      std::cout << "  " << std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() << " s";
    std::cout << "\n";
    std::cout.flush();
    std::fflush(stdout);
  }
  if (list) return 0;
  std::cout << run - failed_cases << "/" << run << " tests passed\n";
  return failed_cases == 0 && run > 0 ? 0 : 1;
}
