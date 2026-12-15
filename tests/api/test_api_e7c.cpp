// E7c (gui.md §4, gui_contracts.md §4.5, §4.10): E7b's follow-ups.
// - Hybrid continuation through the facade: a hybrid Full save continued on hybrid equals the hybrid job that never
//   stopped (bitwise: the state/<street> sections); cpu and hybrid saves continue on the other backend; the first
//   batch of a continuation warms the GPU.
// - Job::build_from_file reports every file problem through Progress::error with a typed code (kIo, kFormat,
//   kUnsupported, kInvalidArgument), like any failed build.
// - Solution::save (Save As): an opened Standard file re-saves as Standard, an opened Full file as Standard or Full
//   (its state copied, so the new file continues like the old one), with parent_solution_id; a live view saves like
//   Job::save and goes stale with its build.
// - JobCore: typed build errors, the warm-up on the first batch of a build, and queries posted during a batch are
//   answered before the batch's exploitability check (gui_s3b.md, Failures 2) without changing any result.
#include <atomic>
#include <cmath>
#include <functional>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <new>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "../test_framework.hpp"
#include "gpusolver/api/engine.hpp"
#include "gsol/gsol.hpp"
#include "gsol/json.hpp"
#include "session/job_core.hpp"
#include "session/solve_backend.hpp"

using namespace gs;
namespace fs = std::filesystem;

