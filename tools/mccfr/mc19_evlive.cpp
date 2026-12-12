// MC19 (docs/design/mc19.md): per-class preflop EVs against the strategy. Derived from the integration scratch
// tool evlive: runs a live nlhe_mccfr job for some seconds (or opens a saved solution), then queries nodes and
// prints, per class of the actor, the EV, the action EVs (with their standard errors when the engine serves
// them) and the strategy, flagging classes that mostly play an action that is not their best by more than
// `flag_se` combined standard errors ("plays non-best").
//
//   mc19_evlive live <spot.ispot> <engine options json> <budget> <threads> [--save file.gsol] path...
//   mc19_evlive open <file.gsol> path...
//   mc19_evlive gate <spot.ispot> <engine options json> <budget> <threads> <max flagged %> <max query ms> path...
//
// <budget>: seconds ("30"), or iterations with the suffix "it" ("700it"). With options {"mode": "deterministic",
// "value_seconds": 0} and an iteration budget the run is the same on any machine (ctest's gate): the solve stops
// at that iteration, and the values spend a fixed deal budget (value_deals) instead of a time cap.
//
// Gate (the 6-max smoke of mc19.md §4): over every class of the actor at every listed node, a clearly decided
// class (one action at least 95% of its strategy, reaching the node with at least 2% of its weight) must not have a best action whose EV beats the played one by
// more than 3 combined standard errors + 0.02 bb; the share of decided classes that do must stay at or under
// `max flagged %`, and every query must answer within `max query ms` (0 = no limit). Exit 1 when the gate fails.
//
// Environment: MC19_FLAG_SE (live / open: the flag threshold in standard errors, default 2; 0 = flag any
// non-best action played more than 60% of the time).
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "gpusolver/api/engine.hpp"
#include "gpusolver/hand_classes.hpp"

using namespace gs::api;

