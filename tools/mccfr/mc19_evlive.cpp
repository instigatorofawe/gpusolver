// MC19 (docs/design/mc19.md): per-class preflop EVs against the strategy. Derived from the integration scratch
// tool evlive: runs a live nlhe_mccfr job for some seconds (or opens a saved solution), then queries nodes and
// prints, per class of the actor, the EV, the action EVs (with their standard errors when the engine serves
// them) and the strategy, flagging classes that mostly play an action that is not their best by more than
// `flag_se` standard errors (2 by default; "plays non-best").
//
//   mc19_evlive live <spot.ispot> <engine options json> <seconds> <threads> [--save file.gsol] path...
//   mc19_evlive open <file.gsol> path...
//
// Environment: MC19_FLAG_SE (the flag threshold in standard errors; 0 = flag any non-best action).
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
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

void dump(Solution& s, const std::string& path, double flag_se, double bb) {
  NodeQuery q;
  q.path = path;
  q.fields = kStrategy | kReach | kValues | kActionValues;
  q.allow_stale_values = false;
  const auto tq = std::chrono::steady_clock::now();
  NavResult r = s.navigate(q);
  const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tq).count();
  std::printf("query %s: %.0f ms\n", path.c_str(), ms);
  const NodeView& v = r.node;
  if (!v.status.ok()) {
    std::printf("%s: %s\n", path.c_str(), v.status.message.c_str());
    return;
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
    return;
  }
  const int actor = v.header.actor, A = int(v.header.actions.size());
  if (actor < 0) return;
  const bool se = !v.action_ev_se.empty();
  int flagged = 0, shown = 0;
  for (const char* nm : kShow) {
    double ev = 0, ev_se = 0;
    std::vector<double> aev(size_t(A), 0), ase(size_t(A), 0), sg(size_t(A), 0);
    int cnt = 0;
    for (int c = 0; c < gs::kNumCombos; ++c) {
      if (gs::hand_class_name(gs::hand_class_of_combo(c)) != nm) continue;
      const size_t ix = size_t(actor) * gs::kNumCombos + size_t(c);
      if (!v.present[ix]) continue;
      ++cnt;
      ev += v.ev[ix];
      if (!v.ev_se.empty()) ev_se += v.ev_se[ix];
      for (int a = 0; a < A; ++a) {
        const size_t j = size_t(a) * gs::kNumCombos + size_t(c);
        aev[size_t(a)] += v.action_ev[j];
        if (se) ase[size_t(a)] += v.action_ev_se[j];
        sg[size_t(a)] += v.strategy[j];
      }
    }
    if (!cnt) continue;
    ++shown;
    int best = 0, most = 0;
    for (int a = 1; a < A; ++a) {
      if (aev[size_t(a)] > aev[size_t(best)]) best = a;
      if (sg[size_t(a)] > sg[size_t(most)]) most = a;
    }
    // A class that mostly plays `most` while `best` beats it by more than flag_se combined standard errors.
    const double gap = (aev[size_t(best)] - aev[size_t(most)]) / cnt;
    const double gse = std::hypot(ase[size_t(best)], ase[size_t(most)]) / cnt;
    const bool flag = best != most && sg[size_t(most)] / cnt > 0.6 && gap > flag_se * gse;
    flagged += flag;
    std::printf("   %-4s ev=%7.2f", nm, ev / cnt / bb);
    if (!v.ev_se.empty()) std::printf("±%.2f", ev_se / cnt / bb);
    std::printf(" |");
    for (int a = 0; a < A; ++a) {
      std::printf(" %s %4.2f @%7.2f", v.header.actions[size_t(a)].token.c_str(), sg[size_t(a)] / cnt, aev[size_t(a)] / cnt / bb);
      if (se) std::printf("±%.2f", ase[size_t(a)] / cnt / bb);
    }
    std::printf("%s\n", flag ? "   <-- plays non-best" : "");
  }
  std::printf("   flagged %d of %d classes shown\n", flagged, shown);
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr,
                 "usage: mc19_evlive live <spot> <options json> <seconds> <threads> [--save file] path...\n"
                 "       mc19_evlive open <file.gsol> path...\n");
    return 2;
  }
  const double flag_se = std::getenv("MC19_FLAG_SE") ? std::atof(std::getenv("MC19_FLAG_SE")) : 2.0;
  const std::string mode = argv[1];
  Status st;
  Solution* s = nullptr;
  Job* j = nullptr;
  int first = 3;
  if (mode == "live") {
    if (argc < 6) return 2;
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
    t.max_seconds = std::atof(argv[4]);
    j->go(t);
    p = wait_for(*j, JobState::kFinished, 3600);
    std::printf("finished: iter=%u values_iter=%u state=%d %s\n", p.iteration, p.values_iteration, int(p.state),
                p.error.message.c_str());
    first = 6;
    if (argc > 7 && std::string(argv[6]) == "--save") {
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
  double bb = 100;  // chips per bb: the spot's; the root's SB+BB blinds are 1.5 bb in every example spot
  if (root.status.ok() && root.header.committed.size() >= 2)
    bb = double(root.header.committed[1]) > 0 ? double(root.header.committed[1]) : bb;
  for (int i = first; i < argc; ++i) dump(*s, argv[i], flag_se, bb);
  return 0;
}
