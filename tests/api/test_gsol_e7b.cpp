// E7b (gui.md §4, gui_contracts.md §4.5): Full saves and continuing them (bitwise on cpu), the optional sections
// (summaries, values) and their reader, a v0.1 file opened and saved again, and the browse-only arena.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <thread>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "../test_framework.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/solver_cpu.hpp"
#include "gpusolver/solver_hybrid.hpp"  // kHasGpuDevice
#include "gpusolver/tree_layout.hpp"
#include "gsol/gsol.hpp"
#include "gsol/hu_solution.hpp"
#include "gsol/json.hpp"
#include "session/hu_backend.hpp"
#include "session/hu_spot.hpp"
#include "session/job_core.hpp"

using namespace gs;
namespace fs = std::filesystem;
namespace sj = gs::solfile::json;

namespace {

// S1 (river, pfs-ref S1: SRP ranges on QsJh2h8d3c, 33% / 75% pot bets, 3x raises).
const char* kS1 =
    R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
    R"("players":[{"id":"BB","role":"OOP","stack":900},{"id":"BTN","role":"IP","stack":900}],)"
    R"("start":{"street":"river","board":"QsJh2h8d3c","pot":200},)"
    R"("ranges":{"BB":"99-22,AJs-A2s,AJo-A8o,KJs-K2s,KJo-K9o,QJs-Q4s,Q9o+,J6s+,J9o+,T6s+,T9o,96s+,98o,85s+,75s+,64s+,53s+,43s",)"
    R"("BTN":"22+,A2s+,A2o+,K2s+,K8o+,Q5s+,Q9o+,J7s+,J9o+,T7s+,T9o,96s+,86s+,75s+,64s+,54s"},)"
    R"("tree":{"kind":"sizes","syntax":"pio","sizes":{"river":[{"seat":"BB","bet":"33,75","raise":"3x"},)"
    R"({"seat":"BTN","bet":"33,75","raise":"3x"}]}}})";

// S2-like turn spot (pfs-ref R2 without rake): QsJh2h8d, pot 120, stacks 940.
std::string s2_spot(const std::string& rake = "") {
  return std::string(R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1)") + rake +
         R"(},"players":[{"id":"BB","role":"OOP","stack":940},{"id":"BTN","role":"IP","stack":940}],)"
         R"("start":{"street":"turn","board":"QsJh2h8d","pot":120},)"
         R"("ranges":{"BB":"99-22,AJs-A2s,KJs-K9s,QJs-Q9s,J9s+,T8s+,97s+,86s+,75s+,64s+,54s,AJo,KJo,QJo",)"
         R"("BTN":"AA-22,AKs-A2s,KQs-KTs,QJs-QTs,JTs,T9s,98s,87s,76s,65s,AKo-ATo,KQo,KJo,QJo"},)"
         R"("tree":{"kind":"sizes","syntax":"pio","sizes":{"turn":[{"seat":"BB","bet":"75","raise":"3x"},)"
         R"({"seat":"BTN","bet":"75","raise":"3x"}],"river":[{"seat":"BB","bet":"75","raise":""},)"
         R"({"seat":"BTN","bet":"75","raise":""}]}}})";
}
// R2: the same with pfs-ref R2's 4% rake without a cap.
std::string r2_spot() { return s2_spot(R"(,"rake":{"pct":4})"); }

// Small flop spot (summary/turns and values/flop need a flop root).
const char* kFlop =
    R"({"schema":"gs.spot/1","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
    R"("players":[{"id":"BB","role":"OOP","stack":80},{"id":"BTN","role":"IP","stack":80}],)"
    R"("start":{"street":"flop","board":"QsJh2h","pot":40},)"
    R"("ranges":{"BB":"AA,KK,KQs,JTs,T9s,A5s","BTN":"QQ,JJ,AKs,98s,KJs,AK"},)"
    R"("tree":{"kind":"sizes","sizes":{"flop":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}],)"
    R"("turn":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}],)"
    R"("river":[{"seat":"BB","bet":"a","raise":""},{"seat":"BTN","bet":"a","raise":""}]}}})";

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

api::EngineOptions cpu(int threads) {
  api::EngineOptions o;
  o.threads = threads;
  o.engine_json = R"({"backend":"cpu","isomorphism":true})";
  return o;
}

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
  static const ScopedTempDir d("gpusolver_e7b");
  return (d.dir / name).string();
}