namespace {
Progress wait_for(Job& j, JobState s, double seconds) {
  const auto t0 = std::chrono::steady_clock::now();
  for (;;) {
    Progress p = j.progress(0);
    if (p.state == s || p.state == JobState::kFailed) return p;
    if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > seconds) return p;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
}

const char* kShow[] = {"AA",  "KK",  "QQ",  "JJ",  "TT",  "99",  "77",  "55",  "22",  "AKs", "AKo", "AQs",
                       "AQo", "AJo", "ATs", "A5s", "A2s", "KQs", "KJo", "K9s", "QJs", "JTs", "T9s", "98s",
                       "76s", "54s", "K7o", "Q8o", "J7o", "T6o", "Q4s", "J5o", "94o", "72o", "32o"};

bool shown(const std::string& name) {
  for (const char* s : kShow)
    if (name == s) return true;
  return false;
}

struct NodeStats {
  double ms = 0;
  int decided = 0, decided_flagged = 0, flagged = 0;
  bool ok = false;
};

NodeStats dump(Solution& s, const std::string& path, double flag_se, double bb, bool gate) {
  NodeStats out;
  NodeQuery q;
  q.path = path;
  q.fields = kStrategy | kReach | kValues | kActionValues;
  q.allow_stale_values = false;
  const auto tq = std::chrono::steady_clock::now();
  NavResult r = s.navigate(q);
  out.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tq).count();
  std::printf("query %s: %.0f ms\n", path.c_str(), out.ms);
  const NodeView& v = r.node;
  if (!v.status.ok()) {
    std::printf("%s: %s\n", path.c_str(), v.status.message.c_str());
    return out;
  }
  const int n = int(v.seats.size());
  std::printf("\n== %s  actor=%s pot=%.1fbb values_iter=%u iter=%u (EVs in bb)\n   seat_ev:", path.c_str(),
              v.header.actor >= 0 ? v.seats[size_t(v.header.actor)].role.c_str() : "-", double(v.header.pot) / bb,
              v.values_iteration, v.iteration);
  for (int k = 0; k < n && k < int(v.seat_ev.size()); ++k)
    std::printf(" %s=%.2f", v.seats[size_t(k)].role.c_str(), v.seat_ev[size_t(k)] / bb);
  std::printf("\n   actions:");
  for (size_t a = 0; a < v.header.actions.size(); ++a)
    std::printf(" [%s freq=%.3f evavg=%.2f]", v.header.actions[a].token.c_str(),
                a < v.action_freq.size() ? v.action_freq[a] : -1, a < v.action_ev_avg.size() ? v.action_ev_avg[a] / bb : -1);
  std::printf("\n");
  if (v.ev.empty()) {
    std::printf("   (no values)\n");
    return out;
  }
  const int actor = v.header.actor, A = int(v.header.actions.size());
  if (actor < 0) {
    out.ok = true;
    return out;
  }
  const bool se = !v.action_ev_se.empty();
  out.ok = !gate || se;
  for (int cls = 0; cls < gs::kNumHandClasses; ++cls) {
    const std::string nm = gs::hand_class_name(cls);
    double ev = 0, ev_se = 0, reach = 0;
    std::vector<double> aev(size_t(A), 0), ase(size_t(A), 0), sg(size_t(A), 0);
    int cnt = 0;
    for (int c = 0; c < gs::kNumCombos; ++c) {
      if (gs::hand_class_of_combo(c) != cls) continue;
      const size_t ix = size_t(actor) * gs::kNumCombos + size_t(c);
      if (!v.present[ix]) continue;
      ++cnt;
      ev += v.ev[ix];
      if (ix < v.reach.size()) reach += v.reach[ix];
      if (!v.ev_se.empty()) ev_se += v.ev_se[ix];
      for (int a = 0; a < A; ++a) {
        const size_t j = size_t(a) * gs::kNumCombos + size_t(c);
        aev[size_t(a)] += v.action_ev[j];
        if (se) ase[size_t(a)] += v.action_ev_se[j];
        sg[size_t(a)] += v.strategy[j];
      }
    }
    if (!cnt) continue;
    int best = 0, most = 0;
    for (int a = 1; a < A; ++a) {
      if (aev[size_t(a)] > aev[size_t(best)]) best = a;
      if (sg[size_t(a)] > sg[size_t(most)]) most = a;
    }
    // A class that mostly plays `most` while `best` beats it by more than flag_se combined standard errors.
    const double gap = (aev[size_t(best)] - aev[size_t(most)]) / cnt;
    const double gse = std::hypot(ase[size_t(best)], ase[size_t(most)]) / cnt;
    const bool flag = best != most && sg[size_t(most)] / cnt > 0.6 && gap > flag_se * gse;
    out.flagged += flag;
    // The gate's rule: a clearly decided class whose played action is clearly worse than the best. Only classes
    // that reach the node (on average at least 2% of their combos' weight): a class that has left the hand
    // before the node is barely trained there, and its strategy says nothing about its EVs.
    const bool decided = sg[size_t(most)] / cnt >= 0.95 && reach / cnt >= 0.02;
    const bool bad = decided && best != most && gap > 3 * gse + 0.02 * bb;
    out.decided += decided;
    out.decided_flagged += bad;
    if (!shown(nm) && !bad) continue;
    std::printf("   %-4s r=%.2f ev=%7.2f", nm.c_str(), reach / cnt, ev / cnt / bb);
    if (!v.ev_se.empty()) std::printf("±%.2f", ev_se / cnt / bb);
    std::printf(" |");
    for (int a = 0; a < A; ++a) {
      std::printf(" %s %4.2f @%7.2f", v.header.actions[size_t(a)].token.c_str(), sg[size_t(a)] / cnt,
                  aev[size_t(a)] / cnt / bb);
      if (se) std::printf("±%.2f", ase[size_t(a)] / cnt / bb);
    }
    std::printf("%s\n", bad ? "   <-- decided on a worse action" : flag ? "   <-- plays non-best" : "");
  }
  std::printf("   %d classes flagged (non-best by %.1f se); %d decided, %d of them on a clearly worse action\n",
              out.flagged, flag_se, out.decided, out.decided_flagged);
  return out;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr,
                 "usage: mc19_evlive live <spot> <options json> <seconds | Nit> <threads> [--save file] path...\n"
                 "       mc19_evlive open <file.gsol> path...\n"
                 "       mc19_evlive gate <spot> <options json> <seconds | Nit> <threads> <max flagged %%> <max ms> path...\n");
    return 2;
  }
  const double flag_se = std::getenv("MC19_FLAG_SE") ? std::atof(std::getenv("MC19_FLAG_SE")) : 2.0;
  const std::string mode = argv[1];
  Status st;
  Solution* s = nullptr;
  Job* j = nullptr;
  // Release both on every return (LeakSanitizer in the nightly full ASan run): the solution first, then its job.
  struct Release {
    Solution*& s;
    Job*& j;
    ~Release() {
      if (s) gs_api_solution_release(s);
      if (j) gs_api_job_release(j);
    }
  } release{s, j};
  int first = 3;
  double max_pct = 100, max_ms = 0;
  if (mode == "live" || mode == "gate") {
    if (argc < (mode == "gate" ? 8 : 6)) return 2;
    std::ifstream f(argv[2]);
    std::stringstream ss;
    ss << f.rdbuf();
    const auto doc = nlohmann::json::parse(ss.str());
    const std::string spot = (doc.contains("spot") ? doc["spot"] : doc).dump();
    j = job_create("nlhe_mccfr", st);
    if (!j) {
      std::printf("job: %s\n", st.message.c_str());
      return 1;
    }
    EngineOptions eo{"nlhe_mccfr", std::atoi(argv[5]), Performance::kBalanced, argv[3]};
    const Status b = j->build(spot, eo);
    if (!b.ok()) {
      std::printf("build: %s\n", b.message.c_str());
      return 1;
    }
    Progress p = wait_for(*j, JobState::kReady, 600);
    if (p.state != JobState::kReady) {
      std::printf("not ready: %s\n", p.error.message.c_str());
      return 1;
    }
    Targets t;
    t.target_metric = 0;
    const std::string budget = argv[4];
    if (budget.size() > 2 && budget.compare(budget.size() - 2, 2, "it") == 0)
      t.max_iterations = uint32_t(std::strtoul(budget.c_str(), nullptr, 10));
    else
      t.max_seconds = std::atof(argv[4]);
    j->go(t);
    p = wait_for(*j, JobState::kFinished, 3600);
    std::printf("finished: iter=%u values_iter=%u state=%d %s\n", p.iteration, p.values_iteration, int(p.state),
                p.error.message.c_str());
    first = 6;
    if (mode == "gate") {
      max_pct = std::atof(argv[6]);
      max_ms = std::atof(argv[7]);
      first = 8;
    } else if (argc > 7 && std::string(argv[6]) == "--save") {
      const SaveResult sr = j->save(argv[7], SaveMode::kStandard);
      std::printf("save %s: %s\n", argv[7], sr.status.ok() ? "ok" : sr.status.message.c_str());
      first = 8;
    }
    s = j->solution();
  } else {
    s = solution_open(argv[2], 0, st);
    if (!s) {
      std::printf("open: %s\n", st.message.c_str());
      return 1;
    }
  }
  const NodeView root = [&] {
    NodeQuery q;
    q.path = "";
    q.fields = 0;
    return s->node(q);
  }();
  double bb = 100;  // chips per bb: the big blind's commitment at the root
  if (root.status.ok() && root.header.committed.size() >= 2 && root.header.committed[1] > 0)
    bb = double(root.header.committed[1]);
  int decided = 0, bad = 0;
  bool ok = true;
  for (int i = first; i < argc; ++i) {
    const NodeStats ns = dump(*s, argv[i], flag_se, bb, mode == "gate");
    decided += ns.decided;
    bad += ns.decided_flagged;
    ok = ok && ns.ok;
    if (max_ms > 0 && ns.ms > max_ms) {
      std::printf("GATE: query %s took %.0f ms (limit %.0f)\n", argv[i], ns.ms, max_ms);
      ok = false;
    }
  }
  const double pct = decided ? 100.0 * bad / decided : 0.0;
  std::printf("\nsummary: %d decided classes, %d on a clearly worse action (%.2f%%)\n", decided, bad, pct);
  if (mode == "gate") {
    if (pct > max_pct) {
      std::printf("GATE: %.2f%% of decided classes play a clearly worse action (limit %.2f%%)\n", pct, max_pct);
      ok = false;
    }
    std::printf("gate %s\n", ok ? "passed" : "FAILED");
    return ok ? 0 : 1;
  }
  return 0;
}
