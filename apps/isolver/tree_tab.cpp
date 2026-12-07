#include "tree_tab.hpp"

#include <algorithm>
#include <cstdlib>

#include "app.hpp"
#include "app/format.hpp"
#include "app/library.hpp"
#include "gpusolver/api/poker.hpp"

namespace isolver {

using gs::app::FieldState;
using gs::app::NumberFormat;
using gs::app::TreeTabModel;
namespace fs = std::filesystem;

namespace {

slint::SharedString ss(const std::string& s) { return slint::SharedString(s); }

template <class T>
std::shared_ptr<slint::VectorModel<T>> vec() {
  return std::make_shared<slint::VectorModel<T>>();
}

TreeRangeGrid grid_data(const pk::RangeGridFeed& f) {
  TreeRangeGrid g{};
  g.weights = f.weights;
  g.labels = f.labels;
  g.blocked = f.blocked;
  g.texts = f.texts;
  g.descriptions = f.descriptions;
  g.caption = ss(f.caption);
  return g;
}

std::vector<float> parsed_weights(const std::string& text) {
  const gs::api::RangeParse r = gs::api::parse_range(text);
  if (r.status.ok() && r.weights.size() == size_t(gs::app::kNumCombos)) return r.weights;
  return std::vector<float>(size_t(gs::app::kNumCombos), 0.0f);
}

int phase_of(gs::api::JobState s) {
  using S = gs::api::JobState;
  switch (s) {
    case S::kEmpty: return 0;
    case S::kBuilding: return 1;
    case S::kReady: return 2;
    case S::kRunning: return 3;
    case S::kStopping: return 4;
    case S::kStopped:
    case S::kFinished: return 5;
    default: return -1;  // failed, closed
  }
}

}  // namespace

TreeTabController::TreeTabController(App& app, gs::app::Workspace& ws, DocumentWindow& window, Host host)
    : app_(app), ws_(&ws), window_(window), host_(std::move(host)) {
  model_ = std::make_unique<TreeTabModel>(ws, app_.settings(), [](gs::app::UiTask t) {
    slint::invoke_from_event_loop(std::move(t));
  });
  std::weak_ptr<bool> alive = alive_;
  model_->on_changed = [this, alive] {
    if (alive.lock() && ws_) push();
  };
  fields_ = vec<TreeFieldData>();
  load_nodes_ = vec<TreeRangeNode>();
  est_rows_ = vec<TreeEstimateRow>();
  est_warnings_ = vec<slint::SharedString>();
  notes_ = vec<slint::SharedString>();
  templates_model_ = vec<slint::SharedString>();
  bind();
  push();
}

TreeTabController::~TreeTabController() {
  *alive_ = false;
  model_.reset();
}

void TreeTabController::detach() {
  *alive_ = false;
  model_.reset();  // the estimate worker stops; the Workspace is about to go
  ws_ = nullptr;
}

void TreeTabController::apply_settings() {
  if (!ws_ || !model_) return;
  model_->set_settings(app_.settings());
  preview_key_[0].clear();
  preview_key_[1].clear();
  pushed_ = ~uint64_t(0);
  push();
}

// ---------------------------------------------------------------------------------------------------------
// Window -> model
// ---------------------------------------------------------------------------------------------------------

void TreeTabController::bind() {
  const auto& g = window_.global<TreeState>();
  g.set_fields(fields_);
  g.set_load_nodes(load_nodes_);
  g.set_est_rows(est_rows_);
  g.set_est_warnings(est_warnings_);
  g.set_notes(notes_);
  g.set_templates(templates_model_);
  g.set_board_slots(board_.slots);
  g.set_picker_cards(picker_.cards);
  g.set_picker_descriptions(picker_.descriptions);
  g.set_picker_suit_colors(picker_.suit_colors);
  g.set_picker_header_colors(picker_.header_suit_colors);
  g.set_suit_colors(board_.suit_colors);

  std::weak_ptr<bool> alive = alive_;
  auto live = [this, alive] { return alive.lock() && ws_ && model_; };

  g.on_field_edited([this, live](int i, slint::SharedString t) {
    if (!live() || i < 0 || i >= gs::app::kNumSetupFields) return;
    const auto id = gs::app::setup_fields()[size_t(i)].id;
    event("tree-edit:" + std::string(id));
    model_->edit(id, std::string(t));
    refresh();
  });
  g.on_field_done([this, live](int) {
    if (!live()) return;
    model_->end_edit();
    refresh();
  });
  g.on_flag_toggled([this, live](slint::SharedString id, bool on) {
    if (!live()) return;
    event("tree-flag:" + std::string(id) + (on ? ":on" : ":off"));
    model_->set_flag(std::string(id), on);
    refresh();
  });
  g.on_choice_set([this, live](slint::SharedString id, int index) {
    if (!live()) return;
    static const char* kForce[] = {"none", "oop_bet", "oop_check_ip_bet"};
    static const char* kSyntax[] = {"pio", "engine"};
    static const char* kBackend[] = {"hybrid", "cpu"};
    const std::string k(id);
    const char* v = nullptr;
    if (k == "opt.force_flop" && index >= 0 && index < 3) v = kForce[index];
    if (k == "tree.syntax" && index >= 0 && index < 2) v = kSyntax[index];
    if (k == "calc.backend" && index >= 0 && index < 2) v = kBackend[index];
    if (!v) return;
    event("tree-choice:" + k + ":" + v);
    model_->set_choice(k, v);
    refresh();
  });
  g.on_action([this, live](slint::SharedString id) {
    if (live()) action(std::string(id));
  });
  g.on_template_apply([this, live](int index) {
    if (!live() || index < 0 || size_t(index) >= templates_.size()) return;
    event("tree-template:" + templates_[size_t(index)].id);
    std::string err;
    if (model_->apply_template(templates_[size_t(index)], &err))
      status("Template “" + templates_[size_t(index)].title + "” applied (Undo takes it back)");
    else
      status(err.empty() ? "Template “" + templates_[size_t(index)].title + "” is the setup already" : "Template: " + err);
    refresh();
  });
  g.on_load_chosen([this, live](int row) {
    if (!live() || row < 0 || size_t(row) >= load_files_.size() || load_files_[size_t(row)].empty()) return;
    const fs::path f = load_files_[size_t(row)];
    window_.global<TreeState>().set_load_open(false);
    event("tree-load:" + f.filename().string());
    std::string err;
    if (model_->load_range(load_seat_, f, &err))
      status("Loaded range “" + f.stem().string() + "”");
    else
      status("Load Range: " + err);
    refresh();
  });
  g.on_save_accepted([this, live](slint::SharedString name) {
    if (!live()) return;
    std::string err;
    auto& g = window_.global<TreeState>();
    // A second Save with the same name (the button reads "Replace") replaces an existing file.
    const bool replace = g.get_save_replace() && std::string(name) == save_confirm_name_;
    bool exists = false;
    const auto p = model_->save_range(save_seat_, app_.model().library_root(), std::string(name), &err, replace, &exists);
    if (!p) {
      if (exists) {
        save_confirm_name_ = std::string(name);
        g.set_save_replace(true);
        err += ": Replace overwrites it";
        event("tree-save-exists");
      }
      g.set_save_message(ss(err));
      return;
    }
    g.set_save_replace(false);
    save_confirm_name_.clear();
    window_.global<TreeState>().set_save_open(false);
    event("tree-save:" + p->filename().string());
    app_.reload_library();  // File ▸ Load Range lists the new file too (S2 integration)
    status("Saved the range to " + p->string());
  });
  // The range editor sheet.
  g.on_sheet_stroke_started([this, live](int c, bool erase, bool rect) {
    if (!live() || !model_->sheet()) return;
    model_->sheet()->press(c, erase, rect);
    push_sheet();
  });
  g.on_sheet_stroke_moved([this, live](int c) {
    if (!live() || !model_->sheet()) return;
    if (model_->sheet()->drag(c)) push_sheet();
  });
  g.on_sheet_stroke_finished([this, live] {
    if (!live() || !model_->sheet()) return;
    if (model_->sheet()->release()) event("tree-sheet:paint");
    push_sheet();
  });
  g.on_sheet_key_painted([this, live](int c, bool erase) {
    if (!live() || !model_->sheet()) return;
    model_->sheet()->key_paint(c, erase);
    push_sheet();
  });
  g.on_sheet_brush_preset([this, live](int i) {
    if (!live() || !model_->sheet()) return;
    model_->sheet()->brush_preset(i);
    push_sheet();
  });
  g.on_sheet_brush_changed([this, live](float w) {
    if (!live() || !model_->sheet()) return;
    model_->sheet()->set_brush(w);
    push_sheet();
  });
  g.on_sheet_text_edited([this, live](slint::SharedString t) {
    if (!live() || !model_->sheet()) return;
    model_->sheet()->set_text(std::string(t));
    push_sheet();
  });
  g.on_sheet_text_done([this, live] {
    if (!live() || !model_->sheet()) return;
    model_->sheet()->end_text();
    push_sheet();
  });
  // The board picker.
  g.on_picker_picked([this, live](int card) {
    if (!live()) return;
    event("tree-pick:" + gs::app::card_name(card));
    model_->pick_card(card);
    push_picker();
  });
  g.on_picker_typed([this, live](slint::SharedString t) {
    if (!live()) return;
    // Typing on the picker grid: "8", "d" -> 8d toggles that card.
    picker_typed_ += std::string(t);
    if (picker_typed_.size() >= 2) {
      if (const auto c = gs::app::parse_card(picker_typed_.substr(picker_typed_.size() - 2))) model_->pick_card(*c);
      picker_typed_.clear();
    }
    push_picker();
  });
}

void TreeTabController::action(const std::string& id) {
  event("tree-action:" + id);
  auto& g = window_.global<TreeState>();
  auto seat_of = [&](size_t prefix) { return std::atoi(id.c_str() + prefix) & 1; };
  if (id == "swap") {
    model_->swap_ranges();
  } else if (id.starts_with("copy-sizes:")) {
    model_->copy_sizes(seat_of(11));
  } else if (id.starts_with("sheet:")) {
    model_->open_sheet(seat_of(6));
  } else if (id == "sheet.invert" || id == "sheet.clear" || id == "sheet.undo" || id == "sheet.redo") {
    if (auto* s = model_->sheet()) {
      if (id == "sheet.invert") s->invert();
      if (id == "sheet.clear") s->clear();
      if (id == "sheet.undo") s->undo();
      if (id == "sheet.redo") s->redo();
    }
    model_->touch();
  } else if (id == "sheet.ok" || id == "sheet.cancel") {
    if (model_->sheet()) model_->sheet()->end_text();
    if (id == "sheet.ok" && model_->sheet() && model_->sheet()->text_check().state == FieldState::kError) {
      status("The range text is invalid: " + model_->sheet()->text_check().message);
      return;
    }
    std::string err;
    model_->close_sheet(id == "sheet.ok", &err);
    if (!err.empty()) {
      status("The range is invalid: " + err);
      event("tree-sheet-ok-refused");
    }
  } else if (id == "picker") {
    picker_typed_.clear();
    model_->open_board_picker();
  } else if (id.starts_with("picker.text:")) {
    model_->type_board(id.substr(12));
  } else if (id == "picker.ok" || id == "picker.cancel") {
    model_->close_board_picker(id == "picker.ok");
  } else if (id.starts_with("load:")) {
    open_load(seat_of(5));
    return;
  } else if (id == "load.cancel") {
    g.set_load_open(false);
    return;
  } else if (id.starts_with("save:")) {
    open_save(seat_of(5));
    return;
  } else if (id == "save.cancel") {
    g.set_save_open(false);
    return;
  } else if (id == "config.copy_json") {
    window_.invoke_copy_to_clipboard(ss(model_->config_text()));
    status("Copied the setup (gs.spot/1 JSON) to the clipboard");
    return;
  } else if (id == "config.paste") {
    command("tree.paste_config");
    return;
  }
  refresh();
}

void TreeTabController::open_load(int seat) {
  load_seat_ = seat;
  model_->set_active_seat(seat);
  std::vector<TreeRangeNode> nodes;
  load_files_.clear();
  const std::function<void(const std::vector<gs::app::RangeEntry>&, int)> walk =
      [&](const std::vector<gs::app::RangeEntry>& entries, int depth) {
        for (const auto& e : entries) {
          TreeRangeNode n{};
          n.title = ss(e.title);
          n.depth = depth;
          n.folder = e.folder;
          nodes.push_back(n);
          load_files_.push_back(e.folder ? fs::path() : e.path);
          if (e.folder) walk(e.children, depth + 1);
        }
      };
  walk(gs::app::list_ranges(app_.model().library_root()), 0);
  pk::sync(*load_nodes_, nodes);
  auto& g = window_.global<TreeState>();
  const auto* s = model_->setup();
  g.set_load_title(ss("Load Range into " + (s ? s->seat_label(seat) : std::string(seat ? "IP" : "OOP"))));
  g.set_load_open(true);
}

void TreeTabController::open_save(int seat) {
  save_seat_ = seat;
  model_->set_active_seat(seat);
  auto& g = window_.global<TreeState>();
  const auto* s = model_->setup();
  g.set_save_title(ss("Save " + (s ? s->seat_label(seat) : std::string("the")) + " range"));
  g.set_save_name(ss(model_->proposed_range_name(seat)));
  g.set_save_message("");
  g.set_save_replace(false);
  save_confirm_name_.clear();
  g.set_save_open(true);
  g.set_save_rev(++save_rev_);
}

bool TreeTabController::command(std::string_view id) {
  if (!ws_ || !model_) return false;
  if (id == "file.save_range_as") {
    open_save(model_->active_seat());
    return true;
  }
  if (id.starts_with("file.range:")) {
    const auto& r = app_.ranges();
    const size_t i = size_t(std::atoi(std::string(id.substr(11)).c_str()));
    if (i >= r.size()) return true;
    std::string err;
    if (auto* s = model_->sheet()) {  // the sheet is open: the range goes into its text box
      const auto text = gs::app::load_range_file(r[i].file, &err);
      if (text) {
        s->set_text(*text);
        s->end_text();
        push_sheet();
      }
    } else if (model_->load_range(model_->active_seat(), r[i].file, &err)) {
      status("Loaded range “" + r[i].title + "” into " + (model_->active_seat() ? "IP" : "OOP"));
    }
    if (!err.empty()) status("Load Range: " + err);
    refresh();
    return true;
  }
  if ((id == "edit.undo" || id == "edit.redo") && model_->sheet()) {
    if (id == "edit.undo") model_->sheet()->undo();
    else model_->sheet()->redo();
    push_sheet();
    return true;
  }
  if (id == "edit.undo" || id == "edit.redo") {
    model_->end_edit();  // a typing burst ends before the document's undo
    return false;
  }
  if (id == "tree.build" && !model_->can_build()) {
    const std::string reason = model_->build_block_reason();
    status("Build: " + (reason.empty() ? std::string("fix the invalid fields first") : reason));
    event("tree-build-blocked");
    return true;
  }
  if (id == "tree.paste_config" && !ws_->browse_mode()) {
    const std::string text(window_.invoke_paste_from_clipboard());
    if (text.empty()) {
      status("Paste Config: the clipboard is empty");
      return true;
    }
    std::string msg;
    std::vector<std::string> notes;
    const bool ok = model_->paste_config(text, &msg, &notes);
    for (const auto& n : notes)
      if (host_.log) host_.log("[Paste Config] " + n);
    status("Paste Config: " + msg);
    event(std::string("tree-paste:") + (ok ? "ok" : "fail"));
    refresh();
    return true;
  }
  return false;
}

// ---------------------------------------------------------------------------------------------------------
// Model -> window
// ---------------------------------------------------------------------------------------------------------

void TreeTabController::refresh() {
  if (!ws_ || !model_) return;
  model_->sync();
  push();
  // Edits made here (not through Document::command) still move the title, Edit ▸ Undo and the job view.
  const auto& d = ws_->document();
  if (d.undo_stack().revision() != doc_rev_ || d.edited() != doc_edited_) {
    doc_rev_ = d.undo_stack().revision();
    doc_edited_ = d.edited();
    if (host_.changed) host_.changed();
    push_job();  // after the window's job view: Build still waits for valid fields
  }
}

void TreeTabController::tick() {
  if (!ws_ || !model_) return;
  model_->tick();
  push();
}

void TreeTabController::push() {
  if (!ws_ || !model_) return;
  push_job();  // every tick: the job moves on its own
  if (model_->revision() == pushed_) return;
  pushed_ = model_->revision();
  auto& g = window_.global<TreeState>();
  const auto* s = model_->setup();
  g.set_editable(!model_->read_only());
  g.set_oop_label(ss(s ? s->seat_label(0) : "OOP"));
  g.set_ip_label(ss(s ? s->seat_label(1) : "IP"));
  g.set_spr_text(ss(model_->spr_text()));
  push_fields();
  g.set_add_allin(model_->flag("opt.add_allin"));
  g.set_dont_3bet(model_->flag("opt.dont_3bet"));
  g.set_cap_limit(model_->flag("opt.cap_limit"));
  g.set_isomorphism(model_->flag("calc.isomorphism"));
  g.set_same_sizes(model_->flag("ui.same_sizes"));
  const std::string ff = model_->choice("opt.force_flop");
  g.set_force_flop(ff == "oop_bet" ? 1 : ff == "oop_check_ip_bet" ? 2 : 0);
  g.set_syntax(model_->choice("tree.syntax") == "engine" ? 1 : 0);
  g.set_backend(model_->choice("calc.backend") == "cpu" ? 1 : 0);
  std::vector<slint::SharedString> notes;
  for (const auto& n : model_->notes()) notes.push_back(ss(n));
  pk::sync(*notes_, notes);
  // Templates: the built-in setups, then the bundled examples and Library/Trees.
  templates_ = gs::app::setup_templates(app_.templates());
  std::vector<slint::SharedString> names;
  for (const auto& t : templates_) names.push_back(ss(t.builtin ? t.title : t.title + " (file)"));
  pk::sync(*templates_model_, names);
  push_previews();
  push_sheet();
  push_picker();
  push_estimate();
}

void TreeTabController::push_fields() {
  std::vector<TreeFieldData> rows;
  for (const auto& f : model_->fields()) {
    TreeFieldData d{};
    d.text = ss(f.text);
    d.rev = int(f.rev);
    d.state = int(f.check.state);
    d.message = ss(f.check.message);
    d.summary = ss(f.check.summary);
    d.tip = ss(f.check.tip);
    d.enabled = f.enabled;
    rows.push_back(d);
  }
  pk::sync(*fields_, rows);
  const std::string reason = model_->build_block_reason();
  window_.global<TreeState>().set_blocked_text(ss(reason.empty() ? "" : "Build blocked: " + reason));
}

void TreeTabController::push_previews() {
  const auto* s = model_->setup();
  const gs::app::CardMask board = s ? s->board_mask() : 0;
  auto& g = window_.global<TreeState>();
  for (int seat = 0; seat < 2; ++seat) {
    const auto& f = model_->field(seat == 0 ? "range.oop" : "range.ip");
    const std::string key = f.value + "\n" + std::to_string(board);
    if (key == preview_key_[seat]) continue;
    preview_key_[seat] = key;
    auto& feed = seat == 0 ? oop_grid_ : ip_grid_;
    feed.apply(parsed_weights(f.value), board);
    if (seat == 0)
      g.set_oop_grid(grid_data(feed));
    else
      g.set_ip_grid(grid_data(feed));
  }
  const auto b = s ? s->board() : std::vector<int32_t>{};
  board_.apply(b, 5, app_.settings().appearance.four_colour_deck);
}

void TreeTabController::menu_state(std::string_view id, MenuState& m) const {
  if (!ws_ || !model_) return;
  const gs::app::RangeSheet* s = model_->sheet();
  if (!s) return;
  if (id == "edit.undo") {
    m.enabled = s->can_undo();
    m.title = s->undo_title();
  } else if (id == "edit.redo") {
    m.enabled = s->can_redo();
    m.title = s->redo_title();
  }
}

void TreeTabController::push_sheet() {
  auto& g = window_.global<TreeState>();
  const gs::app::RangeSheet* s = model_->sheet();
  g.set_sheet_open(s != nullptr);
  // Edit ▸ Undo / Redo follow the sheet while it is open (menu_state), and the document again once it closes.
  const std::string menu_key = s ? s->undo_title() + "\n" + s->redo_title() : std::string();
  if (menu_key != sheet_menu_key_) {
    sheet_menu_key_ = menu_key;
    if (host_.menus) host_.menus();
  }
  if (!s) {
    sheet_was_open_ = false;
    return;
  }
  sheet_grid_.apply(s->weights(), s->board());
  g.set_sheet_grid(grid_data(sheet_grid_));
  g.set_sheet_title(ss(s->title()));
  g.set_sheet_brush(s->brush());
  g.set_sheet_brush_text(ss(NumberFormat::percent(s->brush(), 0)));
  g.set_sheet_can_undo(s->can_undo());
  g.set_sheet_can_redo(s->can_redo());
  const std::string ok_error = model_->sheet_error();  // OK refused (e.g. "empty range")
  const bool text_error = s->text_check().state == FieldState::kError;
  g.set_sheet_text_state(!text_error && !ok_error.empty() ? int(FieldState::kError) : int(s->text_check().state));
  g.set_sheet_message(ss(text_error ? s->text_check().message : !ok_error.empty() ? "OK: " + ok_error : s->caption()));
  // The box shows the formatted range after every grid edit (and when the sheet opens), never while typing.
  if (!sheet_was_open_ || s->text_revision() != sheet_seen_rev_) {
    sheet_was_open_ = true;
    sheet_seen_rev_ = s->text_revision();
    g.set_sheet_text(ss(s->text()));
    g.set_sheet_text_rev(++sheet_text_rev_);
  }
}

void TreeTabController::push_picker() {
  auto& g = window_.global<TreeState>();
  g.set_picker_open(model_->board_picker_open());
  if (!model_->board_picker_open()) return;
  picker_.apply(model_->picker_cards(), app_.settings().appearance.four_colour_deck);
  g.set_picker_text(ss(gs::app::format_board(model_->picked())));
  g.set_picker_ok(model_->picked().size() >= 3);
}

void TreeTabController::push_estimate() {
  auto& g = window_.global<TreeState>();
  const gs::app::EstimateView& e = model_->estimate();
  using St = gs::app::EstimateView::State;
  g.set_est_state(e.state == St::kNone ? 0 : e.state == St::kPending ? 1 : e.state == St::kOk ? 2 : e.state == St::kWarning ? 3 : 4);
  g.set_est_headline(ss(e.state == St::kNone ? "Estimating…" : e.state == St::kPending ? e.headline + " (updating…)" : e.headline));
  std::vector<TreeEstimateRow> rows;
  for (const auto& r : e.rows) {
    TreeEstimateRow x{};
    x.label = ss(r.label);
    x.value = ss(r.value);
    x.warn = r.warn;
    rows.push_back(x);
  }
  pk::sync(*est_rows_, rows);
  std::vector<slint::SharedString> w;
  for (const auto& s : e.warnings) w.push_back(ss(s));
  pk::sync(*est_warnings_, w);
}

void TreeTabController::push_job() {
  const gs::app::JobModel& job = ws_->job();
  const auto st = job.state();
  const int phase = phase_of(st);
  std::string t;
  switch (st) {
    case gs::api::JobState::kEmpty: t = "No tree yet: Build allocates the tree, then Go solves."; break;
    case gs::api::JobState::kBuilding: t = "Building the tree and allocating the solver…"; break;
    case gs::api::JobState::kReady:
      t = job.progress().backend == "cpu" && model_->choice("calc.backend") == "hybrid"
              ? "Ready (using cpu: hybrid unavailable): Go starts solving."
              : "Ready: Go starts solving.";
      break;
    case gs::api::JobState::kRunning: t = "Solving: Stop pauses at the next iteration boundary."; break;
    case gs::api::JobState::kStopping: t = "Stopping at the next iteration boundary…"; break;
    case gs::api::JobState::kStopped: t = "Stopped: Go resumes; the strategies are browsable."; break;
    case gs::api::JobState::kFinished: t = "Finished: the target was reached."; break;
    case gs::api::JobState::kFailed:
      t = "Failed: " + job.progress().error.message +
          (job.progress().error.code == gs::api::Code::kOutOfMemory
               ? " — close other windows or reduce bet sizes."
               : "");
      break;
    default: break;
  }
  if (job.stale()) t += " The setup changed since the build: Rebuild to apply it.";
  const bool can_build = ws_->can("tree.build") && model_->can_build();
  if (have_job_pushed_ && phase == last_job_phase_ && t == last_job_text_ && can_build == last_can_build_) return;
  have_job_pushed_ = true;
  last_job_phase_ = phase;
  last_job_text_ = t;
  last_can_build_ = can_build;
  auto& g = window_.global<TreeState>();
  g.set_job_phase(phase);
  g.set_job_phase_text(ss(t));
  // Build waits for valid fields (the window's own can-build follows the Workspace).
  window_.set_can_build(can_build);
}

}  // namespace isolver
