// v0.2 wave A integration (docs/design/v02_wave_a.md): checks across the packages that each package's own
// tests cannot make alone.
// - E7b x E9 x E6 x JobCore: a continued Full save (Job::build_from_file) reports the saved iteration at Ready,
//   and after running on, its runout reports, line frequencies, categories and outline equal those of the job
//   that never stopped, exactly (the cpu continuation is bitwise, so every query is too);
// - E7b x E9 x E6: an opened Standard file answers runouts with values below the root (E7b's per-node values
//   for opened files), the average row's identity with the chance node holds on it, and a browse-only open
//   answers every v0.2 query exactly like a default open.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "../temp_dir.hpp"
#include "../test_framework.hpp"
#include "gpusolver/api/engine.hpp"

using namespace gs::api;

namespace {

template <class T, void (*Release)(T*)>
struct Ref {
  T* p = nullptr;
  explicit Ref(T* x = nullptr) : p(x) {}
  Ref(const Ref&) = delete;
  Ref(Ref&& o) noexcept : p(o.p) { o.p = nullptr; }
  Ref& operator=(Ref&& o) noexcept {
    std::swap(p, o.p);
    return *this;
  }
  ~Ref() {
    if (p) Release(p);
  }
  T* operator->() const { return p; }
  T& operator*() const { return *p; }
  explicit operator bool() const { return p != nullptr; }
};
using JobRef = Ref<Job, gs_api_job_release>;
using SolRef = Ref<Solution, gs_api_solution_release>;

// Flop QsJh2h (clubs and diamonds interchangeable), small ranges (E9's test flop).
const char* kFlop =
    R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
    R"("players":[{"id":"BB","role":"OOP","stack":80},{"id":"BTN","role":"IP","stack":80}],)"
    R"("start":{"street":"flop","board":"QsJh2h","pot":40},)"
    R"("ranges":{"BB":"AA,KK,KQs,JTs,T9s,A5s","BTN":"QQ,JJ,AKs,98s,KJs,AK"},)"
    R"("tree":{"kind":"sizes","sizes":{"flop":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}],)"
    R"("turn":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}],)"
    R"("river":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}]}}})";

const char* kTemplates[] = {"X/X/D*", "B20/C/D*/X", "X/X/D8c/X/X/D*"};
const char* kLines[] = {"B20/C/D8d/X", "X/X/D8c/X/X/D4h"};
const char* kCategoryNodes[] = {"-", "X/X/D8c", "B20/C/D8d/X", "X/X/D8c/X/X/D4h"};
constexpr uint32_t kRunoutFields = kStrategy | kValues | kEquity;

EngineOptions cpu(int threads) {
  EngineOptions o;
  o.threads = threads;
  o.engine_json = R"({"backend":"cpu","isomorphism":true})";
  return o;
}

Progress wait_for(Job& j, JobState s, int seconds = 120) {
  Progress p;
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
  while (std::chrono::steady_clock::now() < end) {
    p = j.progress(0);
    if (p.state == s || p.state == JobState::kFailed) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return p;
}

bool run_to(Job& j, uint32_t iterations) {
  Targets t;
  t.target_metric = 0;
  t.max_iterations = iterations;
  if (!j.go(t).ok()) return false;
  const Progress p = wait_for(j, JobState::kFinished);
  return p.state == JobState::kFinished && p.iteration == iterations;
}

std::string tmp_path(const std::string& name) {
  static const gs::test::ScopedTempDir d("gpusolver_wave_a");
  return d.file(name);
}

// Exact equality (bitwise for finite doubles).
bool same(const DoubleVec& a, const DoubleVec& b) { return a == b; }
bool same_row(const RunoutRow& a, const RunoutRow& b) {
  return a.card == b.card && a.available == b.available && a.state == b.state &&
         a.representative == b.representative && a.path == b.path && a.weight == b.weight &&
         a.target_freq == b.target_freq && same(a.action_freq, b.action_freq) && same(a.seat_ev, b.seat_ev) &&
         same(a.seat_equity, b.seat_equity) && same(a.seat_combos, b.seat_combos) &&
         same(a.action_ev_avg, b.action_ev_avg);
}
void check_same_report(const RunoutReport& a, const RunoutReport& b, const char* what) {
  CHECK(a.status.ok() && b.status.ok());
  CHECK(a.chance_path == b.chance_path && a.street == b.street && a.target_kind == b.target_kind);
  CHECK_EQ(a.actor, b.actor);
  CHECK_EQ(a.actions.size(), b.actions.size());
  CHECK_EQ(a.rows.size(), b.rows.size());
  int differ = 0;
  for (size_t i = 0; i < a.rows.size() && i < b.rows.size(); ++i) differ += !same_row(a.rows[i], b.rows[i]);
  CHECK(same_row(a.average, b.average));
  CHECK_EQ(differ, 0);
  if (differ) std::fprintf(stderr, "  %s %s: %d rows differ\n", what, a.template_path.c_str(), differ);
}

NavResult nav(Solution& s, const std::string& path, uint32_t fields) {
  NodeQuery q;
  q.path = path;
  q.fields = fields;
  return s.navigate(q);
}

// runouts, kLineFreq, kCategories and the outline of `a` and `b` are equal, exactly.
void check_same_v02_queries(Solution& a, Solution& b, const char* what) {
  for (const char* t : kTemplates) check_same_report(a.runouts(t, kRunoutFields), b.runouts(t, kRunoutFields), what);
  for (const char* l : kLines) {
    const NavResult x = nav(a, l, kStrategy | kReach | kLineFreq), y = nav(b, l, kStrategy | kReach | kLineFreq);
    CHECK(x.status.ok() && y.status.ok());
    CHECK_EQ(x.line.size(), y.line.size());
    for (size_t i = 0; i < x.line.size() && i < y.line.size(); ++i) CHECK(x.line[i].line_freq == y.line[i].line_freq);
    CHECK(x.node.header.line_freq > 0 && x.node.header.line_freq == y.node.header.line_freq);
  }
  for (const char* n : kCategoryNodes) {
    const NavResult x = nav(a, n, kCategories), y = nav(b, n, kCategories);
    CHECK(x.status.ok() && y.status.ok());
    CHECK_EQ(x.node.made_category.size(), size_t(kNumCombos));
    CHECK(x.node.made_category == y.node.made_category && x.node.draw_flags == y.node.draw_flags);
  }
  const TreeOutline x = a.outline("-", -1), y = b.outline("-", -1);
  CHECK(x.status.ok() && y.status.ok());
  CHECK_EQ(x.total_nodes, y.total_nodes);
  CHECK_EQ(x.nodes.size(), y.nodes.size());
  for (size_t i = 0; i < x.nodes.size() && i < y.nodes.size(); ++i)
    CHECK(x.nodes[i].path == y.nodes[i].path && x.nodes[i].pot == y.nodes[i].pot);
}

}  // namespace

// A Full save at n1 continued to n2 in a new job (other thread count) = the job that never stopped, for every
// v0.2 query; the continued job shows the saved iteration at Ready (JobCore publishes the backend's counter).
TEST(api_wave_a_continued_v02_queries) {
  constexpr uint32_t n1 = 6, n2 = 13;
  const std::string full = tmp_path("n1.isol");
  Status st;
  JobRef a(job_create("hu_postflop", st));
  CHECK(a->build(kFlop, cpu(3)).ok());
  CHECK(wait_for(*a.p, JobState::kReady).state == JobState::kReady);
  CHECK_EQ(a->progress(0).iteration, 0u);
  CHECK(run_to(*a.p, n1));
  CHECK(a->save(full, SaveMode::kFull).status.ok());
  CHECK(run_to(*a.p, n2));

  JobRef b(job_create("hu_postflop", st));
  CHECK(b->build_from_file(full, cpu(2)).ok());
  const Progress ready = wait_for(*b.p, JobState::kReady);
  CHECK(ready.state == JobState::kReady);
  CHECK_EQ(ready.iteration, n1);
  CHECK(run_to(*b.p, n2));

  SolRef sa(a->solution()), sb(b->solution());
  CHECK(bool(sa) && bool(sb));
  if (sa && sb) {
    CHECK(sb->capabilities().runouts && sb->capabilities().resumable);
    check_same_v02_queries(*sa.p, *sb.p, "continued");
  }
  std::remove(full.c_str());
}

// An opened Standard file: runout rows carry values below the root (E7b evaluates opened files), the average
// row equals the chance node (E9 §2.4, the values are fresh), and a browse-only open answers like a default one.
TEST(api_wave_a_opened_v02_queries) {
  const std::string file = tmp_path("std.isol");
  Status st;
  JobRef job(job_create("hu_postflop", st));
  CHECK(job->build(kFlop, cpu(2)).ok());
  CHECK(wait_for(*job.p, JobState::kReady).state == JobState::kReady);
  CHECK(run_to(*job.p, 30));
  CHECK(job->save(file, SaveMode::kStandard).status.ok());
  SolRef def(solution_open(file, kLoadDefault, st));
  CHECK(st.ok() && bool(def));
  SolRef browse(solution_open(file, kLoadBrowseOnly, st));
  CHECK(st.ok() && bool(browse));
  if (!def || !browse) return;
  CHECK(browse->memory_bytes() < def->memory_bytes());
  for (const char* t : {"X/X/D*", "B20/C/D*"}) {
    const RunoutReport r = def->runouts(t, kRunoutFields);
    CHECK(r.status.ok());
    int with_values = 0, available = 0;
    for (const RunoutRow& row : r.rows) {
      if (!row.available) continue;
      ++available;
      with_values += row.seat_ev.size() == 2 && row.seat_equity.size() == 2;
    }
    CHECK(available > 0 && with_values == available);
    CHECK(r.values_iteration == r.iteration);
    const NavResult c = nav(*def.p, r.chance_path, kReach | kValues | kEquity);
    CHECK(c.status.ok());
    CHECK(r.average.seat_ev.size() == 2 && c.node.seat_ev.size() == 2);
    for (size_t s = 0; s < 2 && s < r.average.seat_ev.size() && s < c.node.seat_ev.size(); ++s) {
      CHECK_NEAR(r.average.seat_ev[s], c.node.seat_ev[s], 2e-3 * std::max(1.0, std::fabs(c.node.seat_ev[s])));
      CHECK_NEAR(r.average.seat_equity[s], c.node.seat_equity[s], 1e-5);
    }
  }
  check_same_v02_queries(*def.p, *browse.p, "browse-only");
  std::remove(file.c_str());
}
