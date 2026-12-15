// isolver solve: check -> estimate -> Job build -> go -> progress on stderr -> save (Standard .isol).
//
// MC6: preflop-rooted spots solve on nlhe_mccfr (the default for them) or pushfold_exact (--engine); the engine
// options come from the .ispot's engine.options and --engine-json.
//
// SIGINT / SIGTERM ask the job to stop at the next batch boundary (Job::stop); the solve is then saved as
// usual. A second signal, either of the two, ends the process at once without saving.
//
// The output path is checked before the build; if the final save still fails (the directory went away, the
// disk filled up), the solve is saved to the temporary directory instead and the command exits 1.
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <string>
#include <system_error>

#include "cli.hpp"
#include "engine_opts.hpp"
#include "gpusolver/api/engine.hpp"
#include "nlohmann/json.hpp"

namespace isolver {

namespace {

const char* const kHelp =
    "usage: isolver solve SPOT -o OUT.isol [options]\n"
    "       isolver solve SPOT --no-save [options]\n"
    "       isolver solve --continue FULL.isol -o OUT.isol [options]\n"
    "\n"
    "Solves a gs.spot/2 file (or an .ispot document, whose engine options and targets are the defaults;\n"
    "'-' reads stdin) and saves the solution. Progress goes to stderr. Ctrl-C stops at the next batch\n"
    "boundary and still saves; a second Ctrl-C (or SIGTERM) quits without saving.\n"
    "\n"
    "A preflop-rooted spot (start.street \"preflop\", tree.kind \"rules\") solves on nlhe_mccfr unless\n"
    "--engine names pushfold_exact (2-3 seats, push/fold trees: exact). For these engines an iteration\n"
    "(--max-iters, the document's targets.max_iterations) is a round: traversals_per_iteration MCCFR\n"
    "iterations, each one traversal per seat (nlhe_mccfr), or one DCFR iteration (pushfold_exact); --target\n"
    "is in the engine's primary metric (mbb/hand), and a limit is required. A postflop spot of three seats\n"
    "solves on nlhe_mccfr too (abstracted: engine option abstraction.fingerprint is required); its --target "
    "is\n"
    "a sampled exploitability estimate in % of the starting pot.\n"
    "\n"
    "A heads-up postflop PLO spot (game.variant plo4, plo5 or plo6) solves on hu_postflop_omaha (exact, "
    "CPU).\n"
    "Its solutions save standard or no-rivers (turn and flop roots: the river strategies are left out and\n"
    "solved again when a river is browsed); a flop root saves no-rivers unless --save names a mode.\n"
    "\n"
    "Autosave: an nlhe_mccfr solve writes a Full save to OUT.isol.autosave every checkpoint_every_s seconds\n"
    "(default 1800) and when the run ends; --continue resumes it after a crash. A checkpoint_file in the\n"
    "engine options names another file; --no-autosave turns it off. pushfold_exact and postflop solves do\n"
    "not autosave (Ctrl-C still saves).\n"
    "\n"
    "Options:\n"
    "  -o, --output FILE     solution file to write (written atomically; its directory is checked before\n"
    "                        the build, and a save that still fails goes to the temporary directory)\n"
    "  --no-save             solve and print the results without writing a solution (instead of -o)\n"
    "  --engine ID           hu_postflop, hu_postflop_omaha, mw3_postflop, nlhe_mccfr or pushfold_exact\n"
    "                        (default: from the spot)\n"
    "  --engine-json JSON    engine options (a JSON object, or @FILE); its members replace the document's\n"
    "  --backend B           hybrid (default: GPU + CPU where the build has a GPU backend, otherwise the\n"
    "                        engine falls back to cpu and says so) or cpu\n"
    "  --target PCT          stop at this exploitability, % of the starting pot (default 0.3; '0.3%' works)\n"
    "  --max-iters N         stop after N iterations; rounds for nlhe_mccfr (default: no limit)\n"
    "  --max-seconds S       stop after S seconds of solving (default: no limit)\n"
    "  --threads N           worker threads (default 0 = all cores)\n"
    "  --perf P              background, balanced (default) or max: thread priority\n"
    "  --no-isomorphism      solve without suit isomorphism\n"
    "  --save MODE           standard (default), lean (8-bit quantized strategy-only; compact) or full\n"
    "                        (also the solver state, so --continue can resume it; much larger); preflop-only\n"
    "                        for the preflop engines; no-rivers for PLO spots (the default of PLO flop roots);\n"
    "                        no-turns is not available yet\n"
    "  --continue FILE       resume a Full save instead of solving a spot: the file's spot and isomorphism,\n"
    "                        the iteration count goes on (--max-iters counts from the start); --backend as\n"
    "                        for a spot (the same backend and GPU share continue bit for bit)\n"
    "  --no-autosave         no autosave of a preflop solve (see above)\n"
    "  -q, --quiet           only errors and the backend fallback note\n"
    "  -v, --verbose         the engine's full log, including every exploitability measurement\n"
    "  -h, --help            show this help\n"
    "\n"
    "Exit codes: 0 saved (also after Ctrl-C; with --no-save: solved), 1 error, 2 usage error.\n";

// Signals received while solving. The first asks for a stop; the handler answers any later one, SIGINT or
// SIGTERM, with that signal's default action (the process ends, nothing is saved). Counting instead of
// resetting the handlers makes "Ctrl-C, then kill" quit as well, even when the second signal interrupts the
// handler of the first. Lock-free atomics, std::signal for the signal being handled and raise are
// async-signal-safe (C++17 [support.signal], POSIX). On Windows the CRT resets SIGINT to the default before
// calling the handler, so the second Ctrl-C ends the process there too.
std::atomic<int> g_signals{0};
static_assert(std::atomic<int>::is_always_lock_free);
extern "C" void on_signal(int sig) {
  if (g_signals.fetch_add(1) == 0) return;
  std::signal(sig, SIG_DFL);
  std::raise(sig);
}

// Installs the SIGINT / SIGTERM handlers; restores the previous ones on exit.
class SignalScope {
 public:
  SignalScope() {
    g_signals = 0;
    old_int_ = std::signal(SIGINT, on_signal);
    old_term_ = std::signal(SIGTERM, on_signal);
  }
  ~SignalScope() {
    std::signal(SIGINT, old_int_ == SIG_ERR ? SIG_DFL : old_int_);
    std::signal(SIGTERM, old_term_ == SIG_ERR ? SIG_DFL : old_term_);
  }
  SignalScope(const SignalScope&) = delete;
  SignalScope& operator=(const SignalScope&) = delete;

