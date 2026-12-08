// isolver chart: preflop charts (13 x 13 grids, CSV or JSON) from a solution of a preflop engine (gs.sol/2,
// game nlhe_preflop: nlhe_mccfr, pushfold_exact) or from an exact push/fold reference (.pfref, which the
// facade opens like a solution). Public facade only: navigate() from the root down the actions gives each
// decision node's strategy per combo (the same for every combo of a hand class) and its range action
// frequencies; flop roots and terminals end the walk (no outline: a full-depth outline is capped and would
// descend into postflop). MC10: --path may name a blueprint's postflop decision (e.g. C/X/DQsJh2h); its chart
// averages the combos of each class the actor still holds (cards on the board excluded), whose strategies
// differ by card bucket.
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "cli.hpp"
#include "gpusolver/api/engine.hpp"
#include "nlohmann/json.hpp"

namespace isolver {

namespace {

const char* const kHelp =
    "usage: isolver chart FILE [--path P] [--format text|csv|json] [-o OUT]\n"
    "\n"
    "Prints the preflop strategy of a solution as charts: one 13 x 13 grid per decision node and action\n"
    "(pairs on the diagonal, suited above, offsuit below; percent of the hand class taking the action, '.'\n"
    "below 0.5 %). The range percentage is the share of the actor's range at that node (its starting range\n"
    "weights times its own earlier actions) taking the action. FILE is a gs.sol/2 file of a preflop engine\n"
    "(nlhe_mccfr, pushfold_exact) or an exact push/fold reference (.pfref).\n"
    "\n"
    "Options:\n"
    "  --path P            only this decision node (canonical path, e.g. '-' or 'F/F/A900'; a blueprint's\n"
    "                      postflop node such as 'C/X/DQsJh2h': the class average over the combos held);\n"
    "                      default: all preflop decisions\n"
    "  --all-actions       charts for the fold action too (default: every action but fold)\n"
    "  --format F          text (default), csv (one row per node and action: position, path, action,\n"
    "                      range %, then the 169 classes in grid order) or json (also the seat id)\n"
    "  -o, --output FILE   write here instead of stdout\n"
    "  -h, --help          show this help\n"
    "\n"
    "Exit codes: 0 ok, 1 error, 2 usage error.\n";

struct SolutionRef {
  gs::api::Solution* s = nullptr;
  ~SolutionRef() {
    if (s) gs_api_solution_release(s);
  }
};

struct Chart {
  std::string position, seat, path, action, label;
  double range_pct = 0;
  std::vector<double> p;  // 169, grid order
};

std::string fmt(const char* f, double v) {
  char b[64];
  std::snprintf(b, sizeof b, f, v);
  return b;
}

std::string grid(const std::vector<double>& p) {
  static constexpr const char* kRanks = "AKQJT98765432";
  std::string out = "   ";
  for (int c = 0; c < 13; ++c) (out += "   ") += kRanks[c];
  out += "\n";
  for (int r = 0; r < 13; ++r) {
    (out += "  ") += kRanks[r];
    for (int c = 0; c < 13; ++c) {
      const double x = 100.0 * p[size_t(r * 13 + c)];
      out += x < 0.5 ? std::string("   .") : fmt(" %3.0f", x);
    }
    out += "\n";
  }
  return out;
}

}  // namespace

int cmd_chart(int argc, char** argv, int first) {
  using namespace gs::api;
  const Args a = parse_args("chart", argc, argv, first,
                            {{"path", true}, {"format", true}, {"output", true, "-o"}, {"all-actions", false}});
  if (a.help) {
    std::fputs(kHelp, stdout);
    return kExitOk;
  }
  if (a.positional.size() != 1)
    throw UsageError("chart", a.positional.empty() ? "missing the solution file" : "expected one file");
  const std::string format = a.get("format").value_or("text");
  if (format != "text" && format != "csv" && format != "json")
    throw UsageError("chart", "--format: expected text, csv or json, got '" + format + "'");
  const std::string file = a.positional[0];
  Status st;
  SolutionRef sol;
  sol.s = solution_open(file, kLoadBrowseOnly, st);
  if (!sol.s) throw Failure(file + ": " + status_text(st));
  if (!sol.s->capabilities().preflop)
    throw Failure(file + ": not a preflop solution (charts come from nlhe_mccfr, pushfold_exact or a .pfref)");

  const auto want = a.get("path");
  const I32Vec cls = class_of_combo();
  const StringVec names = class_names();
  std::vector<Chart> charts;
  bool found = false;
  // Pre-order from the root (or only --path): a decision node's charts, then its children in action order.
  std::vector<std::string> todo{want ? *want : std::string("-")};
  while (!todo.empty()) {
    const std::string path = todo.back();
    todo.pop_back();
    NodeQuery q;
    q.path = path;
    q.fields = kStrategy;
    const NavResult r = sol.s->navigate(q);
    if (!r.status.ok()) {
      if (want) throw Failure(file + ": " + path + ": " + status_text(r.status));
      throw Failure(path + ": " + status_text(r.status));
    }
    const NodeHeader& h = r.node.header;
    if (h.kind != NodeKind::kDecision) continue;
    found = true;
    const ActionVec& acts = h.actions;
    if (!want)
      for (size_t act = acts.size(); act-- > 0;)
        todo.push_back(path == "-" ? acts[act].token : path + "/" + acts[act].token);
    const int actor = h.actor;
    const Seat* seat = nullptr;
    for (const Seat& si : r.node.seats)
      if (si.index == actor) seat = &si;
    for (size_t act = 0; act < acts.size(); ++act) {
      if (acts[act].kind == ActionKind::kFold && !a.flag("all-actions")) continue;
      Chart c;
      c.seat = seat ? seat->id : std::to_string(actor);
      c.position = seat && !seat->role.empty() ? seat->role : c.seat;
      c.path = r.node.header.path.empty() ? path : r.node.header.path;
      c.action = acts[act].token;
      c.label = acts[act].label;
      c.p.assign(169, 0.0);
      std::vector<int> n(169, 0);
      // Postflop only (a board): preflop strategies are per class, and a class outside the range still charts.
      const bool has_present = !h.board.empty() && r.node.present.size() >= size_t(actor + 1) * 1326;
      for (int k = 0; k < 1326; ++k) {
        if (has_present && !r.node.present[size_t(actor) * 1326 + size_t(k)]) continue;  // not held (or on the board)
        const size_t cl = size_t(cls[size_t(k)]);
        c.p[cl] += r.node.strategy[act * 1326 + size_t(k)];
        ++n[cl];
      }
      for (size_t cl = 0; cl < 169; ++cl) c.p[cl] /= n[cl] > 0 ? n[cl] : 1;
      c.range_pct = act < h.action_freq.size() ? 100.0 * h.action_freq[act] : 0.0;
      charts.push_back(std::move(c));
    }
  }
  if (want && !found) throw Failure(file + ": no decision node at path " + *want);

  std::string out;
  if (format == "csv") {
    out = "position,path,action,range_pct";
    for (const std::string& n : names) out += "," + n;
    out += "\n";
    for (const Chart& c : charts) {
      out += c.position + "," + c.path + "," + c.action + "," + fmt("%.4f", c.range_pct);
      for (double x : c.p) out += "," + fmt("%.4f", x);
      out += "\n";
    }
  } else if (format == "json") {
    nlohmann::ordered_json j;
    j["schema"] = "gs.chart/1";
    j["file"] = file;
    j["classes"] = names;
    j["charts"] = nlohmann::ordered_json::array();
    for (const Chart& c : charts)
      j["charts"].push_back({{"position", c.position},
                             {"seat", c.seat},
                             {"path", c.path},
                             {"action", c.action},
                             {"label", c.label},
                             {"range_pct", c.range_pct},
                             {"freq", c.p}});
    out = j.dump(1) + "\n";
  } else {
    for (const Chart& c : charts)
      out += c.position + " at " + c.path + ": " + c.label + " (" + c.action + ") " + fmt("%.2f", c.range_pct) +
             "% of hands (pairs on the diagonal, suited above, offsuit below)\n" + grid(c.p) + "\n";
  }
  write_output(a.get("output").value_or("-"), out);
  return kExitOk;
}

}  // namespace isolver
