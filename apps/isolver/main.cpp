// iSolver GUI (gui.md; S1 shell: docs/design/gui_s1_shell.md): one window per document (.ispot spots,
// .isol solutions in browse mode), the §2.12 menu bar, Settings, About, the keyboard-shortcut sheet; plus
// the self-terminating smoke run, the feature gate and the component gallery for CI.
//
//   isolver-gui [FILE...] [--engine ID] [--backend B] [--threads N] [--profile P] [--target PCT]
//               [--max-iters N] [--autostart] [--measure S] [--auto-quit S] [--snapshot FILE.png]
//               [--report FILE] [--config-dir DIR] [--file-dialog KIND] [--no-restore] [--new-game KIND]
//               [--smoke] [--gate DIR] [--e2e DIR [--e2e-spot FILE] [--e2e-targets LIST]]
//               [--perf DIR [--perf-spot FILE] [--perf-window S]] [--gallery]
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <string>

#include "adapters.hpp"
#include "app.hpp"
#include "app/cards.hpp"
#include "app/deep_link.hpp"
#include "app/game_chooser.hpp"
#include "app/grid_model.hpp"
#include "app/hand_math.hpp"
#include "app/job_model.hpp"
#include "document.hpp"
#include "gate.hpp"
#include "gate_e2e.hpp"
#include "gate_perf.hpp"
#include "browser_views.hpp"
#include "tree_tab.hpp"

#if defined(_WIN32)
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