 private:
  using Handler = void (*)(int);
  Handler old_int_ = SIG_DFL, old_term_ = SIG_DFL;
};

// Where a solve goes when the output path fails at save time: the temporary directory, under a name that
// does not replace anything there.
std::string rescue_path(const std::string& out) {
  std::error_code ec;
  const std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
  if (ec) return {};
  const std::filesystem::path name = std::filesystem::path(out).filename();
  return (dir / ("isolver-" + unique_suffix() + "-" + (name.empty() ? std::string("solve.isol") : name.string())))
      .string();
}

// Owns the +1 reference from job_create; frees the arena (close) before the release.
struct JobHolder {
  gs::api::Job* job = nullptr;
  ~JobHolder() {
    if (!job) return;
    job->close();
    gs_api_job_release(job);
  }
};

const gs::api::Metric* find_metric(const gs::api::MetricVec& v, const char* id) {
  for (const auto& m : v)
    if (m.id == id) return &m;
  return nullptr;
}

bool terminal(gs::api::JobState s) {
  return s == gs::api::JobState::kStopped || s == gs::api::JobState::kFinished || s == gs::api::JobState::kFailed ||
         s == gs::api::JobState::kClosed;
}

// Engine log lines isolver replaces with its own output unless --verbose: the per-measurement lines ("t=..."),
// the Go line and the final summary (printed from the last progress snapshot instead).
bool own_output_replaces(const std::string& line) {
  return line.rfind("t=", 0) == 0 || line.rfind("Go: ", 0) == 0 || line.rfind("Finished: ", 0) == 0 ||
         line.rfind("Stopped: ", 0) == 0 || line.rfind("Results: ", 0) == 0;
}

}  // namespace

int cmd_solve(int argc, char** argv, int first) {
  using namespace gs::api;
  const Args a = parse_args("solve", argc, argv, first,
                            {{"output", true, "-o"},
                             {"engine", true},
                             {"engine-json", true},
                             {"backend", true},
                             {"target", true},
                             {"max-iters", true},
                             {"max-seconds", true},
                             {"threads", true},
                             {"perf", true},
                             {"save", true},
                             {"continue", true},
                             {"no-isomorphism", false},
                             {"no-autosave", false},
                             {"no-save", false},
                             {"quiet", false, "-q"},
                             {"verbose", false, "-v"}});
  if (a.help) {
    std::fputs(kHelp, stdout);
    return kExitOk;
  }
  const auto cont = a.get("continue");
  if (cont && !a.positional.empty()) throw UsageError("solve", "--continue replaces the spot file");
  if (!cont && a.positional.size() != 1)
    throw UsageError("solve", a.positional.empty() ? "missing the spot file" : "expected one spot file");
  const bool no_save = a.flag("no-save");  // PL4b
  const auto out_arg = a.get("output");
  if (no_save && out_arg) throw UsageError("solve", "-o and --no-save exclude each other");
  if (no_save && a.get("save")) throw UsageError("solve", "--save and --no-save exclude each other");
  if (!no_save && (!out_arg || out_arg->empty()))
    throw UsageError("solve", "missing -o OUT.isol (or --no-save)");
  if (out_arg && *out_arg == "-") throw UsageError("solve", "-o: a solution needs a file, not stdout");
  const std::optional<std::string> out = no_save ? std::optional<std::string>(std::string()) : out_arg;
  const bool quiet = a.flag("quiet"), verbose = a.flag("verbose") && !quiet;

  // Settings: defaults < .ispot document < flags. Flags are validated before any work.
  const std::string file = cont ? *cont : a.positional[0];
  SolveSettings s;
  std::optional<std::string> backend;
  if (const auto v = a.get("backend")) backend = parse_backend("solve", *v);
  std::optional<double> target, max_seconds;
  std::optional<uint32_t> max_iters;
  std::optional<int32_t> threads;
  std::optional<Performance> perf;
  std::optional<std::string> engine, engine_json;
  if (const auto v = a.get("engine")) engine = *v;
  if (const auto v = a.get("engine-json")) engine_json = v->rfind("@", 0) == 0 ? read_input(v->substr(1)) : *v;
  if (const auto v = a.get("target")) target = parse_number("solve", "target", *v, 0);
  if (const auto v = a.get("max-iters")) max_iters = parse_count("solve", "max-iters", *v);
  if (const auto v = a.get("max-seconds")) max_seconds = parse_number("solve", "max-seconds", *v, 0);
  if (const auto v = a.get("threads")) {
    const uint32_t t = parse_count("solve", "threads", *v);
    if (t > uint32_t(std::numeric_limits<int32_t>::max())) {
      throw UsageError("solve", "--threads: value out of range '" + *v + "'");
    }
    threads = int32_t(t);
  }
  if (const auto v = a.get("perf")) perf = parse_perf("solve", *v);
  if (const auto v = a.get("save")) s.save_mode = parse_save_mode("solve", *v);

  std::string text;
  DiagnosticVec doc_errors;
  bool three_way = false;  // MC14: a standalone three-way postflop spot (primary metric exploitability_pct)
  if (cont) {
    // A Full save: the probe (header only) gives the spot and the memory; the build checks the rest.
    const SolutionProbe pr = probe_solution(file);
    if (!pr.status.ok()) throw Failure(file + ": " + status_text(pr.status));
    if (!pr.resumable) throw Failure(file + ": not a Full save (save mode " + pr.save_mode + "); nothing to continue");
    // The engine that wrote it (gs.sol/2 provenance.engine; a preflop solution names nlhe_mccfr).
    const nlohmann::json header = nlohmann::json::parse(pr.header_json, nullptr, false);
    const std::string game = header.is_object() ? header.value("game", "") : std::string();
    if (game == "nlhe_preflop" || game == "nlhe_blueprint" || game == "nlhe_postflop3") {
      s.engine_id = "nlhe_mccfr";
      s.engine_given = true;
    }
    three_way = game == "nlhe_postflop3";
  } else {
    text = read_input(file);
    doc_errors = apply_spotdoc_defaults(text, s);
  }
  if (engine) {
    s.engine_id = *engine;
    s.engine_given = true;
  }
  if (engine_json) s.engine_json = *engine_json;
  if (target) s.target_given = true;
  if (backend) s.backend = *backend;
  if (a.flag("no-isomorphism")) s.isomorphism = false;
  if (!no_save) s.autosave_default = *out + ".autosave";  // used by nlhe_mccfr only (engine_options)
  s.no_autosave = a.flag("no-autosave");
  if (target) s.targets.target_metric = *target;
  if (max_iters) s.targets.max_iterations = *max_iters;
  if (max_seconds) s.targets.max_seconds = *max_seconds;
  if (threads) s.threads = *threads;
  if (perf) s.perf = *perf;
  if (!cont) {
    const SpotCheck pre = check_spot(text);
    if (!s.engine_given && pre.status.ok()) s.engine_id = default_engine_for(pre.normalized_json);  // follows the spot
    const auto j = nlohmann::json::parse(pre.normalized_json, nullptr, false);
    three_way = pre.status.ok() && j.is_object() && j.contains("seats") && j["seats"].is_array() &&
                j["seats"].size() == 3 && j.contains("start") && j["start"].is_object() &&
                j["start"].value("street", "") != "preflop";
  }
  const bool preflop = s.engine_id == "nlhe_mccfr" || s.engine_id == "pushfold_exact";
  if (preflop && !s.target_given) s.targets.target_metric = s.engine_id == "pushfold_exact" ? 1e-4 : 0;
  if (s.engine_id == "nlhe_mccfr" && s.targets.target_metric == 0 && s.targets.max_iterations == 0 &&
      s.targets.max_seconds == 0)
    throw UsageError("solve", std::string("nlhe_mccfr needs a limit: --max-iters (rounds), --max-seconds or --target (") +
                                  (three_way ? "% pot" : "mbb/hand") + ")");
  const EngineOptions eo = engine_options(s);
  const std::string autosave = autosave_file(eo);
  std::string primary = "exploitability_pct", primary_unit = "% pot";
  for (const EngineInfo& e : engines())
    if (e.id == s.engine_id) {
      primary = e.primary_metric;
      for (const MetricDef& m : e.metrics)
        if (m.id == primary) primary_unit = m.unit;
    }
  if (three_way && s.engine_id == "nlhe_mccfr") {  // the job's primary metric for these spots (mc14.md §6.3)
    primary = "exploitability_pct";
    primary_unit = "% pot";
  }

  // PL4b: hu_postflop_omaha is exact and CPU only: the hold'em engine's backend and isomorphism flags do
  // nothing.
  // PL5: a PLO flop root saves No rivers unless --save names a mode (pl5.md §3.5); Full is refused before the
  // build.
  if (s.engine_id == "hu_postflop_omaha" && !no_save) {
    if (!a.get("save") && !cont) {
      const auto j = nlohmann::json::parse(check_spot(text).normalized_json, nullptr, false);
      if (j.is_object() && j.contains("start") && j["start"].is_object() && j["start"].value("street", "") == "flop")
        s.save_mode = SaveMode::kNoRivers;
    }
    for (const EngineInfo& e : engines())
      if (e.id == s.engine_id && !(e.caps.save_modes & (1u << uint32_t(s.save_mode))))
        throw Failure(std::string("save mode ") + save_mode_name(s.save_mode) +
                      " is not available for PLO solutions: use --save standard or no-rivers");
  }
  if (s.engine_id == "hu_postflop_omaha" && (backend || a.flag("no-isomorphism")))
    print_note(
        "note: --backend and --no-isomorphism do not apply to hu_postflop_omaha (CPU, no isomorphism); "
        "ignored");
  if (s.engine_id == "mw3_postflop" && backend)
    print_note("note: --backend does not apply to mw3_postflop (CPU only); ignored");
  // PL4b: an engine without save modes (hu_postflop_omaha) solves only with --no-save; say so before the
  // build.
  if (!no_save)
    for (const EngineInfo& e : engines())
      if (e.id == s.engine_id && e.caps.save_modes == 0)
        throw Failure(s.engine_id +
                      " cannot save solutions yet: solve with --no-save (the results are printed)");

  if (cont) {
    if (!no_save) check_writable(*out);
  } else {
    // Check first: diagnostics with their JSON pointers, before anything is allocated.
    const SpotCheck chk = check_spot(text);
    const int errors = print_diagnostics(file, chk.diagnostics, !quiet, false) +
                       print_diagnostics(file, doc_errors, false, false);
    if (!chk.status.ok() && errors == 0) print_error(file + ": " + status_text(chk.status));
    if (!chk.status.ok() || errors > 0) throw Failure(file + ": invalid spot");

    const Estimate est = estimate(text, eo);
    if (!est.status.ok()) throw Failure("estimate: " + status_text(est.status));
    if (!quiet) {
      std::fprintf(stderr, "Spot %s, memory %s (%s available)\n", chk.spot_key.c_str(), fmt_bytes(est.bytes).c_str(),
                   fmt_bytes(est.bytes_available).c_str());
      for (const auto& w : est.warnings) std::fprintf(stderr, "Estimate: %s\n", w.c_str());
  }
  if (!est.fits_ram) print_note("warning: the estimate exceeds the memory budget; the build may fail");

  // The output path, before anything is built: a typo in the directory must not cost a long solve.
  if (!no_save) check_writable(*out);
  }

  Status st;
  JobHolder h;
  h.job = job_create(s.engine_id, st);
  if (!h.job) throw Failure("job_create(" + s.engine_id + "): " + status_text(st));
  Job& job = *h.job;
  const SignalScope signals;

  uint64_t seq = 0, cursor = 0;
  auto poll = [&](int32_t timeout_ms) {
    Progress p = job.wait_progress(seq, timeout_ms, cursor);
    seq = p.seq;
    cursor = p.log_cursor;
    for (const std::string& line : p.log)
      if (verbose || (!quiet && !own_output_replaces(line))) std::fprintf(stderr, "%s\n", line.c_str());
    return p;
  };

  // ---- Build (tree, allocation).
  st = cont ? job.build_from_file(file, eo) : job.build(text, eo);
  if (!st.ok()) throw Failure("build: " + status_text(st));
  Progress p;
  for (;;) {
    p = poll(200);
    if (p.state == JobState::kReady || p.state == JobState::kFailed) break;
    if (g_signals) throw Failure("interrupted while building; nothing to save");
  }
  if (p.state == JobState::kFailed) throw Failure("build failed: " + status_text(p.error));
  if (s.engine_id == "hu_postflop" && s.backend == "hybrid" && p.backend != "hybrid")
    print_note("note: the hybrid backend is not available here (see the log); solving on " + p.backend);
  {
    Solution* live = job.solution();
    const uint32_t modes = live ? live->capabilities().save_modes : 0;
    if (live) gs_api_solution_release(live);
    if (!no_save && !(modes & (1u << uint32_t(s.save_mode))))
      throw Failure(std::string("save mode ") + save_mode_name(s.save_mode) +
                    (s.engine_id == "hu_postflop_omaha" && s.save_mode == SaveMode::kNoRivers
                         ? " is not available for a river root (use --save standard)"
                         : " is not supported by this engine (use --save standard)"));
  }

  // ---- Solve.
  st = job.go(s.targets);
  if (!st.ok()) throw Failure("go: " + status_text(st));
  if (!quiet) {
    if (preflop)
      std::fprintf(stderr, "Solving: %s, %d threads, %s, target %s %g %s", s.engine_id.c_str(), int(p.threads),
                   perf_name(s.perf), primary.c_str(), s.targets.target_metric, primary_unit.c_str());
    else
      std::fprintf(stderr, "Solving: %s backend, %d threads, %s, target %g%% pot", p.backend.c_str(),
                   int(p.threads), perf_name(s.perf), s.targets.target_metric);
    if (s.targets.max_iterations > 0) std::fprintf(stderr, ", max %u iterations", s.targets.max_iterations);
    if (s.targets.max_seconds > 0) std::fprintf(stderr, ", max %g s", s.targets.max_seconds);
    std::fprintf(stderr, "\n");
    if (!autosave.empty())
      std::fprintf(stderr, "Autosave: %s (a Full save while running and at the end; --no-autosave turns it off)\n",
                   autosave.c_str());
  }
  using Clock = std::chrono::steady_clock;
  auto last_line = Clock::now();
  uint32_t last_it = 0, last_measured = 0;
  bool stop_sent = false;
  for (;;) {
    p = poll(250);
    if (g_signals && !stop_sent) {
      stop_sent = true;
      print_note("interrupted: stopping at the next batch boundary, then saving (Ctrl-C again quits without saving)");
      const Status ss = job.stop();
      if (!ss.ok() && !terminal(job.progress(UINT64_MAX).state)) throw Failure("stop: " + status_text(ss));
    }
    if (terminal(p.state)) break;
    // At most one progress line per second: when a new measurement arrived, or every 10 s without one.
    const auto now = Clock::now();
    const double since = std::chrono::duration<double>(now - last_line).count();
    const Metric* pct = find_metric(p.metrics, primary.c_str());
    const bool fresh = pct && pct->at_iteration != last_measured;
    if (!quiet && !verbose && p.iteration != last_it && since >= 1.0 && (fresh || since >= 10.0)) {
      const Metric* chips = find_metric(p.metrics, "exploitability_chips");
      if (pct && preflop)
        std::fprintf(stderr, "%8.1f s  it %7u  %s %.4g %s (at it %u)  %.3g ms/it\n", p.elapsed_s, p.iteration,
                     primary.c_str(), pct->value, primary_unit.c_str(), pct->at_iteration, p.ms_per_iteration);
      else if (pct && chips)
        std::fprintf(stderr, "%8.1f s  it %7u  exploitability %.3f%% pot (%.3f chips, at it %u)  %.3g ms/it\n",
                     p.elapsed_s, p.iteration, pct->value, chips->value, pct->at_iteration, p.ms_per_iteration);
      else
        std::fprintf(stderr, "%8.1f s  it %7u  %.3g ms/it\n", p.elapsed_s, p.iteration, p.ms_per_iteration);
      last_line = now;
      last_it = p.iteration;
      if (pct) last_measured = pct->at_iteration;
    }
  }
  if (p.state == JobState::kFailed) throw Failure("solve failed: " + status_text(p.error));
  if (p.state == JobState::kClosed) throw Failure("the job closed unexpectedly");
  if (verbose) {
    // The engine's own "Finished: / Stopped:" and "Results:" lines follow the state change, one log append
    // each: drain until the log has been quiet for 100 ms (a poll returns at the first change, and the solver's
    // worker may run below this thread: Linux nice, eng_followups.md §5).
    for (uint64_t before = seq;; before = seq)
      if (poll(100).seq == before) break;
  } else {
    const Metric* pct = find_metric(p.metrics, "exploitability_pct");
    const Metric* chips = find_metric(p.metrics, "exploitability_chips");
    const Metric* e0 = find_metric(p.metrics, "ev_seat0");
    const Metric* e1 = find_metric(p.metrics, "ev_seat1");
    if (!quiet) {
      std::fprintf(stderr, "%s: %s after %u iterations, %.1f s\n",
                   p.state == JobState::kFinished ? "Finished" : "Stopped",
                   p.stop_reason.empty() ? "user" : p.stop_reason.c_str(), p.iteration, p.elapsed_s);
      if (pct && chips)
        std::fprintf(stderr, "Exploitability: %.4f%% pot (%.4f chips)\n", pct->value, chips->value);
      if (preflop) {
        for (const Metric& m : p.metrics)
          if (m.id == "nashconv_mbb" || m.id == "avg_pos_regret_mbb" || (m.id == primary && !(pct && chips)))
            std::fprintf(stderr, "%s: %.6g %s\n", m.id.c_str(), m.value,
                         m.id == primary ? primary_unit.c_str() : "mbb/hand");
        // Exact where the engine has the exact evaluator (it reports nashconv_mbb), else sampled estimates.
        const bool exact = find_metric(p.metrics, "nashconv_mbb") != nullptr;
        std::fprintf(stderr,
                     "EV (mbb/hand%s):", exact ? "" : ", sampled estimates; isolver info shows their errors");
        for (const Metric& m : p.metrics)
          if (m.id.rfind("ev_seat", 0) == 0) std::fprintf(stderr, " seat %s %.3f", m.id.c_str() + 7, m.value);
        std::fprintf(stderr, "\n");
      } else if (e0 && e1) {
        const Metric* e2 = find_metric(p.metrics, "ev_seat2");
        if (e2)
          std::fprintf(stderr, "EV: OOP %.4f, MID %.4f, IP %.4f chips\n", e0->value, e1->value, e2->value);
        else
          std::fprintf(stderr, "EV: OOP %.4f, IP %.4f chips\n", e0->value, e1->value);
      }
    }
  }

  if (no_save) {
    if (!quiet) std::fprintf(stderr, "Not saved (--no-save)\n");
    return kExitOk;
  }
  // ---- Save (atomic: temporary file, fsync, rename; on the job's worker).
  SaveResult r = job.save(*out, s.save_mode);
  if (!r.status.ok()) {
    print_error("save " + *out + ": " + status_text(r.status));
    const std::string rescue = rescue_path(*out);
    if (rescue.empty()) throw Failure("");
    r = job.save(rescue, s.save_mode);
    if (!r.status.ok()) throw Failure("save " + rescue + ": " + status_text(r.status));
    print_note("saved the solve to " + (r.file.empty() ? rescue : r.file) + " instead (" + fmt_bytes(r.bytes) +
               ", solution " + r.solution_id + ")");
    throw Failure("");
  }
  if (!quiet)
    std::fprintf(stderr, "Saved %s (%s, %s, solution %s)\n", r.file.empty() ? out->c_str() : r.file.c_str(),
                 fmt_bytes(r.bytes).c_str(), save_mode_name(s.save_mode), r.solution_id.c_str());
  return kExitOk;
}

}  // namespace isolver
