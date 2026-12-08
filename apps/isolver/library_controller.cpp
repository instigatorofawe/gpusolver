#include "library_controller.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>

#include "app.hpp"
#include "app/deep_link.hpp"
#include "app/format.hpp"
#include "app/pk_line.hpp"
#include "document.hpp"
#include "platform.hpp"

namespace isolver {

namespace fs = std::filesystem;

namespace {

// "2026-12-08T19:00:06Z" (the Store's UTC stamp) -> "2026-12-08 11:00" in local time; other text unchanged.
std::string local_time_text(const std::string& iso) {
  int y = 0, mo = 0, d = 0, h = 0, mi = 0, sec = 0;
  if (std::sscanf(iso.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d", &y, &mo, &d, &h, &mi, &sec) != 6) return iso;
  std::tm utc{};
  utc.tm_year = y - 1900;
  utc.tm_mon = mo - 1;
  utc.tm_mday = d;
  utc.tm_hour = h;
  utc.tm_min = mi;
  utc.tm_sec = sec;
#if defined(_WIN32)
  const std::time_t t = _mkgmtime(&utc);
#else
  const std::time_t t = timegm(&utc);
#endif
  if (t == std::time_t(-1)) return iso;
  std::tm local{};
#if defined(_WIN32)
  localtime_s(&local, &t);
#else
  localtime_r(&t, &local);
#endif
  char buf[32];
  if (std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M", &local) == 0) return iso;
  return buf;
}

slint::SharedString ss(const std::string& s) { return slint::SharedString(std::string_view(s)); }

int badge_kind_for(const gs::app::LibraryRow& r) {
  if (r.legacy || r.missing) return 2;
  if (r.resumable || r.badge == "Full") return 1;
  return 0;
}

std::string fmt_bytes_short(uint64_t b) {
  if (b == 0) return "—";
  char buf[64];
  if (b >= (1ull << 30)) {
    std::snprintf(buf, sizeof buf, "%.2f GB", double(b) / double(1ull << 30));
  } else if (b >= (1ull << 20)) {
    std::snprintf(buf, sizeof buf, "%.1f MB", double(b) / double(1ull << 20));
  } else if (b >= 1024ull) {
    std::snprintf(buf, sizeof buf, "%.1f KB", double(b) / 1024.0);
  } else {
    std::snprintf(buf, sizeof buf, "%llu B", static_cast<unsigned long long>(b));
  }
  return buf;
}

std::string fmt_duration_short(double secs) {
  if (secs < 60.0) return gs::app::NumberFormat::fixed(secs, 1) + " s";
  const int m = int(secs / 60.0);
  const int s = int(secs) % 60;
  char buf[64];
  std::snprintf(buf, sizeof buf, "%dm %02ds", m, s);
  return buf;
}

}  // namespace

LibraryController::LibraryController(App& app)
    : app_(app),
      model_([](gs::app::UiTask t) { slint::invoke_from_event_loop(std::move(t)); }),
      pending_root_(app_.model().library_root()) {
  model_.on_changed = [this] { apply(); };
}

LibraryController::~LibraryController() {
  search_debounce_.stop();
  model_.on_changed = nullptr;
}

void LibraryController::start() {
  if (started_) return;
  started_ = true;
  model_.set_root(pending_root_);
}

void LibraryController::set_root(const fs::path& root) {
  pending_root_ = root;
  selected_row_ = -1;
  selected_sol_id_.clear();
  selected_path_.clear();
  transient_status_.clear();
  if (!started_) return;
  model_.set_root(root);
  if (win_) apply();
}

void LibraryController::on_solution_file_used(const fs::path& file) {
  if (file.empty()) return;
  if (!started_) start();
  model_.add_file(file);
}

void LibraryController::ensure_window() {
  if (win_) return;
  win_ = LibraryWindow::create();
  app_.attach_library_menus(**win_, [this] { hide(); });
  bind_window();
}

void LibraryController::bind_window() {
  if (!win_) return;
  auto& w = **win_;
  w.on_search_changed([this](slint::SharedString text) {
    pending_search_ = std::string(text);
    search_debounce_.start(slint::TimerMode::SingleShot, std::chrono::milliseconds(150), [this] {
      transient_status_.clear();
      model_.set_search(pending_search_);
    });
  });
  w.on_sort_changed([this](int idx) {
    using S = gs::app::LibrarySort;
    S s = S::kCreated;
    bool desc = true;
    switch (idx) {
      case 0: s = S::kCreated; desc = true; break;
      case 1: s = S::kTitle; desc = false; break;
      case 2: s = S::kExploitability; desc = false; break;
      case 3: s = S::kBoard; desc = false; break;
      case 4: s = S::kBytes; desc = true; break;
      default: break;
    }
    model_.set_sort(s, desc);
  });
  w.on_group_toggled([this](bool on) { model_.set_group_by_spot(on); });
  w.on_rescan([this] {
    transient_status_.clear();
    model_.rescan();
  });
  w.on_sidebar_selected([this](slint::SharedString key_ss) {
    const std::string key(key_ss);
    transient_status_.clear();
    using Sec = gs::app::LibrarySection;
    if (key == "view:all") model_.set_section(Sec::kAll);
    else if (key == "view:recent") model_.set_section(Sec::kRecent);
    else if (key == "view:full") model_.set_section(Sec::kFull);
    else if (key == "view:spots") model_.set_section(Sec::kUnsolvedSpots);
    else if (key == "view:legacy") model_.set_section(Sec::kOlderVersion);
    else if (key.rfind("folder:", 0) == 0) model_.set_section(Sec::kFolder, key.substr(7));
    else if (key.rfind("tag:", 0) == 0) model_.set_section(Sec::kTag, key.substr(4));
  });
  w.on_select_row([this](int idx) { select_row(idx); });
  w.on_open_row([this](int idx) { open_row(idx); });
  w.on_open_selected([this] { open_row(selected_row_); });
  w.on_continue_selected([this] { continue_selected(); });
  w.on_resolve_selected([this] { resolve_selected(); });
  w.on_copy_link_selected([this] { copy_link_selected(); });
  w.on_reveal_selected([this] { reveal_selected(); });
  w.on_delete_selected([this] { delete_selected(); });
  w.on_save_tags([this](slint::SharedString text) { save_tags(std::string(text)); });
  w.window().on_close_requested([this] {
    hide();
    return slint::CloseRequestResponse::HideWindow;
  });
}

void LibraryController::show() {
  start();
  ensure_window();
  if (!visible_) {
    if (app_.options().restore_state) {
      if (const auto f = app_.model().ui_state().frame("library"); f && f->valid()) {
        (*win_)->window().set_size(slint::LogicalSize({float(f->width), float(f->height)}));
        (*win_)->window().set_position(slint::LogicalPosition({float(f->x), float(f->y)}));
      }
    }
    visible_ = true;
  }
  apply();
  (*win_)->show();
  model_.rescan();
  app_.event("library-shown");
}

void LibraryController::hide() {
  if (!win_) return;
  save_frame();
  (*win_)->hide();
  visible_ = false;
}

void LibraryController::save_frame() {
  if (!win_ || !app_.options().restore_state) return;
  auto& rw = (*win_)->window();
  const auto sz = rw.size();
  const auto pos = rw.position();
  const float s = rw.scale_factor() > 0 ? rw.scale_factor() : 1.0f;
  gs::app::WindowFrame f{int(std::lround(pos.x / s)), int(std::lround(pos.y / s)),
                         int(std::lround(sz.width / s)), int(std::lround(sz.height / s))};
  if (f.valid()) app_.model().ui_state().set_frame("library", f);
}

void LibraryController::apply_theme(const gs::app::Settings& s) {
  if (!win_) return;
  app_.push_theme_to_window(**win_, s);
}

void LibraryController::apply() {
  if (!win_) return;
  auto& w = **win_;
  w.set_scanning(model_.scanning());
  w.set_search_error(ss(model_.search_error()));
  w.set_group_by_spot(model_.group_by_spot());
  w.set_root_path_text(ss("Library: " + model_.root().string()));
  std::string status = transient_status_.empty() ? model_.status_text() : transient_status_;
  if (const int shown = int(model_.records().size()); model_.listed_total() > shown)
    status += std::string(status.empty() ? "" : " · ") + "Showing the first " + std::to_string(shown) + " of " +
              std::to_string(model_.listed_total()) + "; search to narrow the list";
  w.set_status_text(ss(status));
  apply_sidebar();
  apply_rows();
  apply_inspector();
}

void LibraryController::apply_sidebar() {
  auto& w = **win_;
  using Sec = gs::app::LibrarySection;
  const Sec sec = model_.section();
  const std::string& arg = model_.section_arg();

  auto views = std::make_shared<slint::VectorModel<LibrarySidebarItem>>();
  views->push_back({ss("view:all"), ss("All Solutions"), model_.total_solutions(), sec == Sec::kAll});
  views->push_back({ss("view:recent"), ss("Recent"),
                    std::min(model_.total_solutions(), gs::app::LibraryModel::kRecentLimit), sec == Sec::kRecent});
  views->push_back({ss("view:full"), ss("Full Saves"), model_.full_solutions_count(), sec == Sec::kFull});
  views->push_back({ss("view:spots"), ss("Spots Without Solution"), int(model_.unsolved_spots().size()),
                    sec == Sec::kUnsolvedSpots});
  views->push_back({ss("view:legacy"), ss("Older Version"), model_.legacy_count(), sec == Sec::kOlderVersion});
  w.set_sidebar_views(views);

  auto folders = std::make_shared<slint::VectorModel<LibrarySidebarItem>>();
  for (const auto& f : model_.folders()) {
    folders->push_back({ss("folder:" + f.folder), ss(f.label), f.count, sec == Sec::kFolder && arg == f.folder});
  }
  w.set_sidebar_folders(folders);

  auto tags = std::make_shared<slint::VectorModel<LibrarySidebarItem>>();
  for (const auto& t : model_.tags()) {
    tags->push_back({ss("tag:" + t.tag), ss("#" + t.tag), t.count, sec == Sec::kTag && arg == t.tag});
  }
  w.set_sidebar_tags(tags);
}

void LibraryController::apply_rows() {
  auto& w = **win_;
  const auto& rows = model_.rows();

  // Keep selection anchored to the same solution_id or file path across refreshes.
  int new_sel = -1;
  for (size_t i = 0; i < rows.size(); ++i) {
    const auto& r = rows[i];
    if (r.kind == gs::app::LibraryRow::Kind::kGroupHeader) continue;
    if (r.kind == gs::app::LibraryRow::Kind::kSolution && !selected_sol_id_.empty() && r.index >= 0 &&
        size_t(r.index) < model_.records().size() &&
        model_.records()[size_t(r.index)].solution_id == selected_sol_id_) {
      new_sel = int(i);
      break;
    }
    if (r.kind == gs::app::LibraryRow::Kind::kSpotDoc && selected_kind_ == r.kind && !selected_path_.empty() &&
        r.index >= 0 && size_t(r.index) < model_.unsolved_spots().size() &&
        model_.unsolved_spots()[size_t(r.index)].path == selected_path_) {
      new_sel = int(i);
      break;
    }
    if (r.kind == gs::app::LibraryRow::Kind::kIssue && selected_kind_ == r.kind && !selected_path_.empty() &&
        r.index >= 0 && size_t(r.index) < model_.issues().size() &&
        model_.issues()[size_t(r.index)].path == selected_path_) {
      new_sel = int(i);
      break;
    }
  }
  selected_row_ = new_sel;

  auto m = std::make_shared<slint::VectorModel<LibraryRowData>>();
  for (size_t i = 0; i < rows.size(); ++i) {
    const auto& r = rows[i];
    LibraryRowData d{};
    d.is_group_header = r.kind == gs::app::LibraryRow::Kind::kGroupHeader;
    d.title = ss(r.title);
    d.subtitle = ss(r.subtitle);
    d.badge = ss(r.badge);
    d.badge_kind = badge_kind_for(r);
    d.metrics = ss(r.detail);
    d.tags = ss(r.tags_text);
    d.selected = int(i) == selected_row_;
    m->push_back(std::move(d));
  }
  w.set_rows(m);

  if (rows.empty()) {
    using Sec = gs::app::LibrarySection;
    std::string empty = "No solutions in the Library yet. Save a solve to see it here.";
    if (!model_.search().empty()) empty = "No items match “" + model_.search() + "”.";
    else if (model_.section() == Sec::kFull) empty = "No Full saves yet. Choose Full in Save Solution… to resume solves later.";
    else if (model_.section() == Sec::kUnsolvedSpots) empty = "Every spot in Trees/ already has a saved solution (or Trees/ is empty).";
    else if (model_.section() == Sec::kOlderVersion) empty = "No files made by an older version were found.";
    w.set_empty_text(ss(empty));
  }
}

void LibraryController::apply_inspector() {
  auto& w = **win_;
  const auto& rows = model_.rows();
  if (selected_row_ < 0 || size_t(selected_row_) >= rows.size() ||
      rows[size_t(selected_row_)].kind == gs::app::LibraryRow::Kind::kGroupHeader) {
    w.set_inspector_has_selection(false);
    return;
  }
  const auto& row = rows[size_t(selected_row_)];
  w.set_inspector_has_selection(true);
  w.set_inspector_is_legacy(false);
  w.set_inspector_is_spot(false);
  w.set_inspector_missing(false);
  w.set_inspector_resumable(false);
  w.set_inspector_can_resolve(false);
  w.set_inspector_warning(ss(""));
  w.set_inspector_has_spark(false);
  w.set_inspector_seats(std::make_shared<slint::VectorModel<LibrarySeatRowData>>());

  auto info = std::make_shared<slint::VectorModel<InfoRow>>();

  if (row.kind == gs::app::LibraryRow::Kind::kIssue && row.index >= 0 &&
      size_t(row.index) < model_.issues().size()) {
    const auto& iss = model_.issues()[size_t(row.index)];
    w.set_inspector_is_legacy(true);
    w.set_inspector_title(ss(iss.file_name));
    w.set_inspector_subtitle(ss(iss.relative));
    w.set_inspector_badge(ss(iss.status_label));
    w.set_inspector_badge_kind(2);
    w.set_inspector_warning(
        ss(iss.is_legacy
               ? (iss.message.empty()
                      ? "This file was made by an older version of iSolver and cannot be opened in this version."
                      : iss.message)
               : "This file could not be read: " + iss.message));
    info->push_back({ss("Path"), ss(iss.path.string())});
    info->push_back({ss("Type"), ss(iss.is_solution ? "Solution (.isol)" : "Spot (.ispot)")});
    info->push_back({ss("Size"), ss(fmt_bytes_short(iss.bytes))});
    w.set_inspector_rows(info);
    return;
  }

  if (row.kind == gs::app::LibraryRow::Kind::kSpotDoc && row.index >= 0 &&
      size_t(row.index) < model_.unsolved_spots().size()) {
    const auto& sp = model_.unsolved_spots()[size_t(row.index)];
    w.set_inspector_is_spot(true);
    w.set_inspector_title(ss(sp.title));
    w.set_inspector_subtitle(ss(sp.relative));
    w.set_inspector_badge(ss("No solution"));
    w.set_inspector_badge_kind(0);
    if (!sp.board.empty()) info->push_back({ss("Board"), ss(sp.board)});
    if (!sp.summary.empty()) info->push_back({ss("Spot"), ss(sp.summary)});
    info->push_back({ss("File"), ss(sp.path.filename().string())});
    info->push_back({ss("Size"), ss(fmt_bytes_short(sp.bytes))});
    w.set_inspector_rows(info);
    return;
  }

  if (row.kind != gs::app::LibraryRow::Kind::kSolution || row.index < 0 ||
      size_t(row.index) >= model_.records().size()) {
    w.set_inspector_has_selection(false);
    return;
  }

  const auto& rec = model_.records()[size_t(row.index)];
  const gs::app::LibraryDetail* det =
      (model_.detail() && model_.detail()->record.solution_id == rec.solution_id) ? &*model_.detail() : nullptr;

  w.set_inspector_title(ss(rec.title.empty() ? rec.file_name() : rec.title));
  const std::string sub = !rec.files.empty() && !rec.files.front().relative.empty()
                              ? rec.files.front().relative
                              : (!rec.primary_path().empty() ? rec.primary_path() : rec.solution_id);
  w.set_inspector_subtitle(ss(sub));
  w.set_inspector_badge(ss(row.badge));
  w.set_inspector_badge_kind(badge_kind_for(row));
  w.set_inspector_missing(rec.missing);
  w.set_inspector_resumable(rec.resumable());
  w.set_inspector_can_resolve(det && !det->spot_json.empty());
  if (rec.missing) {
    w.set_inspector_warning(ss("File is missing on disk. Rescan after restoring it, or delete the index entry."));
  }

  if (!rec.board.empty()) info->push_back({ss("Board"), ss(rec.board + (rec.street.empty() ? "" : " (" + rec.street + ")"))});
  info->push_back({ss("Save mode"), ss(rec.save_mode == "full" ? "Full (resumable)" : "Standard")});
  if (rec.exploitability_pct)
    info->push_back({ss("Exploitability"), ss(gs::app::NumberFormat::fixed(*rec.exploitability_pct, 2) + "% pot")});
  if (rec.iterations > 0)
    info->push_back({ss("Iterations"), ss(gs::app::NumberFormat::thousands(uint64_t(rec.iterations)))});
  if (rec.wall_s) info->push_back({ss("Solve time"), ss(fmt_duration_short(*rec.wall_s))});
  if (!rec.engine.empty()) {
    std::string eng = rec.engine;
    if (!rec.backend.empty()) eng += " (" + rec.backend + ")";
    info->push_back({ss("Engine"), ss(eng)});
  }
  info->push_back({ss("Size"), ss(fmt_bytes_short(rec.bytes()))});
  if (!rec.created.empty()) info->push_back({ss("Created"), ss(local_time_text(rec.created))});
  if (!rec.solution_id.empty()) info->push_back({ss("Solution ID"), ss(rec.solution_id)});
  w.set_inspector_rows(info);

  const auto& seats = det && !det->record.seats.empty() ? det->record.seats : rec.seats;
  auto seat_model = std::make_shared<slint::VectorModel<LibrarySeatRowData>>();
  for (const auto& s : seats) {
    LibrarySeatRowData sr{};
    sr.seat = ss(s.id.empty() ? s.role : s.id);
    sr.ev = ss(s.ev ? gs::app::NumberFormat::fixed(*s.ev, 2) : "—");
    sr.equity = ss(s.equity ? gs::app::NumberFormat::fixed(*s.equity * 100.0, 1) + "%" : "—");
    sr.mes = ss(s.mes ? gs::app::NumberFormat::fixed(*s.mes, 2) : "—");
    seat_model->push_back(std::move(sr));
  }
  w.set_inspector_seats(seat_model);

  if (det && det->trace.size() >= 2) {
    std::vector<double> xs, ys;
    xs.reserve(det->trace.size());
    ys.reserve(det->trace.size());
    for (const auto& pt : det->trace) {
      xs.push_back(double(pt.first));
      ys.push_back(double(pt.second));
    }
    const auto sp = gs::app::sparkline_path(xs, ys, true, nullptr, 4.5);
    if (!sp.commands.empty()) {
      SparkData sd{};
      sd.commands = ss(sp.commands);
      sd.view_width = float(sp.view_width);
      sd.last_x = float(sp.last_x);
      sd.last_y = float(sp.last_y);
      sd.target_y = -1.0f;
      sd.description = ss("Exploitability trace");
      w.set_inspector_spark(sd);
      w.set_inspector_has_spark(true);
    }
  }

  // The Tags field is two-way bound: refresh it only when the selection or the stored tags change, so a
  // background rescan does not wipe what the user is typing.
  const std::string tags = gs::app::format_tags_input(rec.tags);
  if (tags_shown_for_ != rec.solution_id || tags_shown_ != tags) {
    w.set_inspector_tags(ss(tags));
    tags_shown_for_ = rec.solution_id;
    tags_shown_ = tags;
  }
}

void LibraryController::select_row(int row_index) {
  const auto& rows = model_.rows();
  if (row_index < 0 || size_t(row_index) >= rows.size()) return;
  const auto& r = rows[size_t(row_index)];
  if (r.kind == gs::app::LibraryRow::Kind::kGroupHeader) return;
  selected_row_ = row_index;
  selected_kind_ = r.kind;
  selected_sol_id_.clear();
  selected_path_.clear();
  transient_status_.clear();
  if (r.kind == gs::app::LibraryRow::Kind::kSolution && r.index >= 0 &&
      size_t(r.index) < model_.records().size()) {
    selected_sol_id_ = model_.records()[size_t(r.index)].solution_id;
    model_.load_detail(selected_sol_id_);
  } else if (r.kind == gs::app::LibraryRow::Kind::kSpotDoc && r.index >= 0 &&
             size_t(r.index) < model_.unsolved_spots().size()) {
    selected_path_ = model_.unsolved_spots()[size_t(r.index)].path;
  } else if (r.kind == gs::app::LibraryRow::Kind::kIssue && r.index >= 0 &&
             size_t(r.index) < model_.issues().size()) {
    selected_path_ = model_.issues()[size_t(r.index)].path;
  }
  apply_rows();
  apply_inspector();
}

void LibraryController::open_row(int row_index) {
  const auto& rows = model_.rows();
  if (row_index < 0 || size_t(row_index) >= rows.size()) return;
  const auto& r = rows[size_t(row_index)];
  if (r.kind == gs::app::LibraryRow::Kind::kSolution && r.index >= 0 &&
      size_t(r.index) < model_.records().size()) {
    const auto& rec = model_.records()[size_t(r.index)];
    if (!rec.missing && !rec.primary_path().empty()) app_.open_path(rec.primary_path());
  } else if (r.kind == gs::app::LibraryRow::Kind::kSpotDoc && r.index >= 0 &&
             size_t(r.index) < model_.unsolved_spots().size()) {
    app_.open_path(model_.unsolved_spots()[size_t(r.index)].path);
  }
}

void LibraryController::continue_selected() {
  const auto& rows = model_.rows();
  if (selected_row_ < 0 || size_t(selected_row_) >= rows.size()) return;
  const auto& r = rows[size_t(selected_row_)];
  if (r.kind != gs::app::LibraryRow::Kind::kSolution || r.index < 0 ||
      size_t(r.index) >= model_.records().size())
    return;
  const auto& rec = model_.records()[size_t(r.index)];
  if (!rec.resumable() || rec.primary_path().empty()) return;
  std::string spot_json;
  if (model_.detail() && model_.detail()->record.solution_id == rec.solution_id)
    spot_json = model_.detail()->spot_json;
  app_.continue_solution_path(rec.primary_path(), std::move(spot_json));
}

void LibraryController::resolve_selected() {
  if (!model_.detail() || model_.detail()->spot_json.empty()) return;
  gs::app::SpotDocument d;
  d.spot_json = model_.detail()->spot_json;
  d.name = model_.detail()->record.title.empty() ? "Re-solve" : model_.detail()->record.title;
  app_.open_spot_document(std::move(d));
}

void LibraryController::copy_link_selected() {
  const auto& rows = model_.rows();
  if (selected_row_ < 0 || size_t(selected_row_) >= rows.size()) return;
  const auto& r = rows[size_t(selected_row_)];
  if (r.kind != gs::app::LibraryRow::Kind::kSolution || r.index < 0 ||
      size_t(r.index) >= model_.records().size())
    return;
  const auto& rec = model_.records()[size_t(r.index)];
  const std::string link = gs::app::format_open_link(rec.solution_id, rec.file_name(), "-");
  if (win_) (*win_)->invoke_copy_to_clipboard(ss(link));
  transient_status_ = "Copied link: " + link;
  if (win_) (*win_)->set_status_text(ss(transient_status_));
  app_.event("library:copy-link");
}

void LibraryController::reveal_selected() {
  const auto& rows = model_.rows();
  if (selected_row_ < 0 || size_t(selected_row_) >= rows.size()) return;
  const auto& r = rows[size_t(selected_row_)];
  fs::path p;
  if (r.kind == gs::app::LibraryRow::Kind::kSolution && r.index >= 0 &&
      size_t(r.index) < model_.records().size()) {
    p = model_.records()[size_t(r.index)].primary_path();
  } else if (r.kind == gs::app::LibraryRow::Kind::kSpotDoc && r.index >= 0 &&
             size_t(r.index) < model_.unsolved_spots().size()) {
    p = model_.unsolved_spots()[size_t(r.index)].path;
  } else if (r.kind == gs::app::LibraryRow::Kind::kIssue && r.index >= 0 &&
             size_t(r.index) < model_.issues().size()) {
    p = model_.issues()[size_t(r.index)].path;
  }
  if (!p.empty()) reveal_in_file_manager(p);
}

void LibraryController::delete_selected() {
  const auto& rows = model_.rows();
  if (selected_row_ < 0 || size_t(selected_row_) >= rows.size()) return;
  const auto& r = rows[size_t(selected_row_)];
  if (r.kind == gs::app::LibraryRow::Kind::kSolution && r.index >= 0 &&
      size_t(r.index) < model_.records().size()) {
    const auto rec = model_.records()[size_t(r.index)];
    ConfirmSpec c;
    c.title = "Delete Solution";
    c.message = "Remove “" + (rec.title.empty() ? rec.file_name() : rec.title) + "”?";
    c.detail = "“Remove from Library” drops only the index entry; “Delete File” permanently removes the .isol file from disk.";
    c.accept = "Remove from Library";
    c.destructive = "Delete File";
    c.cancel = "Cancel";
    app_.confirm(c, [this, id = rec.solution_id](DialogChoice ch) {
      if (ch == DialogChoice::kCancel) return;
      model_.remove_solution(id, ch == DialogChoice::kDestructive);
    });
  } else if (r.kind == gs::app::LibraryRow::Kind::kIssue && r.index >= 0 &&
             size_t(r.index) < model_.issues().size()) {
    const auto iss = model_.issues()[size_t(r.index)];
    ConfirmSpec c;
    c.title = "Delete File";
    c.message = "Delete “" + iss.file_name + "” from disk?";
    c.detail = iss.path.string();
    c.accept = "";
    c.destructive = "Delete File";
    c.cancel = "Cancel";
    app_.confirm(c, [this, p = iss.path](DialogChoice ch) {
      if (ch == DialogChoice::kDestructive) model_.delete_disk_file(p);
    });
  }
}

void LibraryController::save_tags(const std::string& text) {
  if (selected_sol_id_.empty()) return;
  transient_status_.clear();
  model_.set_tags(selected_sol_id_, gs::app::parse_tags_input(text));
}

}  // namespace isolver