namespace {

namespace fs = std::filesystem;

const char* const kUsage =
    "usage: isolver-gui [FILE...] [options]\n"
    "  FILE                 .ispot / gs.spot/2 .json spot (edit mode) or .isol solution (browse mode);\n"
    "                       without one (and no session to restore), an untitled window on File > New's\n"
    "                       game chooser, the game used last selected\n"
    "  --engine ID          engine id (default hu_postflop; hu_postflop_stub for a synthetic solve)\n"
    "  --preflop-engine ID  preflop documents' engine (default nlhe_mccfr when present, else the stub)\n"
    "  --backend B          hybrid or cpu (default: the document's)\n"
    "  --threads N          solver threads (default: all)\n"
    "  --profile P          performance profile: balanced (the Default), max or background\n"
    "  --target PCT         stop at this exploitability, %% of the pot\n"
    "  --max-iters N        iteration cap\n"
    "  --autostart          Build, then Go, in every opened spot\n"
    "  --no-autostart       (accepted for S0 scripts; the default)\n"
    "  --measure S          measure frame times for S seconds while solving, print them, quit\n"
    "  --auto-quit S        quit after S seconds without asking (scripted runs)\n"
    "  --snapshot FILE      PNG of the window after --measure / --smoke\n"
    "  --report FILE        append the measurement / gate report to FILE\n"
    "  --config-dir DIR     settings, recent files and window state here instead of the user's\n"
    "  --file-dialog KIND   auto (default), native, inapp, zenity or kdialog (env ISOLVER_FILE_DIALOG)\n"
    "  --no-restore         do not restore or record window state (an untitled launch window is heads-up\n"
    "                       postflop, without the game chooser)\n"
    "  --new-game KIND      the untitled launch window's game, without the chooser: preflop or hu_postflop\n"
    "  --smoke              open a spot, solve until the first grid, quit (exit 1 when none appears)\n"
    "  --gate DIR           run the S1 feature gate; screenshots and its config dir go to DIR\n"
    "  --e2e DIR            run the end-to-end scenario on a small flop (real engine): Build, Go, browse, save,\n"
    "                       reopen; screenshots, its config dir and e2e_result.json go to DIR\n"
    "  --e2e-spot FILE      the e2e scenario on this spot (.ispot / gs.spot/2 .json) instead of the small flop,\n"
    "                       solved to each --e2e-targets value in turn (default 1,0.5,0.3), no time limit\n"
    "  --e2e-targets LIST   comma-separated targets, %% pot\n"
    "  --perf DIR           the responsiveness scenario (frames, navigation latency while solving and stopped,\n"
    "                       ⌘↓ bursts, throughput); perf_result.json goes to DIR\n"
    "  --perf-spot FILE     its spot (default schemas/examples/S3_QsJh2h.ispot)\n"
    "  --perf-window S      its measurement window while solving (default 30)\n"
    "  --perf-idle          measure solving with no input and no continuous frame-probe strip\n"
    "  --perf-tab TAB       tab during --perf-idle: browser (default) or tree\n"
    "  --gallery            show every C10' component with sample data\n";

double num(const char* flag, const char* v) {
  char* end = nullptr;
  const double d = std::strtod(v, &end);
  if (!end || *end) {
    std::fprintf(stderr, "isolver-gui: %s: not a number: %s\n", flag, v);
    std::exit(2);
  }
  return d;
}

// The gallery: a short stub solve feeds every component (no window until it is done).
int run_gallery(double auto_quit, const std::string& snapshot) {
  using namespace isolver;
  gs::app::JobModel job("hu_postflop_stub");
  job.build("", {});
  while (job.state() != gs::api::JobState::kReady && job.state() != gs::api::JobState::kFailed) job.poll();
  gs::api::Targets t;
  t.target_metric = 0;
  t.max_iterations = 20;
  job.go(t);
  while (job.state() != gs::api::JobState::kFinished && job.state() != gs::api::JobState::kFailed) job.poll();
  auto sol = job.solution();
  if (!sol) return 1;
  gs::api::NodeQuery q;
  q.fields = gs::api::kStrategy | gs::api::kReach | gs::api::kValues | gs::api::kEquity | gs::api::kActionValues;
  const gs::api::NavResult nav = sol->navigate(q);
  const auto& node = nav.node;

  auto g = Gallery::create();
  GridAdapter strat, heat;
  gs::app::GridOptions o;
  const gs::app::GridModel sg = gs::app::build_grid(node, o);
  strat.apply(sg);
  o.mode = gs::app::ViewMode::kEv;
  heat.apply(gs::app::build_grid(node, o));
  g->set_cells(strat.cells);
  g->set_bands(strat.bands);
  g->set_actions(strat.actions);
  g->set_mix_bands(strat.mix);
  g->set_heat_cells(heat.cells);
  auto stops = std::make_shared<slint::VectorModel<slint::Color>>();
  const gs::app::HeatScale scale{gs::app::HeatScale::Kind::kDiverging, -1, 1, 0, gs::app::HeatScale::Palette::kStandard};
  for (int i = 0; i <= 8; ++i) stops->push_back(to_slint(scale.color_at(i / 8.0)));
  g->set_heat_stops(stops);
  auto weights = std::make_shared<slint::VectorModel<float>>();
  auto labels = std::make_shared<slint::VectorModel<slint::SharedString>>();
  for (const auto& a : gs::app::class_grid(node, 1)) {
    weights->push_back(float(a.weight));
    labels->push_back(to_ss(gs::app::class_table()[a.cls].name));
  }
  g->set_range_weights(weights);
  g->set_class_labels(labels);
  auto cards = std::make_shared<slint::VectorModel<CardData>>();
  const gs::api::ChanceView ch = sol->chance("X/B18/C");
  for (int c = 0; c < 52; ++c) {
    int state = 0;
    std::string rep;
    if (ch.status.ok() && size_t(c) < ch.cards.size()) {
      state = ch.cards[size_t(c)].state == gs::api::CardState::kDead         ? 2
              : ch.cards[size_t(c)].state == gs::api::CardState::kIsomorphic ? 1
                                                                             : 0;
      if (state == 1) rep = gs::app::card_name(ch.cards[size_t(c)].representative);
    }
    cards->push_back({c, to_ss(gs::app::card_name(c)), state, to_ss(rep)});
  }
  g->set_cards(cards);
  auto board = std::make_shared<slint::VectorModel<CardData>>();
  for (size_t i = 0; i < 5; ++i) {
    const int c = i < node.header.board.size() ? node.header.board[i] : -1;
    board->push_back({c, to_ss(c >= 0 ? gs::app::card_name(c) : ""), 0, ""});
  }
  g->set_board(board);
  std::string title;
  std::shared_ptr<slint::Model<ComboRowData>> rows;
  std::shared_ptr<slint::Model<slint::SharedString>> cols;
  combo_detail(node, sg, gs::app::ActionPalette{}, gs::app::class_at(0, 1), title, rows, cols);
  g->set_combo_rows(rows);
  g->set_combo_columns(cols);
  g->on_event([](slint::SharedString e) { std::fprintf(stderr, "gallery: %s\n", e.data()); });
  g->show();
  if (auto_quit > 0) {
    slint::Timer::single_shot(std::chrono::milliseconds(int64_t(auto_quit * 1000)), [&] {
      if (!snapshot.empty()) {
        std::string err;
        if (!snapshot_window(g->window(), snapshot, &err)) std::fprintf(stderr, "snapshot: %s\n", err.c_str());
      }
      g->hide();
      slint::quit_event_loop();
    });
  }
  slint::run_event_loop();
  return 0;
}

fs::path temp_config_dir(const char* what) {
  std::error_code ec;
  fs::path d = fs::temp_directory_path(ec) / ("isolver-" + std::string(what) + "-" + std::to_string(getpid()));
  fs::remove_all(d, ec);
  fs::create_directories(d, ec);
  return d;
}

// "file:///home/u/My%20Spot.ispot" -> "/home/u/My Spot.ispot" (desktop entries with %U).
std::string file_url_path(const std::string& url) {
  std::string p = url.substr(7);
  if (p.rfind("localhost/", 0) == 0) p = p.substr(9);
  std::string out;
  for (size_t i = 0; i < p.size(); ++i) {
    auto hex = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    if (p[i] == '%' && i + 2 < p.size() && hex(p[i + 1]) >= 0 && hex(p[i + 2]) >= 0) {
      out += char(hex(p[i + 1]) * 16 + hex(p[i + 2]));
      i += 2;
    } else {
      out += p[i];
    }
  }
  return out;
}

}  // namespace

