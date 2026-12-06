// Contract C4: node path vectors (tests/fixtures/path, generated from the engine's ActionTree by
// tools/path_vectors/make_path_vectors.py) checked against the facade. W0 runs them on the stub backend,
// whose S3-like tree is a subset of the engine tree (one raise per street), so only vectors whose path
// exists in the stub are compared; E3 runs the same test on the real navigation with every vector required.
#include <chrono>
#include <cstdio>
#include <fstream>
#include <thread>

#include "../test_framework.hpp"
#include "gpusolver/api/engine.hpp"
#include "mini_json.hpp"

using namespace gs::api;

namespace {
std::string fixture(const std::string& rel) { return std::string(GPUSOLVER_SOURCE_DIR) + "/" + rel; }

std::string read_file(const std::string& p) {
  std::ifstream f(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(f), {});
}

void run_vectors(const std::string& name, size_t min_matched) {
  const std::string spot_doc = read_file(fixture("schemas/examples/" + name + ".ispot"));
  Status st;
  Job* job = job_create("hu_postflop", st);
  CHECK(job != nullptr);
  if (!job) return;
  CHECK(job->build(spot_doc, {}).ok());  // the stub's tolerant scanner reads board/pot/stack from the doc
  for (int i = 0; i < 5000 && job->progress(0).state != JobState::kReady; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  Solution* sol = job->solution();
  CHECK(sol != nullptr);
  if (!sol) {
    gs_api_job_release(job);
    return;
  }
  const auto doc = gs::test::json::parse_file(fixture("tests/fixtures/path/" + name + ".json"));
  const auto& vs = doc["vectors"];
  size_t matched = 0, absent = 0;
  for (size_t i = 0; i < vs.size(); ++i) {
    const auto& v = vs[i];
    NodeQuery q;
    q.path = v["display"].str;
    q.fields = 0;
    q.with_line = false;
    const NavResult nav = sol->navigate(q);
    if (nav.status.code == Code::kNotFound) {  // outside the stub's smaller tree
      ++absent;
      continue;
    }
    CHECK(nav.status.ok());
    ++matched;
    const bool ok_pio = nav.node.header.pio_id == v["pio"].str;
    const bool ok_res = nav.node.resolved_path == v["resolved"].str;
    if (!ok_pio || !ok_res)
      std::fprintf(stderr, "  %s: pio %s (want %s) resolved %s (want %s)\n", v["display"].str.c_str(),
                   nav.node.header.pio_id.c_str(), v["pio"].str.c_str(), nav.node.resolved_path.c_str(),
                   v["resolved"].str.c_str());
    CHECK(ok_pio);
    CHECK(ok_res);
    Status ps;
    CHECK(sol->canonical_path(v["pio"].str, ps) == v["display"].str);
    CHECK(ps.ok());
  }
  std::printf("  %s: %zu vectors matched, %zu outside the stub tree\n", name.c_str(), matched, absent);
  CHECK(matched >= min_matched);
  gs_api_solution_release(sol);
  gs_api_job_release(job);
}
}  // namespace

TEST(api_path_vectors_S3_QsJh2h) { run_vectors("S3_QsJh2h", 1000); }
TEST(api_path_vectors_S3_QsJh2d) { run_vectors("S3_QsJh2d", 800); }
