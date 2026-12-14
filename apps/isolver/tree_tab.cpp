#include "tree_tab.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>

#include "app.hpp"
#include "app/features.hpp"
#include "app/format.hpp"
#include "app/library.hpp"
#include "app/live_fields.hpp"  // UA6
#include "app/paths.hpp"
#include "app/pk_combo.hpp"
#include "gpusolver/api/poker.hpp"

namespace isolver {

using gs::app::FieldState;
using gs::app::NumberFormat;
using gs::app::TreeTabModel;
namespace fs = std::filesystem;

namespace {

slint::SharedString ss(const std::string& s) { return slint::SharedString(s); }

bool is_blank(std::string_view s) {
  for (char c : s)
    if (!std::isspace(static_cast<unsigned char>(c))) return false;
  return true;
}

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

using gs::app::SpotSetup;

constexpr const char* kSizesHelp =
    "Each box takes a list of sizes separated by commas. A plain number is a share of the pot in percent "
    "(33 = a third of the pot). Add c for an amount in chips (20c), x for a multiple of the bet being raised "
    "(3x; raises only, 2x is the smallest legal raise), e for the geometric size that gets the stacks in by "
    "the river (2e spreads it over two streets), and a for all-in. The engine's own forms (33%, 3e75%) work "
    "too. Hover a box to see how the engine reads it; a box that cannot be read turns red and blocks Build.\n\n"
    "Donk sizes are OOP's leading bets after calling on the street before: empty = OOP's bet sizes, none = no "
    "leading bet. Add allin adds an all-in wherever the box has a size, within the limit set below the boxes.";
constexpr const char* kMergingHelp =
    "When sizes of one list end up close together, only the larger one is kept. Two sizes are compared by "
    "what they add to the pot: with X the larger and Y the smaller (both as a share of the pot after a call), "
    "Y is dropped when (1 + X) / (1 + Y) is at most 1 plus the threshold. With 10 %, a 33 % and a 40 % bet "
    "become one 40 % bet, while 33 % and 75 % both stay. Merging runs after the all-in rules; 0 turns it off.";

bool g_tree_probes = false;  // set_tree_probes_enabled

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
  model_->set_rake_library(&app_.model().rake_library());  // UA5: the rake "from structure" row
  std::weak_ptr<bool> alive = alive_;
  model_->on_changed = [this, alive] {
    if (alive.lock() && ws_) push();
  };
  fields_ = vec<TreeFieldData>();
  load_nodes_ = vec<TreeRangeNode>();
  sheet_tiles_ = vec<TreeComboTile>();
  sheet_menus_ = vec<SheetMenu>();
  sheet_presets_ = vec<SheetMenuItem>();
  sheet_suit_on_ = vec<bool>();
  sheet_locked_cells_ = vec<int>();
  sheet_hand_orders_ = vec<SheetHandOrderRow>();
  sheet_plo_suit_chips_ = vec<PloSheetSuitChip>();
  sheet_plo_classes_ = vec<PloSheetClassRow>();
  sheet_plo_rankings_ = vec<slint::SharedString>();
  est_rows_ = vec<TreeEstimateRow>();
  est_warnings_ = vec<slint::SharedString>();
  notes_ = vec<slint::SharedString>();
  stop_on_options_ = vec<slint::SharedString>();
  variant_options_ = vec<slint::SharedString>();
  seats_ = vec<TreeSeat>();
  size_rows_ = vec<TreeSizeRow>();
  configs_model_ = vec<TreeConfigRow>();
  field_probes_ = std::make_shared<slint::VectorModel<TreeProbe>>(std::vector<TreeProbe>(size_t(gs::app::kNumSetupFields)));
  control_probes_ = std::make_shared<slint::VectorModel<TreeProbe>>(std::vector<TreeProbe>(size_t(tree_slot::kCount)));
  bind();
  reload_configs();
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
  reload_configs();  // the library location may have moved
  push();
}

void TreeTabController::reload_configs() {
  if (!ws_ || !model_) return;
  auto next = gs::app::TreeTabModel::tree_configs(app_.templates(), app_.model().library_root(),
                                                  model_->is_omaha() ? "omaha" : "nlhe");
  const auto same_row = [](const auto& a, const auto& b) {
    return a.title == b.title && a.depth == b.depth && a.kind == b.kind && a.file == b.file &&
           a.template_id == b.template_id;
  };
  if (std::equal(next.begin(), next.end(), configs_.begin(), configs_.end(), same_row)) return;
  configs_ = std::move(next);
  window_.global<TreeState>().set_config_selected(-1);  // the marked row may have moved
  using K = gs::app::TreeTabModel::TreeConfig::Kind;
  std::vector<TreeConfigRow> rows;
  for (const auto& c : configs_) {
    TreeConfigRow r{};
    r.title = ss(c.title);
    r.depth = c.depth;
    r.folder = c.kind == K::kFolder;
    r.kind = ss(c.kind == K::kBuiltin ? "template" : c.kind == K::kSpot ? "spot" : c.kind == K::kPioText ? "pio" : "");
    rows.push_back(r);
  }
  pk::sync(*configs_model_, rows);
}

// ---------------------------------------------------------------------------------------------------------
// Window -> model
// ---------------------------------------------------------------------------------------------------------

void TreeTabController::bind() {
  const auto& g = window_.global<TreeState>();
  g.set_fields(fields_);
  g.set_tree_editor_available(gs::app::feature_available(gs::app::Feature::kTreeEditor) && ws_ &&
                              ws_->supports_tree_editing());
  g.set_sheet_has_presets(gs::app::feature_available(gs::app::Feature::kRangePresets));
  g.set_sheet_has_arithmetic(gs::app::feature_available(gs::app::Feature::kRangeArithmetic));
  g.set_sheet_has_suits(gs::app::feature_available(gs::app::Feature::kRangeSuits));
  g.set_sheet_has_hand_orders(gs::app::feature_available(gs::app::Feature::kRangeHandOrders));
  g.set_sheet_has_swap(gs::app::feature_available(gs::app::Feature::kRangeSwap));
  g.set_load_nodes(load_nodes_);
  g.set_sheet_tiles(sheet_tiles_);
  g.set_sheet_menus(sheet_menus_);
  g.set_sheet_presets(sheet_presets_);
  g.set_sheet_suit_on(sheet_suit_on_);
  g.set_sheet_locked_cells(sheet_locked_cells_);
  g.set_sheet_hand_orders(sheet_hand_orders_);
  g.set_sheet_plo_suit_chips(sheet_plo_suit_chips_);
  g.set_sheet_plo_classes(sheet_plo_classes_);
  g.set_sheet_plo_rankings(sheet_plo_rankings_);
  g.set_sheet_plo_help_text(ss(gs::app::plo_range_syntax_help()));
  g.set_est_rows(est_rows_);
  g.set_est_warnings(est_warnings_);
  g.set_notes(notes_);
  g.set_stop_on_options(stop_on_options_);
  g.set_variant_options(variant_options_);
  g.set_board_slots(board_.slots);
  g.set_picker_cards(picker_.cards);
  g.set_picker_descriptions(picker_.descriptions);
  g.set_picker_suit_colors(picker_.suit_colors);
  g.set_suit_colors(board_.suit_colors);
  g.set_seats(seats_);
  g.set_size_rows(size_rows_);
  g.set_configs(configs_model_);
  g.set_field_probes(field_probes_);
  g.set_control_probes(control_probes_);
  g.set_probes_on(g_tree_probes);
  g.set_probe_epoch(++probe_epoch_);
  g.set_log_lines(window_.get_log_lines());  // the window's log model: the same lines as Copy Log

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
    static const char* kPerf[] = {"balanced", "background", "max"};
    const std::string k(id);
    const char* v = nullptr;
    if (k == "calc.perf" && index >= 0 && index < 3) v = kPerf[index];
    if (k == "opt.force_flop" && index >= 0 && index < 3) v = kForce[index];
    if (k == "tree.syntax" && index >= 0 && index < 2) v = kSyntax[index];
    if (k == "calc.backend" && index >= 0 && index < 2) v = kBackend[index];
    if (k == "calc.stop_on") {
      event("tree-choice:" + k + ":" + std::to_string(index));
      model_->set_stop_on_index(index);
      refresh();
      return;
    }
    if (k == "game.variant") {
      const auto opts = model_->variant_options();
      if (index < 0 || size_t(index) >= opts.size()) return;
      event("tree-choice:" + k + ":" + opts[size_t(index)]);
      model_->set_choice(k, opts[size_t(index)]);
      refresh();
      return;
    }
    if (k == "game.limit") {
      if (index < 0 || index > 1) return;
      const char* lim = index == 0 ? "pl" : "nl";
      event("tree-choice:" + k + ":" + std::string(lim));
      model_->set_choice(k, lim);
      refresh();
      return;
    }
    if (!v) return;
    event("tree-choice:" + k + ":" + v);
    model_->set_choice(k, v);
    refresh();
  });
  g.on_action([this, live](slint::SharedString id) {
    if (live()) action(std::string(id));
  });
  g.on_copy_log([this, live] {
    if (live()) window_.invoke_copy_log();
  });
  g.on_clear_log([this, live] {
    if (live()) window_.invoke_clear_log();
  });
  g.on_config_chosen([this, live](int row) {
    if (!live() || row < 0 || size_t(row) >= configs_.size()) return;
    const auto c = configs_[size_t(row)];  // a copy: the list may be rebuilt below
    if (c.kind == gs::app::TreeTabModel::TreeConfig::Kind::kFolder) return;
    event("tree-config:" + c.title);
    std::string msg;
    std::vector<std::string> notes;
    const bool ok = model_->load_tree_config(c, &msg, &notes);
    for (const auto& n : notes)
      if (host_.log) host_.log("[Load Configuration] " + n);
    const std::string what = model_->flag("ui.tree_only") ? "betting structure of “" : "“";
    if (ok && msg.empty())
      status("Loaded the " + what + c.title + "” (Undo takes it back)");
    else
      status("Load configuration: " + (msg.empty() ? std::string("nothing changed") : msg));
    event(std::string("tree-config-load:") + (ok ? "ok" : "fail"));
    refresh();
    // The row stays marked until the setup changes again (an edit, Undo).
    window_.global<TreeState>().set_config_selected(ok && msg.empty() ? row : -1);
    config_selected_rev_ = model_->revision();
  });
  g.on_config_save_accepted([this, live](slint::SharedString name) {
    if (!live()) return;
    auto& g = window_.global<TreeState>();
    const bool replace = g.get_config_save_replace() && std::string(name) == config_confirm_name_;
    std::string err;
    bool exists = false;
    const auto p = model_->save_tree_config(app_.model().library_root(), std::string(name), &err, replace, &exists);
    if (!p) {
      if (exists) {
        config_confirm_name_ = std::string(name);
        g.set_config_save_replace(true);
        err += ": Replace overwrites it";
        event("tree-config-exists");
      }
      g.set_config_save_message(ss(err));
      return;
    }
    g.set_config_save_replace(false);
    config_confirm_name_.clear();
    g.set_config_save_open(false);
    event("tree-config-save:" + p->filename().string());
    app_.reload_library();  // New from Template lists it too
    reload_configs();
    status("Saved the parameters to " + p->string());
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
    if (save_is_order_) {
      const auto p = model_->save_hand_order(app_.model().library_root(), std::string(name), &err, replace, &exists);
      if (!p) {
        if (exists) {
          save_confirm_name_ = std::string(name);
          g.set_save_replace(true);
          err += ": Replace overwrites it";
          event("tree-order-save-exists");
        }
        g.set_save_message(ss(err));
        return;
      }
      g.set_save_replace(false);
      save_confirm_name_.clear();
      save_is_order_ = false;
      g.set_save_open(false);
      event("tree-order-save:" + p->filename().string());
      if (auto* s = model_->sheet()) {
        const fs::path base =
            gs::app::library_folder(app_.model().library_root(), gs::app::LibraryFolder::kPreflopOrders);
        std::error_code ec;
        const std::string rel = fs::relative(*p, base, ec).generic_string();
        s->set_hand_order_identity("file:" + (ec ? p->filename().string() : rel), p->stem().string());
      }
      fill_hand_order_list();
      push_sheet();
      status("Saved the preflop order to " + p->string());
      return;
    }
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
    if (model_->has_sheet()) fill_range_list();  // L4: and the editor's Ranges list
    status("Saved the range to " + p->string());
  });
  // The range editor sheet (NLHE RangeSheet or PL7d PloRangeSheet).
  g.on_sheet_stroke_started([this, live](int c, bool erase, bool rect) {
    if (!live()) return;
    if (auto* ps = model_->plo_sheet()) {
      ps->press(c, erase, rect);
      push_sheet();
      return;
    }
    if (!model_->sheet()) return;
    model_->sheet()->press(c, erase, rect);
    push_sheet();
  });
  g.on_sheet_stroke_moved([this, live](int c) {
    if (!live()) return;
    if (auto* ps = model_->plo_sheet()) {
      if (ps->drag(c)) push_sheet();
      return;
    }
    if (!model_->sheet()) return;
    if (model_->sheet()->drag(c)) push_sheet();
  });
  g.on_sheet_stroke_finished([this, live] {
    if (!live()) return;
    if (auto* ps = model_->plo_sheet()) {
      if (ps->release()) {
        event("tree-sheet:paint");
        model_->touch();
      }
      push_sheet();
      return;
    }
    if (!model_->sheet()) return;
    if (model_->sheet()->release()) event("tree-sheet:paint");
    push_sheet();
  });
  g.on_sheet_key_painted([this, live](int c, bool erase) {
    if (!live()) return;
    if (auto* ps = model_->plo_sheet()) {
      ps->key_paint(c, erase);
      model_->touch();
      push_sheet();
      return;
    }
    if (!model_->sheet()) return;
    model_->sheet()->key_paint(c, erase);
    push_sheet();
  });
  g.on_sheet_brush_preset([this, live](int i) {
    if (!live()) return;
    if (auto* ps = model_->plo_sheet()) {
      ps->brush_preset(i);
      push_sheet();
      return;
    }
    if (!model_->sheet()) return;
    model_->sheet()->brush_preset(i);
    push_sheet();
  });
  g.on_sheet_brush_changed([this, live](float w) {
    if (!live()) return;
    if (auto* ps = model_->plo_sheet()) {
      ps->set_brush(w);
      push_sheet();
      return;
    }
    if (!model_->sheet()) return;
    model_->sheet()->set_brush(w);
    push_sheet();
  });
  g.on_sheet_brush_step([this, live](int direction) {
    if (!live()) return;
    if (auto* ps = model_->plo_sheet()) {
      ps->step_brush(direction);
      push_sheet();
      return;
    }
    if (!model_->sheet()) return;
    model_->sheet()->step_brush(direction);
    push_sheet();
  });
  g.on_sheet_brush_typed([this, live](slint::SharedString t) {
    if (!live()) return;
    if (auto* ps = model_->plo_sheet()) {
      ps->set_brush_text(std::string(t));
      push_sheet();
      return;
    }
    if (!model_->sheet()) return;
    model_->sheet()->set_brush_text(std::string(t));
    push_sheet();
  });
  g.on_sheet_text_edited([this, live](slint::SharedString t) {
    if (!live()) return;
    if (auto* ps = model_->plo_sheet()) {
      ps->set_text(std::string(t));
      push_sheet();
      return;
    }
    if (!model_->sheet()) return;
    model_->sheet()->set_text(std::string(t));
    push_sheet();
  });
  g.on_sheet_text_done([this, live] {
    if (!live()) return;
    if (auto* ps = model_->plo_sheet()) {
      ps->end_text();
      push_sheet();
      return;
    }
    if (!model_->sheet()) return;
    model_->sheet()->end_text();
    push_sheet();
  });
  g.on_sheet_hovered([this, live](int c) {
    if (!live() || !model_->sheet() || c == sheet_hover_) return;
    sheet_hover_ = c;
    if (model_->sheet()->pinned_class() < 0) push_sheet_tiles();
  });
  // U6 range editor callbacks.
  g.on_sheet_suit_toggled([this, live](int row, int suit, bool solo) {
    if (!live() || !model_->sheet()) return;
    model_->sheet()->toggle_suit(row, suit, solo);
    event("tree-sheet:suit");
    push_sheet();
  });
  g.on_sheet_pin_toggled([this, live](int cls) {
    if (!live() || !model_->sheet()) return;
    if (cls < 0)
      model_->sheet()->set_pinned_class(-1);
    else
      model_->sheet()->toggle_pin(cls);
    event("tree-sheet:pin");
    push_sheet();
  });
  g.on_sheet_combo_clicked([this, live](int combo, bool erase) {
    if (!live() || !model_->sheet()) return;
    if (model_->sheet()->click_combo(combo, erase)) {
      event("tree-sheet:combo-paint");
      model_->touch();
    }
    push_sheet();
  });
  g.on_sheet_combo_lock_toggled([this, live](int combo) {
    if (!live() || !model_->sheet()) return;
    if (model_->sheet()->toggle_combo_lock(combo)) event("tree-sheet:combo-lock");
    push_sheet();
  });
  g.on_sheet_order_chosen([this, live](int row) {
    if (!live() || !model_->sheet() || row < 0 || size_t(row) >= hand_orders_.size()) return;
    const auto& entry = hand_orders_[size_t(row)];
    if (entry.folder || entry.id == "custom") return;
    auto* s = model_->sheet();
    if (entry.builtin) {
      if (const auto* o = gs::app::find_builtin_hand_order(entry.id)) {
        s->set_hand_order(o->id, o->title, o->order);
        status("Preflop order: " + o->title);
        event("tree-sheet:order:" + o->id);
      }
    } else {
      const auto p = gs::app::load_hand_order_file(entry.path);
      if (p.ok) {
        s->set_hand_order(entry.id, entry.title, p.order);
        status("Loaded preflop order “" + entry.title + "”");
        event("tree-sheet:order:file");
      } else {
        status("Preflop order: " + p.error);
      }
    }
    fill_hand_order_list();
    model_->touch();
    push_sheet();
  });
  g.on_sheet_top_changed([this, live](float from, float to, bool commit) {
    if (!live()) return;
    if (auto* ps = model_->plo_sheet()) {
      ps->set_top_range(double(from), double(to), true);
      if (commit) {
        ps->end_slider();
        event("tree-sheet:top-pct");
      }
      model_->touch();
      push_sheet();
      return;
    }
    if (!model_->sheet()) return;
    auto* s = model_->sheet();
    s->set_top_range(double(from), double(to), true);
    if (commit) {
      s->end_slider();
      event("tree-sheet:top-pct");
    }
    model_->touch();
    push_sheet();
  });
  g.on_sheet_top_step([this, live](bool is_from, int dir) {
    if (!live()) return;
    if (auto* ps = model_->plo_sheet()) {
      ps->step_top(is_from, dir);
      event("tree-sheet:top-step");
      model_->touch();
      push_sheet();
      return;
    }
    if (!model_->sheet()) return;
    model_->sheet()->step_top(is_from, dir);
    event("tree-sheet:top-step");
    model_->touch();
    push_sheet();
  });
  g.on_sheet_top_typed([this, live](bool is_from, slint::SharedString t) {
    if (!live()) return;
    if (auto* ps = model_->plo_sheet()) {
      if (ps->set_top_text(is_from, std::string(t))) {
        event("tree-sheet:top-typed");
        model_->touch();
      }
      push_sheet();
      return;
    }
    if (!model_->sheet()) return;
    if (model_->sheet()->set_top_text(is_from, std::string(t))) {
      event("tree-sheet:top-typed");
      model_->touch();
    }
    push_sheet();
  });
  g.on_sheet_from_to_toggled([this, live](bool on) {
    if (!live()) return;
    if (auto* ps = model_->plo_sheet()) {
      ps->set_from_to_mode(on);
      event(on ? "tree-sheet:from-to:on" : "tree-sheet:from-to:off");
      model_->touch();
      push_sheet();
      return;
    }
    if (!model_->sheet()) return;
    model_->sheet()->set_from_to_mode(on);
    event(on ? "tree-sheet:from-to:on" : "tree-sheet:from-to:off");
    model_->touch();
    push_sheet();
  });
  // PL7d: PLO range editor callbacks.
  g.on_sheet_plo_suit_toggled([this, live](int chip, bool solo) {
    if (!live() || !model_->plo_sheet()) return;
    if (chip >= 0 && chip < int(gs::app::PloSuitChip::kCount))
      model_->plo_sheet()->toggle_suit_class(gs::app::PloSuitChip(chip), solo);
    push_sheet();
  });
  g.on_sheet_plo_class_toggled([this, live](int row) {
    if (!live() || !model_->plo_sheet()) return;
    model_->plo_sheet()->toggle_class_expand(row);
    push_sheet();
  });
  g.on_sheet_plo_class_weight_set([this, live](int row, float w) {
    if (!live() || !model_->plo_sheet()) return;
    if (model_->plo_sheet()->set_class_row_weight(row, w)) model_->touch();
    push_sheet();
  });
  g.on_sheet_plo_ranking_selected([this, live](int idx) {
    if (!live() || !model_->plo_sheet()) return;
    model_->plo_sheet()->set_ranking_index(idx);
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
  } else if (id == "clear-sizes") {
    model_->clear_sizes();
  } else if (id == "estimate.open" || id == "estimate.close") {
    g.set_estimate_open(id == "estimate.open");
    return;
  } else if (id == "help:sizes" || id == "help:merging") {
    g.set_help_title(id == "help:sizes" ? "Setting bet sizes" : "How merging works");
    g.set_help_text(id == "help:sizes" ? kSizesHelp : kMergingHelp);
    return;
  } else if (id == "help.close") {
    g.set_help_text("");
    return;
  } else if (id == "config.save") {
    open_config_save();
    return;
  } else if (id == "config.save.cancel") {
    g.set_config_save_open(false);
    return;
  } else if (id == "log.copy_last") {
    window_.invoke_copy_last_log();
    return;
  } else if (id.starts_with("sheet:")) {
    sheet_hover_ = -1;
    if (model_->open_sheet(seat_of(6))) {
      fill_range_list();       // L4: the editor's Ranges list
      fill_hand_order_list();  // U6: the editor's Preflop hand orders tree
    }
  } else if (id == "sheet.invert" || id == "sheet.clear" || id == "sheet.undo" || id == "sheet.redo" ||
             id == "sheet.all") {
    if (auto* ps = model_->plo_sheet()) {
      if (id == "sheet.invert") ps->invert();
      if (id == "sheet.clear") ps->clear();
      if (id == "sheet.all") ps->select_all();
      if (id == "sheet.undo") ps->undo();
      if (id == "sheet.redo") ps->redo();
    } else if (auto* s = model_->sheet()) {
      if (id == "sheet.invert") s->invert();
      if (id == "sheet.clear") s->clear();
      if (id == "sheet.all") s->select_all();
      if (id == "sheet.undo") s->undo();
      if (id == "sheet.redo") s->redo();
    }
    model_->touch();
  } else if (id == "sheet.plo.simplify") {
    if (auto* ps = model_->plo_sheet()) {
      if (ps->simplify()) {
        status("Simplified range text (Undo takes it back)");
        model_->touch();
      }
    }
    push_sheet();
    return;
  } else if (id == "sheet.plo.store_weights") {
    if (auto* ps = model_->plo_sheet()) {
      if (ps->store_as_weights()) {
        status("Stored range as custom weights over 16,432 classes (Undo takes it back)");
        model_->touch();
      }
    }
    push_sheet();
    return;
  } else if (id == "sheet.preset.add") {
    if (auto* s = model_->sheet()) {
      s->toggle_preset_add();
      status(s->preset_add() ? "Presets now add to the current range" : "Presets now replace the current range");
    }
    push_sheet();
    return;
  } else if (id.starts_with("sheet.preset:")) {
    if (auto* s = model_->sheet()) {
      const std::string pid = id.substr(13);
      if (s->apply_preset(pid)) {
        status("Applied preset (“" + s->caption() + "”; Undo takes it back)");
        event("tree-sheet-preset:" + pid);
        model_->touch();
      }
    }
  } else if (id == "sheet.arith.add" || id == "sheet.arith.sub" || id == "sheet.arith.max" ||
             id == "sheet.arith.min") {
    if (auto* s = model_->sheet()) {
      const std::string clip(window_.invoke_paste_from_clipboard());
      const gs::app::RangeArithOp op = id == "sheet.arith.add"   ? gs::app::RangeArithOp::kAdd
                                     : id == "sheet.arith.sub"   ? gs::app::RangeArithOp::kSub
                                     : id == "sheet.arith.max"   ? gs::app::RangeArithOp::kMax
                                                                 : gs::app::RangeArithOp::kMin;
      const auto check = s->apply_arithmetic(op, clip);
      status(check.state == FieldState::kError
                 ? "Range Arithmetic: " + check.message
                 : gs::app::arith_label(op) + " applied (" + s->caption() + "; Undo takes it back)");
      event(std::string("tree-sheet-arith:") + (check.state == FieldState::kError ? "error" : "ok"));
    }
    model_->touch();
  } else if (id == "sheet.swap") {
    if (auto* ps = model_->plo_sheet()) {
      if (ps->swap_with_other()) {
        status("Swapped with " + ps->other_label() + " (OK applies both seats; Cancel discards)");
        event("tree-sheet-swap:ok");
        model_->touch();
      } else {
        status(ps->has_other_seat() ? "Cannot swap while weights are read-only" : "No other seat to swap with");
      }
    } else if (auto* s = model_->sheet()) {
      if (s->swap_with_other()) {
        status("Swapped with " + s->other_label() + " (OK applies both seats; Cancel discards)");
        event("tree-sheet-swap:ok");
        model_->touch();
      } else {
        status(s->has_other_seat() ? "Both seats already have the same range" : "No other seat to swap with");
      }
    }
  } else if (id == "sheet.suits.reset") {
    if (auto* s = model_->sheet()) s->reset_suits();
    push_sheet();
    return;
  } else if (id == "sheet.tiles.pin") {
    if (auto* s = model_->sheet()) {
      const int cls = s->pinned_class() >= 0 ? s->pinned_class() : sheet_hover_;
      if (cls >= 0) s->toggle_pin(cls);
    }
    push_sheet();
    return;
  } else if (id == "sheet.tiles.lock") {
    if (auto* s = model_->sheet()) {
      const int cls = s->pinned_class() >= 0 ? s->pinned_class() : sheet_hover_;
      if (cls >= 0) s->toggle_class_lock(cls);
    }
    push_sheet();
    return;
  } else if (id == "sheet.lock.in_range") {
    if (auto* s = model_->sheet()) {
      s->lock_in_range();
      status("Locked " + std::to_string(s->locked_count()) + " in-range combos");
    }
    push_sheet();
    return;
  } else if (id == "sheet.lock.unlock_all") {
    if (auto* s = model_->sheet()) {
      s->unlock_all();
      status("Unlocked all combos");
    }
    push_sheet();
    return;
  } else if (id == "sheet.order.save") {
    if (model_->sheet()) open_save_order();
    return;
  } else if (id == "sheet.order.copy") {
    if (auto* s = model_->sheet()) {
      window_.invoke_copy_to_clipboard(ss(s->copy_hand_order()));
      status("Copied preflop hand order (“" + s->hand_order_title() + "”, 169 classes) to the clipboard");
    }
    return;
  } else if (id == "sheet.order.paste") {
    if (auto* s = model_->sheet()) {
      const std::string clip(window_.invoke_paste_from_clipboard());
      if (is_blank(clip)) {
        status("Paste Preflop Order: the clipboard is empty");
        return;
      }
      int count = 0;
      const auto check = s->paste_hand_order(clip, &count);
      if (check.state == FieldState::kError) {
        status("Paste Preflop Order: " + check.message);
        event("tree-sheet-order-paste:error");
      } else {
        status("Pasted preflop order (" + std::to_string(count) + " classes" +
               (count < gs::app::kNumClasses ? "; remaining filled from Default)" : ")"));
        event("tree-sheet-order-paste:ok");
        fill_hand_order_list();
      }
    }
    model_->touch();
  } else if (id == "sheet.order.reset") {
    if (auto* s = model_->sheet()) {
      s->reset_hand_order();
      fill_hand_order_list();
      status("Reset preflop hand order to Default");
    }
    model_->touch();
  } else if (id == "sheet.copy") {  // L4: the editor's Copy / Paste ▾ and From clipboard
    if (auto* ps = model_->plo_sheet()) {
      ps->end_text();
      window_.invoke_copy_to_clipboard(ss(ps->result()));
      status("Copied the range (" + ps->caption() + ") to the clipboard");
    } else if (auto* s = model_->sheet()) {
      s->end_text();
      window_.invoke_copy_to_clipboard(ss(s->result()));
      status("Copied the range (" + s->caption() + ") to the clipboard");
    }
    return;
  } else if (id == "sheet.paste") {
    const std::string text(window_.invoke_paste_from_clipboard());
    if (auto* ps = model_->plo_sheet()) {
      if (is_blank(text)) {
        status("From clipboard: the clipboard is empty");
        return;
      }
      const auto check = ps->replace_text(text, "Paste Range");
      status(check.state == FieldState::kError ? "From clipboard: " + check.message
                                               : "Pasted the range from the clipboard (Undo takes it back)");
      event(std::string("tree-sheet-paste:") + (check.state == FieldState::kError ? "error" : "ok"));
    } else if (auto* s = model_->sheet()) {
      if (is_blank(text)) {
        status("From clipboard: the clipboard is empty");
        return;
      }
      const auto check = s->replace_text(text, "Paste Range");
      status(check.state == FieldState::kError ? "From clipboard: " + check.message
                                               : "Pasted the range from the clipboard (Undo takes it back)");
      event(std::string("tree-sheet-paste:") + (check.state == FieldState::kError ? "error" : "ok"));
    }
    model_->touch();
  } else if (id == "sheet.save") {
    if (auto* ps = model_->plo_sheet()) open_save(ps->seat());
    else if (auto* s = model_->sheet()) open_save(s->seat());  // the editor's range (TreeTabModel::save_range)
    return;
  } else if (id.starts_with("sheet.range:")) {
    const size_t row = size_t(std::atoi(id.c_str() + 12));
    if (!model_->has_sheet() || row >= load_files_.size() || load_files_[row].empty()) return;
    std::string err;
    const auto text = gs::app::load_range_file(load_files_[row], &err);
    gs::app::FieldCheck check;
    if (text) {
      check = model_->plo_sheet() ? model_->plo_sheet()->replace_text(*text, "Load Range")
                                  : model_->sheet()->replace_text(*text, "Load Range");
    } else {
      check.state = FieldState::kError;
      check.message = err;
    }
    if (check.state != FieldState::kError) {
      status("Loaded “" + load_files_[row].stem().string() + "” into the editor (Undo takes it back)");
      event("tree-sheet-range:" + load_files_[row].filename().string());
    } else {
      status("Load Range: " + check.message);
    }
    model_->touch();
  } else if (id == "sheet.weights") {  // View ▸ Weights in Cells
    if (auto* ps = model_->plo_sheet()) ps->toggle_show_weights();
    else if (auto* s = model_->sheet()) s->toggle_show_weights();
    push_sheet();
    return;
  } else if (id == "sheet.ranges_folder") {
    if (host_.command) host_.command("file.ranges_folder");
    return;
  } else if (id == "sheet.ok" || id == "sheet.cancel") {
    if (auto* ps = model_->plo_sheet()) {
      ps->end_text();
      ps->end_slider();
      if (id == "sheet.ok" && ps->text_check().state == FieldState::kError) {
        status("The range text is invalid: " + ps->text_check().message);
        return;
      }
    } else if (model_->sheet()) {
      model_->sheet()->end_text();
      model_->sheet()->end_slider();
      if (id == "sheet.ok" && model_->sheet()->text_check().state == FieldState::kError) {
        status("The range text is invalid: " + model_->sheet()->text_check().message);
        return;
      }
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
    save_is_order_ = false;
    g.set_save_open(false);
    return;
  } else if (id == "config.copy_json") {
    window_.invoke_copy_to_clipboard(ss(model_->config_text()));
    status("Copied the setup (gs.spot/2 JSON) to the clipboard");
    return;
  } else if (id == "config.paste") {
    command("tree.paste_config");
    return;
  }
  refresh();
}

void TreeTabController::fill_range_list() {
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
}

void TreeTabController::fill_hand_order_list() {
  hand_orders_ = gs::app::list_hand_orders(app_.model().library_root());
  const std::string active_id = model_->sheet() ? model_->sheet()->hand_order_id() : std::string("default");
  if (active_id == "custom" && model_->sheet()) {
    hand_orders_.push_back({model_->sheet()->hand_order_title(), 0, false, false, "custom", {}});
  }
  std::vector<SheetHandOrderRow> rows;
  rows.reserve(hand_orders_.size());
  for (const auto& e : hand_orders_) {
    SheetHandOrderRow r{};
    r.title = ss(e.title);
    r.depth = e.depth;
    r.folder = e.folder;
    r.selected = !e.folder && e.id == active_id;
    rows.push_back(r);
  }
  pk::sync(*sheet_hand_orders_, rows);
}

void TreeTabController::open_load(int seat) {
  load_seat_ = seat;
  model_->set_active_seat(seat);
  fill_range_list();
  auto& g = window_.global<TreeState>();
  const auto* s = model_->setup();
  g.set_load_title(ss("Load Range into " + (s ? s->seat_label(seat) : std::string(seat ? "IP" : "OOP"))));
  g.set_load_open(true);
  if (host_.covered) host_.covered();
}

void TreeTabController::open_save(int seat) {
  save_is_order_ = false;
  save_seat_ = seat;
  model_->set_active_seat(seat);
  auto& g = window_.global<TreeState>();
  const auto* s = model_->setup();
  g.set_save_title(ss("Save " + (s ? s->seat_label(seat) : std::string("the")) + " range"));
  g.set_save_name(ss(model_->proposed_range_name(seat)));
  g.set_save_message("");
  g.set_save_hint("");
  g.set_save_replace(false);
  save_confirm_name_.clear();
  g.set_save_open(true);
  g.set_save_rev(++save_rev_);
  if (host_.covered) host_.covered();
}

void TreeTabController::open_save_order() {
  save_is_order_ = true;
  auto& g = window_.global<TreeState>();
  const auto* sh = model_->sheet();
  g.set_save_title("Save current preflop order");
  g.set_save_name(ss(sh ? sh->hand_order_title() : std::string("Custom Order")));
  g.set_save_message("");
  g.set_save_hint("Saved as a plain .txt in the library's PreflopOrders folder; \"/\" makes a subfolder.");
  g.set_save_replace(false);
  save_confirm_name_.clear();
  g.set_save_open(true);
  g.set_save_rev(++save_rev_);
  if (host_.covered) host_.covered();
}

void set_tree_probes_enabled(bool on) { g_tree_probes = on; }
bool tree_probes_enabled() { return g_tree_probes; }

TreeProbeRect tree_probe_rect(const TreeState& g, int slot, bool field) {
  const auto m = field ? g.get_field_probes() : g.get_control_probes();
  const auto r = m && slot >= 0 ? m->row_data(size_t(slot)) : std::nullopt;
  if (!r || (r->width <= 0 && r->height <= 0)) return {};
  return {r->x, r->y, r->width, r->height};
}

void TreeTabController::open_config_save() {
  auto& g = window_.global<TreeState>();
  g.set_config_save_name(ss(model_->proposed_config_name()));
  g.set_config_save_message("");
  g.set_config_save_replace(false);
  config_confirm_name_.clear();
  g.set_config_save_open(true);
  g.set_config_save_rev(++config_save_rev_);
  if (host_.covered) host_.covered();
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
    if (auto* ps = model_->plo_sheet()) {
      const auto text = gs::app::load_range_file(r[i].file, &err);
      if (text) {
        const auto check = ps->replace_text(*text, "Load Range");
        if (!check.ok()) err = check.message;
        push_sheet();
      }
    } else if (auto* s = model_->sheet()) {  // the sheet is open: the range goes into it (one undo step; L4: the box shows it)
      const auto text = gs::app::load_range_file(r[i].file, &err);
      if (text) {
        const auto check = s->replace_text(*text, "Load Range");
        if (!check.ok()) err = check.message;
        push_sheet();
      }
    } else if (model_->load_range(model_->active_seat(), r[i].file, &err)) {
      status("Loaded range “" + r[i].title + "” into " + (model_->active_seat() ? "IP" : "OOP"));
    }
    if (!err.empty()) status("Load Range: " + err);
    refresh();
    return true;
  }
  if ((id == "edit.undo" || id == "edit.redo") && model_->has_sheet()) {
    if (auto* ps = model_->plo_sheet()) {
      if (id == "edit.undo") ps->undo();
      else ps->redo();
    } else if (auto* s = model_->sheet()) {
      if (id == "edit.undo") s->undo();
      else s->redo();
    }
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
  if (id == "solver.go" && !model_->can_go()) {
    status("Go: " + model_->solve_block_reason());
    event("tree-go-blocked");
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
  // The right column's log follows the window's (the same model; Slint skips an unchanged tick).
  window_.global<TreeState>().set_log_scroll_tick(window_.get_log_scroll_tick());
  const bool shown = ws_->tab() == gs::app::Tab::kTree;
  if (shown && !shown_) reload_configs();  // files saved elsewhere since the tab was last on screen
  shown_ = shown;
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
  g.set_is_omaha(model_->is_omaha());
  g.set_is_pot_limit(model_->is_pot_limit());
  {
    std::vector<slint::SharedString> vlabels;
    for (const auto& l : model_->variant_labels()) vlabels.push_back(ss(l));
    pk::sync(*variant_options_, vlabels);
    g.set_variant_index(model_->variant_index());
    g.set_variant_label(vlabels.empty() ? ss("") : vlabels[size_t(std::clamp(model_->variant_index(), 0, int(vlabels.size()) - 1))]);
  }
  g.set_limit_pl_enabled(model_->limit_supported("pl"));
  g.set_limit_nl_enabled(model_->limit_supported("nl"));
  g.set_limit_pl_tip(ss(model_->limit_disabled_reason("pl")));
  g.set_limit_nl_tip(ss(model_->limit_disabled_reason("nl")));
  g.set_cap_max_label(ss(model_->cap_max_radio_text()));
  g.set_cap_mode_error(ss(model_->cap_mode_error()));
  g.set_pot_limit_preview(ss(model_->pot_limit_preview()));
  g.set_solve_block_text(ss(model_->solve_block_reason()));
  g.set_srp_flop_blocked(model_->is_srp_flop_blocked());
  g.set_solve_note(ss(model_->solve_note()));
  g.set_tree_editor_available(gs::app::feature_available(gs::app::Feature::kTreeEditor) && ws_ &&
                              ws_->supports_tree_editing());
  g.set_spr_text(ss(model_->spr_text()));
  push_fields();
  g.set_cap_limit(model_->flag("opt.cap_limit"));
  g.set_isomorphism(model_->flag("calc.isomorphism"));
  const std::string ff = model_->choice("opt.force_flop");
  g.set_force_flop(ff == "oop_bet" ? 1 : ff == "oop_check_ip_bet" ? 2 : 0);
  g.set_backend(model_->choice("calc.backend") == "cpu" ? 1 : 0);
  const std::string perf = model_->choice("calc.perf");
  g.set_perf(perf == "background" ? 1 : perf == "max" ? 2 : 0);
  g.set_tree_only(model_->flag("ui.tree_only"));
  g.set_one_size_bet(model_->flag("opt.one_size.bet.on"));
  g.set_one_size_raise(model_->flag("opt.one_size.raise.on"));
  g.set_merging_on(model_->flag("opt.merging.on"));
  g.set_cap_on(model_->flag("opt.cap.on"));
  g.set_accuracy_on(model_->flag("calc.accuracy.on"));
  g.set_max_seconds_on(model_->flag("calc.max_seconds.on"));
  {
    std::vector<slint::SharedString> opts;
    for (const auto& o : model_->stop_on_options()) opts.push_back(ss(o));
    pk::sync(*stop_on_options_, opts);
    g.set_stop_on_index(model_->stop_on_index());
    g.set_stop_on_suffix(ss(model_->stop_on_suffix()));
  }
  g.set_force_flop_allowed(s && s->start_street() == 0);
  g.set_extra_lines_text(ss(model_->extra_lines_text()));
  g.set_has_extra_lines(model_->has_extra_lines());
  g.set_spot_title(ss(ws_->document().doc().title()));
  push_layout();
  if (g.get_config_selected() >= 0 && model_->revision() != config_selected_rev_) g.set_config_selected(-1);
  std::vector<slint::SharedString> notes;
  for (const auto& n : model_->notes()) notes.push_back(ss(n));
  pk::sync(*notes_, notes);
  push_previews();
  push_sheet();
  push_picker();
  push_estimate();
}

void TreeTabController::push_fields() {
  std::vector<TreeFieldData> rows;
  const auto* setup = model_->setup();
  const int first = setup ? setup->start_street() : 0;
  for (size_t i = 0; i < model_->fields().size(); ++i) {
    const auto& f = model_->fields()[i];
    const std::string_view id = gs::app::setup_fields()[i].id;
    bool street_ok = true;  // a size box of a street before the board's is not in the tree
    for (int st = 0; st < first; ++st)
      if (id.starts_with("size." + std::string(SpotSetup::streets()[size_t(st)].id) + ".")) street_ok = false;
    TreeFieldData d{};
    d.text = ss(f.text);
    d.rev = int(f.rev);
    d.state = int(f.check.state);
    d.message = ss(f.check.message);
    d.summary = ss(f.check.summary);
    d.tip = ss(f.check.tip);
    d.enabled = f.enabled && street_ok;
    if (f.check.state == FieldState::kError && f.check.error_pos >= 0 && f.check.error_len > 0) {
      const auto [pref, span] = gs::app::error_span_strings(f.text, f.check.error_pos, f.check.error_len);
      d.error_prefix = ss(pref);
      d.error_span = ss(span);
    }
    rows.push_back(d);
  }
  pk::sync(*fields_, rows);
  const std::string reason = model_->build_block_reason();
  window_.global<TreeState>().set_blocked_text(ss(reason.empty() ? "" : "Build blocked: " + reason));
}

void TreeTabController::push_layout() {
  const auto* s = model_->setup();
  const int seats = s ? s->seat_count() : 2;
  const auto role = [s](int seat) { return s ? s->seat_role(seat) : std::string(seat == 0 ? "OOP" : "IP"); };
  const int first = s ? s->start_street() : 0;
  // Seat rows, in seat order (OOP first); the thumbnails are set by push_previews.
  std::vector<TreeSeat> seat_rows;
  for (int seat = 0; seat < seats; ++seat) {
    TreeSeat r = seats_->row_count() > size_t(seat) ? *seats_->row_data(size_t(seat)) : TreeSeat{};
    r.label = ss(s ? s->seat_label(seat) : SpotSetup::seat_key(seat));
    r.range_field = gs::app::field_index("range." + SpotSetup::seat_key(seat));
    r.stack_field = gs::app::field_index("stack." + SpotSetup::seat_key(seat));
    seat_rows.push_back(r);
  }
  pk::sync(*seats_, seat_rows);
  // Street boxes: one row per seat, the last to act on top (IP's row first, as the common layout draws it).
  if (size_boxes_.size() != size_t(seats)) {
    size_boxes_.clear();
    std::vector<TreeSizeRow> rows;
    for (int i = 0; i < seats; ++i) {
      size_boxes_.push_back(vec<TreeSizeBox>());
      TreeSizeRow r{};
      r.boxes = size_boxes_.back();
      rows.push_back(r);
    }
    pk::sync(*size_rows_, rows);
  }
  for (int row = 0; row < seats; ++row) {
    const int seat = seats - 1 - row;
    const std::string k = SpotSetup::seat_key(seat);
    const bool dont3 = s ? s->has_dont_3bet(seat) : seat == seats - 1;
    std::vector<TreeSizeBox> boxes;
    const auto streets = SpotSetup::streets();
    for (size_t st = 0; st < streets.size(); ++st) {
      const std::string street(streets[st].id);
      TreeSizeBox b{};
      b.title = ss(std::string(streets[st].title) + " " + role(seat));
      b.bet_field = gs::app::field_index("size." + street + "." + k + ".bet");
      b.raise_field = gs::app::field_index("size." + street + "." + k + ".raise");
      const bool donk = s ? s->has_donk(seat, int(st)) : false;
      b.donk_field = donk ? gs::app::field_index("size." + street + ".donk") : -1;
      b.allin_id = ss("opt.add_allin." + street + "." + k);
      b.allin = model_->flag("opt.add_allin." + street + "." + k);
      b.dont3_id = ss(dont3 ? "opt.dont_3bet." + street : std::string());
      b.dont3 = dont3 && model_->flag("opt.dont_3bet." + street);
      b.enabled = int(st) >= first;
      boxes.push_back(b);
    }
    pk::sync(*size_boxes_[size_t(row)], boxes);
  }
  // The copy buttons between the first two rows (the upper row is the last seat to act).
  if (seats >= 2) {
    auto& g = window_.global<TreeState>();
    g.set_copy_down_label(ss("Copy from " + role(seats - 1) + " to " + role(seats - 2)));
    g.set_copy_up_label(ss("Copy from " + role(seats - 2) + " to " + role(seats - 1)));
  }
}

void TreeTabController::push_previews() {
  const auto* s = model_->setup();
  const gs::app::CardMask board = s ? s->board_mask() : 0;
  const int seats = s ? s->seat_count() : 2;
  if (!model_->is_omaha()) {
    for (int seat = 0; seat < seats && seat < 2; ++seat) {  // preview_key_ and the feeds: today's two seats
      const auto& f = model_->field("range." + SpotSetup::seat_key(seat));
      const std::string key = f.value + "\n" + std::to_string(board);
      if (key == preview_key_[seat]) continue;
      preview_key_[seat] = key;
      auto& feed = seat == 0 ? oop_grid_ : ip_grid_;
      feed.apply(parsed_weights(f.value), board);
      if (seats_->row_count() > size_t(seat)) {
        TreeSeat r = *seats_->row_data(size_t(seat));
        r.grid = grid_data(feed);
        seats_->set_row_data(size_t(seat), r);
      }
    }
  }
  const auto b = s ? s->board() : std::vector<int32_t>{};
  board_.apply(b, 5, app_.settings().appearance.four_colour_deck);
}

void TreeTabController::menu_state(std::string_view id, MenuState& m) const {
  if (!ws_ || !model_) return;
  if (const gs::app::PloRangeSheet* ps = model_->plo_sheet()) {
    if (id == "edit.undo") {
      m.enabled = ps->can_undo();
      m.title = ps->undo_title();
    } else if (id == "edit.redo") {
      m.enabled = ps->can_redo();
      m.title = ps->redo_title();
    }
    return;
  }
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

void TreeTabController::push_plo_sheet(const gs::app::PloRangeSheet& s) {
  auto& g = window_.global<TreeState>();
  g.set_sheet_is_omaha(true);

  // Feed 169 top2s cells into sheet_grid_ (yellow range weight fill).
  const auto& cells = s.grid_cells();
  std::vector<float> w(gs::app::kNumClasses);
  std::vector<slint::SharedString> labels(gs::app::kNumClasses), texts(gs::app::kNumClasses),
      descs(gs::app::kNumClasses);
  std::vector<bool> blocked(gs::app::kNumClasses);
  for (size_t i = 0; i < gs::app::kNumClasses; ++i) {
    w[i] = cells[i].weight;
    labels[i] = ss(cells[i].label);
    texts[i] = ss(cells[i].text);
    descs[i] = ss(cells[i].description);
    blocked[i] = cells[i].blocked;
  }
  pk::sync(*sheet_grid_.weights, w);
  pk::sync(*sheet_grid_.labels, labels);
  pk::sync(*sheet_grid_.texts, texts);
  pk::sync(*sheet_grid_.descriptions, descs);
  pk::sync(*sheet_grid_.blocked, blocked);
  sheet_grid_.caption = s.caption();
  g.set_sheet_grid(grid_data(sheet_grid_));

  g.set_sheet_title(ss(s.title()));
  g.set_sheet_brush(s.brush());
  g.set_sheet_brush_text(ss(s.brush_field_text()));
  g.set_sheet_show_weights(s.show_weights());
  g.set_sheet_can_undo(s.can_undo());
  g.set_sheet_can_redo(s.can_redo());
  g.set_sheet_from_to(s.from_to_mode());
  g.set_sheet_top_from(float(s.top_from()));
  g.set_sheet_top_to(float(s.top_to()));
  g.set_sheet_top_from_text(ss(s.top_from_text()));
  g.set_sheet_top_to_text(ss(s.top_to_text()));
  g.set_sheet_has_other_seat(s.has_other_seat());
  g.set_sheet_swap_label(ss(s.has_other_seat() ? "Swap with " + s.other_label() : std::string("Swap")));
  g.set_sheet_swap_tip(ss(s.has_other_seat() ? "Exchange this range with " + s.other_label() + "'s (applied on OK)"
                                             : std::string("No other seat to swap with")));

  // Suit-class chips.
  std::vector<PloSheetSuitChip> chips;
  for (const auto& c : gs::app::plo_suit_chips(s.variant())) {
    PloSheetSuitChip d{};
    d.chip = int(c.chip);
    d.label = ss(c.label);
    d.tip = ss(c.tip);
    d.checked = (s.suit_classes() & (1u << uint8_t(c.chip))) != 0;
    chips.push_back(std::move(d));
  }
  pk::sync(*sheet_plo_suit_chips_, chips);

  // Class tree rows (Pairs > Suits).
  std::vector<PloSheetClassRow> crows;
  for (const auto& r : s.class_rows()) {
    PloSheetClassRow d{};
    d.label = ss(r.label);
    d.depth = r.depth;
    d.expandable = r.expandable;
    d.expanded = r.expanded;
    d.share_text = ss(gs::app::NumberFormat::fixed(r.share_pct, 1) + "%");
    d.weight = r.mean_weight;
    d.weight_text = ss(std::to_string(int(std::llround(double(r.mean_weight) * 100.0))) + "%");
    crows.push_back(std::move(d));
  }
  pk::sync(*sheet_plo_classes_, crows);

  // Rankings & noise note (or disabled reason).
  std::vector<slint::SharedString> rks;
  for (const auto& rk : s.rankings()) rks.push_back(ss(rk.label));
  pk::sync(*sheet_plo_rankings_, rks);
  g.set_sheet_plo_ranking_available(s.ranking_available());
  if (s.ranking_available() && g.get_sheet_plo_ranking_index() != s.ranking_index())
    g.set_sheet_plo_ranking_index(s.ranking_index());
  g.set_sheet_plo_ranking_note(ss(s.ranking_available() ? s.ranking_noise_note() : s.ranking_disabled_reason()));
  g.set_sheet_plo_can_simplify(s.can_simplify());
  g.set_sheet_plo_offer_weights(s.offer_store_as_weights());
  g.set_sheet_plo_weights_notice(ss(s.weights_notice()));
  g.set_sheet_plo_interpreted_as(ss(s.interpreted_as()));
  g.set_sheet_plo_error_prefix(ss(s.error_prefix()));
  g.set_sheet_plo_error_span(ss(s.error_span()));

  // Minimal File / Copy / Selection / View pull-down menus for PLO sheet.
  {
    const std::string mkey = "plo|" + std::string(s.show_weights() ? "1" : "0");
    if (mkey != sheet_menus_key_) {
      sheet_menus_key_ = mkey;
      auto make_menu = [](const char* title, std::initializer_list<SheetMenuItem> items) {
        SheetMenu m{};
        m.title = ss(title);
        m.items = std::make_shared<slint::VectorModel<SheetMenuItem>>(std::vector<SheetMenuItem>(items));
        return m;
      };
      std::vector<SheetMenu> menus;
      menus.push_back(make_menu("File", {{"Save Current Range…", "sheet.save", true, false},
                                         {"Open Ranges Folder", "sheet.ranges_folder", true, false}}));
      menus.push_back(make_menu("Copy / Paste", {{"Copy Range", "sheet.copy", true, false},
                                                 {"Paste From Clipboard", "sheet.paste", true, false}}));
      menus.push_back(make_menu("Selection", {{"Select All", "sheet.all", true, false},
                                              {"Clear", "sheet.clear", true, false},
                                              {"Invert", "sheet.invert", true, false}}));
      menus.push_back(make_menu("View", {{"Weights in Cells", "sheet.weights", true, s.show_weights()}}));
      sheet_menus_->set_vector(menus);
    }
  }

  const std::string ok_error = model_->sheet_error();
  const bool text_error = s.text_check().state == FieldState::kError;
  g.set_sheet_text_state(!text_error && !ok_error.empty() ? int(FieldState::kError) : int(s.text_check().state));
  g.set_sheet_message(ss(text_error ? s.text_check().message : !ok_error.empty() ? "OK: " + ok_error : s.caption()));
  if (!sheet_was_open_ || s.text_revision() != sheet_seen_rev_) {
    sheet_was_open_ = true;
    sheet_seen_rev_ = s.text_revision();
    g.set_sheet_text(ss(s.text()));
    g.set_sheet_text_rev(++sheet_text_rev_);
  }
}

void TreeTabController::push_sheet() {
  auto& g = window_.global<TreeState>();
  const gs::app::PloRangeSheet* ps = model_->plo_sheet();
  const gs::app::RangeSheet* s = model_->sheet();
  const bool open = ps != nullptr || s != nullptr;
  if (open && !g.get_sheet_open() && host_.covered) host_.covered();  // the range editor opens
  g.set_sheet_open(open);
  // Edit ▸ Undo / Redo follow the sheet while it is open (menu_state), and the document again once it closes.
  const std::string menu_key = ps ? ps->undo_title() + "\n" + ps->redo_title()
                                  : s ? s->undo_title() + "\n" + s->redo_title()
                                      : std::string();
  if (menu_key != sheet_menu_key_) {
    sheet_menu_key_ = menu_key;
    if (host_.menus) host_.menus();
  }
  if (!open) {
    sheet_was_open_ = false;
    sheet_hover_ = -1;
    g.set_sheet_is_omaha(false);
    g.set_sheet_plo_error_prefix(ss(""));
    g.set_sheet_plo_error_span(ss(""));
    return;
  }
  if (ps) {
    push_plo_sheet(*ps);
    return;
  }
  g.set_sheet_is_omaha(false);
  g.set_sheet_plo_error_prefix(ss(""));
  g.set_sheet_plo_error_span(ss(""));
  sheet_grid_.apply(s->weights(), s->board());
  push_sheet_tiles();
  g.set_sheet_grid(grid_data(sheet_grid_));
  g.set_sheet_title(ss(s->title()));
  g.set_sheet_brush(s->brush());
  g.set_sheet_brush_text(ss(s->brush_field_text()));
  g.set_sheet_show_weights(s->show_weights());
  push_sheet_menus(*s);
  g.set_sheet_can_undo(s->can_undo());
  g.set_sheet_can_redo(s->can_redo());
  // U6 state: suits, locks, pin, hand orders, Top-X % / From-To, Swap.
  {
    std::vector<bool> suit_on;
    suit_on.reserve(size_t(s->hand_cards()) * 4);
    for (int row = 0; row < s->hand_cards(); ++row)
      for (int st = 0; st < 4; ++st) suit_on.push_back(s->suit_on(row, st));
    pk::sync(*sheet_suit_on_, suit_on);
    g.set_sheet_suits_filtered(s->suits_filtered());
    g.set_sheet_pinned_class(s->pinned_class());
    const auto lc = s->locked_classes();
    std::vector<int> locked_cls;
    for (int k = 0; k < gs::app::kNumClasses; ++k)
      if (lc[size_t(k)]) locked_cls.push_back(k);
    pk::sync(*sheet_locked_cells_, locked_cls);
    g.set_sheet_locked_count(s->locked_count());
    g.set_sheet_order_title(ss(s->hand_order_title()));
    g.set_sheet_from_to(s->from_to_mode());
    g.set_sheet_top_from(float(s->top_from()));
    g.set_sheet_top_to(float(s->top_to()));
    g.set_sheet_top_from_text(ss(s->top_from_text()));
    g.set_sheet_top_to_text(ss(s->top_to_text()));
    g.set_sheet_has_other_seat(s->has_other_seat());
    g.set_sheet_swap_label(ss(s->has_other_seat() ? "Swap with " + s->other_label() : std::string("Swap")));
    g.set_sheet_swap_tip(ss(s->has_other_seat() ? "Exchange this range with " + s->other_label() + "'s (applied on OK)"
                                                : std::string("No other seat to swap with")));
  }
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

// L4 + U6: the editor's pull-down menus and presets dropdown from the app core (rebuilt only on change).
void TreeTabController::push_sheet_menus(const gs::app::RangeSheet& s) {
  const auto menus = s.menus();
  const auto presets = s.preset_menu_items();
  std::string key;
  for (const auto& m : menus) {
    key += m.title + "\n";
    for (const auto& it : m.items) key += it.title + "\t" + it.id + char('0' + it.enabled) + char('0' + it.checked) + "\n";
  }
  key += "---presets---\n";
  for (const auto& it : presets) key += it.title + "\t" + it.id + char('0' + it.enabled) + char('0' + it.checked) + "\n";
  if (key == sheet_menus_key_) return;
  sheet_menus_key_ = key;
  std::vector<SheetMenu> v;
  for (const auto& m : menus) {
    std::vector<SheetMenuItem> items;
    for (const auto& it : m.items) items.push_back({ss(it.title), ss(it.id), it.enabled, it.checked});
    v.push_back({ss(m.title), std::make_shared<slint::VectorModel<SheetMenuItem>>(std::move(items))});
  }
  sheet_menus_->set_vector(std::move(v));
  std::vector<SheetMenuItem> pv;
  pv.reserve(presets.size());
  for (const auto& it : presets) pv.push_back({ss(it.title), ss(it.id), it.enabled, it.checked});
  pk::sync(*sheet_presets_, pv);
}

// L4 + U6: the combo tiles of the hovered or pinned class, all at once (interactive per-combo editing & locks).
void TreeTabController::push_sheet_tiles() {
  auto& g = window_.global<TreeState>();
  const gs::app::RangeSheet* s = model_->sheet();
  const int cls = s && s->pinned_class() >= 0 ? s->pinned_class() : sheet_hover_;
  std::vector<TreeComboTile> tiles;
  std::string title;
  if (s && cls >= 0 && cls < gs::app::kNumClasses) {
    title = gs::app::class_table()[size_t(cls)].name;
    for (const auto& t : s->combo_tiles(cls)) {
      TreeComboTile x{};
      x.combo = t.combo;
      std::vector<TreeTileCard> cards;
      std::string name;
      for (const int c : t.cards) {
        cards.push_back({ss(std::string(1, gs::app::rank_char(gs::app::card_rank(c)))), gs::app::card_suit(c)});
        name += gs::app::card_name(c);
      }
      x.name = ss(name);
      x.cards = std::make_shared<slint::VectorModel<TreeTileCard>>(std::move(cards));
      x.weight = t.blocked ? 0.0f : t.weight;
      x.text = ss(t.blocked ? std::string("blocked") : NumberFormat::fixed(t.weight, 2));
      x.blocked = t.blocked;
      x.locked = t.locked;
      x.suit_match = t.suit_match;
      tiles.push_back(x);
    }
  }
  pk::sync(*sheet_tiles_, tiles);
  g.set_sheet_tiles_title(ss(title));
  g.set_sheet_tiles_pinned(s && s->pinned_class() >= 0);
  g.set_sheet_tiles_locked(s && cls >= 0 && s->class_all_locked(cls));
  const gs::app::TileGrid grid = gs::app::tile_grid(int(tiles.size()));  // every combo at once
  g.set_sheet_tile_columns(grid.columns);
  g.set_sheet_tile_rows(grid.rows);
  if (s) g.set_sheet_hand_cards(s->hand_cards());
}

void TreeTabController::push_picker() {
  auto& g = window_.global<TreeState>();
  if (model_->board_picker_open() && !g.get_picker_open() && host_.covered) host_.covered();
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
    case gs::api::JobState::kFinished:
      t = job.progress().stop_reason.empty() ? "Finished." : "Finished: " + job.progress().stop_reason + ".";
      break;
    case gs::api::JobState::kFailed:
      t = "Failed: " + job.progress().error.message +
          (job.progress().error.code == gs::api::Code::kOutOfMemory
               ? " — close other windows or reduce bet sizes."
               : "");
      break;
    default: break;
  }
  if (job.stale()) t += " The setup changed since the build: Rebuild to apply it.";
  auto& g = window_.global<TreeState>();
  g.set_job_phase(phase);
  g.set_job_phase_text(ss(t));
  // The big line under the buttons: the last measured exploitability, with the iteration and time.
  const auto pct = job.metric("exploitability_pct");
  const auto& pr = job.progress();
  const bool solved_state = st == gs::api::JobState::kRunning || st == gs::api::JobState::kStopping ||
                            st == gs::api::JobState::kStopped || st == gs::api::JobState::kFinished;
  // UA6: widths that hold while the numbers change (gs::app::live; the line's box is as wide as its template).
  g.set_exploit_text(ss(pct && solved_state
                            ? "Exploitable for " + gs::app::live::fixed_width(*pct, 3, 3) + " % of the pot per hand"
                            : std::string()));
  const std::string gains = job.stats().gains;
  g.set_exploit_detail(ss(pct && solved_state ? "it " + gs::app::live::iteration(pr.iteration) + " · " +
                                                    gs::app::live::elapsed(pr.elapsed_s) +
                                                    (gains.empty() ? "" : " · " + gains) +
                                                    (pr.stop_reason.empty() ? "" : " · " + pr.stop_reason)
                                              : std::string()));
  g.set_can_calc(ws_->can("nav.refresh"));
  // Build waits for valid fields; Go also respects Omaha exact-solve guards (PL7a §3.3).
  window_.set_can_build(ws_->can("tree.build") && model_->can_build());
  window_.set_can_go(ws_->can("solver.go") && model_->can_go());
}

}  // namespace isolver