int main(int argc, char** argv) {
  isolver::LaunchOptions o;
  std::string gate_dir, e2e_dir, perf_dir;
  isolver::E2EOptions e2e_opts;
  isolver::PerfOptions perf_opts;
  bool gallery = false, smoke = false, perf_tab_set = false;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto value = [&](const char* flag) -> const char* {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "isolver-gui: %s needs a value\n", flag);
        std::exit(2);
      }
      return argv[++i];
    };
    if (a == "-h" || a == "--help") {
      std::fputs(kUsage, stdout);
      return 0;
    } else if (a == "--backend")
      o.backend = value("--backend");
    else if (a == "--threads")
      o.threads = int32_t(num("--threads", value("--threads")));
    else if (a == "--target")
      o.target = num("--target", value("--target"));
    else if (a == "--max-iters")
      o.max_iters = uint32_t(num("--max-iters", value("--max-iters")));
    else if (a == "--autostart")
      o.autostart = true;
    else if (a == "--no-autostart")
      o.autostart = false;
    else if (a == "--measure")
      o.measure_s = num("--measure", value("--measure")), o.autostart = true;
    else if (a == "--auto-quit")
      o.auto_quit_s = num("--auto-quit", value("--auto-quit"));
    else if (a == "--snapshot")
      o.snapshot = value("--snapshot");
    else if (a == "--report")
      o.report = value("--report");
    else if (a == "--config-dir")
      o.config_dir = value("--config-dir");
    else if (a == "--file-dialog")
      o.file_dialog = value("--file-dialog");
    else if (a == "--no-restore")
      o.restore_state = false;
    else if (a == "--new-game") {  // UA3
      const std::string k = value("--new-game");
      const gs::app::GameEntry* g = gs::app::find_game(k);
      if (!g || !gs::app::game_offered(g->kind)) {
        std::fprintf(stderr, "isolver-gui: --new-game: preflop or hu_postflop, not %s\n", k.c_str());
        return 2;
      }
      o.new_game = g->kind;
    }
    else if (a == "--gate")
      gate_dir = value("--gate");
    else if (a == "--e2e")
      e2e_dir = value("--e2e");
    else if (a == "--e2e-spot")
      e2e_opts.spot = fs::absolute(value("--e2e-spot"));
    else if (a == "--e2e-targets") {
      std::string list = value("--e2e-targets");
      for (size_t p = 0; p <= list.size();) {
        const size_t q = std::min(list.find(',', p), list.size());
        if (q > p) e2e_opts.targets.push_back(num("--e2e-targets", list.substr(p, q - p).c_str()));
        p = q + 1;
      }
    } else if (a == "--perf")
      perf_dir = value("--perf");
    else if (a == "--perf-spot")
      perf_opts.spot = fs::absolute(value("--perf-spot"));
    else if (a == "--perf-window")
      perf_opts.window_s = num("--perf-window", value("--perf-window"));
    else if (a == "--perf-idle")
      perf_opts.idle = true;
    else if (a == "--perf-tab") {
      perf_tab_set = true;
      const std::string t = value("--perf-tab");
      if (t == "tree")
        perf_opts.tree_tab = true;
      else if (t == "browser")
        perf_opts.tree_tab = false;
      else {
        std::fprintf(stderr, "isolver-gui: --perf-tab: tree or browser, not %s\n", t.c_str());
        return 2;
      }
    }
    else if (a == "--profile") {
      const std::string p = value("--profile");
      if (p == "balanced" || p == "default")
        o.perf = gs::api::Performance::kBalanced;
      else if (p == "max")
        o.perf = gs::api::Performance::kMax;
      else if (p == "background")
        o.perf = gs::api::Performance::kBackground;
      else {
        std::fprintf(stderr, "isolver-gui: --profile: balanced, max or background, not %s\n", p.c_str());
        return 2;
      }
    }
    else if (a == "--smoke")
      smoke = true;
    else if (a == "--gallery")
      gallery = true;
    else if (a == "--engine")
      o.engine_id = value("--engine");
    else if (a == "--preflop-engine")
      o.preflop_engine_id = value("--preflop-engine");
    else if (!a.empty() && a[0] == '-' && a.size() > 1) {
      if (a.rfind("-psn_", 0) == 0) continue;  // old macOS Finder launches
      if (a == "-NSDocumentRevisionsDebugMode" || a.rfind("-Apple", 0) == 0) {  // Xcode / AppKit defaults
        ++i;
        continue;
      }
      std::fprintf(stderr, "isolver-gui: unknown option %s\n%s", a.c_str(), kUsage);
      return 2;
    } else if (gs::app::is_deep_link(a)) {
      o.urls.push_back(a);
    } else if (a.rfind("file://", 0) == 0) {
      o.files.emplace_back(file_url_path(a));  // Linux launchers pass %U (file:// URLs) for local files
    } else
      o.files.emplace_back(a);
  }
  if (int(!gate_dir.empty()) + int(!e2e_dir.empty()) + int(!perf_dir.empty()) > 1) {
    std::fprintf(stderr, "isolver-gui: --gate, --e2e and --perf are mutually exclusive\n");
    return 2;
  }
  if (!e2e_opts.targets.empty() && e2e_opts.spot.empty())
    std::fprintf(stderr, "isolver-gui: warning: --e2e-targets is ignored without --e2e-spot\n");
  if (perf_tab_set && !perf_opts.idle)
    std::fprintf(stderr, "isolver-gui: warning: --perf-tab is ignored without --perf-idle\n");
  try {
    if (gallery) return run_gallery(o.auto_quit_s, o.snapshot);
    isolver::set_tree_probes_enabled(!gate_dir.empty() || !e2e_dir.empty() || !perf_dir.empty());
    isolver::set_views_probes_enabled(!gate_dir.empty() || !e2e_dir.empty() || !perf_dir.empty());  // L2
    if (!gate_dir.empty()) {
      fs::create_directories(gate_dir);
      gate_dir = fs::absolute(gate_dir)
                     .lexically_normal()
                     .string();  // the in-app dialog resolves paths from its folder
      if (o.config_dir.empty()) o.config_dir = fs::path(gate_dir) / "config";
      if (o.auto_quit_s <= 0) o.auto_quit_s = 900;  // a stuck gate still ends (and fails); v0.2 runs ~4 min
      o.file_dialog = "inapp";                      // the gate scripts its dialogs
      o.files = {isolver::prepare_gate(gate_dir)};
      o.library_root = fs::path(gate_dir) / "library";
      o.autostart = false;                          // the gate starts the first document's solve itself
    }
    if (!e2e_dir.empty()) {  // as the gate, with the scenario's own spot
      fs::create_directories(e2e_dir);
      e2e_dir = fs::absolute(e2e_dir).lexically_normal().string();
      if (o.config_dir.empty()) o.config_dir = fs::path(e2e_dir) / "config";
      if (o.auto_quit_s <= 0) o.auto_quit_s = e2e_opts.spot.empty() ? 150 : 3600;  // a large spot to 0.3%
      o.file_dialog = "inapp";
      o.files = {isolver::prepare_e2e(e2e_dir, e2e_opts)};
      o.library_root = fs::path(e2e_dir) / "library";
      o.autostart = false;
      o.restore_state = false;
    }
    if (!perf_dir.empty()) {  // as the e2e scenario
      fs::create_directories(perf_dir);
      perf_dir = fs::absolute(perf_dir).lexically_normal().string();
      if (o.config_dir.empty()) o.config_dir = fs::path(perf_dir) / "config";
      if (o.auto_quit_s <= 0) o.auto_quit_s = 900 + perf_opts.window_s;
      o.file_dialog = "inapp";
      o.files = {isolver::prepare_perf(perf_dir, perf_opts)};
      o.library_root = fs::path(perf_dir) / "library";
      o.autostart = false;
      o.restore_state = false;
    }
    // A smoke run's own temporary config directory (settings, state, library) goes when the run ends,
    // after the App (declared below, so destroyed first).
    struct RemoveDir {
      fs::path dir;
      ~RemoveDir() {
        std::error_code ec;
        if (!dir.empty()) fs::remove_all(dir, ec);
      }
    } smoke_tmp;
    if (smoke) {
      if (o.config_dir.empty()) smoke_tmp.dir = o.config_dir = temp_config_dir("smoke");
      o.library_root = o.config_dir / "library";
      if (o.auto_quit_s <= 0) o.auto_quit_s = 90;
      o.autostart = true;
      o.restore_state = false;
      o.defer_untitled = false;
      if (!o.target) o.target = 1.0;
    }
    if (!o.config_dir.empty()) fs::create_directories(o.config_dir);
    isolver::App app(o, fs::absolute(argv[0]));
    std::shared_ptr<int> gate_failures;
    if (!gate_dir.empty()) {
      gate_failures = isolver::run_gate(app, gate_dir);
    } else if (!e2e_dir.empty()) {
      gate_failures = isolver::run_e2e(app, e2e_dir, e2e_opts);
    } else if (!perf_dir.empty()) {
      gate_failures = isolver::run_perf(app, perf_dir, perf_opts);
    } else {
      app.start();
    }
    if (smoke) {
      if (app.templates().empty()) {
        std::fprintf(stderr, "isolver-gui: smoke: no bundled templates found (templates_dir='%s')\n",
                     app.model().paths().templates_dir.string().c_str());
        return 1;
      }
      auto docs = app.documents();
      if (docs.empty()) {
        std::fprintf(stderr, "isolver-gui: smoke: no document window\n");
        return 1;
      }
      auto* d = docs.front();
      auto got_grid = std::make_shared<bool>(false);
      d->on_first_grid = [&app, d, &o, got_grid] {
        *got_grid = true;
        // Let the window render once more, then report and quit.
        slint::Timer::single_shot(std::chrono::milliseconds(300), [&app, d, &o] {
          if (!o.snapshot.empty()) {
            std::string err;
            if (!isolver::snapshot_window(d->window()->window(), o.snapshot, &err))
              std::fprintf(stderr, "isolver-gui: smoke snapshot: %s\n", err.c_str());
          }
          app.report("SMOKE PASS  document window, " + std::to_string(d->grid_updates()) + " grid update(s), state " +
                     std::string(gs::app::state_name(d->job().state())));
          app.quit_now(0);
        });
      };
      const int code = app.run();
      if (!*got_grid) {
        std::fprintf(stderr, "isolver-gui: smoke: no grid before the time limit\n");
        return 1;
      }
      return code;
    }
    const int code = app.run();
    if (gate_failures && *gate_failures != 0) {
      std::fprintf(stderr, "isolver-gui: %s %s\n", !perf_dir.empty() ? "perf" : e2e_dir.empty() ? "gate" : "e2e",
                   *gate_failures < 0 ? "did not finish" : "failed");
      return 1;
    }
    return code;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "isolver-gui: %s\n", e.what());
    return 1;
  }
}
