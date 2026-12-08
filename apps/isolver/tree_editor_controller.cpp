#include "tree_editor_controller.hpp"

#include <string_view>
#include <vector>

#include "app.hpp"

namespace isolver {

namespace {

slint::SharedString ss(const std::string& s) { return slint::SharedString(std::string_view(s)); }

std::string badge_for(gs::app::TreeEditKind k) {
  switch (k) {
    case gs::app::TreeEditKind::kAdd: return "Add";
    case gs::app::TreeEditKind::kRemove: return "Remove";
    case gs::app::TreeEditKind::kReplace: return "Replace";
    case gs::app::TreeEditKind::kCap: return "Cap";
  }
  return "Edit";
}

}  // namespace

TreeEditorController::TreeEditorController(App& app, gs::app::Workspace& ws, std::function<void()> on_applied,
                                           std::function<void(const std::string&)> on_status,
                                           std::function<void(const std::string&)> on_event)
    : app_(app),
      ws_(&ws),
      on_applied_(std::move(on_applied)),
      on_status_(std::move(on_status)),
      on_event_(std::move(on_event)),
      model_([](gs::app::UiTask t) { slint::invoke_from_event_loop(std::move(t)); }, app_.settings()),
      prov_rows_(std::make_shared<slint::VectorModel<TreeProvenanceRowData>>()),
      edit_rows_(std::make_shared<slint::VectorModel<TreeEditRowData>>()),
      seat_options_(std::make_shared<slint::VectorModel<slint::SharedString>>()) {
  model_.on_changed = [this] { apply(); };
}

TreeEditorController::~TreeEditorController() {
  *alive_ = false;
  pending_apply_ = false;
  model_.on_changed = nullptr;
  unbind_window();
  // Defer dropping the ComponentHandle via the event loop (gui_contracts.md §3.3 / Slint 1.19.1 timer safety).
  if (win_) {
    (*win_)->hide();
    auto w = std::move(*win_);
    win_.reset();
    slint::invoke_from_event_loop([w = std::move(w)] {});
  }
}

void TreeEditorController::detach() {
  *alive_ = false;
  pending_apply_ = false;
  model_.on_changed = nullptr;
  ws_ = nullptr;
  unbind_window();
  hide();
}

void TreeEditorController::apply_settings() {
  model_.set_settings(app_.settings());
  if (win_) {
    app_.push_theme_to_window(**win_, app_.settings());
    apply();
  }
}

void TreeEditorController::ensure_window() {
  if (win_) return;
  win_ = TreeEditorWindow::create();
  std::weak_ptr<bool> alive = alive_;
  app_.attach_tree_editor_menus(**win_, [this, alive] {
    if (alive.lock()) hide();
  });
  bind_window();
}

void TreeEditorController::unbind_window() {
  if (!win_) return;
  auto& w = **win_;
  w.global<AppMenu>().on_command([](slint::SharedString) {});
  w.window().on_close_requested([] { return slint::CloseRequestResponse::HideWindow; });
  w.on_action_clicked([](int, int) {});
  w.on_chance_clicked([](int) {});
  w.on_box_clicked([](int) {});
  w.on_refresh_requested([] {});
  w.on_add_size_requested([](slint::SharedString) {});
  w.on_remove_selected_requested([] {});
  w.on_replace_sizes_requested([](slint::SharedString, slint::SharedString, int, int) {});
  w.on_raise_cap_requested([](slint::SharedString) {});
  w.on_filter_changed([](int) {});
  w.on_edit_row_clicked([](int) {});
  w.on_delete_edit_requested([](int) {});
  w.on_clear_all_requested([] {});
  w.on_revert_requested([] {});
  w.on_apply_requested([] {});
  w.on_cancel_requested([] {});
}

void TreeEditorController::bind_window() {
  if (!win_) return;
  auto& w = **win_;
  w.set_line_boxes(line_.boxes);
  w.set_provenance_rows(prov_rows_);
  w.set_edit_rows(edit_rows_);
  w.set_seat_filter_options(seat_options_);

  w.window().on_close_requested([this] {
    pending_apply_ = false;
    if (model_.dirty() && !model_.read_only()) {  // unapplied edits: ask before they go
      request_cancel();
      return slint::CloseRequestResponse::KeepWindowShown;
    }
    visible_ = false;
    if (on_event_) on_event_("tree-editor:close");
    return slint::CloseRequestResponse::HideWindow;
  });

  w.on_action_clicked([this](int box, int action) {
    pending_apply_ = false;
    if (box >= 0) {
      model_.take_action(size_t(box), action);
      if (on_event_) on_event_("tree-editor:action:" + std::to_string(box) + ":" + std::to_string(action));
    }
  });
  w.on_chance_clicked([this](int box) {
    pending_apply_ = false;
    if (box >= 0) {
      model_.click_chance(size_t(box));
      if (on_event_) on_event_("tree-editor:chance:" + std::to_string(box));
    }
  });
  w.on_box_clicked([this](int box) {
    pending_apply_ = false;
    if (box >= 0) {
      model_.select_box(size_t(box));
      if (on_event_) on_event_("tree-editor:box:" + std::to_string(box));
    }
  });
  w.on_refresh_requested([this] {
    pending_apply_ = false;
    refresh_from_document();
    if (on_event_) on_event_("tree-editor:refresh");
  });
  w.on_add_size_requested([this](slint::SharedString text) {
    pending_apply_ = false;
    clear_add_on_next_ok_ = true;
    if (model_.add_size(std::string(text))) {
      if (on_event_) on_event_("tree-editor:add-size");
    } else {
      clear_add_on_next_ok_ = false;
    }
  });
  w.on_remove_selected_requested([this] {
    pending_apply_ = false;
    if (model_.remove_selected_action()) {
      if (on_event_) on_event_("tree-editor:remove-selected");
    }
  });
  w.on_replace_sizes_requested([this](slint::SharedString bet, slint::SharedString raise, int scope_idx, int seat_idx) {
    pending_apply_ = false;
    const bool node_scope = (scope_idx == 1);
    std::string seat_id;
    if (!node_scope && seat_idx > 0 && size_t(seat_idx - 1) < model_.seats().size())
      seat_id = model_.seats()[size_t(seat_idx - 1)].id;
    clear_replace_on_next_ok_ = true;
    if (model_.replace_sizes(std::string(bet), std::string(raise), node_scope, seat_id)) {
      if (on_event_) on_event_("tree-editor:replace-sizes");
    } else {
      clear_replace_on_next_ok_ = false;
    }
  });
  w.on_raise_cap_requested([this](slint::SharedString cap_text) {
    pending_apply_ = false;
    clear_cap_on_next_ok_ = true;
    if (model_.set_raise_cap_text(std::string(cap_text))) {
      if (on_event_) on_event_("tree-editor:raise-cap");
    } else {
      clear_cap_on_next_ok_ = false;
    }
  });
  w.on_filter_changed([this](int idx) {
    filter_ = idx == 1 ? gs::app::TreeEditFilter::kAdded
            : idx == 2 ? gs::app::TreeEditFilter::kRemoved
            : idx == 3 ? gs::app::TreeEditFilter::kOther
                       : gs::app::TreeEditFilter::kAll;
    apply_edit_rows();
  });
  w.on_edit_row_clicked([this](int edit_idx) {
    pending_apply_ = false;
    if (edit_idx >= 0 && size_t(edit_idx) < model_.edit_entries().size()) {
      model_.navigate_to(model_.edit_entries()[size_t(edit_idx)].at);
      if (on_event_) on_event_("tree-editor:jump:" + std::to_string(edit_idx));
    }
  });
  w.on_delete_edit_requested([this](int edit_idx) {
    pending_apply_ = false;
    if (edit_idx >= 0 && model_.delete_edit(size_t(edit_idx))) {
      if (on_event_) on_event_("tree-editor:delete:" + std::to_string(edit_idx));
    }
  });
  w.on_clear_all_requested([this] {
    pending_apply_ = false;
    if (model_.clear_all_edits()) {
      if (on_event_) on_event_("tree-editor:clear-all");
    }
  });
  w.on_revert_requested([this] {
    pending_apply_ = false;
    if (model_.revert()) {
      if (on_event_) on_event_("tree-editor:revert");
    }
  });
  w.on_apply_requested([this] { commit_and_close(); });
  w.on_cancel_requested([this] { request_cancel(); });
}

void TreeEditorController::request_cancel() {
  pending_apply_ = false;
  if (!model_.dirty() || model_.read_only()) {
    if (on_event_) on_event_("tree-editor:cancel");
    hide();
    return;
  }
  // Cancel, Escape and closing the window would otherwise drop every staged edit (the next open starts from
  // the document's edits).
  ConfirmSpec spec;
  spec.message = "Discard the tree edits you have not applied?";
  spec.detail = "Apply adds them to the spot; Discard closes the Tree Editor without them.";
  spec.accept = "";
  spec.destructive = "Discard";
  spec.cancel = "Keep Editing";
  std::weak_ptr<bool> alive = alive_;
  app_.confirm(spec, [this, alive](DialogChoice c) {
    if (alive.expired() || c != DialogChoice::kDestructive) return;
    if (on_event_) on_event_("tree-editor:cancel");
    hide();
  });
}

void TreeEditorController::show() {
  if (!ws_) return;
  ensure_window();
  auto& w = **win_;
  app_.push_theme_to_window(w, app_.settings());

  const auto& doc = ws_->document().doc();
  const auto opts = ws_->build_options();
  pending_apply_ = false;
  if (!visible_) {
    filter_ = gs::app::TreeEditFilter::kAll;
    w.set_edit_filter(0);
    w.set_add_size_text(ss(""));
    w.set_replace_bet_text(ss(""));
    w.set_replace_raise_text(ss(""));
    w.set_raise_cap_text(ss(""));
    w.set_replace_scope_index(0);
    w.set_replace_seat_index(0);
    clear_add_on_next_ok_ = clear_replace_on_next_ok_ = clear_cap_on_next_ok_ = false;
    synced_spot_rev_ = ws_->document().spot_revision();
    model_.open(doc.spot_json, opts, ws_->browse_mode());
  } else if (!model_.dirty()) {
    synced_spot_rev_ = ws_->document().spot_revision();
    model_.refresh_base(doc.spot_json, opts);
  }
  visible_ = true;
  apply();
  w.show();
  w.invoke_focus_window();
  if (on_event_) on_event_("tree-editor:open");
}

void TreeEditorController::hide() {
  pending_apply_ = false;
  visible_ = false;
  if (win_) (*win_)->hide();
}

void TreeEditorController::refresh_from_document() {
  if (!ws_) return;
  const auto& doc = ws_->document().doc();
  synced_spot_rev_ = ws_->document().spot_revision();
  model_.refresh_base(doc.spot_json, ws_->build_options());
}

void TreeEditorController::sync_from_document_if_clean() {
  // Not skipped while busy: refresh_base supersedes the work in flight (epoch), and a document change that
  // arrives meanwhile would otherwise never reach the preview.
  if (!visible_ || !ws_ || model_.dirty()) return;
  const size_t rev = ws_->document().spot_revision();
  if (rev == synced_spot_rev_) return;
  synced_spot_rev_ = rev;
  model_.refresh_base(ws_->document().doc().spot_json, ws_->build_options());
}

void TreeEditorController::commit_and_close() {
  if (!ws_ || !model_.can_apply()) return;
  const std::string live_spot = ws_->document().doc().spot_json;
  if (!model_.base_spot_matches(live_spot)) {
    // Tab 1 changed while the non-modal editor was open: rebase draft edits onto live_spot and validate
    // before committing so concurrent Tab 1 edits are never overwritten or combined into an invalid spot.
    pending_apply_ = true;
    std::weak_ptr<bool> alive = alive_;
    model_.refresh_base(live_spot, ws_->build_options(), [this, alive](bool ok) {
      if (alive.expired() || !pending_apply_ || !ws_ || !visible_) return;
      pending_apply_ = false;
      if (!ok) {
        if (on_event_) on_event_("tree-editor:apply-conflict");
        return;
      }
      commit_and_close();
    });
    return;
  }

  pending_apply_ = false;
  const std::string next_spot = model_.spot_json();
  const std::string summary = model_.extra_lines_summary();
  ws_->document().update("Edit Tree Lines", [&](gs::app::SpotDocument& d) { d.spot_json = next_spot; });
  synced_spot_rev_ = ws_->document().spot_revision();
  hide();
  if (on_applied_) on_applied_();
  if (on_status_) on_status_("Applied tree edits (" + summary + ")");
  if (on_event_) on_event_("tree-editor:apply");
}

void TreeEditorController::apply() {
  if (!win_) return;
  auto& w = **win_;

  if (!model_.busy() && model_.error_text().empty()) {
    if (clear_add_on_next_ok_) {
      w.set_add_size_text(ss(""));
      clear_add_on_next_ok_ = false;
    }
    if (clear_replace_on_next_ok_) {
      w.set_replace_bet_text(ss(""));
      w.set_replace_raise_text(ss(""));
      clear_replace_on_next_ok_ = false;
    }
    if (clear_cap_on_next_ok_) {
      w.set_raise_cap_text(ss(""));
      clear_cap_on_next_ok_ = false;
    }
  } else if (!model_.busy() && !model_.error_text().empty()) {
    clear_add_on_next_ok_ = clear_replace_on_next_ok_ = clear_cap_on_next_ok_ = false;
  }

  const std::string title = ws_ ? ws_->document().display_name() : std::string();
  w.set_spot_title(ss(title));
  w.set_current_path_text(ss(gs::app::format_template_path(model_.current_path())));
  w.set_node_summary_text(ss(model_.current_node_summary()));
  w.set_stats_summary_text(ss(model_.stats_summary_text()));
  w.set_extra_lines_text(ss(model_.extra_lines_summary()));
  w.set_busy(model_.busy());
  w.set_read_only(model_.read_only());
  w.set_dirty(model_.dirty());
  w.set_can_apply(model_.can_apply());
  w.set_error_text(ss(model_.error_text()));
  w.set_status_text(ss(model_.status_text()));

  line_.apply(model_.line_boxes(), app_.settings().appearance.four_colour_deck);

  // Selected action & E8b provenance
  const auto& sel = model_.selected_action();
  w.set_has_selected_action(sel.has_action);
  if (sel.has_action) {
    w.set_selected_action_headline(ss("Selected line: " + sel.label + " at " +
                                      gs::app::format_template_path(sel.parent_path)));
    w.set_provenance_summary(ss(sel.provenance_summary));
  } else {
    w.set_selected_action_headline(ss("Root selected"));
    w.set_provenance_summary(ss("Select a bet, raise, or all-in chip above to inspect its size sources or remove it."));
  }
  w.set_can_remove_selected(model_.can_remove_selected());
  w.set_remove_button_text(ss(sel.removable ? ("Remove " + sel.token) : std::string("Remove Line")));

  std::vector<TreeProvenanceRowData> prows;
  prows.reserve(sel.provenance_entries.size());
  for (const auto& pe : sel.provenance_entries) {
    TreeProvenanceRowData r{};
    r.label = ss(pe.source_label);
    r.expr = ss(pe.expr);
    r.detail = ss(pe.detail);
    prows.push_back(std::move(r));
  }
  pk::sync(*prov_rows_, prows);

  // Node edit controls
  w.set_can_add_size(model_.can_add_size());
  w.set_can_replace_sizes(model_.can_replace_sizes());
  w.set_can_raise_cap(model_.can_raise_cap());
  w.set_add_size_placeholder(ss(model_.current_is_facing() ? "e.g. 3x, 75, a" : "e.g. 50, 120c, e, a"));

  std::vector<slint::SharedString> seats;
  seats.push_back(ss("All seats"));
  for (const auto& s : model_.seats()) {
    const std::string lbl = (!s.role.empty() && !s.id.empty() && s.role != s.id)
                                ? (s.role + " (" + s.id + ")")
                                : (!s.id.empty() ? s.id : s.role);
    seats.push_back(ss(lbl));
  }
  pk::sync(*seat_options_, seats);

  apply_edit_rows();
}

void TreeEditorController::apply_edit_rows() {
  if (!win_) return;
  auto& w = **win_;
  int added = 0, removed = 0, other = 0;
  for (const auto& e : model_.edit_entries()) {
    if (e.kind == gs::app::TreeEditKind::kAdd) ++added;
    else if (e.kind == gs::app::TreeEditKind::kRemove) ++removed;
    else ++other;
  }
  w.set_total_edit_count(int(model_.edit_entries().size()));
  w.set_added_edit_count(added);
  w.set_removed_edit_count(removed);
  w.set_other_edit_count(other);

  if (filter_ == gs::app::TreeEditFilter::kOther && other == 0) {
    filter_ = gs::app::TreeEditFilter::kAll;
    w.set_edit_filter(0);
  }

  std::vector<TreeEditRowData> rows;
  for (const auto& e : model_.filtered_edits(filter_)) {
    TreeEditRowData r{};
    r.edit_index = e.index;
    r.kind = int(e.kind);
    r.badge = ss(badge_for(e.kind));
    r.summary = ss(e.summary);
    r.detail = ss(e.detail);
    r.at = ss(e.at);
    rows.push_back(std::move(r));
  }
  pk::sync(*edit_rows_, rows);
}

}  // namespace isolver
