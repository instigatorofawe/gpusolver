// The menu bar of one DocumentWindow (document_window.slint): section and submenu models filled from the
// merged command catalog (shell_catalog.hpp), and kept in step with the document's state. Unbuilt features
// are hidden until built (gui.md §2.12, user decision 2026-12-07; src/app/features.hpp); built items are
// enabled or disabled by state. Rows are rewritten only when they change, so a state change rebuilds at most
// the native NSMenu items that differ.
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app.h"
#include "shell_catalog.hpp"

namespace isolver {

struct MenuState {
  bool enabled = true;
  std::optional<bool> checked;  // radio / toggle items
  std::string title;            // replaces the catalog title when set ("Undo Paste Config")
};
using MenuStateFn = std::function<MenuState(std::string_view id)>;

// A runtime item (templates, recent files, the window list).
struct DynamicItem {
  std::string id, title;
  bool enabled = true;
  bool checkable = false, checked = false;
};

class MenuAdapter {
 public:
  MenuAdapter();
  void attach(DocumentWindow& w);
  // Recomputes enabled / checked / shortcut of every catalog item. While a text field has focus the
  // text-editing shortcuts are dropped (shell_catalog.hpp, shortcut_is_text_editing).
  void refresh(const MenuStateFn& state, bool text_focused);
  // Dynamic models: "sub:templates", "sub:tree_templates", "sub:recent", "sub:load_range", "window:list".
  void set_dynamic(std::string_view slot, const std::vector<DynamicItem>& items);
  // The catalog item ids with their current enabled state (the gate's menu audit).
  std::vector<std::pair<std::string, bool>> items() const;
  bool enabled(std::string_view id) const;
  bool has_shortcut(std::string_view id) const;  // the entry currently carries its key (not dropped)
  std::string title(std::string_view id) const;

 private:
  using Model = std::shared_ptr<slint::VectorModel<MenuEntry>>;
  struct Item {
    ShellCommand cmd;
    Model model;
    size_t row = 0;
    std::optional<slint::Keys> keys;
  };
  Model model_for(ShellMenu m, std::string_view slot);
  std::vector<std::vector<Model>> sections_;            // [menu][section]
  std::vector<std::pair<std::string, Model>> subs_;     // slot -> model
  std::vector<Item> items_;
  std::vector<DynamicItem> recent_;                     // "sub:recent" keeps "Clear Menu" at the end
  std::vector<DynamicItem> windows_;
};

MenuEntry make_entry(const std::string& id, const std::string& title, bool enabled, bool checkable = false,
                     bool checked = false);

}  // namespace isolver