// Runs the job to `iterations` (absolute) and waits for Finished.
bool run_to(api::Job& j, uint32_t iterations) {
  api::Targets t;
  t.target_metric = 0;  // never reached: the iteration cap ends the run
  t.max_iterations = iterations;
  if (!j.go(t).ok()) return false;
  const api::Progress p = wait_state(j, api::JobState::kFinished);
  return p.state == api::JobState::kFinished && p.iteration == iterations;
}

// Every state/<street> section's bytes, concatenated (equal bytes <=> equal regrets and cumulative strategies:
// the writer is deterministic, pinned zstd).
std::string state_bytes(const std::string& file) {
  const solfile::FileInfo fi = solfile::read_info(file);
  std::string out;
  for (const char* n : {"state/flop", "state/turn", "state/river"})
    if (const solfile::SectionRef* s = fi.find(n)) out += std::string(n) + ":" + solfile::read_section(fi, *s);
  return out;
}

// The continuation rule (gui_contracts.md §4.5): Full save at n1, continue to n2 through Job::build_from_file
// = the run that stopped and went on in the same job = the run that never stopped, bitwise (cpu).
void check_continue_bitwise(const std::string& spot, uint32_t n1, uint32_t n2) {
  const std::string full1 = tmp("cont_n1.isol"), a = tmp("cont_a.isol"), b = tmp("cont_b.isol"),
                    c = tmp("cont_c.isol");
  api::Status st;
  std::string id1;
  {  // A: stop at n1 (Full save), go on to n2 in the same job.
    JobRef job(api::job_create("hu_postflop", st));
    CHECK(job->build(spot, cpu(3)).ok());
    CHECK(wait_state(*job.p, api::JobState::kReady).state == api::JobState::kReady);
    CHECK(run_to(*job.p, n1));
    const api::SaveResult r = job->save(full1, api::SaveMode::kFull);
    CHECK(r.status.ok());
    id1 = r.solution_id;
    CHECK(run_to(*job.p, n2));
    CHECK(job->save(a, api::SaveMode::kFull).status.ok());
  }
  {  // B: a new job continues the Full save (other thread count: results never depend on it).
    JobRef job(api::job_create("hu_postflop", st));
    CHECK(job->build_from_file(full1, cpu(2)).ok());
    const api::Progress p = wait_state(*job.p, api::JobState::kReady);
    CHECK(p.state == api::JobState::kReady);
    if (p.state != api::JobState::kReady) std::fprintf(stderr, "    build_from_file: %s\n", p.error.message.c_str());
    {
      SolRef live(job->solution());
      CHECK(bool(live) && live->capabilities().resumable);
      CHECK(live && live->provenance_json().find("\"parent_solution_id\":\"" + id1 + "\"") != std::string::npos);
    }
    CHECK(run_to(*job.p, n2));
    const api::SaveResult r = job->save(b, api::SaveMode::kFull);
    CHECK(r.status.ok());
    const solfile::FileInfo fi = solfile::read_info(b);
    CHECK(fi.header["provenance"]["parent_solution_id"].as_string() == id1);
    CHECK(fi.header["provenance"]["iterations"].as_int() == int64_t(n2));
    CHECK(fi.header["state"]["iteration"].as_int() == int64_t(n2));
  }
  {  // C: never stopped.
    JobRef job(api::job_create("hu_postflop", st));
    CHECK(job->build(spot, cpu(4)).ok());
    CHECK(wait_state(*job.p, api::JobState::kReady).state == api::JobState::kReady);
    CHECK(run_to(*job.p, n2));
    CHECK(job->save(c, api::SaveMode::kFull).status.ok());
  }
  const std::string sa = state_bytes(a), sb = state_bytes(b), sc = state_bytes(c);
  CHECK(!sa.empty());
  CHECK(sa == sb);
  CHECK(sa == sc);
  CHECK(state_bytes(full1) != sa);  // the continuation did move on
  // The strategies (and so every query) agree too.
  for (const char* n : {"strategy/turn", "strategy/river"}) {
    const solfile::FileInfo fa = solfile::read_info(a), fb = solfile::read_info(b);
    const solfile::SectionRef *x = fa.find(n), *y = fb.find(n);
    CHECK(bool(x) == bool(y));
    if (x && y) CHECK(solfile::read_section(fa, *x) == solfile::read_section(fb, *y));
  }
  for (const std::string& f : {full1, a, b, c}) std::remove(f.c_str());
}

}  // namespace

