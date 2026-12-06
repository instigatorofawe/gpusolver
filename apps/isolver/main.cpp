// iSolver GUI, S0 prototype (docs/design/gui_s0.md): one Spot window that solves a spot through gs::api on
// the engine's worker thread, polls progress at 10 Hz (D5) and draws the strategy grid of the current node,
// refreshed while solving; plus the Slint feature gate and the component gallery.
//
//   isolver-gui [SPOT] [--backend B] [--threads N] [--target PCT] [--max-iters N] [--no-autostart]
//               [--measure SECONDS] [--auto-quit SECONDS] [--snapshot FILE.png] [--report FILE]
//               [--gate DIR] [--gallery] [--engine ID]
//
// SPOT defaults to schemas/examples/S3_QsJh2h.ispot of the source tree.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <string>

#include "adapters.hpp"
#include "app/cards.hpp"
#include "app/grid_model.hpp"
#include "app/hand_math.hpp"
#include "app/job_model.hpp"
#include "controller.hpp"
#include "gate.hpp"

namespace {

const char* const kUsage =
    "usage: isolver-gui [SPOT] [options]\n"
    "  SPOT                 .ispot or gs.spot/1 file (default: schemas/examples/S3_QsJh2h.ispot)\n"
    "  --backend B          hybrid or cpu (default: the document's)\n"
    "  --threads N          solver threads (default: all)\n"
    "  --target PCT         stop at this exploitability, %% of the pot\n"
    "  --max-iters N        iteration cap\n"
    "  --no-autostart       do not Build / Go on launch\n"
    "  --measure S          measure frame times for S seconds while solving, print them, quit\n"
    "  --auto-quit S        quit after S seconds\n"
    "  --snapshot FILE      PNG of the window after --measure\n"
    "  --report FILE        append the measurement / gate report to FILE\n"
    "  --gate DIR           run the Slint feature gate; screenshots to DIR\n"
    "  --gallery            show every C10' component with sample data\n"
    "  --engine ID          engine id (default hu_postflop; hu_postflop_stub for a synthetic solve)\n";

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
  q.fields =
      gs::api::kStrategy | gs::api::kReach | gs::api::kValues | gs::api::kEquity | gs::api::kActionValues;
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
  const gs::app::HeatScale scale{gs::app::HeatScale::Kind::kDiverging, -1, 1, 0,
                                 gs::app::HeatScale::Palette::kStandard};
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
        if (!snapshot_window(g->window(), snapshot, &err))
          std::fprintf(stderr, "snapshot: %s\n", err.c_str());
      }
      g->hide();
      slint::quit_event_loop();
    });
  }
  slint::run_event_loop();
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  isolver::RunOptions o;
  o.spot_file = std::string(GPUSOLVER_SOURCE_DIR) + "/schemas/examples/S3_QsJh2h.ispot";
  std::string gate_dir;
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
    else if (a == "--no-autostart")
      o.autostart = false;
    else if (a == "--measure")
      o.measure_s = num("--measure", value("--measure"));
    else if (a == "--auto-quit")
      o.auto_quit_s = num("--auto-quit", value("--auto-quit"));
    else if (a == "--snapshot")
      o.snapshot = value("--snapshot");
    else if (a == "--report")
      o.report = value("--report");
    else if (a == "--gate")
      o.gate = true, gate_dir = value("--gate");
    else if (a == "--gallery")
      o.gallery = true;
    else if (a == "--engine")
      o.engine_id = value("--engine");
    else if (!a.empty() && a[0] == '-' && a.size() > 1) {
      // macOS passes -psn_... when launched from Finder on old systems; ignore unknown flags there.
      if (a.rfind("-psn_", 0) == 0) continue;
      std::fprintf(stderr, "isolver-gui: unknown option %s\n%s", a.c_str(), kUsage);
      return 2;
    } else
      o.spot_file = a;
  }
  try {
    if (o.gallery) return run_gallery(o.auto_quit_s, o.snapshot);
    if (o.gate && o.auto_quit_s <= 0) o.auto_quit_s = 120;  // a stuck gate still ends (and fails)
    isolver::SpotController c(o);
    std::shared_ptr<int> gate_failures;
    if (o.gate) {
      std::filesystem::create_directories(gate_dir);
      gate_failures = isolver::run_gate(c, gate_dir, o.report);
    }
    c.start();
    slint::run_event_loop();
    if (gate_failures && *gate_failures != 0) {
      std::fprintf(stderr, "isolver-gui: gate %s\n", *gate_failures < 0 ? "did not run" : "failed");
      return 1;
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "isolver-gui: %s\n", e.what());
    return 1;
  }
  return 0;
}
