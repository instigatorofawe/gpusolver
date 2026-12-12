#include "preflop_tree_editor_controller.hpp"

#include <string_view>
#include <vector>

#include "app.hpp"
#include "component_adapters.hpp"

namespace isolver {

namespace {

slint::SharedString ss(const std::string& s) { return slint::SharedString(std::string_view(s)); }

}  // namespace

PreflopTreeEditorController::PreflopTreeEditorController(App& app, gs::app::Workspace& ws, Host host)
    : app_(app),
      ws_(&ws),
      host_(std::move(host)),
      model_([](gs::app::UiTask t) { slint::invoke_from_event_loop(std::move(t)); }),
      seats_(std::make_shared<slint::VectorModel<PreflopSeatChip>>()),
      rows_(std::make_shared<slint::VectorModel<PfRowData>>()),
      chips_(std::make_shared<slint::VectorModel<PfRowData>>()),
      below_(std::make_shared<slint::VectorModel<PfRowData>>()),
      chip_rows_(std::make_shared<slint::VectorModel<int>>()),
      spots_(std::make_shared<slint::VectorModel<PreflopSpotRow>>()),
      terms_(std::make_shared<slint::VectorModel<PfTermData>>()),
      anchors_(std::make_shared<slint::VectorModel<slint::SharedString>>()),
      edits_(std::make_shared<slint::VectorModel<PfEditData>>()) {
  model_.on_changed = [this] { push(); };
}

PreflopTreeEditorController::~PreflopTreeEditorController() {
  *alive_ = false;
  model_.on_changed = nullptr;
  unbind_window();
  if (win_) {  // drop the handle from the event loop (gui_contracts.md §3.3)
    (*win_)->hide();
    auto w = std::move(*win_);
    win_.reset();
    slint::invoke_from_event_loop([w = std::move(w)] {});
  }
}

void PreflopTreeEditorController::detach() {
  *alive_ = false;
  pending_apply_ = false;
  model_.on_changed = nullptr;
  ws_ = nullptr;
  unbind_window();
  hide();
}

void PreflopTreeEditorController::apply_settings() {
  if (!win_) return;
  app_.push_theme_to_window(**win_, app_.settings());
  push();
}

void PreflopTreeEditorController::ensure_window() {
  if (win_) return;
  win_ = PreflopTreeEditorWindow::create();
  std::weak_ptr<bool> alive = alive_;
  app_.attach_preflop_tree_editor_menus(**win_, [this, alive] {
    if (alive.lock()) request_cancel();
  });
  bind_window();
}

void PreflopTreeEditorController::unbind_window() {
  if (!win_) return;
  auto& w = **win_;
  w.global<AppMenu>().on_command([](slint::SharedString) {});
  w.window().on_close_requested([] { return slint::CloseRequestResponse::HideWindow; });
  w.on_chip_clicked([](int) {});
  w.on_row_toggled([](int) {});
  w.on_back([] {});
  w.on_root_clicked([] {});
  w.on_spots_toggled([] {});
  w.on_spot_chosen([](int) {});
  w.on_scope_changed([](int) {});
  w.on_term_toggled([](int) {});
  w.on_anchor_changed([](int) {});
  w.on_size_edited([](slint::SharedString) {});
  w.on_add_size([](slint::SharedString) {});
  w.on_reset_spot([] {});
  w.on_turn_on_limps([] {});
  w.on_filter_changed([](int) {});
  w.on_edit_clicked([](int) {});
  w.on_delete_edit([](int) {});
  w.on_reanchor([](int, int) {});
  w.on_remove_edit([](int) {});
  w.on_undo([] {});
  w.on_redo([] {});
  w.on_clear_all([] {});
  w.on_revert([] {});
  w.on_cancel([] {});
  w.on_apply([] {});
}

void PreflopTreeEditorController::bind_window() {
  auto& w = **win_;
  w.set_seats(seats_);
  w.set_rows(rows_);
  w.set_chips(chips_);
  w.set_chip_rows(chip_rows_);
  w.set_below_rows(below_);
  w.set_spots(spots_);
  w.set_terms(terms_);
  w.set_anchors(anchors_);
  w.set_edit_rows(edits_);
  w.window().on_close_requested([this] {
    if (model_.dirty() && !model_.read_only()) {
      request_cancel();
      return slint::CloseRequestResponse::KeepWindowShown;
    }
    visible_ = false;
    event("pf-tree-editor:close");
    return slint::CloseRequestResponse::HideWindow;
  });
  w.on_chip_clicked([this](int i) {
    if (i >= 0 && model_.take_action(size_t(i))) event("pf-tree-editor:step:" + model_.rows()[size_t(i)].token);
  });
  w.on_row_toggled([this](int i) {
    if (i < 0) return;
    const std::string token = size_t(i) < model_.rows().size() ? model_.rows()[size_t(i)].token : "";
    if (model_.toggle_action(size_t(i))) event("pf-tree-editor:toggle:" + token);
  });
  w.on_back([this] { model_.back(); });
  w.on_root_clicked([this] { model_.root(); });
  w.on_spots_toggled([this] {
    spots_open_ = !spots_open_;
    if (spots_open_) model_.request_spots();
    push();
  });
  w.on_spot_chosen([this](int i) {
    if (i < 0 || size_t(i) >= spot_index_.size() || spot_index_[size_t(i)] < 0) return;
    spots_open_ = false;
    model_.choose_spot(size_t(spot_index_[size_t(i)]));
    push();
  });
  w.on_scope_changed([this](int s) {
    model_.set_scope(s == 2 ? gs::app::PfEditScope::kSimilar
                     : s == 1 ? gs::app::PfEditScope::kInLine
                              : gs::app::PfEditScope::kThisSpot);
  });
  w.on_term_toggled([this](int i) {
    if (i >= 0 && size_t(i) < model_.terms().size()) model_.set_term(size_t(i), !model_.terms()[size_t(i)].on);
  });
  w.on_anchor_changed([this](int i) {
    if (i >= 0) model_.set_anchor(size_t(i));
  });
  w.on_size_edited([this](slint::SharedString t) { model_.preview_size(std::string(t)); });
  w.on_add_size([this](slint::SharedString t) {
    clear_size_ = true;
    if (model_.add_size(std::string(t))) {
      event("pf-tree-editor:add-size:" + std::string(t));
    } else {
      clear_size_ = false;
      model_.preview_size(std::string(t));  // says why
    }
  });
  w.on_reset_spot([this] { model_.reset_spot(); });
  w.on_turn_on_limps([this] {
    if (model_.turn_on_open_limps()) event("pf-tree-editor:open-limps");
  });
  w.on_filter_changed([this](int f) {
    filter_ = f == 1   ? gs::app::PfEditFilter::kThisSpot
              : f == 2 ? gs::app::PfEditFilter::kPatterns
              : f == 3 ? gs::app::PfEditFilter::kStale
                       : gs::app::PfEditFilter::kAll;
    push_edits();
  });
  w.on_edit_clicked([this](int index) {
    for (const auto& e : model_.edit_rows())
      if (e.index == index && !e.path.empty()) {
        model_.navigate(e.path);
        event("pf-tree-editor:jump:" + std::to_string(index));
      }
  });
  w.on_delete_edit([this](int index) {
    if (index >= 0 && model_.delete_edit(size_t(index))) event("pf-tree-editor:delete:" + std::to_string(index));
  });
  w.on_reanchor([this](int index, int c) {
    if (index >= 0 && c >= 0 && model_.reanchor(size_t(index), size_t(c)))
      event("pf-tree-editor:reanchor:" + std::to_string(index));
  });
  w.on_remove_edit([this](int index) {
    if (index >= 0 && model_.remove_edits({size_t(index)})) event("pf-tree-editor:remove:" + std::to_string(index));
  });
  w.on_undo([this] { model_.undo(); });
  w.on_redo([this] { model_.redo(); });
  w.on_clear_all([this] { model_.clear_all(); });
  w.on_revert([this] { model_.revert(); });
  w.on_cancel([this] { request_cancel(); });
  w.on_apply([this] { commit(); });
}

void PreflopTreeEditorController::show(const std::string& at) {
  if (!ws_) return;
  ensure_window();
  auto& w = **win_;
  app_.push_theme_to_window(w, app_.settings());
  const auto& doc = ws_->document().doc();
  const bool read_only = ws_->browse_mode();
  if (!visible_ || model_.read_only() != read_only) {
    // Opening: the document's edits are the draft; the node asked for, else the one last shown.
    const std::string node = !at.empty() ? at : visible_ ? model_.path() : "-";
    filter_ = gs::app::PfEditFilter::kAll;
    w.set_edit_filter(0);
    w.set_scope(0);
    w.set_add_size_text(ss(""));
    spots_open_ = false;
    synced_spot_rev_ = ws_->document().spot_revision();
    model_.open(doc.spot_json, read_only, node);
  } else if (!at.empty()) {
    model_.navigate(at);
  }
  visible_ = true;
  push();
  w.show();
  w.invoke_focus_window();
  event("pf-tree-editor:open");
}

void PreflopTreeEditorController::hide() {
  pending_apply_ = false;
  visible_ = false;
  if (win_) (*win_)->hide();
}

void PreflopTreeEditorController::sync_from_document_if_clean() {
  if (!visible_ || !ws_ || model_.dirty()) return;
  const size_t rev = ws_->document().spot_revision();
  if (rev == synced_spot_rev_) return;
  synced_spot_rev_ = rev;
  model_.refresh_base(ws_->document().doc().spot_json);
}

void PreflopTreeEditorController::request_cancel() {
  pending_apply_ = false;
  if (!model_.dirty() || model_.read_only()) {
    event("pf-tree-editor:cancel");
    hide();
    return;
  }
  ConfirmSpec spec;
  spec.title = "Preflop Tree Editor";
  spec.message = "Discard the tree edits you have not applied?";
  spec.detail = "Apply writes them to the spot; Discard closes the editor without them.";
  spec.accept = "";
  spec.destructive = "Discard";
  spec.cancel = "Keep Editing";
  std::weak_ptr<bool> alive = alive_;
  app_.confirm(spec, [this, alive](DialogChoice c) {
    if (alive.expired() || c != DialogChoice::kDestructive) return;
    event("pf-tree-editor:cancel");
    hide();
  });
}

void PreflopTreeEditorController::commit() {
  if (!ws_ || !model_.can_apply()) return;
  const std::string live = ws_->document().doc().spot_json;
  if (!model_.base_matches(live)) {
    // The setup tab changed the rules while the window was open: the staged edits are validated against the
    // document's spot first (they may have gone stale there), then applied.
    pending_apply_ = true;
    std::weak_ptr<bool> alive = alive_;
    model_.refresh_base(live, [this, alive](bool ok) {
      if (alive.expired() || !pending_apply_ || !ws_ || !visible_) return;
      pending_apply_ = false;
      if (!ok || !model_.can_apply()) {
        event("pf-tree-editor:apply-conflict");
        if (host_.status) host_.status("The setup changed: check the tree edits, then Apply");
        return;
      }
      commit();
    });
    return;
  }
  pending_apply_ = false;
  const std::string next = model_.applied_spot_json();
  const std::string summary = model_.applied_summary();
  ws_->document().update("Edit Preflop Tree", [&](gs::app::SpotDocument& d) { d.spot_json = next; });
  synced_spot_rev_ = ws_->document().spot_revision();
  hide();
  if (host_.applied) host_.applied();
  if (host_.status) host_.status("Tree edits applied (" + summary + ")");
  event("pf-tree-editor:apply");
}

void PreflopTreeEditorController::ask_question() {
  if (asking_ || !model_.question()) return;
  const gs::app::PfQuestion q = *model_.question();
  asking_ = true;
  ConfirmSpec spec;
  spec.title = "Delete Tree Edit";
  spec.message = q.message;
  spec.detail = q.detail;
  spec.accept = q.accept;
  spec.destructive = q.destructive;
  spec.cancel = "Cancel";
  std::weak_ptr<bool> alive = alive_;
  app_.confirm(spec, [this, alive](DialogChoice c) {
    if (alive.expired()) return;
    asking_ = false;
    model_.answer(c == DialogChoice::kAccept ? 0 : c == DialogChoice::kDestructive ? 2 : 1);
  });
}

void PreflopTreeEditorController::push() {
  if (!win_) return;
  auto& w = **win_;
  if (clear_size_ && !model_.busy()) {
    if (model_.error_text().empty()) w.set_add_size_text(ss(""));
    clear_size_ = false;
  }
  w.set_spot_title(ss(ws_ ? ws_->document().display_name() : std::string()));
  w.set_node_title(ss(model_.node_title()));
  w.set_stats_text(ss(model_.stats_text()));
  w.set_node_kind_text(ss(model_.node_kind_text()));
  w.set_busy(model_.busy());
  w.set_read_only(model_.read_only());
  w.set_dirty(model_.dirty());
  w.set_can_apply(model_.can_apply());
  w.set_can_undo(model_.can_undo());
  w.set_can_redo(model_.can_redo());
  w.set_can_back(model_.path() != "-");
  w.set_error_text(ss(model_.error_text()));
  w.set_status_text(ss(model_.status_text()));
  w.set_size_preview(ss(model_.size_preview()));
  w.set_size_preview_error(model_.size_preview_error());

  std::vector<PreflopSeatChip> seats;
  for (const auto& c : model_.seats())
    seats.push_back(PreflopSeatChip{ss(c.position), ss(c.stack), ss(c.action), int(c.state), false, ss(c.tip), false});
  pk::sync(*seats_, seats);

  bool reset = false;
  std::vector<PfRowData> rows;
  for (const auto& r : model_.rows()) {
    PfRowData d{};
    d.token = ss(r.token);
    d.label = ss(r.label);
    d.pot_text = ss(r.pot_text);
    d.source = ss(r.source);
    d.note = ss(r.note);
    d.below = ss(r.below);
    d.tail = ss(r.tail);
    d.offered = r.offered;
    d.struck = r.struck;
    d.edited = r.edited;
    d.changed = r.changed;
    d.enabled = r.enabled && !model_.read_only();
    d.steppable = r.steppable;
    d.disabled_row = r.disabled_row;
    d.offer_limps = r.offer_open_limps && !model_.read_only();
    rows.push_back(std::move(d));
  }
  for (const auto& e : model_.edit_rows())
    if (e.here && e.kind != 3) reset = true;
  pk::sync(*rows_, rows);
  std::vector<PfRowData> chips, below;
  std::vector<int> chip_rows;
  for (size_t i = 0; i < rows.size(); ++i) {
    if (rows[i].offered) {
      chips.push_back(rows[i]);
      chip_rows.push_back(int(i));
    }
    if (!rows[i].disabled_row) below.push_back(rows[i]);
  }
  pk::sync(*chips_, chips);
  pk::sync(*chip_rows_, chip_rows);
  pk::sync(*below_, below);
  w.set_can_reset(reset);

  // Scope.
  w.set_scope(int(model_.scope()));
  std::vector<PfTermData> terms;
  for (const auto& t : model_.terms()) terms.push_back(PfTermData{ss(t.label), t.on});
  pk::sync(*terms_, terms);
  std::vector<slint::SharedString> anchors;
  for (const auto& a : model_.anchors()) anchors.push_back(ss(a.label));
  pk::sync(*anchors_, anchors);
  w.set_anchor(int(model_.anchor()));
  w.set_scope_text(ss(model_.scope_text()));

  // Spots ▾ (headers interleaved; spot_index_ maps a shown row to the model's entry).
  w.set_spots_open(spots_open_);
  // An open list follows the draft: a staged edit, undo or redo asks again (one walk at a time).
  if (spots_open_ && !model_.spots_ready() && !model_.spots_busy()) model_.request_spots();
  if (spots_open_) {
    std::vector<PreflopSpotRow> srows;
    spot_index_.clear();
    std::string group;
    const auto& list = model_.spots();
    for (size_t i = 0; i < list.size(); ++i) {
      if (list[i].group != group) {
        group = list[i].group;
        srows.push_back(PreflopSpotRow{ss(group), true, false});
        spot_index_.push_back(-1);
      }
      srows.push_back(PreflopSpotRow{ss(list[i].title), false, list[i].path == model_.path()});
      spot_index_.push_back(int(i));
    }
    pk::sync(*spots_, srows);
    w.set_spots_status(ss(!model_.spots_ready() ? "Finding spots…" : list.empty() ? "No spots found" : ""));
  }
  push_edits();
  if (model_.question() && !asking_) ask_question();
}

void PreflopTreeEditorController::push_edits() {
  if (!win_) return;
  auto& w = **win_;
  int here = 0, patterns = 0;
  for (const auto& e : model_.edit_rows()) {
    here += e.here ? 1 : 0;
    patterns += e.kind == 3 ? 1 : 0;
  }
  w.set_total_count(int(model_.edit_rows().size()));
  w.set_here_count(here);
  w.set_pattern_count(patterns);
  w.set_stale_count(model_.stale_count());
  if (filter_ == gs::app::PfEditFilter::kStale && model_.stale_count() == 0) {
    filter_ = gs::app::PfEditFilter::kAll;
    w.set_edit_filter(0);
  }
  std::vector<PfEditData> rows;
  for (const auto& e : model_.filtered_edits(filter_)) {
    PfEditData d{};
    d.index = e.index;
    d.badge = ss(e.badge);
    d.kind = e.kind;
    d.scope = ss(e.scope);
    d.title = ss(e.title);
    d.summary = ss(e.summary);
    d.status = ss(e.status);
    d.message = ss(e.message);
    d.stale = e.stale;
    d.error = e.error;
    d.here = e.here;
    d.can_jump = !e.path.empty();
    std::vector<slint::SharedString> cands;
    for (const auto& c : e.candidates) cands.push_back(ss(c.label));
    d.candidates = std::make_shared<slint::VectorModel<slint::SharedString>>(cands);
    d.preselect = e.preselect;
    rows.push_back(std::move(d));
  }
  // Rows carry a model of candidates (compared by identity): replace the list only when its text changed.
  std::string key;
  for (const auto& e : model_.filtered_edits(filter_)) {
    key += std::to_string(e.index) + e.badge + e.scope + e.title + e.summary + e.status + e.message +
           (e.stale ? "s" : "") + (e.here ? "h" : "") + (e.path.empty() ? "" : "j") + std::to_string(e.preselect);
    for (const auto& c : e.candidates) key += "|" + c.label;
    key += "\n";
  }
  const bool same = key == edits_key_;
  edits_key_ = key;
  if (!same) pk::sync(*edits_, rows);
}

}  // namespace isolver