// ---- Core: the training state is regrets + cumulative strategy + the iteration counter.
TEST(api_e7b_cpu_state_restore_bitwise) {
  const session::HuSpot sp = session::compile_hu_spot(s2_spot());
  const ActionTree tree(sp.config);
  auto hands = [&] {
    return std::array<PrivateHands, 2>{private_hands(Range::parse(sp.range_text[0]), mask_of(sp.board)),
                                       private_hands(Range::parse(sp.range_text[1]), mask_of(sp.board))};
  };
  CpuSolverOptions o;
  o.use_isomorphism = true;
  o.num_threads = 3;
  CpuSolver a(tree, sp.board, hands(), o), b(tree, sp.board, hands(), o);
  a.iterate(6);
  (void)a.best_response_values();  // a measurement in between must not change the trajectory
  const TreeLayout& L = a.layout();
  for (ArrayKind k : {ArrayKind::kRegret, ArrayKind::kCumStrategy})
    std::memcpy(b.state_arena().data() + L.region_offset(k), a.arena().data() + L.region_offset(k), L.region_bytes(k));
  b.set_iterations(a.iterations());
  a.iterate(5);
  b.iterate(5);
  CHECK_EQ(a.iterations(), b.iterations());
  for (ArrayKind k : {ArrayKind::kRegret, ArrayKind::kCumStrategy})
    CHECK(std::memcmp(a.arena().data() + L.region_offset(k), b.arena().data() + L.region_offset(k), L.region_bytes(k)) == 0);
}

