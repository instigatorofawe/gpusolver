#include "plo_fixtures.hpp"

#include <chrono>
#include <thread>

namespace gs::api::plo_fixtures {

namespace {

// A gs.spot/2 PLO4 spot (pl5's test spots): pot 100, stacks 300, pot-limit sizes on every street from
// `street`.
std::string spot(const char* street, const char* board, const char* r0, const char* r1, const char* bet,
                 const char* raise) {
  const std::string st = street;
  const int first = st == "flop" ? 0 : st == "turn" ? 1 : 2;
  const char* names[] = {"flop", "turn", "river"};
  std::string sizes;
  for (int s = first; s < 3; ++s) {
    if (!sizes.empty()) sizes += ",";
    sizes += std::string("\"") + names[s] + "\":[{\"seat\":\"BB\",\"bet\":\"" + bet + "\",\"raise\":\"" +
             raise + "\"},{\"seat\":\"BTN\",\"bet\":\"" + bet + "\",\"raise\":\"" + raise + "\"}]";
  }
  return std::string(R"({"schema":"gs.spot/2","game":{"variant":"plo4","bb":2,"chip_unit":1},)") +
         R"("start":{"pot":100,"street":")" + street + R"(","board":")" + board + R"("},)" +
         R"("seats":[{"id":"BB","stack":300,"range":")" + r0 + R"("},{"id":"BTN","stack":300,"range":")" +
         r1 + R"("}],)" +
         R"("tree":{"kind":"sizes","syntax":"pio","add_allin_spr":0,"force_allin_spr":0,"merging":0,)" +
         R"("raise_cap":[1,1,1],"cap_mode":"limit","sizes":{)" + sizes + "}}}";
}

Progress wait_for(Job& j, std::initializer_list<JobState> states) {
  Progress p;
  for (int i = 0; i < 600000; ++i) {
    p = j.progress(UINT64_MAX);
    for (JobState s : states)
      if (p.state == s) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return p;
}

// Solves `spot_json` for `iterations`; the live Solution (+1 reference) or null with `error`.
Solution* solve(const std::string& spot_json, uint32_t iterations, Job*& job, std::string& error) {
  Status st;
  job = job_create("hu_postflop_omaha", st);
  if (!job) {
    error = "job_create: " + st.message;
    return nullptr;
  }
  EngineOptions o;
  o.engine_id = "hu_postflop_omaha";
  o.threads = 2;
  if (!job->build(spot_json, o).ok() ||
      wait_for(*job, {JobState::kReady, JobState::kFailed}).state != JobState::kReady) {
    error = "build failed: " + job->progress(0).error.message;
    return nullptr;
  }
  Targets t;
  t.target_metric = 0;
  t.max_iterations = iterations;
  job->go(t);
  const Progress p = wait_for(*job, {JobState::kFinished, JobState::kFailed, JobState::kStopped});
  if (p.state != JobState::kFinished || p.iteration != iterations) {
    error = "solve did not finish at iteration " + std::to_string(iterations);
    return nullptr;
  }
  return job->solution();
}

constexpr uint32_t kAll = uint32_t(HandTableField::kFreq) | uint32_t(HandTableField::kEv) |
                          uint32_t(HandTableField::kActionEv) | uint32_t(HandTableField::kEquity) |
                          uint32_t(HandTableField::kEqr);

HandTableQuery query(const char* path, StringVec group_by, const char* sort_key = "reach",
                     uint32_t limit = 200) {
  HandTableQuery q;
  q.path = path;
  q.group_by = std::move(group_by);
  q.sort_key = sort_key;
  q.limit = limit;
  q.fields = kAll;
  return q;
}

// The turn spot of make() and make_runouts().
std::string turn_spot() { return spot("turn", "Jc8d5d2s", "AA**,KK**,QJT9", "AA**,QQ**,T987", "pot", ""); }

}  // namespace

std::vector<Page> make(std::string& error) {
  std::vector<Page> out;
  struct Spot {
    const char* name;
    std::string json;
    uint32_t iterations;
  };
  const Spot spots[] = {
      {"river",
       spot("river", "Th8h4s3c2h", "AA**,KK**,JT98,$ds:T9**", "AA**,KK**,AKQJ,9876", "50,pot", "pot"), 40},
      {"turn", turn_spot(), 20},
      {"flop", spot("flop", "Jc8d5d", "AAKK,QQJJ,T987", "AAQQ,KKJJ,9876", "pot", ""), 10},
  };
  for (const Spot& s : spots) {
    Job* job = nullptr;
    Solution* sol = solve(s.json, s.iterations, job, error);
    if (!sol) {
      if (job) gs_api_job_release(job);
      error = std::string(s.name) + ": " + error;
      return {};
    }
    const std::string base = std::string("query_hands_plo4_") + s.name;
    // The root (river, flop: OOP to act) or IP after OOP's check (turn), grouped by made category, every
    // field.
    Page p{base + ".json", query(std::string(s.name) == "turn" ? "X" : "-", {"made"}), {}};
    p.page = sol->query_hands(p.query);
    const bool ok = p.page.status.ok() && !p.page.rows.empty();
    out.push_back(p);
    if (ok && std::string(s.name) == "river") {
      // A drill-down: the hands of the largest made row, the 20 best by EV.
      Page w{base + "_within.json", query("-", {"hand"}, "ev", 20), {}};
      w.query.within = p.page.rows.front().key;
      w.page = sol->query_hands(w.query);
      out.push_back(w);
    }
    gs_api_solution_release(sol);
    gs_api_job_release(job);
    if (!ok) {
      error = base + ": " + p.page.status.message;
      return {};
    }
  }
  return out;
}

Report make_runouts(std::string& error, const std::function<void(Solution&, const RunoutReport&)>& inspect) {
  Report r{"runouts_plo4.json", "X/X/D*", kStrategy | kValues | kEquity, {}};
  Job* job = nullptr;
  Solution* sol = solve(turn_spot(), 20, job, error);
  if (!sol) {
    if (job) gs_api_job_release(job);
    error = "turn: " + error;
    r.report.status = {Code::kInternal, error, ""};
    return r;
  }
  r.report = sol->runouts(r.path_template, r.fields);
  if (!r.report.status.ok()) error = "runouts " + r.path_template + ": " + r.report.status.message;
  else if (inspect) inspect(*sol, r.report);
  gs_api_solution_release(sol);
  gs_api_job_release(job);
  return r;
}

}  // namespace gs::api::plo_fixtures
