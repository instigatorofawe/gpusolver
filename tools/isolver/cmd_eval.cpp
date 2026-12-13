// isolver eval: the heads-up bridge's checks (MC11; preflop_scope.md §5.6, §6: T1-T3) on a blueprint's heads-up flop
// roots. Each --path (a flop decision "<preflop line>/D<flop>") is projected to an exact heads-up spot
// (Solution::project), solved by the CPU engine, and compared with the blueprint's abstract postflop strategy
// played in the same game (Solution::evaluate_flop): exploitability and per-seat gains (T1), a richer best
// responder (T2), per-class root EVs (T3). Public facade only. --project prints the projected spot instead (a
// gs.spotdoc/2 to solve with `isolver solve`, whose provenance then records derived_from).
#include <algorithm>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "cli.hpp"
#include "gpusolver/api/engine.hpp"
#include "nlohmann/json.hpp"

namespace isolver {

namespace {

const char* const kHelp =
    "usage: isolver eval FILE --path P [--path P ...] [options]\n"
    "       isolver eval FILE --root R --random-flops N [--seed S] [options]\n"
    "       isolver eval FILE --path P --project [-o SPOT.ispot]\n"
    "\n"
    "Measures a blueprint's abstracted postflop strategy at 2-way or 3-way flop roots. Each flop decision is\n"
    "projected to a postflop spot (the live seats' ranges as their reach at the flop root, the line's pot,\n"
    "effective stacks, the blueprint's postflop tree), solved exactly, and the blueprint's strategy is\n"
    "measured in that game. Folded preflop players' cards are ignored. Reports:\n"
    "  T1  exploitability (and 3-way NashConv) of the blueprint's strategy, each seat's gain, game values\n"
    "      against the exact solve, and the reach-weighted L1 distance between the two strategies per street\n"
    "  T2  each seat's best response with extra bet sizes against the blueprint (heads-up only)\n"
    "  T3  per hand class, each seat's root EV under the blueprint's strategy against the exact EV\n"
    "\n"
    "Options:\n"
    "  --path P             a flop decision, e.g. 'C/X/DQsJh2h' (repeatable)\n"
    "  --root R             a 2-way or 3-way flop root (a preflop path) for --random-flops\n"
    "  --random-flops N     evaluate N distinct flops drawn uniformly at random at --root\n"
    "                       (N at most 22100, the number of distinct flops)\n"
    "  --seed S             seed of the flop draw (default 1)\n"
    "  --target PCT         the exact solve stops at this exploitability, % of the pot (default 0.5)\n"
    "  --max-iters N        ... or after N iterations (default 500)\n"
    "  --threads N          CPU threads (default: all cores)\n"
    "  --t2 SIZES           T2's extra bet sizes, pot percent (default 25,50,100,150); 'none' skips T2\n"
    "  --no-isomorphism     solve without suit isomorphism\n"
    "  --abstraction FILE   the blueprint's gs.abs/1 file, when its header's file is not found\n"
    "  --project            print the projected spot of the one --path instead of evaluating: a gs.spotdoc/2\n"
    "                       for hu_postflop (2-way) or mw3_postflop (3-way) recording derived_from\n"
    "  --format F           text (default) or json (gs.flop_evals/1: one gs.flop_eval/1 report per flop)\n"
    "  -o, --output FILE    write here instead of stdout\n"
    "  -h, --help           show this help\n"
    "\n"
    "Exit codes: 0 ok, 1 error, 2 usage error.\n";

struct SolutionRef {
  gs::api::Solution* s = nullptr;
  ~SolutionRef() {
    if (s) gs_api_solution_release(s);
  }
};

std::string fmt(const char* f, double v) {
  char b[64];
  std::snprintf(b, sizeof b, f, v);
  return b;
}

// There are C(52, 3) distinct flops.
constexpr uint32_t kDistinctFlops = 22100;

// N distinct flops drawn uniformly (seeded), as "D<cards>" steps in the canonical order (descending cards);
// n <= kDistinctFlops.
std::vector<std::string> random_flops(int n, uint64_t seed) {
  static constexpr const char* kRanks = "23456789TJQKA";
  static constexpr const char* kSuits = "cdhs";
  std::mt19937_64 rng(seed);
  std::vector<std::string> out;
  std::vector<char> seen(size_t(52 * 52 * 52), 0);
  while (int(out.size()) < n) {
    std::vector<int> deck(52);
    for (int i = 0; i < 52; ++i) deck[size_t(i)] = i;
    for (int i = 0; i < 3; ++i) std::swap(deck[size_t(i)], deck[size_t(i) + size_t(rng() % uint64_t(52 - i))]);
    std::vector<int> f(deck.begin(), deck.begin() + 3);
    std::sort(f.begin(), f.end(), std::greater<int>());
    const int key = (f[0] * 52 + f[1]) * 52 + f[2];
    if (seen[size_t(key)]) continue;
    seen[size_t(key)] = 1;
    std::string s = "D";
    for (int c : f) (s += kRanks[c / 4]) += kSuits[c % 4];
    out.push_back(s);
  }
  return out;
}

}  // namespace

int cmd_eval(int argc, char** argv, int first) {
  using namespace gs::api;
  const Args a = parse_args("eval", argc, argv, first,
                            {{"path", true},
                             {"root", true},
                             {"random-flops", true},
                             {"seed", true},
                             {"target", true},
                             {"max-iters", true},
                             {"threads", true},
                             {"t2", true},
                             {"no-isomorphism", false},
                             {"abstraction", true},
                             {"project", false},
                             {"format", true},
                             {"output", true, "-o"}});
  if (a.help) {
    std::fputs(kHelp, stdout);
    return kExitOk;
  }
  if (a.positional.size() != 1)
    throw UsageError("eval", a.positional.empty() ? "missing the solution file" : "expected one file");
  const std::string format = a.get("format").value_or("text");
  if (format != "text" && format != "json") throw UsageError("eval", "--format: expected text or json, got '" + format + "'");
  // Every --path (Args keeps the last value of an option: collect them from argv).
  std::vector<std::string> paths;
  for (int i = first; i < argc; ++i) {
    const std::string s = argv[i];
    if (s == "--path" && i + 1 < argc) paths.push_back(argv[++i]);
    else if (s.rfind("--path=", 0) == 0) paths.push_back(s.substr(7));
  }
  if (const auto n = a.get("random-flops")) {
    const auto root = a.get("root");
    if (!root) throw UsageError("eval", "--random-flops needs --root (a 2-way or 3-way flop root)");
    const uint32_t count = parse_count("eval", "--random-flops", *n);
    if (count > kDistinctFlops)
      throw UsageError("eval", "--random-flops: at most " + std::to_string(kDistinctFlops) + " (the distinct flops), got " +
                                   std::to_string(count));
    const uint64_t seed = a.get("seed") ? parse_count("eval", "--seed", *a.get("seed")) : 1;
    for (const std::string& f : random_flops(int(count), seed)) paths.push_back((*root == "-" ? std::string() : *root + "/") + f);
  } else if (a.get("root")) {
    throw UsageError("eval", "--root goes with --random-flops");
  }
  if (paths.empty()) throw UsageError("eval", "give --path (a flop decision) or --root with --random-flops");

  const std::string file = a.positional[0];
  OpenOptions oo;
  oo.load_mode = kLoadBrowseOnly;
  oo.abstraction_file = a.get("abstraction").value_or("");
  Status st;
  SolutionRef sol;
  sol.s = solution_open(file, oo, st);
  if (!sol.s) throw Failure(file + ": " + status_text(st));
  if (!sol.s->capabilities().preflop) throw Failure(file + ": not a preflop-rooted solution (eval needs a blueprint)");

  if (a.flag("project")) {
    if (paths.size() != 1) throw UsageError("eval", "--project takes one --path");
    const Projection p = sol.s->project(paths[0]);
    if (!p.status.ok()) throw Failure(file + ": " + paths[0] + ": " + status_text(p.status));
    const bool mw3 = p.seats.size() == 3;
    nlohmann::ordered_json doc;
    doc["schema"] = "gs.spotdoc/2";
    doc["name"] = (mw3 ? "3-way projection of " : "Heads-up projection of ") + p.root_path;
    doc["spot"] = nlohmann::ordered_json::parse(p.spot_json);
    doc["engine"] = {{"engine_id", mw3 ? "mw3_postflop" : "hu_postflop"},
                     {"options", {{"derived_from", nlohmann::ordered_json::parse(p.derived_from_json)}}}};
    write_output(a.get("output").value_or("-"), doc.dump(1) + "\n");
    return kExitOk;
  }

  FlopEvalQuery base;
  if (const auto t = a.get("target")) base.target_pct = parse_number("eval", "--target", *t, 0);
  if (const auto m = a.get("max-iters")) base.max_iterations = parse_count("eval", "--max-iters", *m);
  if (const auto t = a.get("threads")) base.threads = int32_t(parse_count("eval", "--threads", *t));
  if (const auto t = a.get("t2")) base.t2_sizes = *t == "none" ? std::string() : *t;
  base.isomorphism = !a.flag("no-isomorphism");

  nlohmann::ordered_json all;
  all["schema"] = "gs.flop_evals/1";
  all["file"] = file;
  all["reports"] = nlohmann::ordered_json::array();
  std::string text;
  int failed = 0;
  for (const std::string& path : paths) {
    FlopEvalQuery q = base;
    q.path = path;
    print_note("eval " + path + " ...");
    const FlopEval e = sol.s->evaluate_flop(q);
    if (!e.status.ok()) {
      // Reported in place; the other flops still run, and the exit code is 1.
      ++failed;
      print_error(path + ": " + status_text(e.status));
      all["reports"].push_back({{"path", path}, {"error", status_text(e.status)}});
      text += path + ": error: " + status_text(e.status) + "\n";
      continue;
    }
    const auto r = nlohmann::ordered_json::parse(e.report_json);
    all["reports"].push_back(r);
    const bool mw3 = r["projection"].value("players", 2) == 3;
    text += path + "\n";
    if (r["exact"].is_object()) {
      text += "  exact      " + fmt("%.4f", r["exact"]["exploitability_pct"].get<double>()) + " % pot";
      if (mw3 && r["exact"].contains("nash_conv_pct")) {
        text += " (NashConv " + fmt("%.4f", r["exact"]["nash_conv_pct"].get<double>()) + " % pot)";
      }
      text += " after " + std::to_string(r["exact"]["iterations"].get<int64_t>()) + " iterations (" +
              fmt("%.1f", r["exact"]["solve_s"].get<double>()) + " s)\n";
    } else if (r.contains("exact_skipped_reason") && r["exact_skipped_reason"].is_string()) {
      text += "  exact      skipped (" + r["exact_skipped_reason"].get<std::string>() + ")\n";
    }
    if (r["t1"].is_object()) {
      const auto& t1 = r["t1"];
      std::string gains;
      for (size_t gi = 0; gi < t1["gain_pct"].size(); ++gi) {
        if (gi) gains += " / ";
        gains += fmt("%.4f", t1["gain_pct"][gi].get<double>());
      }
      text += "  T1         blueprint exploitability " + fmt("%.4f", t1["exploitability_pct"].get<double>()) +
              " % pot (" + fmt("%.1f", t1["exploitability_mbb"].get<double>()) + " mbb)";
      if (mw3 && t1.contains("nash_conv_pct")) {
        text += ", NashConv " + fmt("%.4f", t1["nash_conv_pct"].get<double>()) + " % pot";
      }
      text += "; gains " + gains + " % pot; L1 " + fmt("%.4f", t1["l1"]["all"].get<double>()) + "\n";
    }
    if (r.contains("t2") && r["t2"].is_object() && r["t2"].contains("gain_vs_t1_pct"))
      text += "  T2         richer best responder (" + r["t2"]["sizes"].get<std::string>() + "): +" +
              fmt("%.4f", r["t2"]["gain_vs_t1_pct"][0].get<double>()) + " / +" +
              fmt("%.4f", r["t2"]["gain_vs_t1_pct"][1].get<double>()) + " % pot over T1\n";
    else if (r.contains("t2") && r["t2"].is_object() && r["t2"].contains("error"))
      text += "  T2         error: " + r["t2"]["error"].get<std::string>() + "\n";
    if (r["t3"].is_object() && r["t3"].contains("seats")) {
      for (const auto& s : r["t3"]["seats"])
        text += "  T3 " + s["seat"].get<std::string>() +
                std::string(8 - std::min<size_t>(7, s["seat"].get<std::string>().size()), ' ') +
                "mean EV difference " + fmt("%+.4f", s["mean_diff_bb"].get<double>()) + " bb, mean |difference| " +
                fmt("%.4f", s["mean_abs_diff_bb"].get<double>()) + " bb, largest " +
                fmt("%.4f", s["max_abs_diff_bb"].get<double>()) + " bb (" + s["max_class"].get<std::string>() + ")\n";
    }
    if (r.contains("sampled") && r["sampled"].is_object()) {
      const auto& sm = r["sampled"];
      std::string sgains;
      for (size_t gi = 0; gi < sm["gain_pct"].size(); ++gi) {
        if (gi) sgains += " / ";
        sgains += fmt("%.4f", sm["gain_pct"][gi].get<double>());
      }
      text += "  sampled    mean gain " + fmt("%.4f", sm["mean_gain_pct"].get<double>()) + " % pot, NashConv " +
              fmt("%.4f", sm["nash_conv_pct"].get<double>()) + " % pot; gains " + sgains + " % pot (" +
              std::to_string(sm["deals"].get<uint64_t>()) + " deals, " + fmt("%.2f", sm["seconds"].get<double>()) +
              " s)\n";
    }
  }
  write_output(a.get("output").value_or("-"), format == "json" ? all.dump(1) + "\n" : text);
  if (failed > 0) throw Failure("");
  return kExitOk;
}

}  // namespace isolver
