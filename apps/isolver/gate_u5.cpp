// U5: gate steps for Save Full, Continue Solving, Library window over Store (including
// "Made by an older version" listing), Favorites (⌘D, SolutionID-based), isolver:// deep links,
// and SolverRegistry window parking (docs/design/gui.md §6.3 U5; docs/design/ui_u5.md).
#include "gate_steps.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>

#include "app.hpp"
#include "app/deep_link.hpp"
#include "app/file_io.hpp"
#include "app/job_model.hpp"
#include "app/library.hpp"
#include "app/spot_document.hpp"
#include "document.hpp"
#include "gpusolver/api/engine.hpp"
#include "library_controller.hpp"
#include "shell_catalog.hpp"

namespace isolver {

namespace fs = std::filesystem;

namespace {

void click(slint::Window& w, float x, float y) {
  const slint::LogicalPosition p(slint::Point<float>{x, y});
  w.dispatch_pointer_move_event(p);
  w.dispatch_pointer_press_event(p, slint::PointerEventButton::Left);
  w.dispatch_pointer_release_event(p, slint::PointerEventButton::Left);
}

void write_legacy_sol_v1(const fs::path& file) {
  std::error_code ec;
  fs::create_directories(file.parent_path(), ec);
  std::ofstream out(file, std::ios::binary);
  const char magic[6] = {'G', 'S', 'S', 'O', 'L', '\0'};
  const uint32_t ver = 1;
  const uint64_t hdr_len = 2;
  out.write(magic, 6);
  out.write(reinterpret_cast<const char*>(&ver), 4);
  out.write(reinterpret_cast<const char*>(&hdr_len), 8);
  out.write("{}", 2);
}

void write_legacy_spot_v1(const fs::path& file) {
  std::error_code ec;
  fs::create_directories(file.parent_path(), ec);
  gs::app::write_file_atomic(file,
                             R"({"schema":"gs.spotdoc/1","name":"LegacySpotV1","spot":{"schema":"gs.spot/1"}})");
}

void write_unsolved_spot_v2(const fs::path& file) {
  std::error_code ec;
  fs::create_directories(file.parent_path(), ec);
  const std::string body =
      R"({"schema":"gs.spotdoc/2","name":"UnsolvedSpot","spot":{)"
      R"("schema":"gs.spot/2","game":{"variant":"nlhe","bb":10,"rake":{"pct":0,"cap":null},"chip_unit":1},)"
      R"("seats":[{"id":"BB","stack":300,"committed":25,"range":"AA,KK,QQ"},{"id":"BTN","stack":300,"committed":25,"range":"AA,KK,JJ"}],)"
      R"("start":{"street":"river","board":"AsKd7c4h2s","pot":50},)"
      R"("tree":{"kind":"sizes","syntax":"pio","sizes":{"river":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}]}})"
      R"(}})";
  gs::app::write_file_atomic(file, body);
}

// Writes two real gs.sol/2 files (Full + Standard of the same tiny river spot, < 20 ms on CPU) so the Store
// indexes real provenance, root values, convergence trace, and spot_key grouping in the Library gate.
std::string seed_real_library_solutions(const fs::path& full_file, const fs::path& std_file) {
  std::error_code ec;
  fs::create_directories(full_file.parent_path(), ec);
  static constexpr const char* kSpot =
      R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":10,"rake":{"pct":0,"cap":null},"chip_unit":1},)"
      R"("seats":[{"id":"BB","stack":200,"committed":50,"range":"AA,KK,QQ,AKs"},{"id":"BTN","stack":200,"committed":50,"range":"AA,KK,JJ,AQs"}],)"
      R"("start":{"street":"river","board":"QsJh2h8d3c","pot":100},)"
      R"("tree":{"kind":"sizes","syntax":"pio","sizes":{"river":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}]}}})";
  gs::app::JobModel job("hu_postflop");
  gs::api::EngineOptions opts;
  opts.engine_id = "hu_postflop";
  opts.engine_json = R"({"backend":"cpu","isomorphism":true})";
  if (!job.build(kSpot, opts).ok()) return {};
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (job.state() != gs::api::JobState::kReady && job.state() != gs::api::JobState::kFailed &&
         std::chrono::steady_clock::now() < deadline) {
    job.poll();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  if (job.state() != gs::api::JobState::kReady) return {};
  // Run 4 short bursts (total ~5 ms on CPU) so provenance.trace records multiple convergence points for the Sparkline.
  for (uint32_t cap : {10u, 20u, 35u, 50u}) {
    gs::api::Targets t;
    t.target_metric = 0;
    t.max_iterations = cap;
    if (!job.go(t).ok()) return {};
    while ((job.state() != gs::api::JobState::kFinished || job.progress().iteration < cap) &&
           job.state() != gs::api::JobState::kFailed && std::chrono::steady_clock::now() < deadline) {
      job.poll();
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (job.state() != gs::api::JobState::kFinished) return {};
  }
  auto sol = job.solution();
  if (!sol) return {};
  const auto r1 = sol->save(full_file.string(), gs::api::SaveMode::kFull);
  (void)sol->save(std_file.string(), gs::api::SaveMode::kStandard);
  return r1.status.ok() ? r1.solution_id : std::string();
}

}  // namespace

void add_u5_steps(const GateHooks& h) {
  struct State {
    GateHooks h;
    fs::path full_file, copy_std_file, moved_root, orig_root;
    Document* browse_doc = nullptr;
    Document* park1 = nullptr;
    Document* park2 = nullptr;
    Document* solve2 = nullptr;
    Document* link_doc = nullptr;
    std::string link_target_id;
    Document* solve_link_doc = nullptr;
    size_t docs_before = 0;
    uint32_t saved_it = 0;
    std::string full_sol_id;
    std::string real_lib_sol_id;
    std::string fav_link;
    gs::app::Settings saved_settings;
    uint64_t orig_budget = 0;
    bool ok = false;
    std::string detail;
  };

  auto st = std::make_shared<State>();
  st->h = h;
  App* app = h.app;
  Document* A = h.doc;
  auto win = [](Document* d) -> slint::Window& { return d->window()->window(); };
  auto add = [&](std::string name, std::function<bool()> fn, int max_ticks = 80) {
    h.add(std::move(name), std::move(fn), max_ticks);
  };

  // ---- 1. Save Full, reopen browse-only, Save As Standard, and Continue Solving -------------------------
  add("u5-save-full-open", [app, A, st, win] {
    st->saved_settings = app->settings();
    st->orig_root = app->model().library_root();
    st->full_file = st->orig_root / "Solutions" / "u5_full.isol";
    st->copy_std_file = st->orig_root / "Solutions" / "u5_copy_std.isol";
    A->command("view.tab.browser");
    A->window()->invoke_focus_browser();
    st->h.clear_events();
    st->h.chord(win(A), find_shell_command("file.save_solution")->shortcut);
    return true;
  });

  add("u5-save-full-pick", [A, st, win] {
    auto& g = A->window()->global<BrowserNav>();
    if (!g.get_save_open() || st->h.waited() < 2) return false;
    auto& w = *A->window();
    // Click the second radio row (Full).
    const float mx = w.get_save_sheet_modes_x();
    const float my = w.get_save_sheet_modes_y() + w.get_save_sheet_modes_height() * 0.75f;
    click(win(A), mx, my);
    return true;
  });

  add("u5-save-full-shot-light", [app, A, st, win] {
    if (st->h.waited() < 2) return false;
    auto& g = A->window()->global<BrowserNav>();
    st->ok = g.get_save_modes()->row_count() == 2 && g.get_save_mode() == 1;
    st->h.shot(win(A), "u5_save_sheet_light.png");
    auto s = app->settings();
    s.appearance.theme = gs::app::UiTheme::kDark;
    app->set_settings(s);
    return true;
  });

  add("u5-save-full-shot-dark", [app, A, st, win] {
    if (st->h.waited() < 3) return false;
    st->h.shot(win(A), "u5_save_sheet_dark.png");
    app->set_settings(st->saved_settings);
    return true;
  });

  add("u5-save-full-accept", [A, st, win] {
    if (st->h.waited() < 3) return false;
    st->h.answer_dialog(st->full_file);
    auto& w = *A->window();
    click(win(A), w.get_save_sheet_save_x(), w.get_save_sheet_save_y());
    return true;
  });

  add("u5-save-full-verify", [app, A, st] {
    std::error_code ec;
    if (A->saving_solution() || !fs::exists(st->full_file, ec)) return false;
    const auto probe = gs::api::probe_solution(st->full_file.string());
    st->saved_it = A->job().progress().iteration;
    st->full_sol_id = A->workspace() ? A->workspace()->solution_id() : std::string();
    const bool ok = st->ok && probe.status.ok() && probe.save_mode == "full" && probe.resumable &&
                    !st->full_sol_id.empty();
    st->h.record("u5-save-full", ok,
                 "Save Solution sheet picked Full (mode 1), wrote " + st->full_file.filename().string() +
                     " (save_mode=" + probe.save_mode + ", resumable=" + std::to_string(probe.resumable) +
                     ", it=" + std::to_string(st->saved_it) + ")");
    st->docs_before = app->documents().size();
    st->browse_doc = app->open_path(st->full_file);
    return true;
  }, 120);

  add("u5-browse-full-check", [app, st, win] {
    Document* B = st->browse_doc;
    if (!B || !B->workspace() || B->workspace()->loader().busy() || !B->has_source() || st->h.waited() < 2)
      return false;
    auto& g = B->window()->global<BrowserNav>();
    st->ok = B->browse_mode() && B->workspace()->can_continue_solution() && g.get_browse_resumable() &&
             std::string(g.get_browse_banner()).find("Full, resumable") != std::string::npos;
    st->h.shot(win(B), "u5_browse_full_light.png");
    auto s = app->settings();
    s.appearance.theme = gs::app::UiTheme::kDark;
    app->set_settings(s);
    return true;
  }, 120);

  add("u5-browse-full-dark", [app, st, win] {
    Document* B = st->browse_doc;
    if (!B || st->h.waited() < 3) return false;
    st->h.shot(win(B), "u5_browse_full_dark.png");
    app->set_settings(st->saved_settings);
    // Test Save As (Standard) of an opened Full solution (E7c).
    B->command("file.save_solution");
    return true;
  });

  add("u5-browse-save-as", [st, win] {
    Document* B = st->browse_doc;
    if (!B) return true;
    auto& g = B->window()->global<BrowserNav>();
    if (!g.get_save_open() || st->h.waited() < 2) return false;
    g.invoke_save_mode_selected(0);  // Standard
    st->h.answer_dialog(st->copy_std_file);
    auto& w = *B->window();
    click(win(B), w.get_save_sheet_save_x(), w.get_save_sheet_save_y());
    return true;
  });

  add("u5-continue-click", [st, win] {
    Document* B = st->browse_doc;
    if (!B) return true;
    std::error_code ec;
    if (B->saving_solution() || !fs::exists(st->copy_std_file, ec)) return false;
    const auto p = gs::api::probe_solution(st->copy_std_file.string());
    const bool save_as_ok = p.status.ok() && p.save_mode == "standard" && !p.resumable;
    st->ok = st->ok && save_as_ok;
    auto& w = *B->window();
    click(win(B), w.get_browse_continue_x(), w.get_browse_continue_y());
    return true;
  }, 120);

  add("u5-continue-ready", [st] {
    Document* B = st->browse_doc;
    if (!B || !B->workspace()) return true;
    if (B->browse_mode() || B->job().state() != gs::api::JobState::kReady) return false;
    const uint32_t it = B->job().progress().iteration;
    st->ok = st->ok && it == st->saved_it;
    B->workspace()->document().update("Raise Cap", [&](gs::app::SpotDocument& d) {
      gs::api::Targets t;
      t.target_metric = 0;
      t.max_iterations = it + 8;
      d.targets = t;
    });
    B->command("solver.go");
    return true;
  }, 120);

  add("u5-continue-done", [st] {
    Document* B = st->browse_doc;
    if (!B || !B->workspace()) return true;
    if (B->job().state() != gs::api::JobState::kFinished) return false;
    const uint32_t after = B->job().progress().iteration;
    st->h.record("u5-continue-solving", st->ok && after > st->saved_it,
                 "browse Full -> Save As Standard -> Continue Solving -> Ready at it " +
                     std::to_string(st->saved_it) + " -> Go finished at it " + std::to_string(after));
    B->close_now();
    st->browse_doc = nullptr;
    return true;
  }, 120);

  // ---- 2. Library window over Store + "Made by an older version" listing --------------------------------
  add("u5-library-open", [app, st] {
    st->real_lib_sol_id = seed_real_library_solutions(st->orig_root / "Solutions" / "RiverSpot_full.isol",
                                                      st->orig_root / "Solutions" / "RiverSpot_std.isol");
    write_unsolved_spot_v2(st->orig_root / "Trees" / "UnsolvedSpot.ispot");
    write_legacy_sol_v1(st->orig_root / "Solutions" / "LegacyV1.isol");
    write_legacy_spot_v1(st->orig_root / "Trees" / "LegacySpotV1.ispot");
    app->show_library();
    return true;
  });

  add("u5-library-inspect", [app, st] {
    auto* lib = app->library();
    auto* lw = app->library_window();
    if (!lib || !lw || !lib->model().idle() || lib->model().scanning() || st->h.waited() < 2) return false;
    // Find and select u5_full.isol in All Solutions.
    int full_idx = -1;
    const auto& rows = lib->model().rows();
    for (size_t i = 0; i < rows.size(); ++i) {
      if (rows[i].kind == gs::app::LibraryRow::Kind::kSolution && rows[i].resumable) {
        full_idx = int(i);
        break;
      }
    }
    if (full_idx >= 0) (**lw).invoke_select_row(full_idx);
    return true;
  }, 120);

  add("u5-library-tags-and-group", [app, st] {
    auto* lib = app->library();
    auto* lw = app->library_window();
    if (!lib || !lw || !lib->model().idle() || st->h.waited() < 2) return false;
    (**lw).invoke_save_tags("u5-gate, srp");
    (**lw).invoke_group_toggled(true);
    return true;
  }, 120);

  add("u5-library-shot-light", [app, st] {
    auto* lib = app->library();
    auto* lw = app->library_window();
    if (!lib || !lw || !lib->model().idle() || st->h.waited() < 3) return false;
    bool has_group = false;
    bool group_has_subtitle = false;
    for (const auto& r : lib->model().rows()) {
      if (r.kind == gs::app::LibraryRow::Kind::kGroupHeader) {
        has_group = true;
        group_has_subtitle = r.subtitle.find("solutions") != std::string::npos;
      }
    }
    const bool has_tags = std::string((**lw).get_inspector_tags()).find("u5-gate") != std::string::npos;
    const bool has_spark = (**lw).get_inspector_has_spark();
    st->ok = lib->model().total_solutions() >= 2 && has_group && group_has_subtitle && has_tags && has_spark &&
             (**lw).get_inspector_resumable();
    st->h.shot((**lw).window(), "u5_library_light.png");
    auto s = app->settings();
    s.appearance.theme = gs::app::UiTheme::kDark;
    app->set_settings(s);
    return true;
  }, 120);

  add("u5-library-shot-dark", [app, st] {
    auto* lw = app->library_window();
    if (!lw || st->h.waited() < 3) return false;
    st->h.shot((**lw).window(), "u5_library_dark.png");
    app->set_settings(st->saved_settings);
    // Test invalid search query reports inline search-error, then clear and check Older Version section.
    app->library()->model().set_search("explo<notanumber");
    return true;
  });

  add("u5-library-search-and-legacy", [app, st] {
    auto* lib = app->library();
    auto* lw = app->library_window();
    if (!lib || !lw || !lib->model().idle() || st->h.waited() < 2) return false;
    const bool bad_search_reported = !lib->model().search_error().empty();
    st->ok = st->ok && bad_search_reported;
    lib->model().set_search("");
    (**lw).invoke_group_toggled(false);
    (**lw).invoke_sidebar_selected("view:legacy");
    return true;
  }, 120);

  add("u5-library-legacy-light", [app, st] {
    auto* lib = app->library();
    auto* lw = app->library_window();
    if (!lib || !lw || !lib->model().idle() || st->h.waited() < 2) return false;
    const auto& rows = lib->model().rows();
    bool legacy_ok = rows.size() == 2;
    for (const auto& r : rows) legacy_ok = legacy_ok && r.badge == "Made by an older version";
    if (!rows.empty()) (**lw).invoke_select_row(0);
    st->ok = st->ok && legacy_ok && lib->model().unsolved_spots().size() >= 1;
    st->h.shot((**lw).window(), "u5_library_legacy_light.png");
    auto s = app->settings();
    s.appearance.theme = gs::app::UiTheme::kDark;
    app->set_settings(s);
    return true;
  }, 120);

  add("u5-library-legacy-dark", [app, st] {
    auto* lib = app->library();
    auto* lw = app->library_window();
    if (!lib || !lw || st->h.waited() < 3) return false;
    st->h.shot((**lw).window(), "u5_library_legacy_dark.png");
    app->set_settings(st->saved_settings);
    st->h.record("u5-library", st->ok,
                 "Library over Store: " + std::to_string(lib->model().total_solutions()) +
                     " solutions, spot grouping, tags, search error, " +
                     std::to_string(lib->model().unsolved_spots().size()) + " unsolved spot, " +
                     std::to_string(lib->model().legacy_count()) + " legacy files ('Made by an older version')");
    (**lw).invoke_sidebar_selected("view:all");
    lib->hide();
    return true;
  });

  // ---- 3. Favorites (⌘D) + Manage Favorites + isolver:// links surviving moved library ------------------
  add("u5-favorites-add", [A, st, win] {
    if (st->h.waited() < 2) return false;
    A->window()->invoke_focus_browser();
    st->h.chord(win(A), find_shell_command("fav.add_node")->shortcut);
    A->command("fav.add_spot");
    return true;
  });

  add("u5-favorites-window", [app, st] {
    if (st->h.waited() < 2) return false;
    app->show_favorites();
    return true;
  });

  add("u5-favorites-shot-light", [app, st] {
    auto* fw = app->favorites_window();
    if (!fw || st->h.waited() < 3) return false;
    st->ok = app->model().favorites().items().size() >= 1;
    if (st->ok) {
      (**fw).invoke_select_item(0);
      (**fw).invoke_rename_item(0, "Gate Favorite Root");
    }
    st->h.shot((**fw).window(), "u5_favorites_light.png");
    auto s = app->settings();
    s.appearance.theme = gs::app::UiTheme::kDark;
    app->set_settings(s);
    return true;
  });

  add("u5-favorites-shot-dark", [app, st] {
    auto* fw = app->favorites_window();
    if (!fw || st->h.waited() < 3) return false;
    st->h.shot((**fw).window(), "u5_favorites_dark.png");
    app->set_settings(st->saved_settings);
    (**fw).hide();
    // Move the library folder so the favorite's old path hint is stale, update library_root, and wait for rescan.
    st->moved_root = st->orig_root.parent_path() / "library_moved_u5";
    std::error_code ec;
    fs::remove_all(st->moved_root, ec);
    fs::rename(st->orig_root, st->moved_root, ec);
    auto s = app->settings();
    s.files.library_root = st->moved_root.string();
    app->set_settings(s);
    return true;
  });

  add("u5-links-moved-library", [app, A, st] {
    auto* lib = app->library();
    if (!lib || !lib->model().idle() || lib->model().scanning() || st->h.waited() < 2) return false;
    // Open an isolver://open link for the CLOSED real Library solution with a stale file hint ->
    // DeepLinkRouter must resolve it by SolutionID through Store after the library folder moved!
    st->link_target_id = !st->real_lib_sol_id.empty() ? st->real_lib_sol_id : st->full_sol_id;
    const std::string link = gs::app::format_open_link(st->link_target_id, "renamed_elsewhere.isol", "-");
    // A link not open in a window resolves on a worker (never on the UI thread): the window follows.
    st->link_doc = app->open_url(link);
    // Also test isolver://solve pasted into the node field -> opens a new Spot window!
    const std::string solve_url = gs::app::format_solve_link(A->workspace()->document().doc().spot_json);
    const size_t before = app->documents().size();
    A->window()->invoke_node_entered(slint::SharedString(solve_url));
    const auto after_docs = app->documents();
    if (after_docs.size() > before) st->solve_link_doc = after_docs.back();
    return true;
  });

  add("u5-links-resolved", [app, A, st] {
    if (!st->link_doc) {
      for (Document* d : app->documents())
        if (d != A && d != st->solve_link_doc && d->workspace() && d->workspace()->solution_id() == st->link_target_id)
          st->link_doc = d;
      if (!st->link_doc && st->h.waited() < 70) return false;  // ~10 s
    }
    const bool moved_ok = st->ok && st->link_doc != nullptr && st->link_doc != A &&
                          st->solve_link_doc != nullptr &&
                          app->model().favorites().items()[0].title == "Gate Favorite Root";
    st->h.record("u5-favorites-links", moved_ok,
                 "⌘D + Manage Favorites rename + isolver://open resolved closed solution by SolutionID via Store "
                 "after library move + isolver://solve via node field opened new Spot window");
    if (st->solve_link_doc && st->solve_link_doc != A) {
      st->solve_link_doc->close_now();
      st->solve_link_doc = nullptr;
    }
    if (st->link_doc && st->link_doc != A) {
      st->link_doc->close_now();
      st->link_doc = nullptr;
    }
    // Restore original library folder and settings (remove any recreated empty orig_root first).
    std::error_code ec;
    fs::remove_all(st->orig_root, ec);
    fs::rename(st->moved_root, st->orig_root, ec);
    app->set_settings(st->saved_settings);
    return true;
  }, 120);

  // ---- 4. SolverRegistry parking -----------------------------------------------------------------------
  add("u5-parking-open", [app, st] {
    if (app->library() && (!app->library()->model().idle() || app->library()->model().scanning())) return false;
    st->orig_budget = app->model().registry().budget_bytes();
    st->park1 = app->open_path(st->full_file);
    st->park2 = app->open_path(st->copy_std_file);
    return true;
  }, 120);

  add("u5-parking-trigger", [app, A, st] {
    if (!st->park1 || !st->park2 || !st->park1->workspace() || !st->park2->workspace()) return false;
    if (st->park1->workspace()->loader().busy() || st->park2->workspace()->loader().busy()) return false;
    if (!st->park1->has_source() || !st->park2->has_source()) return false;
    const uint64_t b2 = st->park2->workspace()->arena_bytes();
    const uint64_t bA = A->workspace() ? A->workspace()->arena_bytes() : 0;
    // Focus order before lowering budget: park1 (oldest) < A < park2 (newest).
    app->note_activated(*st->park1);
    app->note_activated(*A);
    app->note_activated(*st->park2);
    // Budget fits A + one browse window, NOT A + two browse windows -> focusing park2 via Window menu parks park1!
    app->model().registry().set_budget_bytes(bA + b2 + 1);
    app->app_command("window.doc:" + std::to_string(st->park2->serial()), nullptr);
    const std::string parked_phase(st->park1->window()->global<BrowserNav>().get_open_phase());
    st->ok = st->park1->workspace()->parked() && st->park1->workspace()->arena_bytes() == 0 &&
             parked_phase.find("Parked to save memory") != std::string::npos &&
             !st->park2->workspace()->parked() && !A->workspace()->parked();
    // Touch A so park2 is now oldest, then focus park1 via Window menu (B3) -> unparks park1 and parks park2!
    app->app_command("window.doc:" + std::to_string(A->serial()), nullptr);
    app->app_command("window.doc:" + std::to_string(st->park1->serial()), nullptr);
    st->ok = st->ok && !st->park1->workspace()->parked() && st->park2->workspace()->parked();
    // Both parking transitions are verified; restore budget before park1's async reload so a delayed
    // macOS window-activation event on park2 cannot park A.
    app->model().registry().set_budget_bytes(st->orig_budget);
    return true;
  }, 120);

  add("u5-parking-verify", [app, A, st] {
    if (!st->park1 || !st->park1->workspace()) return true;
    if (st->park1->workspace()->loader().busy() || !st->park1->has_source()) return false;
    st->h.record("u5-parking", st->ok && st->park1->has_source(),
                 "SolverRegistry parked oldest unfocused browse window (parked OpenSolutionPanel shown), "
                 "then unparked and reloaded via window.doc: focus");
    app->model().registry().set_budget_bytes(st->orig_budget);
    if (st->park2) st->park2->close_now();
    if (st->park1) st->park1->close_now();
    st->park1 = st->park2 = nullptr;
    app->app_command("window.doc:" + std::to_string(A->serial()), nullptr);
    return true;
  }, 120);

  // ---- 5. One-solving-job confirmation dialog (m3 + n4) ------------------------------------------------
  add("u5-one-job-setup", [app, A, st] {
    st->solve2 = app->new_spot();
    if (!st->solve2 || !st->solve2->workspace()) return true;
    st->solve2->command("tree.build");
    // Give A plenty of iterations so it stays Running while we trigger Go in solve2.
    A->workspace()->document().update("Long Cap", [&](gs::app::SpotDocument& d) {
      gs::api::Targets t;
      t.target_metric = 0;
      t.max_iterations = A->job().progress().iteration + 500000;
      d.targets = t;
    });
    return true;
  }, 120);

  add("u5-one-job-trigger", [A, st] {
    if (!st->solve2 || !st->solve2->workspace()) return true;
    if (st->solve2->job().state() != gs::api::JobState::kReady) return false;
    if (A->job().state() != gs::api::JobState::kRunning) {
      A->command("solver.go");
      return false;
    }
    // Ask solve2 to Go while A is running -> confirmation dialog must appear.
    st->solve2->command("solver.go");
    return true;
  }, 120);

  add("u5-one-job-cancel-then-accept", [app, A, st] {
    if (!app->confirm_open()) return false;
    // Cancel leaves A running and solve2 ready.
    app->answer_confirm(DialogChoice::kCancel);
    st->ok = A->job().is_solving() && st->solve2->job().state() == gs::api::JobState::kReady;
    // Trigger again and accept "Stop Other and Go" -> waits for A to stop before starting solve2.
    st->solve2->workspace()->document().update("Short Cap", [](gs::app::SpotDocument& d) {
      gs::api::Targets t;
      t.target_metric = 0;
      t.max_iterations = 8;
      d.targets = t;
    });
    st->solve2->command("solver.go");
    return true;
  }, 120);

  add("u5-one-job-accept", [app, st] {
    if (!app->confirm_open()) return false;
    app->answer_confirm(DialogChoice::kAccept);
    return true;
  }, 120);

  add("u5-one-job-verify", [app, A, st] {
    if (!st->solve2 || !st->solve2->workspace()) return true;
    const bool s2_done = st->solve2->job().state() == gs::api::JobState::kFinished ||
                         st->solve2->job().state() == gs::api::JobState::kRunning;
    if (!s2_done || A->job().is_solving()) return false;
    const bool ok = st->ok && !A->job().is_solving() &&
                    (st->solve2->job().state() == gs::api::JobState::kFinished ||
                     st->solve2->job().state() == gs::api::JobState::kRunning);
    st->h.record("u5-one-solving-job", ok,
                 "One-solving-job prompt: Cancel kept first solve running; Accept stopped first before starting second");
    st->solve2->close_now();
    st->solve2 = nullptr;
    // Restore A's original targets ("Long Cap") so later gate sections (U11/U15/MC7) do not inherit a 500k cap.
    A->workspace()->document().undo();
    app->app_command("window.doc:" + std::to_string(A->serial()), nullptr);
    return true;
  }, 120);
}

// The gate runs the step sets in key order (gate_steps.hpp).
const GateStepRegistration kGateSteps(1100, "u5", add_u5_steps);

}  // namespace isolver
