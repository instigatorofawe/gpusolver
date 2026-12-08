// U5: LibraryController, the toolkit-side controller for the Library window (Window ▸ Library, ⌥⌘L;
// gui.md §2.11, §6.3 U5). Owns gs::app::LibraryModel (backed by gs::api::Store on a background worker)
// and drives ui/library_window.slint. Event-loop thread only.
#pragma once

#include <filesystem>
#include <optional>
#include <string>

#include "app.h"
#include "app/library_model.hpp"
#include "app/settings.hpp"

namespace isolver {

class App;

class LibraryController {
 public:
  explicit LibraryController(App& app);
  ~LibraryController();
  LibraryController(const LibraryController&) = delete;
  LibraryController& operator=(const LibraryController&) = delete;

  gs::app::LibraryModel& model() { return model_; }
  const gs::app::LibraryModel& model() const { return model_; }
  gs::api::Store* store() const { return model_.store(); }
  gs::app::StoreRef store_ref() const { return model_.store_ref(); }

  void start();
  void set_root(const std::filesystem::path& root);
  void on_solution_file_used(const std::filesystem::path& file);

  void show();
  void hide();
  bool visible() const { return visible_; }
  void apply();
  void apply_theme(const gs::app::Settings& s);

  slint::ComponentHandle<LibraryWindow>* window() { return win_ ? &*win_ : nullptr; }

 private:
  void ensure_window();
  void bind_window();
  void apply_sidebar();
  void apply_rows();
  void apply_inspector();
  void select_row(int row_index);
  void open_row(int row_index);
  void continue_selected();
  void resolve_selected();
  void copy_link_selected();
  void reveal_selected();
  void delete_selected();
  void save_tags(const std::string& text);
  void save_frame();

  App& app_;
  gs::app::LibraryModel model_;
  std::filesystem::path pending_root_;
  bool started_ = false;
  std::optional<slint::ComponentHandle<LibraryWindow>> win_;
  bool visible_ = false;
  int selected_row_ = -1;
  std::string selected_sol_id_;
  std::filesystem::path selected_path_;
  gs::app::LibraryRow::Kind selected_kind_ = gs::app::LibraryRow::Kind::kSolution;
  std::string transient_status_;
  std::string tags_shown_for_, tags_shown_;  // the Tags field's last value from the model (and its solution)
  slint::Timer search_debounce_;
  std::string pending_search_;
};

}  // namespace isolver