// ---- state/<street> integrity: a CRC-32 over the raw records, and value checks, so bit rot inside the state data
// fails the load instead of continuing from garbage.
TEST(api_e7b_state_checksum_and_values) {
  const char* v = "123456789";
  CHECK_EQ(solfile::crc32(0, v, 9), 0xCBF43926u);
  CHECK_EQ(solfile::crc32(solfile::crc32(0, v, 4), v + 4, 5), 0xCBF43926u);
  std::string big(100003, '\0');
  for (size_t i = 0; i < big.size(); ++i) big[i] = char((i * 2654435761u) >> 13);
  CHECK_EQ(solfile::crc32(solfile::crc32(0, big.data(), 7777), big.data() + 7777, big.size() - 7777),
           solfile::crc32(0, big.data(), big.size()));

  const session::HuSpot sp = session::compile_hu_spot(kS1);
  const ActionTree tree(sp.config);
  auto hands = [&] {
    return std::array<PrivateHands, 2>{private_hands(Range::parse(sp.range_text[0]), mask_of(sp.board)),
                                       private_hands(Range::parse(sp.range_text[1]), mask_of(sp.board))};
  };
  CpuSolverOptions o;
  o.num_threads = 2;
  CpuSolver a(tree, sp.board, hands(), o);
  a.iterate(3);
  const TreeLayout& L = a.layout();
  const std::string path = tmp("state_river.bin");
  auto info = [&](const std::string& bytes) {
    std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;
    solfile::FileInfo fi;
    fi.path = path;
    fi.file_size = bytes.size();
    solfile::SectionRef s;
    s.name = "state/river";
    s.codec = "chunked";
    s.street = "river";
    s.length = bytes.size();
    fi.sections.push_back(s);
    return fi;
  };
  // Loads `bytes` as state/river into a fresh solver; returns the FormatError message ("" when it loaded).
  auto load = [&](const std::string& bytes, CpuSolver* into = nullptr) -> std::string {
    CpuSolver b(tree, sp.board, hands(), o);
    try {
      solfile::load_state(info(bytes), tree, (into ? into : &b)->layout(), (into ? into : &b)->state_arena());
    } catch (const solfile::FormatError& e) {
      return e.what();
    }
    return "";
  };
  const std::string good = solfile::state_section(a, a.arena(), Street::kRiver);
  CHECK(good.size() > 16 && uint8_t(good[1]) == solfile::kChunkFlagCrc32);
  {
    CpuSolver b(tree, sp.board, hands(), o);
    CHECK(load(good, &b).empty());
    for (ArrayKind k : {ArrayKind::kRegret, ArrayKind::kCumStrategy})
      CHECK(std::memcmp(a.arena().data() + L.region_offset(k), b.arena().data() + L.region_offset(k), L.region_bytes(k)) == 0);
  }
  // One flipped byte anywhere in the chunk data (raw or zstd chunks) is caught.
  const uint32_t nchunks = [&] { uint32_t n; std::memcpy(&n, good.data() + 8, 4); return n; }();
  const size_t data0 = 16 + size_t(nchunks) * 32;
  CHECK(good.size() > data0 + 64);
  int caught = 0, tried = 0;
  for (size_t off = data0; off < good.size(); off += std::max<size_t>(1, (good.size() - data0) / 97)) {
    std::string bad = good;
    bad[off] = char(uint8_t(bad[off]) ^ 0xFF);
    ++tried;
    const std::string m = load(bad);
    if (!m.empty()) ++caught;
    else std::fprintf(stderr, "    flip at %zu not caught\n", off);
  }
  CHECK(tried > 50);
  CHECK_EQ(caught, tried);
  {  // the stored CRC itself, and a state section without a checksum
    std::string bad = good;
    bad[12] = char(uint8_t(bad[12]) ^ 1);
    CHECK(load(bad).find("checksum mismatch") != std::string::npos);
    bad = good;
    bad[1] = 0;
    CHECK(load(bad).find("has no checksum") != std::string::npos);
    bad = good;
    bad[1] = 2;
    CHECK(load(bad).find("unknown flags") != std::string::npos);
  }
  // Values the solver never produces are refused even with a valid checksum.
  const uint32_t root = 0;
  CHECK(tree.node(root).kind == NodeKind::kDecision);
  {
    float* r = a.state_arena().at<float>(L.offset(ArrayKind::kRegret, root, 0));
    const float keep = r[0];
    r[0] = std::numeric_limits<float>::quiet_NaN();
    CHECK(load(solfile::state_section(a, a.arena(), Street::kRiver)).find("invalid regret") != std::string::npos);
    r[0] = std::numeric_limits<float>::infinity();
    CHECK(load(solfile::state_section(a, a.arena(), Street::kRiver)).find("invalid regret") != std::string::npos);
    r[0] = keep;
    float* c = a.state_arena().at<float>(L.offset(ArrayKind::kCumStrategy, root, 0));
    const float keepc = c[0];
    c[0] = -1.f;
    CHECK(load(solfile::state_section(a, a.arena(), Street::kRiver)).find("invalid cumulative strategy") != std::string::npos);
    c[0] = keepc;
    CHECK(load(solfile::state_section(a, a.arena(), Street::kRiver)).empty());
  }
  std::remove(path.c_str());
}

// ---- Core: the browse-only layout aliases regrets to the cumulative strategy and refuses to train.
TEST(api_e7b_browse_only_layout) {
  const session::HuSpot sp = session::compile_hu_spot(kFlop);
  const ActionTree tree(sp.config);
  const std::array<PrivateHands, 2> ph{private_hands(Range::parse(sp.range_text[0]), mask_of(sp.board)),
                                       private_hands(Range::parse(sp.range_text[1]), mask_of(sp.board))};
  LayoutOptions lo;
  lo.river_scratch = false;
  lo.terminal_lanes = 1;
  lo.use_isomorphism = true;
  const TreeLayout full(tree, sp.board, {ph[0].hands, ph[1].hands}, lo, isomorphic_outcomes);
  lo.alias_regrets = true;
  const TreeLayout browse(tree, sp.board, {ph[0].hands, ph[1].hands}, lo, isomorphic_outcomes);
  CHECK_EQ(browse.region_bytes(ArrayKind::kRegret), size_t(0));
  CHECK_EQ(browse.arena_bytes(), full.arena_bytes() - full.region_bytes(ArrayKind::kRegret));
  for (uint32_t n = 0; n < tree.size(); ++n)
    if (tree.node(n).kind == NodeKind::kDecision)
      for (int b = 0; b < browse.num_boards(tree.node(n).street); ++b)
        CHECK_EQ(browse.offset(ArrayKind::kRegret, n, b), browse.offset(ArrayKind::kCumStrategy, n, b));
  CpuSolverOptions o;
  o.use_isomorphism = true;
  o.browse_only = true;
  CpuSolver s(tree, sp.board, ph, o);
  CHECK(s.browse_only());
  CHECK(s.arena_bytes() < full.arena_bytes());
  bool threw = false;
  try {
    s.iterate(1);
  } catch (const std::logic_error&) {
    threw = true;
  }
  CHECK(threw);
  threw = false;
  try {
    (void)s.state_arena();
  } catch (const std::logic_error&) {
    threw = true;
  }
  CHECK(threw);
}

