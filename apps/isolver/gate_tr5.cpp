// TR5 (docs/design/trainer.md §8, docs/design/tr2_tr5.md): GUI gate steps for the iSolver Trainer
// window, Practice feedback, keyboard shortcut dispatch, session stats/graph, Replayer, and safe cleanup.
//
// Steps registered at key 2700:
//   tr5-open       Analysis ▸ Trainer… command available & opens TrainerWindow via App::open_trainer()
//   tr5-play       Start postflop drill session, verify table & actions, play 2+ hands (with keyboard shortcut),
//                  verify Practice feedback and session stats/3-line graph update
//   tr5-replayer   Open Replayer on hand #1, step through decisions, verify replayer_browser_target() & cleanup
#include <algorithm>
#include <memory>
#include <string>

#include "app.hpp"
#include "document.hpp"
#include "gate_steps.hpp"
#include "shell_catalog.hpp"
#include "trainer_controller.hpp"

namespace isolver {

namespace {

struct TR5 {
  GateHooks h;
  Document* src_doc = nullptr;
  bool ok = true;
  std::string why;

  bool alive(const Document* d) const {
    if (!d) return false;
    for (auto* x : h.app->documents())
      if (x == d && !x->closing() && x->workspace()) return true;
    return false;
  }

  Document* active_solved_doc() const {
    auto eligible = [](const Document* d) {
      return d && !d->closing() && d->workspace() && d->workspace()->browser().source() &&
             !d->workspace()->preflop() && !d->workspace()->omaha();
    };
    if (alive(h.doc) && eligible(h.doc)) return h.doc;
    for (auto* d : h.app->documents())
      if (eligible(d)) return d;
    return nullptr;
  }

  void start() {
    ok = true;
    why.clear();
  }

  void need(bool cond, const std::string& what) {
    if (!cond) {
      ok = false;
      why += (why.empty() ? "" : "; ") + what;
    }
  }

