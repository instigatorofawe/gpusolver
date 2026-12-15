// TR5: TrainerController, the toolkit-side controller for the Trainer window (Analysis ▸ Trainer…;
// docs/design/trainer.md §8, docs/design/tr2_tr5.md). Owns gs::app::TrainerModel, drives
// ui/trainer_window.slint, paces bot actions with a slint::Timer, persists sessions to
// <library_root>/trainer.sqlite, and bridges "Open in Browser" to App::open_path().
// Event-loop thread only.
#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "app.h"
#include "app/settings.hpp"
#include "app/trainer_model.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/types.hpp"

namespace isolver {

class App;

class TrainerController {
 public:
  explicit TrainerController(App& app);
  ~TrainerController();
  TrainerController(const TrainerController&) = delete;
  TrainerController& operator=(const TrainerController&) = delete;

  void show();
  void hide();
  void close_window();
  bool visible() const { return visible_ && win_.has_value(); }
  void apply_theme(const gs::app::Settings& s);
  void set_library_root(const std::filesystem::path& root);

  // Programmatic / UI-driven operations (usable by both UI callbacks and the GUI gate).
  gs::api::Status start_session(const gs::app::TrainerSessionConfig& cfg);
  gs::api::Status start_session_with_solutions(const gs::app::TrainerSessionConfig& cfg,
                                               gs::api::Solution* primary,
                                               const gs::api::SolutionPtrVec& postflop = {});
  gs::api::Status hero_act(int32_t action_index);
  bool dispatch_key(const std::string& key);
  gs::api::Status next_hand();
  gs::api::Status open_replayer(uint64_t hand_index);
  void close_replayer();
  void replayer_first();
  void replayer_prev();
  void replayer_next();
  void replayer_last();
  void replayer_jump(int32_t step_index);
  void open_in_browser(bool from_replayer);
  void sync_ui();

  gs::app::TrainerModel& model() { return model_; }
  const gs::app::TrainerModel& model() const { return model_; }
  slint::ComponentHandle<TrainerWindow>* window() { return win_ ? &*win_ : nullptr; }

 private:
  void open_store_under(const std::filesystem::path& root);
  void ensure_window();
  void bind_window();
  void unbind_window(TrainerWindow& w);
  void schedule_bot_step();
  void stop_bot_timer();

  void open_new_session_sheet();
  void start_session_from_sheet();
  void refresh_library_solutions();
  void open_sessions_sheet();
  void refresh_saved_sessions();
  void browse_primary_file();
  void browse_postflop_path(bool folder);
  void export_jsonl_dialog();
  void export_hh_dialog();

  void sync_table(const gs::app::TrainerTableView& tv, const gs::app::TrainerReplayerView& rv);
  void sync_session(const gs::app::TrainerSessionView& sv, const gs::app::TrainerReplayerView& rv);
  void sync_graph(const gs::app::TrainerGraphView& g);
  void sync_breakdown(const gs::app::TrainerSessionView& sv);
  void sync_replayer(const gs::app::TrainerReplayerView& rv);
  void set_status(const std::string& msg);
  void save_frame();

  App& app_;
  gs::app::TrainerModel model_;
  std::optional<slint::ComponentHandle<TrainerWindow>> win_;
  slint::Timer bot_timer_;
  bool visible_ = false;
  int breakdown_tab_ = 0;  // 0 Seat, 1 Pot, 2 Street, 3 Source
  float graph_w_ = 360.0f;
  float graph_h_ = 140.0f;
  gs::app::TrainerGraphView last_graph_;
  std::string status_message_;
  std::vector<std::string> library_solution_paths_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

}  // namespace isolver