// ---- Continuing a Full save reproduces the run that never stopped (cpu, bitwise): S1, S2, R2.
TEST(api_e7b_continue_bitwise_s1) { check_continue_bitwise(kS1, 7, 16); }
TEST(api_e7b_continue_bitwise_s2) { check_continue_bitwise(s2_spot(), 5, 11); }
TEST(api_e7b_continue_bitwise_r2) { check_continue_bitwise(r2_spot(), 5, 11); }

// ---- Full files: probe, open (browse), capabilities; Standard files and other inputs do not continue.
TEST(api_e7b_full_probe_open_and_refusals) {
  api::Status st;
  const std::string full = tmp("probe_full.isol"), standard = tmp("probe_std.isol");
  {
    JobRef job(api::job_create("hu_postflop", st));
    CHECK(job->build(s2_spot(), cpu(2)).ok());
    wait_state(*job.p, api::JobState::kReady);
    CHECK(run_to(*job.p, 4));
    CHECK(job->save(full, api::SaveMode::kFull).status.ok());
    CHECK(job->save(standard, api::SaveMode::kStandard).status.ok());
    SolRef live(job->solution());
    CHECK(live && (live->capabilities().save_modes & (1u << uint32_t(api::SaveMode::kFull))));
  }
  const api::SolutionProbe pf = api::probe_solution(full), ps = api::probe_solution(standard);
  CHECK(pf.status.ok() && ps.status.ok());
  CHECK(pf.save_mode == "full" && pf.resumable);
  CHECK(ps.save_mode == "standard" && !ps.resumable);
  CHECK(pf.browse_bytes < pf.open_bytes && ps.browse_bytes < ps.open_bytes);
  CHECK(fs::file_size(full) > fs::file_size(standard));
  {  // A Full file opens like a Standard one, and says it can continue.
    SolRef a(api::solution_open(full, api::kLoadDefault, st));
    CHECK(st.ok() && bool(a));
    SolRef b(api::solution_open(standard, api::kLoadDefault, st));
    CHECK(st.ok() && bool(b));
    if (a && b) {
      CHECK(a->capabilities().resumable);
      CHECK(!b->capabilities().resumable);
      api::NodeQuery q;
      q.path = "X";
      q.fields = api::kStrategy | api::kValues;
      const api::NodeView va = a->node(q), vb = b->node(q);
      CHECK(va.status.ok() && vb.status.ok());
      CHECK(va.strategy == vb.strategy && va.ev == vb.ev);
    }
  }
  JobRef job(api::job_create("hu_postflop", st));
  // E7c: build_from_file is a Build; the file is read on the worker, so refusals arrive in Progress::error.
  auto refused = [&](const std::string& file, api::Code code) {
    CHECK(job->build_from_file(file, cpu(2)).ok());
    const api::Progress p = wait_state(*job.p, api::JobState::kFailed);
    CHECK(p.state == api::JobState::kFailed && p.error.code == code);
  };
  refused(standard, api::Code::kUnsupported);
  refused(tmp("no_such_file.isol"), api::Code::kIo);
  {
    std::ofstream(tmp("garbage.isol")) << "not a solution";
    refused(tmp("garbage.isol"), api::Code::kFormat);
  }
  // A Full file whose state is damaged fails the build (kFailed), not the process.
  {
    std::string bytes;
    {
      std::ifstream f(full, std::ios::binary);
      std::stringstream ss;
      ss << f.rdbuf();
      bytes = ss.str();
    }
    const solfile::FileInfo fi = solfile::read_info(full);
    const solfile::SectionRef* s = fi.find("state/river");
    CHECK(s != nullptr);
    if (s) {
      bytes[size_t(fi.data_start + s->offset)] = 9;  // record kind
      std::ofstream(tmp("damaged.isol"), std::ios::binary) << bytes;
      CHECK(job->build_from_file(tmp("damaged.isol"), cpu(2)).ok());
      const api::Progress p = wait_state(*job.p, api::JobState::kFailed);
      CHECK(p.state == api::JobState::kFailed && p.error.code == api::Code::kFormat);
      CHECK(p.error.message.find("record kind") != std::string::npos);
      // A flipped byte inside the state data (the last chunk's last byte) fails the build too.
      bytes[size_t(fi.data_start + s->offset)] = char(solfile::kChunkKindState);
      const size_t last = size_t(fi.data_start + s->offset + s->length - 1);
      bytes[last] = char(uint8_t(bytes[last]) ^ 0xFF);
      std::ofstream(tmp("damaged.isol"), std::ios::binary | std::ios::trunc) << bytes;
      CHECK(job->build_from_file(tmp("damaged.isol"), cpu(2)).ok());
      const api::Progress q = wait_state(*job.p, api::JobState::kFailed);
      CHECK(q.state == api::JobState::kFailed);
      CHECK(q.error.message.find("state/river") != std::string::npos);
      CHECK(q.error.message.find("record kind") == std::string::npos);  // this build's error, not the last one's
    }
  }
  // hybrid requested: since E7c the continuation runs on hybrid (cpu where there is no GPU) and says so.
  {
    api::EngineOptions o = cpu(2);
    o.engine_json = R"({"backend":"hybrid"})";
    CHECK(job->build_from_file(full, o).ok());
    const api::Progress p = wait_state(*job.p, api::JobState::kReady);
    CHECK(p.state == api::JobState::kReady);
    if (!kHasGpuDevice) CHECK(p.backend == "cpu");
    bool said = false;
    for (const std::string& l : job->progress(0).log)
      said = said || l.find("Restored the solver state at iteration 4 (" + p.backend + ")") == 0;
    CHECK(said);
    CHECK(run_to(*job.p, 6));  // continues from 4
  }
  for (const char* f : {"probe_full.isol", "probe_std.isol", "garbage.isol", "damaged.isol"}) std::remove(tmp(f).c_str());
}

