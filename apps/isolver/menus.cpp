#include "menus.hpp"

#include <algorithm>

namespace isolver {

namespace {
slint::SharedString ss(const std::string& s) { return slint::SharedString(std::string_view(s)); }
}  // namespace

MenuEntry make_entry(const std::string& id, const std::string& title, bool enabled, bool checkable,
                     bool checked) {
  // Value-initialise: slint::Keys() = default leaves its inner flags indeterminate otherwise, and a garbage
  // Keys crashes the native macOS menu (gui_contracts.md §3.1 rule 4).
  MenuEntry e{};
  e.id = ss(id);
  e.title = ss(title);
  e.enabled = enabled;
  e.checkable = checkable;
  e.checked = checked;
  return e;
}

MenuAdapter::MenuAdapter() {
  sections_.resize(size_t(ShellMenu::kCount));
  for (size_t m = 0; m < sections_.size(); ++m)
    for (int s = 0; s < section_count(ShellMenu(m)); ++s)
      sections_[m].push_back(std::make_shared<slint::VectorModel<MenuEntry>>());
  for (const auto& sub : submenus())
    subs_.emplace_back(std::string(sub.slot), std::make_shared<slint::VectorModel<MenuEntry>>());
  subs_.emplace_back("fav:list", sections_[size_t(ShellMenu::kFavorites)][1]);
  subs_.emplace_back("window:list", sections_[size_t(ShellMenu::kWindow)][1]);

  for (const auto& slot : menu_layout()) {
    if (slot.menu == ShellMenu::kApp) continue;  // About / Settings / Quit: static role items in the .slint
    auto cmd = find_shell_command(slot.id);
    if (!cmd || !cmd->available()) continue;  // hidden until built (features.hpp)
    Item it;
    it.cmd = std::move(*cmd);
    it.model = model_for(slot.menu, slot.slot);
    if (!it.model) continue;
    if (!it.cmd.bare_key && !it.cmd.shortcut.empty())
      it.keys = slint::Keys::from_parts(gs::app::shortcut_parts(it.cmd.shortcut));
    it.row = it.model->row_count();
    MenuEntry e = make_entry(it.cmd.id, it.cmd.menu_title(), false, it.cmd.checkable, false);
    if (it.keys) e.shortcut = *it.keys;
    it.model->push_back(e);
    items_.push_back(std::move(it));
  }
}

MenuAdapter::Model MenuAdapter::model_for(ShellMenu m, std::string_view slot) {
  if (slot.substr(0, 4) == "sub:") {
    for (auto& [name, model] : subs_)
      if (name == slot) return model;
    return nullptr;
  }
  if (slot.size() >= 2 && slot[0] == 's') {
    const int n = std::atoi(std::string(slot.substr(1)).c_str());
    auto& secs = sections_[size_t(m)];
    if (n >= 0 && size_t(n) < secs.size()) return secs[size_t(n)];
  }
  return nullptr;
}

void MenuAdapter::attach(DocumentWindow& w) {
  auto menu = [&](ShellMenu m) {
    auto outer = std::make_shared<slint::VectorModel<std::shared_ptr<slint::Model<MenuEntry>>>>();
    for (auto& s : sections_[size_t(m)]) outer->push_back(s);
    return outer;
  };
  w.set_menu_file(menu(ShellMenu::kFile));
  w.set_menu_edit(menu(ShellMenu::kEdit));
  w.set_menu_view(menu(ShellMenu::kView));
  w.set_menu_navigate(menu(ShellMenu::kNavigate));
  w.set_menu_tree(menu(ShellMenu::kTree));
  w.set_menu_solver(menu(ShellMenu::kSolver));
  w.set_menu_analysis(menu(ShellMenu::kAnalysis));
  w.set_menu_favorites(menu(ShellMenu::kFavorites));
  w.set_menu_window(menu(ShellMenu::kWindow));
  w.set_menu_help(menu(ShellMenu::kHelp));
  auto sub = [&](std::string_view slot) -> std::shared_ptr<slint::Model<MenuEntry>> {
    for (auto& [name, model] : subs_)
      if (name == slot) return model;
    return std::make_shared<slint::VectorModel<MenuEntry>>();
  };
  w.set_sub_templates(sub("sub:templates"));
  w.set_sub_recent(sub("sub:recent"));
  w.set_sub_load_range(sub("sub:load_range"));
  w.set_sub_export(sub("sub:export"));
  w.set_sub_units(sub("sub:units"));
  w.set_sub_freq(sub("sub:freq"));
  w.set_sub_cell(sub("sub:cell"));
  w.set_sub_panels(sub("sub:panels"));
  w.set_sub_layout(sub("sub:layout"));
  w.set_sub_hand_layout(sub("sub:hand_layout"));
  w.set_sub_tree_templates(sub("sub:tree_templates"));
  w.set_sub_perf(sub("sub:perf"));
  w.set_sub_backend(sub("sub:backend"));
}

void MenuAdapter::refresh(const MenuStateFn& state, bool text_focused) {
  for (auto& it : items_) {
    const MenuState st = state(it.cmd.id);
    MenuEntry e = make_entry(it.cmd.id, st.title.empty() ? it.cmd.menu_title() : st.title,
                             st.enabled && it.cmd.available(), it.cmd.checkable, st.checked.value_or(false));
    if (it.keys && !(text_focused && shortcut_is_text_editing(it.cmd.shortcut))) e.shortcut = *it.keys;
    if (it.row < it.model->row_count() && !(it.model->row_data(it.row) == e)) it.model->set_row_data(it.row, e);
  }
}

void MenuAdapter::set_dynamic(std::string_view slot, const std::vector<DynamicItem>& items) {
  Model model;
  for (auto& [name, m] : subs_)
    if (name == slot) model = m;
  if (!model) return;
  // Catalog items of this model keep their entries and move behind the dynamic ones.
  std::vector<MenuEntry> rows;
  for (const auto& d : items) rows.push_back(make_entry(d.id, d.title, d.enabled, d.checkable, d.checked));
  for (auto& it : items_) {
    if (it.model != model) continue;
    const MenuEntry e = it.row < model->row_count() ? model->row_data(it.row).value() : MenuEntry{};
    it.row = rows.size();
    rows.push_back(e);
  }
  if (model->row_count() == rows.size()) {
    for (size_t i = 0; i < rows.size(); ++i)
      if (!(model->row_data(i) == rows[i])) model->set_row_data(i, rows[i]);
  } else {
    model->set_vector(rows);
  }
}

std::vector<std::pair<std::string, bool>> MenuAdapter::items() const {
  std::vector<std::pair<std::string, bool>> out;
  for (const auto& it : items_)
    out.emplace_back(it.cmd.id, it.row < it.model->row_count() && it.model->row_data(it.row)->enabled);
  return out;
}

bool MenuAdapter::enabled(std::string_view id) const {
  for (const auto& it : items_)
    if (it.cmd.id == id) return it.row < it.model->row_count() && it.model->row_data(it.row)->enabled;
  return false;
}

bool MenuAdapter::has_shortcut(std::string_view id) const {
  for (const auto& it : items_)
    if (it.cmd.id == id && it.row < it.model->row_count())
      return it.model->row_data(it.row)->shortcut.to_parts().size() > 0;
  return false;
}

std::string MenuAdapter::title(std::string_view id) const {
  for (const auto& it : items_)
    if (it.cmd.id == id && it.row < it.model->row_count()) return std::string(it.model->row_data(it.row)->title);
  return "";
}

}  // namespace isolver