  std::string verdict(const std::string& detail) const {
    return ok ? detail : "wrong: " + why + " (" + detail + ")";
  }
};

void add_tr5_steps(const GateHooks& h) {
  auto st = std::make_shared<TR5>();
  st->h = h;

  // 1. tr5-open: Analysis ▸ Trainer… registered & enabled, opens TrainerWindow.
  h.add(
      "tr5-open",
      [st] {
        st->start();
        const auto cmd = find_shell_command("analysis.trainer");
        st->need(cmd.has_value() && cmd->available(), "analysis.trainer in shell catalog & available");
        st->need(cmd && cmd->menu == ShellMenu::kAnalysis, "analysis.trainer under Analysis menu");
        st->need(App::is_app_command("analysis.trainer"), "App::is_app_command(analysis.trainer)");
        if (st->alive(st->h.doc)) {
          st->need(st->h.doc->menu_state("analysis.trainer").enabled, "Analysis ▸ Trainer... enabled");
          st->h.doc->command("analysis.trainer");
        } else {
          st->h.app->open_trainer();
        }
        TrainerController* tr = st->h.app->trainer();
        st->need(tr != nullptr, "analysis.trainer opens controller");
        st->need(tr && tr->window() != nullptr && tr->visible(), "TrainerWindow created & visible");
        st->h.record("tr5-open", st->ok, st->verdict("Analysis ▸ Trainer... opened TrainerWindow"));
        return true;
      },
      60);

  // 2. tr5-play: Start session on active solved document, verify table & actions, play 2+ hands
  //    (including keyboard shortcut dispatch), verify Practice feedback & session stats/graph.
  h.add(
      "tr5-play",
      [st] {
        st->start();
        TrainerController* tr = st->h.app->trainer();
        if (!tr || !tr->window()) {
          st->h.record("tr5-play", false, "TrainerWindow not open");
          return true;
        }
        Document* src_doc = st->active_solved_doc();
        if (!src_doc || !src_doc->workspace() || !src_doc->workspace()->browser().source()) {
          st->h.record("tr5-play", false, "no solved document with active Solution");
          return true;
        }
        st->src_doc = src_doc;

        gs::app::TrainerSessionConfig cfg;
        cfg.name = "TR5 Gate Drill";
        cfg.mode = gs::api::PracticeMode::kPostflopDrill;
        if (!src_doc->workspace()->solution_file().empty())
          cfg.primary_path = src_doc->workspace()->solution_file().string();
        else if (!src_doc->file().empty())
          cfg.primary_path = src_doc->file().string();
        else
          cfg.primary_path = (st->h.docs / "tr5_gate.isol").string();
        cfg.start_path = "-";
        cfg.rotation = gs::api::SeatRotation::kFixed;
        cfg.hero_seat = 0;
        cfg.seed = 42;
        cfg.bot_speed_ms = 0;
        cfg.feedback = gs::app::TrainerFeedbackMode::kPractice;

        gs::api::Solution* sol = src_doc->workspace()->browser().source().get();
        const gs::api::Status start_st = tr->start_session_with_solutions(cfg, sol);
        st->need(start_st.ok(), "start_session_with_solutions: " + start_st.message);

        auto& w = **tr->window();
        const auto tv0 = tr->model().table_view();
        st->need(tv0.active, "table_view.active");
        st->need(tv0.seats.size() >= 2, "table_view has >= 2 seats");
        st->need(tv0.board.size() == 5, "table_view has 5 board slots");
        st->need(w.get_session_active(), "TrainerWindow.session-active");
        st->need(w.get_top_seats()->row_count() >= 1 && w.get_bottom_seats()->row_count() == 1,
                 "seat rows populated");

        bool used_keyboard = false;
        bool saw_actions = false;
        bool saw_feedback = false;
        int hands_finished = 0;

        auto play_one_hand = [&](bool prefer_keyboard) {
          for (int step = 0; step < 32; ++step) {
            auto tv = tr->model().table_view();
            if (tv.hand_over) {
              ++hands_finished;
              return true;
            }
            if (!tv.hero_to_act) {
              tr->model().finish_bots();
              tr->sync_ui();
              tv = tr->model().table_view();
              if (tv.hand_over) {
                ++hands_finished;
                return true;
              }
            }
            if (tv.hero_to_act) {
              if (!tv.actions.empty() && w.get_actions()->row_count() > 0) saw_actions = true;
              if (prefer_keyboard && !used_keyboard && !tv.actions.empty()) {
                const std::string key = tv.actions.front().shortcut.empty() ? "1" : tv.actions.front().shortcut;
                st->h.clear_events();
                w.invoke_focus_table();
                const slint::SharedString k(key);
                w.window().dispatch_key_press_event(k);
                w.window().dispatch_key_release_event(k);
                used_keyboard = st->h.saw_prefix("trainer:action:");
              } else if (!tv.actions.empty()) {
                // Prefer a non-fold action when multiple actions exist so hands exercise multi-step play.
                const int idx = tv.actions.size() > 1 ? tv.actions[1].index : tv.actions[0].index;
                w.invoke_action_clicked(idx);
              } else {
                return false;
              }
              const auto after = tr->model().table_view();
              if (after.feedback.visible && w.get_feedback_visible() && !after.feedback.probs.empty()) {
                saw_feedback = true;
              }
            }
          }
          if (tr->model().table_view().hand_over) {
            ++hands_finished;
            return true;
          }
          return false;
        };

        st->need(play_one_hand(true), "hand #1 completed");
        w.invoke_next_hand();
        st->need(play_one_hand(false), "hand #2 completed");

        const auto sv = tr->model().session_view();
        st->need(hands_finished >= 2, "finished >= 2 hands");
        st->need(used_keyboard, "dispatched action via keyboard shortcut");
        st->need(saw_actions, "legal actions populated on window");
        st->need(saw_feedback, "Practice feedback visible with strategy probabilities");
        st->need(sv.hands >= 2, "session_view.hands >= 2");
        st->need(sv.hand_list.size() >= 2, "session_view.hand_list >= 2");
        st->need(sv.graph.has_data && !sv.graph.actual_path.empty(), "3-line cumulative graph populated");
        st->need(w.get_total_hands() >= 2, "TrainerWindow.total-hands >= 2");
        st->need(w.get_graph_has_data(), "TrainerWindow.graph-has-data");
        st->need(w.get_hand_rows()->row_count() >= 2, "TrainerWindow.hand-rows >= 2");

        st->h.shot(w.window(), "tr5_session.png");
        st->h.record("tr5-play", st->ok,
                     st->verdict("hands=" + std::to_string(sv.hands) + " actual=" + sv.actual_summary));
        return true;
      },
      80);

  // 3. tr5-replayer: Open Replayer on hand #1, step through decisions, verify browser target & cleanup.
  h.add(
      "tr5-replayer",
      [st] {
        st->start();
        TrainerController* tr = st->h.app->trainer();
        if (!tr || !tr->window()) {
          st->h.record("tr5-replayer", false, "TrainerWindow not open");
          return true;
        }
        auto& w = **tr->window();

        // Open hand #1 (oldest in newest-first hand_list) via the hand-list click callback.
        const auto sv = tr->model().session_view();
        const uint64_t first_hand_idx = sv.hand_list.empty() ? 0 : sv.hand_list.back().hand_index;
        w.invoke_hand_selected(int(first_hand_idx));
        const auto rv0 = tr->model().replayer_view();
        st->need(rv0.active, "replayer_view.active");
        st->need(rv0.hand_index == first_hand_idx, "replayer opened hand #1");
        st->need(rv0.total_steps > 0, "replayer has decision steps");
        st->need(w.get_replayer_active(), "TrainerWindow.replayer-active");
        st->need(w.get_replayer_steps()->row_count() > 0, "TrainerWindow.replayer-steps populated");

        // Exercise step controls.
        w.invoke_replayer_first();
        st->need(tr->model().replayer_view().current_step == 0, "replayer_first -> step 0");
        if (rv0.total_steps > 1) {
          w.invoke_replayer_next();
          st->need(tr->model().replayer_view().current_step == 1, "replayer_next -> step 1");
          w.invoke_replayer_last();
          st->need(tr->model().replayer_view().current_step == rv0.total_steps - 1, "replayer_last -> final step");
          w.invoke_replayer_prev();
          st->need(tr->model().replayer_view().current_step == rv0.total_steps - 2, "replayer_prev -> previous step");
        }

        const gs::app::TrainerBrowserTarget target = tr->model().replayer_browser_target();
        st->need(target.valid(), "replayer_browser_target().valid()");
        st->need(!target.solution_path.empty() && !target.node_path.empty(),
                 "browser target has solution_path & node_path");

        st->h.shot(w.window(), "tr5_replayer.png");

        // Verify Open in Browser switches an already-open document visually to Browser tab.
        if (st->alive(st->src_doc) && !st->src_doc->browse_mode() && st->src_doc->tab() == gs::app::Tab::kBrowser) {
          st->src_doc->command("view.tab.tree");
        }
        st->h.clear_events();
        tr->open_in_browser(true);
        st->need(st->h.saw_prefix("trainer:open-in-browser:"), "open_in_browser(true) opened node");
        Document* front = st->h.app->frontmost();
        st->need(front != nullptr && front->tab() == gs::app::Tab::kBrowser,
                 "open_in_browser switched document to Browser tab");

        // Close Replayer, then close TrainerWindow safely and verify cleanup.
        w.invoke_replayer_close();
        st->need(!tr->model().replayer_view().active && !w.get_replayer_active(), "replayer closed");

        tr->close_window();
        st->need(tr->window() == nullptr && !tr->visible(), "TrainerWindow cleaned up safely");

        st->h.record("tr5-replayer", st->ok,
                     st->verdict("steps=" + std::to_string(rv0.total_steps) + " target=" + target.node_path));
        return true;
      },
      80);
}

const GateStepRegistration kGateSteps(2700, "tr5", add_tr5_steps);

}  // namespace

}  // namespace isolver
