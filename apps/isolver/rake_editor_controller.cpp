#include "rake_editor_controller.hpp"

#include <utility>
#include <vector>

#include "app/preflop_tab_model.hpp"
#include "app/tree_tab_model.hpp"

namespace isolver {

using gs::app::RakeEditorModel;

namespace {

slint::SharedString ss(const std::string& s) { return slint::SharedString(s); }

std::shared_ptr<slint::VectorModel<slint::SharedString>> strings(const std::vector<std::string>& v) {
  auto m = std::make_shared<slint::VectorModel<slint::SharedString>>();
  for (const auto& s : v) m->push_back(ss(s));
  return m;
}

bool same_strings(const std::shared_ptr<slint::Model<slint::SharedString>>& cur, const std::vector<std::string>& v) {
  bool same = cur && cur->row_count() == v.size();
  for (size_t i = 0; same && i < v.size(); ++i) same = cur->row_data(i) == ss(v[i]);
  return same;
}

}  // namespace

RakeEditorController::RakeEditorController(gs::app::RakeLibrary& library, DocumentWindow& window, Host host)
    : lib_(library), window_(window), host_(std::move(host)), model_(library) {
  bind();
  push(true);
  push_tree(true);
}

RakeEditorController::~RakeEditorController() {
  *alive_ = false;
  if (detached_) return;
  auto& g = window_.global<RakeEditorState>();
  g.on_entry_clicked([](int) {});
  g.on_field_edited([](int, slint::SharedString) {});
  g.on_nfnd_toggled([](bool) {});
  g.on_tier_by_set([](int) {});
  g.on_tier_edited([](int, int, slint::SharedString) {});
  g.on_tier_added([] {});
  g.on_tier_removed([](int) {});
  g.on_save([] {});
  g.on_remove([] {});
  g.on_use([] {});
  g.on_close([] {});
  g.on_geometry([](int, float, float, float, float) {});
  g.on_tree_structure_chosen([](int) {});
  g.on_tree_players_chosen([](int) {});
  g.on_edit_library([] {});
}

void RakeEditorController::detach() {
  *alive_ = false;
  detached_ = true;
  host_ = Host{};
  auto& g = window_.global<RakeEditorState>();
  g.set_open(false);
}

void RakeEditorController::bind() {
  auto& g = window_.global<RakeEditorState>();
  std::weak_ptr<bool> alive = alive_;
  auto live = [alive] { return !alive.expired() && *alive.lock(); };
  auto open_live = [this, live] { return live() && model_.is_open(); };
  g.on_entry_clicked([this, open_live](int i) {
    if (!open_live()) return;
    model_.select(i);
    if (i >= 0 && size_t(i) < model_.entries().size()) event("rake-editor:select:" + model_.entries()[size_t(i)].name);
    push(true);
  });
  g.on_field_edited([this, open_live](int f, slint::SharedString t) {
    if (!open_live() || f < 0 || f >= RakeEditorModel::kFieldCount) return;
    model_.set_text(f, std::string(t));
    push(false);
  });
  g.on_nfnd_toggled([this, open_live](bool on) {
    if (!open_live()) return;
    model_.set_no_flop_no_drop(on);
    push(false);
  });
  g.on_tier_by_set([this, open_live](int by) {
    if (!open_live()) return;
    model_.set_tier_by(by);
    event(std::string("rake-editor:by:") + (model_.tier_by() ? "saw_flop" : "dealt"));
    push(false);
  });
  g.on_tier_edited([this, open_live](int row, int col, slint::SharedString t) {
    if (!open_live() || row < 0 || size_t(row) >= model_.tiers().size()) return;
    if (col == 0)
      model_.set_tier_players(row, std::string(t));
    else
      model_.set_tier_cap(row, std::string(t));
    push(false);
  });
  g.on_tier_added([this, open_live] {
    if (!open_live()) return;
    if (model_.add_tier()) event("rake-editor:add-tier:" + std::to_string(model_.tiers().size()));
    push(true);
  });
  g.on_tier_removed([this, open_live](int row) {
    if (!open_live()) return;
    model_.remove_tier(row);
    event("rake-editor:remove-tier:" + std::to_string(row));
    push(true);
  });
  g.on_save([this, open_live] {
    if (!open_live() || !model_.can_save()) return;
    std::string err, note;
    const auto d = model_.draft();
    if (model_.save(&err, &note)) {
      event("rake-editor:save:" + (d ? d->name : std::string()));
      status("Saved the rake structure “" + (d ? d->name : std::string()) + "”" + (note.empty() ? "" : "; " + note));
      window_.global<RakeEditorState>().set_message("");
    } else {
      window_.global<RakeEditorState>().set_message(ss(err));
    }
    push(true);
    if (host_.library) host_.library();
    push_tree(true);
  });
  g.on_remove([this, open_live] {
    if (!open_live() || !model_.can_delete()) return;
    const std::string name = model_.entries()[size_t(model_.selected())].name;
    std::string err, note;
    if (model_.remove_selected(&err, &note)) {
      event("rake-editor:delete:" + name);
      status("Deleted the rake structure “" + name + "”" + (note.empty() ? "" : "; " + note));
      window_.global<RakeEditorState>().set_message("");
    } else {
      window_.global<RakeEditorState>().set_message(ss(err));
    }
    push(true);
    if (host_.library) host_.library();
    push_tree(true);
  });
  g.on_use([this, open_live] {
    if (open_live()) use();
  });
  g.on_close([this, open_live] {
    if (!open_live()) return;
    event("rake-editor:close");
    close();
  });
  g.on_geometry([this, live](int id, float x, float y, float w, float h) {
    if (live()) geo_[id] = Rect{x, y, w, h};
  });
  // The tree tab's row.
  g.on_tree_structure_chosen([this, live](int i) {
    gs::app::TreeTabModel* t = live() && host_.tree ? host_.tree() : nullptr;
    if (!t) return;
    const auto items = t->rake_structure_items();
    if (i >= 1 && size_t(i) < items.size()) event("tree-rake-structure:" + items[size_t(i)]);
    if (t->set_rake_structure(i) && host_.changed) host_.changed();
    push_tree(true);
  });
  g.on_tree_players_chosen([this, live](int i) {
    gs::app::TreeTabModel* t = live() && host_.tree ? host_.tree() : nullptr;
    if (!t) return;
    event("tree-rake-players:" + std::to_string(i + 2));
    if (t->set_rake_players(i + 2) && host_.changed) host_.changed();
    push_tree(true);
  });
  g.on_edit_library([this, live] {
    if (!live()) return;
    event("tree-rake-edit-library");
    open(RakeEditorModel::Purpose::kLibrary);
  });
}

void RakeEditorController::open(RakeEditorModel::Purpose purpose) {
  if (detached_) return;
  gs::app::RakeStructure start;
  if (purpose == RakeEditorModel::Purpose::kPreflop) {
    gs::app::PreflopTabModel* p = host_.preflop ? host_.preflop() : nullptr;
    if (!p) return;
    start = p->current_rake();
  } else if (gs::app::TreeTabModel* t = host_.tree ? host_.tree() : nullptr) {
    // The library from the tree tab: on the structure the fields were filled from, else on a blank one.
    const int i = t->rake_structure();
    const auto items = t->rake_structure_items();
    if (i >= 1 && size_t(i) < items.size())
      if (const auto* s = lib_.find(items[size_t(i)])) start = *s;
  }
  const bool was_open = model_.is_open();
  model_.open(start, purpose);
  window_.global<RakeEditorState>().set_message("");
  push(true);
  if (!was_open && host_.covered) host_.covered();
  window_.invoke_focus_rake_editor();
  event(std::string("rake-editor:open:") + (purpose == RakeEditorModel::Purpose::kPreflop ? "preflop" : "library"));
}

void RakeEditorController::close() {
  if (!model_.is_open()) return;
  model_.close();
  push(false);
  if (host_.closed) host_.closed();
}

void RakeEditorController::use() {
  gs::app::PreflopTabModel* p = host_.preflop ? host_.preflop() : nullptr;
  const auto d = model_.draft();
  if (!p || !d || !model_.can_use()) return;
  const bool changed = p->apply_rake(*d);
  event(std::string("rake-editor:use:") + (changed ? "changed" : "same"));
  status(changed ? "Rake: " + gs::app::rake_summary(*d) + " (Undo takes it back)" : "The rake is already that");
  close();
  if (changed && host_.changed) host_.changed();
}

void RakeEditorController::push(bool texts) {
  auto& g = window_.global<RakeEditorState>();
  if (!model_.is_open()) {
    g.set_open(false);
    return;
  }
  std::vector<std::string> names;
  int builtin = 0;
  for (const auto& e : model_.entries()) {
    names.push_back(e.name);
    if (e.builtin) ++builtin;
  }
  if (!same_strings(g.get_entries(), names)) g.set_entries(strings(names));
  g.set_builtin_count(builtin);
  g.set_selected(model_.selected());
  g.set_name_message(ss(model_.message(RakeEditorModel::kName)));
  g.set_pct_message(ss(model_.message(RakeEditorModel::kPct)));
  g.set_cap_message(ss(model_.message(RakeEditorModel::kCap)));
  std::vector<RakeTierRowData> rows;
  for (const auto& t : model_.tiers()) rows.push_back(RakeTierRowData{ss(t.players), ss(t.cap), ss(t.message)});
  auto cur = g.get_tiers();
  if (texts || !cur || cur->row_count() != rows.size()) {
    // New rows (the line edits take their texts when they are made).
    g.set_tiers(std::make_shared<slint::VectorModel<RakeTierRowData>>(rows));
  } else {
    for (size_t i = 0; i < rows.size(); ++i)
      if (!(*cur->row_data(i) == rows[i])) cur->set_row_data(i, rows[i]);
  }
  g.set_can_add_tier(int(model_.tiers().size()) < gs::app::kMaxRakeTierRows);
  const std::string err = model_.error();
  g.set_summary(ss(model_.summary()));
  g.set_summary_error(!err.empty());
  g.set_save_note(ss(model_.save_note()));
  g.set_can_save(model_.can_save());
  g.set_can_delete(model_.can_delete());
  g.set_show_use(model_.purpose() == RakeEditorModel::Purpose::kPreflop);
  g.set_can_use(model_.can_use());
  if (texts) {
    g.set_name(ss(model_.text(RakeEditorModel::kName)));
    g.set_pct(ss(model_.text(RakeEditorModel::kPct)));
    g.set_cap(ss(model_.text(RakeEditorModel::kCap)));
    g.set_nfnd(model_.no_flop_no_drop());
    g.set_tier_by(model_.tier_by());
    g.set_text_rev(++text_rev_);
  }
  g.set_open(true);
}

void RakeEditorController::push_tree(bool force) {
  gs::app::TreeTabModel* t = host_.tree ? host_.tree() : nullptr;
  if (!t) return;
  const auto items = t->rake_structure_items();
  const int index = t->rake_structure();
  const int players = t->rake_players();
  const std::string note = t->rake_structure_note();
  std::string key = std::to_string(index) + "|" + std::to_string(players) + "|" + note;
  for (const auto& i : items) key += "|" + i;
  if (!force && key == tree_key_) return;
  tree_key_ = key;
  auto& g = window_.global<RakeEditorState>();
  if (!same_strings(g.get_tree_items(), items)) g.set_tree_items(strings(items));
  g.set_tree_index(index);
  g.set_tree_players(players - 2);
  g.set_tree_note(ss(note));
}

void RakeEditorController::tick() {
  if (detached_) return;
  if (lib_.revision() != lib_rev_) {  // another window saved or deleted a structure
    lib_rev_ = lib_.revision();
    if (host_.library) host_.library();
    if (model_.is_open()) {
      model_.library_changed();  // the draft kept; the list as the library is now
      push(false);
    }
  }
  push_tree(false);
}

std::optional<RakeEditorController::Rect> RakeEditorController::geometry(int id) const {
  const bool sheet = id >= 0 || (id <= rake_geo::kUse && id >= rake_geo::kTierBy) || id <= rake_geo::kTier0;
  if (sheet && !model_.is_open()) return std::nullopt;
  const auto it = geo_.find(id);
  if (it == geo_.end() || it->second.width <= 0 || it->second.height <= 0) return std::nullopt;
  if (id >= 0 && size_t(id) >= model_.entries().size()) return std::nullopt;
  return it->second;
}

}  // namespace isolver