namespace {

// S2-like turn spot (as test_gsol_e7b.cpp): QsJh2h8d, pot 120, stacks 940.
const char* kS2 =
    R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
    R"("start":{"street":"turn","board":"QsJh2h8d","pot":120},)"
    R"("seats":[{"id":"BB","stack":940,"range":"99-22,AJs-A2s,KJs-K9s,QJs-Q9s,J9s+,T8s+,97s+,86s+,75s+,64s+,54s,AJo,KJo,QJo"},)"
    R"({"id":"BTN","stack":940,"range":"AA-22,AKs-A2s,KQs-KTs,QJs-QTs,JTs,T9s,98s,87s,76s,65s,AKo-ATo,KQo,KJo,QJo"}],)"
    R"("tree":{"kind":"sizes","syntax":"pio","sizes":{"turn":[{"seat":"BB","bet":"75","raise":"3x"},)"
    R"({"seat":"BTN","bet":"75","raise":"3x"}],"river":[{"seat":"BB","bet":"75","raise":""},)"
    R"({"seat":"BTN","bet":"75","raise":""}]}}})";

template <class T, void (*Release)(T*)>
struct Ref {
  T* p = nullptr;
  explicit Ref(T* x = nullptr) : p(x) {}
  Ref(const Ref&) = delete;
  ~Ref() {
    if (p) Release(p);
  }
  T* operator->() const { return p; }
  explicit operator bool() const { return p != nullptr; }
};
using JobRef = Ref<api::Job, gs_api_job_release>;
using SolRef = Ref<api::Solution, gs_api_solution_release>;

api::Progress wait_state(api::Job& j, api::JobState s, double seconds = 120) {
  api::Progress p;
  const auto t0 = std::chrono::steady_clock::now();
  while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < seconds) {
    p = j.progress(UINT64_MAX);
    if (p.state == s || p.state == api::JobState::kFailed) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return p;
}

api::EngineOptions opts(const char* backend, int threads) {
  api::EngineOptions o;
  o.threads = threads;
  o.engine_json = std::string(R"({"backend":")") + backend + R"(","isomorphism":true})";
  return o;
}

// A per-process folder (parallel worktrees and test runs must not share files), removed at exit.
struct ScopedTempDir {
  fs::path dir;
  explicit ScopedTempDir(const char* prefix) {
#ifdef _WIN32
    const long long pid = static_cast<long long>(_getpid());
#else
    const long long pid = static_cast<long long>(getpid());
#endif
    const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
    dir = fs::temp_directory_path() / (std::string(prefix) + "_" + std::to_string(pid) + "_" + std::to_string(ts));
    fs::create_directories(dir);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
};

std::string tmp(const std::string& name) {
  static const ScopedTempDir d("gpusolver_e7c");
  return (d.dir / name).string();
}

bool run_to(api::Job& j, uint32_t iterations) {
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = iterations;
  if (!j.go(t).ok()) return false;
  const api::Progress p = wait_state(j, api::JobState::kFinished);
  return p.state == api::JobState::kFinished && p.iteration == iterations;
}

std::string state_bytes(const std::string& file) {
  const solfile::FileInfo fi = solfile::read_info(file);
  std::string out;
  for (const char* n : {"state/flop", "state/turn", "state/river"})
    if (const solfile::SectionRef* s = fi.find(n)) out += std::string(n) + ":" + solfile::read_section(fi, *s);
  return out;
}
std::string section_bytes(const std::string& file, const std::string& name) {
  const solfile::FileInfo fi = solfile::read_info(file);
  const solfile::SectionRef* s = fi.find(name);
  return s ? solfile::read_section(fi, *s) : std::string("<missing>");
}

bool log_has(api::Job& j, const std::string& prefix, int* count = nullptr) {
  int n = 0;
  for (const std::string& l : j.progress(0).log) n += l.rfind(prefix, 0) == 0;
  if (count) *count = n;
  return n > 0;
}

// A job built (and run to `n`) on `backend`; returns the backend the job reports.
std::string build_and_run(api::Job& j, const char* backend, int threads, uint32_t n) {
  CHECK(j.build(kS2, opts(backend, threads)).ok());
  const api::Progress p = wait_state(j, api::JobState::kReady);
  CHECK(p.state == api::JobState::kReady);
  CHECK(run_to(j, n));
  return p.backend;
}

}  // namespace

// ---- Hybrid continuation (bitwise on the same backend and board split), and across backends.
TEST(api_e7c_continue_hybrid_bitwise) {
  constexpr uint32_t n1 = 5, n2 = 11;
  const std::string full1 = tmp("h_n1.isol"), a = tmp("h_a.isol"), b = tmp("h_b.isol"), c = tmp("h_c.isol");
  api::Status st;
  std::string backend;
  {  // A: hybrid, Full save at n1, then on to n2 in the same job.
    JobRef job(api::job_create("hu_postflop", st));
    backend = build_and_run(*job.p, "hybrid", 3, n1);
    CHECK(job->save(full1, api::SaveMode::kFull).status.ok());
    CHECK(run_to(*job.p, n2));
    CHECK(job->save(a, api::SaveMode::kFull).status.ok());
  }
  if (backend != "hybrid")
    std::printf("    NOTE: no GPU here (backend %s): the hybrid rule is checked on cpu\n", backend.c_str());
  {  // B: a new hybrid job continues the hybrid save (another thread count).
    JobRef job(api::job_create("hu_postflop", st));
    CHECK(job->build_from_file(full1, opts("hybrid", 2)).ok());
    const api::Progress p = wait_state(*job.p, api::JobState::kReady);
    CHECK(p.state == api::JobState::kReady && p.iteration == n1 && p.backend == backend);
    if (p.state != api::JobState::kReady) std::fprintf(stderr, "    build_from_file: %s\n", p.error.message.c_str());
    CHECK(log_has(*job.p, "Restored the solver state at iteration 5 (" + backend + ")"));
    CHECK(!log_has(*job.p, "Continuing a Full save on cpu"));
    CHECK(run_to(*job.p, n2));
    // The first batch of the continuation warms the GPU (it starts at n1, not 0), once.
    int warm = 0;
    log_has(*job.p, "Warming GPU", &warm);
    CHECK_EQ(warm, log_has(*job.p, "GPU: ") ? 1 : 0);
    CHECK(job->save(b, api::SaveMode::kFull).status.ok());
  }
  {  // C: never stopped.
    JobRef job(api::job_create("hu_postflop", st));
    build_and_run(*job.p, "hybrid", 4, n2);
    CHECK(job->save(c, api::SaveMode::kFull).status.ok());
  }
  const std::string sa = state_bytes(a), sb = state_bytes(b), sc = state_bytes(c);
  CHECK(!sa.empty());
  CHECK(sa == sb);
  CHECK(sa == sc);
  CHECK(section_bytes(a, "strategy/river") == section_bytes(b, "strategy/river"));
  CHECK(section_bytes(a, "summary/root") == section_bytes(c, "summary/root"));

  // Across backends: the hybrid save continues on cpu, a cpu save on hybrid. Not bitwise (each backend rounds
  // its own way); the continuation starts at the saved iteration on the requested backend and keeps solving.
  const std::string cfull = tmp("c_n1.isol"), d = tmp("h_then_c.isol"), e = tmp("c_then_h.isol");
  {
    JobRef job(api::job_create("hu_postflop", st));
    CHECK(build_and_run(*job.p, "cpu", 3, n1) == "cpu");
    CHECK(job->save(cfull, api::SaveMode::kFull).status.ok());
  }
  const struct {
    const std::string& from;
    const char* on;
    const std::string& out;
  } cross[] = {{full1, "cpu", d}, {cfull, "hybrid", e}};
  for (const auto& x : cross) {
    JobRef job(api::job_create("hu_postflop", st));
    CHECK(job->build_from_file(x.from, opts(x.on, 3)).ok());
    const api::Progress p = wait_state(*job.p, api::JobState::kReady);
    CHECK(p.state == api::JobState::kReady && p.iteration == n1);
    CHECK(p.backend == (std::string(x.on) == "cpu" ? std::string("cpu") : backend));
    CHECK(run_to(*job.p, n2));
    CHECK(job->save(x.out, api::SaveMode::kFull).status.ok());
    const solfile::FileInfo fi = solfile::read_info(x.out);
    const solfile::FileInfo src = solfile::read_info(x.from);
    CHECK(fi.header["state"]["iteration"].as_int() == int64_t(n2));
    CHECK(fi.header["provenance"]["parent_solution_id"].as_string() == src.header["solution_id"].as_string());
  }
  // Mixed continuations stay close to the run that made the state (hybrid_suite continuation_across_backends):
  // compare the stored exploitability (summary/root) at n2.
  auto expl = [](const std::string& f) {
    const solfile::json::Value v = solfile::json::parse(section_bytes(f, "summary/root"));
    return v["exploitability_pct"].as_number();
  };
  const double ea = expl(a), ed = expl(d), ee = expl(e);
  std::printf("    at %u: hybrid %.6f%%, hybrid then cpu %.6f%%, cpu then hybrid %.6f%% pot\n", n2, ea, ed, ee);
  CHECK(std::fabs(ed - ea) <= 0.05 * ea);
  for (const std::string& f : {full1, a, b, c, cfull, d, e}) std::remove(f.c_str());
}

// ---- build_from_file: every refusal through Progress::error with a typed code (the call only enqueues).
TEST(api_e7c_build_from_file_errors) {
  api::Status st;
  const std::string standard = tmp("err_std.isol"), full = tmp("err_full.isol");
  {
    JobRef job(api::job_create("hu_postflop", st));
    build_and_run(*job.p, "cpu", 2, 3);
    CHECK(job->save(standard, api::SaveMode::kStandard).status.ok());
    CHECK(job->save(full, api::SaveMode::kFull).status.ok());
  }
  std::ofstream(tmp("err_garbage.isol")) << "not a solution";
  std::string damaged;
  {
    std::ifstream f(full, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    damaged = ss.str();
    const solfile::FileInfo fi = solfile::read_info(full);
    const solfile::SectionRef* s = fi.find("state/river");
    CHECK(s != nullptr);
    if (s) damaged[size_t(fi.data_start + s->offset + s->length - 1)] ^= char(0xFF);
    std::ofstream(tmp("err_damaged.isol"), std::ios::binary) << damaged;
  }
  struct Case {
    std::string file;
    api::EngineOptions o;
    api::Code code;
    const char* text;
  };
  api::EngineOptions bad = opts("cpu", 2);
  bad.engine_json = "{not json";
  api::EngineOptions bad_backend = opts("cpu", 2);
  bad_backend.engine_json = R"({"backend":"gpu"})";
  const Case cases[] = {
      {tmp("no_such_file.isol"), opts("cpu", 2), api::Code::kIo, "cannot open"},
      {tmp("err_garbage.isol"), opts("cpu", 2), api::Code::kFormat, "not a gs.sol file"},
      {standard, opts("cpu", 2), api::Code::kUnsupported, "only Full saves"},
      {full, bad, api::Code::kInvalidArgument, "engine options"},
      {full, bad_backend, api::Code::kInvalidArgument, "backend"},
      {tmp("err_damaged.isol"), opts("cpu", 2), api::Code::kFormat, "state/river"},
  };
  JobRef job(api::job_create("hu_postflop", st));
  for (const Case& c : cases) {
    CHECK(job->build_from_file(c.file, c.o).ok());  // a Build: accepted, fails on the worker
    const api::Progress p = wait_state(*job.p, api::JobState::kFailed);
    CHECK(p.state == api::JobState::kFailed);
    CHECK(p.error.code == c.code);
    CHECK(p.error.message.find(c.text) != std::string::npos);
    if (p.error.code != c.code || p.error.message.find(c.text) == std::string::npos)
      std::fprintf(stderr, "    %s: code %d, %s\n", c.file.c_str(), int(p.error.code), p.error.message.c_str());
    CHECK(log_has(*job.p, "Build failed: "));
  }
  // A failed continuation leaves the job buildable; a good file then continues.
  CHECK(job->build_from_file(full, opts("cpu", 2)).ok());
  const api::Progress p = wait_state(*job.p, api::JobState::kReady);
  CHECK(p.state == api::JobState::kReady && p.iteration == 3 && p.error.ok());
  // A plain build's errors are typed the same way: a wrong spot is kInvalidArgument.
  CHECK(job->build(R"({"schema":"gs.spot/2"})", opts("cpu", 2)).ok());
  CHECK(wait_state(*job.p, api::JobState::kFailed).error.code == api::Code::kInvalidArgument);
  // The stub engine: the header is read before its backend, so a missing file is kIo there too.
  JobRef stub(api::job_create("hu_postflop_stub", st));
  CHECK(stub->build_from_file(tmp("no_such_file.isol"), {}).ok());
  CHECK(wait_state(*stub.p, api::JobState::kFailed).error.code == api::Code::kIo);
  for (const char* f : {"err_std.isol", "err_full.isol", "err_garbage.isol", "err_damaged.isol"})
    std::remove(tmp(f).c_str());
}

// ---- Solution::save (Save As).
TEST(api_e7c_solution_save) {
  api::Status st;
  const std::string standard = tmp("sv_std.isol"), full = tmp("sv_full.isol");
  std::string std_id, full_id;
  {
    JobRef job(api::job_create("hu_postflop", st));
    build_and_run(*job.p, "cpu", 3, 4);
    SolRef live(job->solution());
    CHECK(bool(live));
    // A live view saves like Job::save (Finished here).
    const api::SaveResult r = live->save(standard, api::SaveMode::kStandard);
    CHECK(r.status.ok());
    std_id = r.solution_id;
    const api::SaveResult f = job->save(full, api::SaveMode::kFull);
    CHECK(f.status.ok());
    full_id = f.solution_id;
    // Running: the C8 table refuses (as Job::save); after a rebuild the old view is stale.
    api::Targets t;
    t.target_metric = 0;
    t.max_iterations = 400;
    CHECK(job->go(t).ok());
    CHECK(!live->save(tmp("sv_running.isol"), api::SaveMode::kStandard).status.ok());
    CHECK(job->stop().ok());
    wait_state(*job.p, api::JobState::kStopped);
    CHECK(job->build(kS2, opts("cpu", 3)).ok());
    wait_state(*job.p, api::JobState::kReady);
    CHECK(live->save(tmp("sv_stale.isol"), api::SaveMode::kStandard).status.code == api::Code::kStale);
  }
  const char* required[] = {"tree", "hands", "boards", "strategy/turn", "strategy/river", "summary/root"};
  for (const int32_t mode : {api::kLoadDefault, api::kLoadBrowseOnly}) {
    {  // An opened Standard file: Standard or Lean.
      SolRef s(api::solution_open(standard, mode, st));
      CHECK(st.ok() && bool(s));
      if (!s) continue;
      CHECK_EQ(s->capabilities().save_modes,
               (1u << uint32_t(api::SaveMode::kStandard)) | (1u << uint32_t(api::SaveMode::kLean)));
      const std::string out = tmp("sv_std_again.isol");
      const api::SaveResult r = s->save(out, api::SaveMode::kStandard);
      CHECK(r.status.ok() && r.solution_id != std_id && !r.solution_id.empty());
      for (const char* n : required) CHECK(section_bytes(out, n) == section_bytes(standard, n));
      const solfile::FileInfo fi = solfile::read_info(out);
      CHECK(fi.header["provenance"]["parent_solution_id"].as_string() == std_id);
      CHECK(fi.header["save_mode"].as_string() == "standard");
      CHECK(fi.find("summary/nodes") != nullptr && fi.find("values/turn") != nullptr);
      const api::SaveResult rf = s->save(tmp("sv_std_full.isol"), api::SaveMode::kFull);
      CHECK(rf.status.code == api::Code::kUnsupported);
      CHECK(s->save(tmp("sv_norivers.isol"), api::SaveMode::kNoRivers).status.code == api::Code::kUnsupported);
      CHECK(s->save(tmp("no_dir/x/y.isol"), api::SaveMode::kStandard).status.code != api::Code::kOk);
      std::remove(out.c_str());
    }
    {  // An opened Full file: Standard, Full, or Lean; the Full copy continues exactly like the original.
      SolRef s(api::solution_open(full, mode, st));
      CHECK(st.ok() && bool(s));
      if (!s) continue;
      CHECK_EQ(s->capabilities().save_modes,
               (1u << uint32_t(api::SaveMode::kStandard)) | (1u << uint32_t(api::SaveMode::kFull)) |
                   (1u << uint32_t(api::SaveMode::kLean)));
      const std::string out = tmp("sv_full_again.isol"), out_std = tmp("sv_full_std.isol");
      const api::SaveResult r = s->save(out, api::SaveMode::kFull);
      CHECK(r.status.ok());
      CHECK(state_bytes(out) == state_bytes(full));
      for (const char* n : required) CHECK(section_bytes(out, n) == section_bytes(full, n));
      const solfile::FileInfo fi = solfile::read_info(out), src = solfile::read_info(full);
      CHECK(fi.header["save_mode"].as_string() == "full");
      CHECK(solfile::json::canonical(fi.header["state"]) == solfile::json::canonical(src.header["state"]));
      CHECK(fi.header["provenance"]["parent_solution_id"].as_string() == full_id);
      CHECK(s->save(out_std, api::SaveMode::kStandard).status.ok());
      CHECK(solfile::read_info(out_std).header["save_mode"].as_string() == "standard");
      CHECK(api::probe_solution(out).resumable && !api::probe_solution(out_std).resumable);
      // Continue the copy and the original to 9: same state.
      std::string cont[2];
      for (int k = 0; k < 2; ++k) {
        JobRef job(api::job_create("hu_postflop", st));
        CHECK(job->build_from_file(k == 0 ? full : out, opts("cpu", 2)).ok());
        CHECK(wait_state(*job.p, api::JobState::kReady).iteration == 4);
        CHECK(run_to(*job.p, 9));
        cont[k] = tmp(k == 0 ? "sv_cont0.isol" : "sv_cont1.isol");
        CHECK(job->save(cont[k], api::SaveMode::kFull).status.ok());
      }
      CHECK(state_bytes(cont[0]) == state_bytes(cont[1]));
      for (const std::string& f : {out, out_std, cont[0], cont[1]}) std::remove(f.c_str());
    }
  }
  {  // Saving over the opened file itself, then again as Full: the second save reads the new file's sections.
    const std::string copy = tmp("sv_self.isol");
    fs::copy_file(full, copy, fs::copy_options::overwrite_existing);
    SolRef s(api::solution_open(copy, api::kLoadDefault, st));
    CHECK(bool(s));
    if (s) {
      const api::SaveResult r1 = s->save(copy, api::SaveMode::kFull);
      CHECK(r1.status.ok());
      CHECK(state_bytes(copy) == state_bytes(full));
      const api::SaveResult r2 = s->save(tmp("sv_self2.isol"), api::SaveMode::kFull);
      CHECK(r2.status.ok());
      CHECK(state_bytes(tmp("sv_self2.isol")) == state_bytes(full));
      CHECK(solfile::read_info(tmp("sv_self2.isol")).header["provenance"]["parent_solution_id"].as_string() ==
            r1.solution_id);
    }
    std::remove(copy.c_str());
    std::remove(tmp("sv_self2.isol").c_str());
  }
  {  // A Full file saved over itself as Standard is a Standard file from then on: Standard only, not resumable.
    const std::string copy = tmp("sv_self_std.isol"), out = tmp("sv_self_std_full.isol");
    fs::copy_file(full, copy, fs::copy_options::overwrite_existing);
    SolRef s(api::solution_open(copy, api::kLoadDefault, st));
    CHECK(bool(s));
    if (s) {
      CHECK(s->capabilities().resumable);
      const api::SaveResult r = s->save(copy, api::SaveMode::kStandard);
      CHECK(r.status.ok());
      CHECK(!api::probe_solution(copy).resumable);
      const api::Capabilities c = s->capabilities();
      CHECK_EQ(c.save_modes,
               (1u << uint32_t(api::SaveMode::kStandard)) | (1u << uint32_t(api::SaveMode::kLean)));
      CHECK(!c.resumable);
      CHECK(s->provenance_json().find(full_id) != std::string::npos);  // the new file's provenance (parent)
      CHECK(s->save(out, api::SaveMode::kFull).status.code == api::Code::kUnsupported);
      CHECK(!fs::exists(out));
      CHECK(s->save(out, api::SaveMode::kStandard).status.ok());
      CHECK(solfile::read_info(out).header["provenance"]["parent_solution_id"].as_string() == r.solution_id);
    }
    for (const std::string& f : {copy, out}) std::remove(f.c_str());
  }
  {  // The opened Full file replaced on disk (its job continued and saved over it): a Full Save As refuses
     // (kIo) instead of copying the new file's bytes under the old header; Standard still saves from memory.
    const std::string src = tmp("sv_moved.isol"), out = tmp("sv_moved_out.isol");
    JobRef job(api::job_create("hu_postflop", st));
    build_and_run(*job.p, "cpu", 2, 4);
    CHECK(job->save(src, api::SaveMode::kFull).status.ok());
    SolRef s(api::solution_open(src, api::kLoadBrowseOnly, st));
    CHECK(bool(s));
    CHECK(run_to(*job.p, 9));
    CHECK(job->save(src, api::SaveMode::kFull).status.ok());
    if (s) {
      const api::SaveResult r = s->save(out, api::SaveMode::kFull);
      CHECK(r.status.code == api::Code::kIo);
      CHECK(r.status.message.find("changed on disk") != std::string::npos);
      CHECK(!fs::exists(out));
      CHECK(s->save(out, api::SaveMode::kStandard).status.ok());
      CHECK(solfile::read_info(out).header["save_mode"].as_string() == "standard");
    }
    for (const std::string& f : {src, out}) std::remove(f.c_str());
  }
  {  // The stub engine's loaded files save as Standard (its header-only format).
    JobRef job(api::job_create("hu_postflop_stub", st));
    CHECK(job->build("", {}).ok());
    wait_state(*job.p, api::JobState::kReady);
    CHECK(run_to(*job.p, 20));
    const std::string sf = tmp("sv_stub.isol");
    if (job->save(sf, api::SaveMode::kStandard).status.ok()) {
      SolRef s(api::solution_open(sf, api::kLoadDefault, st));
      CHECK(bool(s));
      if (s) CHECK(s->save(tmp("sv_stub2.isol"), api::SaveMode::kStandard).status.ok());
      if (s) CHECK(s->save(tmp("sv_stub3.isol"), api::SaveMode::kFull).status.code == api::Code::kUnsupported);
    }
    for (const char* f : {"sv_stub.isol", "sv_stub2.isol"}) std::remove(tmp(f).c_str());
  }
  for (const std::string& f : {standard, full}) std::remove(f.c_str());
}

// ---- Queries during a solve leave every result unchanged (they are now answered before the check).
TEST(api_e7c_queries_during_solve_change_nothing) {
  api::Status st;
  const std::string quiet = tmp("q_quiet.isol"), busy = tmp("q_busy.isol");
  for (int k = 0; k < 2; ++k) {
    JobRef job(api::job_create("hu_postflop", st));
    CHECK(job->build(kS2, opts("hybrid", 3)).ok());
    CHECK(wait_state(*job.p, api::JobState::kReady).state == api::JobState::kReady);
    std::atomic<bool> done{false};
    std::atomic<int> answered{0};
    std::thread q;
    if (k == 1) {
      api::Solution* live = job->solution();  // +1, released by the thread
      CHECK(live != nullptr);
      q = std::thread([&, s = live] {
        const char* paths[] = {"", "X", "B90", "X/B90", "X/X/D8c", "B90/C/D3s/X"};
        for (int i = 0; !done.load(); ++i) {
          api::NodeQuery nq;
          nq.path = paths[i % 6];
          nq.fields = api::kStrategy | api::kValues | api::kEquity;
          nq.allow_stale_values = (i % 3) != 0;  // some force a value pass in the middle of the solve
          if (s->node(nq).status.ok()) answered.fetch_add(1);
        }
        gs_api_solution_release(s);
      });
    }
    CHECK(run_to(*job.p, 24));
    done = true;
    if (q.joinable()) q.join();
    if (k == 1) std::printf("    %d queries answered during the solve\n", answered.load());
    CHECK(job->save(k == 0 ? quiet : busy, api::SaveMode::kFull).status.ok());
  }
  CHECK(state_bytes(quiet) == state_bytes(busy));
  std::remove(quiet.c_str());
  std::remove(busy.c_str());
}

// ---------------------------------------------------------------------------------------------------------
// JobCore with a fake backend
// ---------------------------------------------------------------------------------------------------------

namespace {

struct FakeScript {
  // build
  std::function<void(const session::BuildRequest&)> on_build;
  uint32_t start_iteration = 0;
  bool warmup = false;
  // run: the first batch waits until a query is pending on the core (set after create)
  std::weak_ptr<session::JobCore> core;
  bool wait_for_query_in_first_batch = false;
  std::atomic<int> queries_answered{0};
  std::atomic<int> answered_at_first_check{-1};
  std::atomic<int> batches{0}, checks{0};
};

class FakeBackend final : public session::SolveBackend {
 public:
  explicit FakeBackend(FakeScript* s) : s_(s) {}
  void build(const session::BuildRequest& req, const PhaseFn&, const LogFn&) override {
    if (s_->on_build) s_->on_build(req);
    it_ = s_->start_iteration;
  }
  std::string backend_name() const override { return "fake"; }
  uint64_t memory_bytes() const override { return 0; }
  api::Capabilities capabilities() const override { return {}; }
  std::string spot_json() const override { return "{}"; }
  std::string provenance_json() const override { return "{}"; }
  void set_performance(api::Performance, int32_t) override {}
  int32_t threads() const override { return 1; }
  bool needs_warmup() const override { return s_->warmup; }
  void iterate(uint32_t n) override {
    if (s_->batches.fetch_add(1) == 0 && s_->wait_for_query_in_first_batch) {
      // Hold the batch until the test's query waits in the queue (bounded: a broken test must not hang).
      const auto t0 = std::chrono::steady_clock::now();
      for (;;) {
        auto c = s_->core.lock();
        if (c && c->queries_pending()) break;
        if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(30)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
    it_ += n;
  }
  uint32_t iteration() const override { return it_; }
  api::MetricVec measure() override {
    if (s_->checks.fetch_add(1) == 0) s_->answered_at_first_check = s_->queries_answered.load();
    return {{"exploitability_pct", 100.0 / double(it_ + 1), it_}};
  }
  std::string primary_metric() const override { return "exploitability_pct"; }
  void value_pass() override {}
  uint32_t values_iteration() const override { return it_; }
  session::PathResolution resolve(const std::string&) override { return {}; }
  api::NavResult navigate(const api::NodeQuery&) override { return {}; }
  api::LineResult line(const std::string&) override { return {}; }
  api::NodeView node(const api::NodeQuery&) override {
    s_->queries_answered.fetch_add(1);
    return {};
  }
  api::ChanceView chance(const std::string&) override { return {}; }
  std::string canonical_path(const std::string&, api::Status&) override { return {}; }
  api::SaveResult save(const std::string&, api::SaveMode, const session::SaveContext&) override { return {}; }

 private:
  FakeScript* s_;
  uint32_t it_ = 0;
};

std::shared_ptr<session::JobCore> fake_core(FakeScript& s, session::JobCoreOptions o = {}) {
  o.simulated_ms_per_iteration = 1;
  api::Status st;
  auto core = session::JobCore::create(
      "fake", [&s](const std::string&, api::Status&) { return std::make_unique<FakeBackend>(&s); }, st, o);
  CHECK(st.ok() && core);
  s.core = core;
  return core;
}

bool wait_core(session::JobCore& c, api::JobState s, double seconds = 30) {
  const auto t0 = std::chrono::steady_clock::now();
  while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < seconds) {
    const api::JobState x = c.state();
    if (x == s) return true;
    if (x == api::JobState::kFailed && s != api::JobState::kFailed) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return false;
}

}  // namespace

TEST(api_e7c_job_core_query_answered_before_check) {
  // Every batch is 1 iteration and measures (check_every 1). The first batch holds until a query is queued, so
  // the query arrives during the batch: it must be answered before that batch's check, not after it.
  FakeScript s;
  s.wait_for_query_in_first_batch = true;
  session::JobCoreOptions o;
  o.fixed_batch = 1;
  o.check_every = 1;
  auto core = fake_core(s, o);
  CHECK(core->build("{}", {}).ok());
  CHECK(wait_core(*core, api::JobState::kReady));
  const uint64_t gen = core->generation();
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = 3;
  CHECK(core->go(t).ok());
  while (s.batches.load() == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  const api::Code c = core->query(gen, 0, [](session::SolveBackend& b) { (void)b.node({}); });
  CHECK(c == api::Code::kOk);
  CHECK(wait_core(*core, api::JobState::kFinished));
  CHECK_EQ(s.answered_at_first_check.load(), 1);  // answered between the iteration and the check
  CHECK(s.checks.load() >= 1);
  core->close();
}

TEST(api_e7c_job_core_typed_build_errors) {
  struct Case {
    std::function<void()> fail;
    api::Code code;
  };
  const Case cases[] = {
      {[] { throw session::BuildError(api::Code::kFormat, "bad file"); }, api::Code::kFormat},
      {[] { throw session::BuildError(api::Code::kUnsupported, "not full"); }, api::Code::kUnsupported},
      {[] { throw std::invalid_argument("bad spot"); }, api::Code::kInvalidArgument},
      {[] { throw std::runtime_error("engine bug"); }, api::Code::kInternal},
      {[] { throw std::bad_alloc(); }, api::Code::kOutOfMemory},
  };
  for (const Case& k : cases) {
    FakeScript s;
    s.on_build = [&](const session::BuildRequest&) { k.fail(); };
    auto core = fake_core(s);
    CHECK(core->build("{}", {}).ok());
    CHECK(wait_core(*core, api::JobState::kFailed));
    CHECK(core->progress(0).error.code == k.code);
    core->close();
  }
  {  // A prepare step runs on the worker first: it can complete the request or fail the build.
    FakeScript s;
    std::string seen;
    s.on_build = [&](const session::BuildRequest& r) { seen = r.spot_json; };
    auto core = fake_core(s);
    CHECK(core->build("", {}, [](session::BuildRequest& r) { r.spot_json = "{\"from\":\"prepare\"}"; }).ok());
    CHECK(wait_core(*core, api::JobState::kReady));
    CHECK(seen == "{\"from\":\"prepare\"}");
    const session::PrepareFn fail = [](session::BuildRequest&) {
      throw session::BuildError(api::Code::kIo, "cannot open x");
    };
    CHECK(core->build("", {}, fail).ok());
    CHECK(wait_core(*core, api::JobState::kFailed));
    const api::Progress p = core->progress(0);
    CHECK(p.error.code == api::Code::kIo && p.error.message == "cannot open x");
    core->close();
  }
}

// Progress takes the job's states in the order they happen (jobcore.md §6). The Build command's thread used to
// read the state (kBuilding), release the job's lock and only then update the board; when it was preempted there
// and the worker failed the build at once, the board's kFailed was overwritten by the stale kBuilding and stayed
// (mc14_api_three_way_flop stalled "in kBuilding with no phase" on a loaded box). Here the command thread is held
// for 200 ms between reading the state and publishing it, the window that preemption opened.
// The worker's build waits (up to 5 s) until the command thread is inside that window: otherwise, on a slow run
// (ASan with shards in parallel, 2026-12-13), the worker can fail the build before the command thread reads the
// state, the command thread then publishes kFailed itself, and the window is never exercised.
TEST(api_job_core_state_reaches_progress_in_order) {
  FakeScript s;
  std::atomic<bool> held{false};
  s.on_build = [&](const session::BuildRequest&) {
    for (int i = 0; i < 5000 && !held.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    throw std::invalid_argument("refused at once");
  };
  const std::thread::id commander = std::this_thread::get_id();
  session::JobCoreOptions o;
  o.on_publish_state = [&](api::JobState st) {
    if (st == api::JobState::kBuilding && std::this_thread::get_id() == commander && !held.exchange(true))
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
  };
  auto core = fake_core(s, o);
  CHECK(core->build("{}", {}).ok());
  CHECK(held.load());
  CHECK(wait_core(*core, api::JobState::kFailed));
  bool published = false;
  for (int i = 0; i < 2000 && !published; ++i) {
    published = core->progress(0).state == api::JobState::kFailed;
    if (!published) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  const api::Progress p = core->progress(0);
  CHECK(published);
  CHECK(p.state == api::JobState::kFailed && p.error.code == api::Code::kInvalidArgument);
  if (!published) std::fprintf(stderr, "  progress state %d with the job in kFailed\n", int(p.state));
  core->close();
}

TEST(api_e7c_job_core_warmup_on_first_batch_of_a_build) {
  // A continuation starts at its saved iteration: the GPU still warms on the build's first batch (only).
  FakeScript s;
  s.warmup = true;
  s.start_iteration = 40;
  session::JobCoreOptions o;
  o.fixed_batch = 2;
  auto core = fake_core(s, o);
  for (int build = 0; build < 2; ++build) {
    CHECK(core->build("{}", {}).ok());
    CHECK(wait_core(*core, api::JobState::kReady));
    CHECK_EQ(core->progress(0).iteration, 40u);
    api::Targets t;
    t.target_metric = 0;
    t.max_iterations = 46;
    CHECK(core->go(t).ok());
    CHECK(wait_core(*core, api::JobState::kFinished));
    int warm = 0;
    for (const std::string& l : core->progress(0).log) warm += l.rfind("Warming GPU", 0) == 0;
    CHECK_EQ(warm, build + 1);  // one per build (the log keeps the first build's line)
  }
  core->close();
}