// ---- Optional sections: summary/nodes, summary/turns, values/<street> (flop spot) and their reader.
TEST(api_e7b_optional_sections) {
  session::JobCoreOptions jo;
  jo.fixed_batch = 5;
  api::Status st;
  auto job = session::JobCore::create(
      "hu_postflop",
      [](const std::string&, api::Status&) -> std::unique_ptr<session::SolveBackend> {
        return std::make_unique<session::HuBackend>();
      },
      st, jo);
  CHECK(job->build(kFlop, cpu(3)).ok());
  for (int i = 0; i < 20000 && job->state() != api::JobState::kReady; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = 20;
  CHECK(job->go(t).ok());
  for (int i = 0; i < 60000 && job->state() != api::JobState::kFinished; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  const std::string file = tmp("optional.isol");
  CHECK(job->save(file, api::SaveMode::kStandard).status.ok());
  const solfile::FileInfo fi = solfile::read_info(file);
  CHECK(fi.header["save_mode"].as_string() == "standard");
  CHECK(fi.find("state/flop") == nullptr);
  for (const char* n : {"summary/nodes", "summary/turns", "values/flop", "values/turn"}) {
    const solfile::SectionRef* s = fi.find(n);
    CHECK(s != nullptr);
    if (s) CHECK(!s->required);
  }
  CHECK(fi.find("summary/categories") == nullptr);  // E6's hook
  CHECK(fi.find("values/river") == nullptr);
  // summary/nodes: the root record equals the root NodeView (values, equity, EQR).
  const sj::Value nodes = sj::parse(solfile::read_section(fi, *fi.find("summary/nodes")));
  CHECK(nodes["iteration"].as_int() == 20);
  const sj::Value& root = nodes["nodes"].as_array().at(0);
  CHECK(root["path"].as_string() == "-");
  api::NodeQuery q;
  q.path = "-";
  q.fields = api::kStrategy | api::kReach | api::kValues | api::kActionValues | api::kEquity;
  api::NodeView rv;
  CHECK(job->query(job->generation(), 0, [&](session::SolveBackend& b) { rv = b.node(q); }) == api::Code::kOk);
  CHECK(rv.status.ok());
  for (size_t s = 0; s < 2; ++s) {
    CHECK_NEAR(root["seat_ev"].as_array().at(s).as_number(), rv.seat_ev[s], 1e-9);
    CHECK_NEAR(root["seat_equity"].as_array().at(s).as_number(), rv.seat_equity[s], 1e-9);
  }
  for (size_t a = 0; a < rv.action_freq.size(); ++a)
    CHECK_NEAR(root["action_freq"].as_array().at(a).as_number(), rv.action_freq[a], 1e-9);
  // summary/turns: every live turn card below every flop line.
  const sj::Value turns = sj::parse(solfile::read_section(fi, *fi.find("summary/turns")));
  size_t lines = 0;
  CHECK(job->query(job->generation(), 0, [&](session::SolveBackend& b) {
    const Solver& s = dynamic_cast<session::HuBackend&>(b).solver();
    for (uint32_t i = 0; i < s.tree().size(); ++i)
      lines += s.tree().node(i).kind == NodeKind::kChance && s.tree().node(i).street == Street::kFlop && !s.tree().node(i).runout;
  }) == api::Code::kOk);
  CHECK(lines > 0);
  CHECK_EQ(turns["nodes"].as_array().size(), lines * 49);  // 52 - 3 board cards
  // values/<street>: within one quantization step of the evaluator.
  CHECK(job->query(job->generation(), 0, [&](session::SolveBackend& b) {
    auto& hb = dynamic_cast<session::HuBackend&>(b);
    size_t records = 0;
    double worst_ev = 0, worst_eq = 0;
    for (const char* n : {"values/flop", "values/turn"}) {
      solfile::read_values(fi, *fi.find(n), hb.solver(), [&](NodeRef at, int seat, const float* ev, const float* eq) {
        const NodeValues nv = hb.values().node_values(at, seat, ValueEvaluator::kValues | ValueEvaluator::kEquity);
        double mx = 0;
        for (size_t h = 0; h < nv.ev.size(); ++h)
          if (nv.matchups[h] > 0) mx = std::max(mx, std::fabs(double(nv.ev[h])));
        for (size_t h = 0; h < nv.ev.size(); ++h) {
          if (nv.matchups[h] > 0) worst_ev = std::max(worst_ev, std::fabs(double(ev[h]) - nv.ev[h]) / std::max(mx, 1e-9));
          else CHECK(std::isnan(ev[h]));
          worst_eq = std::max(worst_eq, std::fabs(double(eq[h]) - nv.equity[h]));
        }
        ++records;
      });
    }
    CHECK(records > 0);
    CHECK(worst_ev <= 0.5 / 32767 + 1e-6);
    CHECK(worst_eq <= 0.5 / 65535 + 1e-6);
  }) == api::Code::kOk);
  job->close();
  std::remove(file.c_str());
}

// ---- A v0.1 Standard file opens unchanged and gains the optional sections when saved again.
TEST(api_e7b_v01_file_resave) {
  const std::string src = std::string(GPUSOLVER_SOURCE_DIR) + "/tests/fixtures/gsol/golden_turn.isol";
  const solfile::FileInfo old = solfile::read_info(src);
  CHECK(old.find("summary/nodes") == nullptr);  // a v0.1 file
  api::Status st;
  auto loaded = solfile::open_solution(src, st);
  CHECK(st.ok() && bool(loaded));
  if (!loaded) return;
  // Per-node values now (v0.1 answered the root only).
  api::NodeQuery q;
  q.path = "X";
  q.fields = api::kStrategy | api::kValues;
  const api::NodeView v = loaded->node(q);
  CHECK(v.status.ok() && v.seat_ev.size() == 2);
  const std::string out = tmp("resaved.isol");
  session::SaveContext ctx;
  ctx.solution_id = "019aaaaa-bbbb-7ccc-8ddd-eeeeeeeeeeee";
  const api::SaveResult r = loaded->save(out, api::SaveMode::kStandard, ctx);
  CHECK(r.status.ok());
  const solfile::FileInfo nf = solfile::read_info(out);
  CHECK(nf.find("summary/nodes") != nullptr && nf.find("values/turn") != nullptr);
  CHECK(nf.find("summary/turns") == nullptr);  // a turn spot
  // The required sections are those of the original (strategies re-quantized from the decoded ones: equal).
  for (const char* n : {"tree", "hands", "boards", "summary/root", "strategy/turn", "strategy/river"}) {
    const solfile::SectionRef *a = old.find(n), *b = nf.find(n);
    CHECK(a && b);
    if (a && b) CHECK(solfile::read_section(old, *a) == solfile::read_section(nf, *b));
  }
  const std::string old_id = old.header["solution_id"].as_string();
  CHECK(nf.header["provenance"]["parent_solution_id"].as_string() == old_id);
  CHECK(nf.header["solution_id"].as_string() == ctx.solution_id);
  // A v0.1 reader ignores the new optional sections: the re-saved file still opens, browse-only too.
  SolRef again(api::solution_open(out, api::kLoadBrowseOnly, st));
  CHECK(st.ok() && bool(again));
  std::remove(out.c_str());
}

// ---- Browse-only: every query answers exactly as with the full arena, with less memory.
TEST(api_e7b_browse_only_queries_equal) {
  api::Status st;
  const std::string file = tmp("browse.isol");
  {
    JobRef job(api::job_create("hu_postflop", st));
    CHECK(job->build(kFlop, cpu(3)).ok());
    wait_state(*job.p, api::JobState::kReady);
    CHECK(run_to(*job.p, 15));
    CHECK(job->save(file, api::SaveMode::kStandard).status.ok());
  }
  SolRef full(api::solution_open(file, api::kLoadDefault, st));
  CHECK(st.ok() && bool(full));
  SolRef browse(api::solution_open(file, api::kLoadBrowseOnly, st));
  CHECK(st.ok() && bool(browse));
  if (!full || !browse) return;
  CHECK(browse->memory_bytes() < full->memory_bytes());
  const api::SolutionProbe p = api::probe_solution(file);
  CHECK(p.browse_bytes < p.open_bytes);
  CHECK(p.browse_bytes >= browse->memory_bytes());
  CHECK(p.open_bytes >= full->memory_bytes());
  // Walk every decision line on the flop and turn (two turn cards, one isomorphic) and some river nodes.
  std::vector<std::string> paths = {"-"};
  for (size_t i = 0; i < paths.size() && paths.size() < 400; ++i) {
    api::NodeQuery q;
    q.path = paths[i];
    q.fields = api::kStrategy | api::kReach | api::kValues | api::kActionValues | api::kEquity | api::kMatchups;
    const api::NodeView a = full->node(q), b = browse->node(q);
    CHECK(a.status.ok() == b.status.ok());
    if (!a.status.ok()) continue;
    CHECK(a.strategy == b.strategy && a.reach == b.reach && a.ev == b.ev && a.equity == b.equity);
    CHECK(a.action_ev == b.action_ev && a.matchups == b.matchups && a.seat_ev == b.seat_ev && a.eqr == b.eqr);
    const std::string pre = paths[i] == "-" ? "" : paths[i] + "/";
    if (a.header.kind == api::NodeKind::kDecision) {
      for (const api::Action& act : a.header.actions)
        if (act.kind != api::ActionKind::kFold) paths.push_back(pre + act.token);
    } else if (a.header.kind == api::NodeKind::kChance && a.header.street != api::Street::kRiver) {
      for (const char* c : {"D8c", "D8d", "D3c"}) paths.push_back(pre + c);  // dead cards fail in both
    }
  }
  CHECK(paths.size() > 20);
  std::remove(file.c_str());
}
