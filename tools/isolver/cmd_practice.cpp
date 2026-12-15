// isolver practice: headless trainer runner over gs::api::PracticeTable (TR1 + TR3; docs/design/trainer.md §7.1, §8).
//
// Plays hands against a solution's strategies (preflop drill, postflop drill, or end-to-end) using the public
// gs::api facade only, writes optional JSONL hand records and plain-text hand histories, and prints actual,
// all-in adjusted, and AIVAT luck-adjusted results with 95% confidence intervals and EV loss.
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include "cli.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/practice.hpp"
#include "nlohmann/json.hpp"

namespace isolver {

namespace {

using ojson = nlohmann::ordered_json;

const char* const kHelp =
    "usage: isolver practice --solution FILE [options]\n"
    "\n"
    "Plays hands headless against a solution's strategies (preflop drill, postflop drill, or end-to-end)\n"
    "and reports actual, all-in adjusted, and AIVAT luck-adjusted results with 95% confidence intervals,\n"
    "variance reduction factor, hero EV loss, and session breakdowns.\n"
    "\n"
    "Options:\n"
    "  --solution FILE           primary solution (.isol or .pfref)\n"
    "  --postflop PATH           postflop .isol file or directory of .isol files (repeatable)\n"
    "  --mode M                  preflop, postflop, or e2e (default: auto-detected from solution)\n"
    "  --start-path PATH         canonical starting node path (default: '-')\n"
    "  --seat N|rotating         hero seat index (0..N-1) or 'rotating' (default: 0)\n"
    "  --hands N                 number of hands to play (default: 100)\n"
    "  --hero POLICY             headless hero policy: solver (default), random, or fold\n"
    "  --seed S                  PRNG seed (default: 1)\n"
    "  --flop-draw M             flop set draw weights: natural (default) or uniform\n"
    "  --no-aivat                disable AIVAT luck-adjusted scoring\n"
    "  --no-ev-loss              disable per-decision EV loss scoring\n"
    "  --aivat-samples N         board samples for sampled chance expectations (default: 64)\n"
    "  --json                    print machine-readable JSON summary to stdout\n"
    "  --jsonl FILE              write one JSON hand record (gs.hand/1) per line to FILE\n"
    "  --hh FILE                 write plain-text hand histories to FILE\n"
    "  -h, --help                show this help\n"
    "\n"
    "Exit codes: 0 ok, 1 error, 2 usage error.\n";

struct PracticeTableRef {
  gs::api::PracticeTable* t = nullptr;
  ~PracticeTableRef() {
    if (t) gs_api_practice_release(t);
  }
};

gs::api::PracticeMode detect_practice_mode(const std::string& solution_file, bool has_postflop) {
  using gs::api::PracticeMode;
  const gs::api::SolutionProbe probe = gs::api::probe_solution(solution_file);
  if (!probe.header_json.empty()) {
    const nlohmann::json hdr = nlohmann::json::parse(probe.header_json, nullptr, false);
    if (hdr.is_object()) {
      const std::string game = hdr.value("game", std::string());
      if (game == "nlhe_blueprint") {
        return PracticeMode::kEndToEnd;
      }
      if (game == "nlhe_preflop" || game == "pushfold_exact") {
        return has_postflop ? PracticeMode::kEndToEnd : PracticeMode::kPreflopDrill;
      }
      if (game == "hu_postflop" || game == "mw3_postflop" || game == "nlhe_postflop3" ||
          game == "hu_postflop_omaha") {
        return PracticeMode::kPostflopDrill;
      }
      if (hdr.contains("spot") && hdr["spot"].is_object()) {
        const auto& sp = hdr["spot"];
        if (sp.contains("start") && sp["start"].is_object() &&
            sp["start"].value("street", std::string()) == "preflop") {
          const bool has_abs = hdr.contains("abstraction") && !hdr["abstraction"].is_null();
          return (has_postflop || has_abs) ? PracticeMode::kEndToEnd : PracticeMode::kPreflopDrill;
        }
        return PracticeMode::kPostflopDrill;
      }
    }
  }
  // .pfref files (push/fold exact) are preflop-rooted; invalid/missing paths fail cleanly in practice_open_files.
  return has_postflop ? PracticeMode::kEndToEnd : PracticeMode::kPreflopDrill;
}

enum class HeroPolicy { kSolver, kRandom, kFold };

struct SplitMix64 {
  uint64_t state;
  explicit SplitMix64(uint64_t seed) : state(seed ^ 0x9e3779b97f4a7c15ULL) {}
  uint64_t next_u64() {
    uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
  }
  double next_unit() {
    return double(next_u64() >> 11) * (1.0 / 9007199254740992.0);  // [0, 1)
  }
};

uint64_t parse_u64(const std::string& command, const std::string& option, const std::string& text) {
  uint64_t v = 0;
  const auto [p, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
  if (text.empty() || ec != std::errc() || p != text.data() + text.size()) {
    throw UsageError(command, "--" + option + ": expected a whole number >= 0, got '" + text + "'");
  }
  return v;
}

std::string fmt(const char* f, double v) {
  char buf[64];
  std::snprintf(buf, sizeof buf, f, v);
  return buf;
}

double finite_or(double v, double fallback = 0.0) { return std::isfinite(v) ? v : fallback; }

const char* mode_name(gs::api::PracticeMode m) {
  switch (m) {
    case gs::api::PracticeMode::kPostflopDrill: return "postflop";
    case gs::api::PracticeMode::kPreflopDrill: return "preflop";
    case gs::api::PracticeMode::kEndToEnd: return "e2e";
  }
  return "unknown";
}

const char* hero_name(HeroPolicy h) {
  switch (h) {
    case HeroPolicy::kSolver: return "solver";
    case HeroPolicy::kRandom: return "random";
    case HeroPolicy::kFold: return "fold";
  }
  return "unknown";
}

// Collects every occurrence of `--<opt_name>` in argv[first..argc), respecting `--` and skipping values
// belonging to other value-taking options.
std::vector<std::string> collect_repeated(int argc, char** argv, int first, const std::vector<OptSpec>& specs,
                                          const std::string& opt_name) {
  std::vector<std::string> out;
  const std::string prefix = "--" + opt_name + "=";
  const std::string exact = "--" + opt_name;
  for (int i = first; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--") break;
    if (arg == exact) {
      if (i + 1 < argc) out.push_back(argv[++i]);
      continue;
    }
    if (arg.rfind(prefix, 0) == 0) {
      out.push_back(arg.substr(prefix.size()));
      continue;
    }
    if (arg.rfind("--", 0) == 0 && arg.find('=') == std::string::npos) {
      const std::string name = arg.substr(2);
      for (const OptSpec& s : specs) {
        if (s.name == name && s.takes_value && i + 1 < argc) {
          ++i;
          break;
        }
      }
    } else if (arg.size() >= 2 && arg[0] == '-' && arg[1] != '-') {
      for (const OptSpec& s : specs) {
        if (!s.short_name.empty() && s.short_name == arg && s.takes_value && i + 1 < argc) {
          ++i;
          break;
        }
      }
    }
  }
  return out;
}

std::vector<std::string> expand_postflop_paths(const std::vector<std::string>& raw_paths) {
  namespace fs = std::filesystem;
  std::vector<std::string> files;
  for (const std::string& raw : raw_paths) {
    std::error_code ec;
    const fs::path p(raw);
    if (!fs::exists(p, ec)) {
      throw Failure("postflop path not found: " + raw);
    }
    if (fs::is_directory(p, ec)) {
      std::vector<std::string> dir_files;
      fs::recursive_directory_iterator it(p, ec);
      if (ec) throw Failure("cannot scan directory " + raw + ": " + ec.message());
      auto is_isol_ext = [](const fs::path& fp) {
        std::string ext = fp.extension().string();
        for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
        return ext == ".isol";
      };
      for (const fs::recursive_directory_iterator end; it != end; it.increment(ec)) {
        if (ec) throw Failure("error scanning directory " + raw + ": " + ec.message());
        std::error_code fe;
        if (it->is_regular_file(fe) && is_isol_ext(it->path())) {
          dir_files.push_back(it->path().string());
        }
      }
      std::sort(dir_files.begin(), dir_files.end());
      if (dir_files.empty()) {
        print_note("no .isol files found in " + raw);
      }
      files.insert(files.end(), dir_files.begin(), dir_files.end());
    } else {
      files.push_back(raw);
    }
  }
  return files;
}

void open_out_file(const std::string& path, std::ofstream& ofs) {
  if (path.empty()) throw UsageError("practice", "output file path cannot be empty");
  std::error_code ec;
  if (std::filesystem::is_directory(std::filesystem::path(path), ec)) {
    throw Failure("cannot write " + path + ": it is a directory");
  }
  ofs.open(path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    throw Failure("cannot write " + path + ": " + std::strerror(errno));
  }
}

int32_t choose_hero_action(HeroPolicy policy, const gs::api::PracticeTable& table,
                           const gs::api::PracticeState& st, SplitMix64& rng) {
  using gs::api::ActionKind;
  const size_t n = st.legal.size();
  if (n <= 1) return 0;

  if (policy == HeroPolicy::kFold) {
    auto find_kind = [&](ActionKind k) -> int32_t {
      for (size_t i = 0; i < n; ++i) {
        if (st.legal[i].action.kind == k) return int32_t(i);
      }
      return -1;
    };
    if (int32_t idx = find_kind(ActionKind::kFold); idx >= 0) return idx;
    if (int32_t idx = find_kind(ActionKind::kCheck); idx >= 0) return idx;
    if (int32_t idx = find_kind(ActionKind::kCall); idx >= 0) return idx;
    return 0;
  }

  if (policy == HeroPolicy::kSolver) {
    const gs::api::HandRow row = table.hero_row(false);
    if (row.status.ok() && row.probs.size() == n) {
      double total = 0.0;
      for (float p : row.probs) {
        if (p > 0.0f && std::isfinite(p)) total += double(p);
      }
      if (total > 0.0) {
        const double u = rng.next_unit() * total;
        double acc = 0.0;
        int32_t last_pos = 0;
        for (size_t i = 0; i < n; ++i) {
          const double p = (row.probs[i] > 0.0f && std::isfinite(row.probs[i])) ? double(row.probs[i]) : 0.0;
          if (p > 0.0) last_pos = int32_t(i);
          acc += p;
          if (u < acc) return int32_t(i);
        }
        return last_pos;
      }
    }
    // Unreachable or zero-mass combo fallback: uniform legal action.
    return int32_t(rng.next_u64() % uint64_t(n));
  }

  // HeroPolicy::kRandom
  return int32_t(rng.next_u64() % uint64_t(n));
}

ojson metric_to_json(const gs::api::MetricSummary& m) {
  return {{"mean_bb100", finite_or(m.mean_bb100)},
          {"ci95_bb100", finite_or(m.ci95_bb100)},
          {"total_bb", finite_or(m.total_bb)},
          {"variance_bb2", finite_or(m.variance_bb2)}};
}

ojson breakdown_to_json(const gs::api::BreakdownRowVec& rows) {
  ojson arr = ojson::array();
  for (const gs::api::BreakdownRow& r : rows) {
    arr.push_back({{"key", r.key},
                   {"hands", r.hands},
                   {"actual", metric_to_json(r.actual)},
                   {"allin_adj", metric_to_json(r.allin_adj)},
                   {"aivat", metric_to_json(r.aivat)},
                   {"ev_loss_bb100", finite_or(r.ev_loss_bb100)}});
  }
  return arr;
}

std::string format_metric_cell(const gs::api::MetricSummary& m) {
  return fmt("%+8.2f", finite_or(m.mean_bb100)) + " +/-" + fmt("%6.2f", finite_or(m.ci95_bb100));
}

void append_breakdown_text(std::string& out, const char* title, const gs::api::BreakdownRowVec& rows,
                           bool show_aivat, bool show_ev_loss) {
  if (rows.empty()) return;
  out += "\n";
  out += title;
  out += ":\n";
  out += "  Key                  Hands       Actual bb/100       All-in bb/100";
  if (show_aivat) out += "        AIVAT bb/100";
  if (show_ev_loss) out += "    EV loss";
  out += "\n";
  for (const gs::api::BreakdownRow& r : rows) {
    std::string key = r.key;
    if (key.size() > 18) key.resize(18);
    out += "  " + key + std::string(19 - key.size(), ' ');
    char hbuf[32];
    std::snprintf(hbuf, sizeof hbuf, "%7llu", static_cast<unsigned long long>(r.hands));
    out += hbuf;
    out += "  " + format_metric_cell(r.actual);
    out += "  " + format_metric_cell(r.allin_adj);
    if (show_aivat) out += "  " + format_metric_cell(r.aivat);
    if (show_ev_loss) out += "  " + fmt("%9.2f", finite_or(r.ev_loss_bb100));
    out += "\n";
  }
}

}  // namespace

int cmd_practice(int argc, char** argv, int first) {
  using namespace gs::api;

  const std::vector<OptSpec> specs = {
      {"solution", true},
      {"postflop", true},
      {"mode", true},
      {"start-path", true},
      {"seat", true},
      {"hands", true},
      {"hero", true},
      {"seed", true},
      {"flop-draw", true},
      {"no-aivat", false},
      {"no-ev-loss", false},
      {"aivat-samples", true},
      {"json", false},
      {"jsonl", true},
      {"hh", true},
  };

  const Args a = parse_args("practice", argc, argv, first, specs);
  if (a.help) {
    std::fputs(kHelp, stdout);
    return kExitOk;
  }

  std::string solution_file;
  if (const auto sol = a.get("solution")) {
    if (!a.positional.empty()) {
      throw UsageError("practice", "unexpected positional argument '" + a.positional[0] + "'");
    }
    solution_file = *sol;
  } else if (a.positional.size() == 1) {
    solution_file = a.positional[0];
  } else if (a.positional.empty()) {
    throw UsageError("practice", "missing --solution FILE");
  } else {
    throw UsageError("practice", "expected at most one solution file");
  }

  const std::vector<std::string> raw_postflop = collect_repeated(argc, argv, first, specs, "postflop");
  const std::vector<std::string> postflop_files = expand_postflop_paths(raw_postflop);

  std::optional<PracticeMode> explicit_mode;
  if (const auto m = a.get("mode")) {
    if (*m == "preflop") explicit_mode = PracticeMode::kPreflopDrill;
    else if (*m == "postflop") explicit_mode = PracticeMode::kPostflopDrill;
    else if (*m == "e2e") explicit_mode = PracticeMode::kEndToEnd;
    else throw UsageError("practice", "--mode: expected preflop, postflop, or e2e, got '" + *m + "'");
  }

  PracticeOptions opts;
  if (const auto sp = a.get("start-path")) opts.start_path = *sp;

  if (const auto seat = a.get("seat")) {
    if (*seat == "rotating") {
      opts.rotation = SeatRotation::kRotating;
      opts.hero_seat = 0;
    } else {
      const uint32_t s = parse_count("practice", "seat", *seat);
      if (s > 2147483647u) throw UsageError("practice", "--seat: value out of range '" + *seat + "'");
      opts.rotation = SeatRotation::kFixed;
      opts.hero_seat = int32_t(s);
    }
  }

  const uint64_t hands = a.get("hands") ? parse_u64("practice", "hands", *a.get("hands")) : 100ULL;

  HeroPolicy hero_policy = HeroPolicy::kSolver;
  if (const auto h = a.get("hero")) {
    if (*h == "solver") hero_policy = HeroPolicy::kSolver;
    else if (*h == "random") hero_policy = HeroPolicy::kRandom;
    else if (*h == "fold") hero_policy = HeroPolicy::kFold;
    else throw UsageError("practice", "--hero: expected solver, random, or fold, got '" + *h + "'");
  }

  if (const auto seed_str = a.get("seed")) {
    opts.seed = parse_u64("practice", "seed", *seed_str);
  }

  if (const auto fd = a.get("flop-draw")) {
    if (*fd == "natural") opts.flop_draw = FlopDrawMode::kNatural;
    else if (*fd == "uniform") opts.flop_draw = FlopDrawMode::kUniform;
    else throw UsageError("practice", "--flop-draw: expected natural or uniform, got '" + *fd + "'");
  }

  opts.score_aivat = !a.flag("no-aivat");
  opts.score_ev_loss = !a.flag("no-ev-loss");

  if (const auto samples = a.get("aivat-samples")) {
    const uint32_t n = parse_count("practice", "aivat-samples", *samples);
    if (n == 0 || n > 2147483647u) {
      throw UsageError("practice", "--aivat-samples: expected a whole number in 1..2147483647, got '" + *samples + "'");
    }
    opts.aivat_samples = int32_t(n);
  }

  // Validate and open output streams early so bad paths fail before loading large solutions.
  std::ofstream jsonl_out;
  std::ofstream hh_out;
  const auto jsonl_path = a.get("jsonl");
  const auto hh_path = a.get("hh");
  if (jsonl_path) open_out_file(*jsonl_path, jsonl_out);
  if (hh_path) open_out_file(*hh_path, hh_out);

  // Determine practice mode (explicit --mode or auto-detected via lightweight header probe).
  if (explicit_mode) {
    opts.mode = *explicit_mode;
  } else {
    opts.mode = detect_practice_mode(solution_file, !postflop_files.empty());
  }

  // Open primary + postflop files via lean strategy-only reader (arena-free for postflop .isol).
  Status st;
  PracticeTableRef table;
  table.t = practice_open_files(solution_file, postflop_files, opts, st);
  if (!table.t) throw Failure("practice_open_files: " + status_text(st));

  const auto t0 = std::chrono::steady_clock::now();
  SplitMix64 hero_rng(opts.seed);
  uint64_t hh_written = 0;

  for (uint64_t h = 0; h < hands; ++h) {
    PracticeState state = table.t->deal();
    if (!state.status.ok()) {
      throw Failure("hand " + std::to_string(h + 1) + ": deal: " + status_text(state.status));
    }
    while (!state.hand_over) {
      if (!state.hero_to_act) {
        state = table.t->step_to_hero();
        if (!state.status.ok()) {
          throw Failure("hand " + std::to_string(h + 1) + ": step_to_hero: " + status_text(state.status));
        }
        continue;
      }
      if (state.legal.empty()) {
        throw Failure("hand " + std::to_string(h + 1) + ": no legal actions at path " + state.path);
      }
      const int32_t action_idx = choose_hero_action(hero_policy, *table.t, state, hero_rng);
      state = table.t->act(action_idx);
      if (!state.status.ok()) {
        throw Failure("hand " + std::to_string(h + 1) + ": act: " + status_text(state.status));
      }
      if (!state.hand_over) {
        state = table.t->step_to_hero();
        if (!state.status.ok()) {
          throw Failure("hand " + std::to_string(h + 1) + ": step_to_hero: " + status_text(state.status));
        }
      }
    }

    if (jsonl_out.is_open() || hh_out.is_open()) {
      const PracticeHandRecord rec = table.t->record();
      if (!rec.status.ok()) {
        throw Failure("hand " + std::to_string(h + 1) + ": record: " + status_text(rec.status));
      }
      if (jsonl_out.is_open()) {
        std::string line = practice_record_json(rec);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
        jsonl_out << line << '\n';
        if (jsonl_out.fail()) throw Failure("error writing " + *jsonl_path);
      }
      if (hh_out.is_open()) {
        std::string txt = practice_record_text(rec);
        while (!txt.empty() && txt.back() == '\n') txt.pop_back();
        if (hh_written > 0) hh_out << '\n';
        hh_out << txt << '\n';
        ++hh_written;
        if (hh_out.fail()) throw Failure("error writing " + *hh_path);
      }
    }
  }

  if (jsonl_out.is_open()) {
    jsonl_out.flush();
    if (jsonl_out.fail()) throw Failure("error flushing " + *jsonl_path);
  }
  if (hh_out.is_open()) {
    hh_out.flush();
    if (hh_out.fail()) throw Failure("error flushing " + *hh_path);
  }

  const double elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  const PracticeSessionStats stats = table.t->stats();

  if (a.flag("json")) {
    ojson doc;
    doc["schema"] = "gs.practice.summary/1";
    doc["solution"] = solution_file;
    doc["postflop_count"] = postflop_files.size();
    doc["mode"] = mode_name(opts.mode);
    doc["start_path"] = opts.start_path;
    doc["hero"] = hero_name(hero_policy);
    if (opts.rotation == SeatRotation::kRotating) doc["seat"] = "rotating";
    else doc["seat"] = opts.hero_seat;
    doc["seed"] = opts.seed;
    doc["hands"] = stats.hands;
    doc["elapsed_s"] = elapsed_s;
    doc["actual"] = metric_to_json(stats.actual);
    doc["allin_adj"] = metric_to_json(stats.allin_adj);
    doc["aivat"] = metric_to_json(stats.aivat);
    doc["aivat_enabled"] = opts.score_aivat;
    doc["aivat_estimated"] = stats.aivat_estimated;
    doc["aivat_variance_factor"] = finite_or(stats.aivat_variance_factor, 1.0);
    doc["ev_loss_enabled"] = opts.score_ev_loss;
    doc["ev_loss_bb100"] = finite_or(stats.ev_loss_bb100);
    doc["total_ev_loss_bb"] = finite_or(stats.total_ev_loss_bb);
    doc["by_seat"] = breakdown_to_json(stats.by_seat);
    doc["by_pot_type"] = breakdown_to_json(stats.by_pot_type);
    doc["by_street"] = breakdown_to_json(stats.by_street);
    doc["by_source"] = breakdown_to_json(stats.by_source);
    write_output("-", doc.dump(2) + "\n");
    return kExitOk;
  }

  std::string out;
  out += "Practice session: " + std::to_string(stats.hands) + " hands (mode: " + mode_name(opts.mode) +
         ", hero: " + hero_name(hero_policy) + ", seat: " +
         (opts.rotation == SeatRotation::kRotating ? std::string("rotating") : std::to_string(opts.hero_seat)) +
         ", seed: " + std::to_string(opts.seed) + ", " + fmt("%.2f", elapsed_s) + " s)\n";
  out += "  Actual:      " + fmt("%+8.2f", finite_or(stats.actual.mean_bb100)) + " +/- " +
         fmt("%6.2f", finite_or(stats.actual.ci95_bb100)) + " bb/100 (total " +
         fmt("%+.2f", finite_or(stats.actual.total_bb)) + " bb)\n";
  out += "  All-in adj:  " + fmt("%+8.2f", finite_or(stats.allin_adj.mean_bb100)) + " +/- " +
         fmt("%6.2f", finite_or(stats.allin_adj.ci95_bb100)) + " bb/100 (total " +
         fmt("%+.2f", finite_or(stats.allin_adj.total_bb)) + " bb)\n";
  if (opts.score_aivat) {
    out += "  AIVAT:       " + fmt("%+8.2f", finite_or(stats.aivat.mean_bb100)) + " +/- " +
           fmt("%6.2f", finite_or(stats.aivat.ci95_bb100)) + " bb/100 (total " +
           fmt("%+.2f", finite_or(stats.aivat.total_bb)) + " bb, " +
           fmt("%.2fx", finite_or(stats.aivat_variance_factor, 1.0)) + " variance reduction";
    if (stats.aivat_estimated) out += ", sampled values";
    out += ")\n";
  } else {
    out += "  AIVAT:       disabled\n";
  }
  if (opts.score_ev_loss) {
    out += "  EV loss:     " + fmt("%8.2f", finite_or(stats.ev_loss_bb100)) + " bb/100 (total " +
           fmt("%.2f", finite_or(stats.total_ev_loss_bb)) + " bb)\n";
  } else {
    out += "  EV loss:     disabled\n";
  }

  append_breakdown_text(out, "By seat", stats.by_seat, opts.score_aivat, opts.score_ev_loss);
  append_breakdown_text(out, "By pot type", stats.by_pot_type, opts.score_aivat, opts.score_ev_loss);
  append_breakdown_text(out, "By street", stats.by_street, opts.score_aivat, opts.score_ev_loss);
  append_breakdown_text(out, "By source", stats.by_source, opts.score_aivat, opts.score_ev_loss);

  write_output("-", out);
  return kExitOk;
}

}  // namespace isolver
