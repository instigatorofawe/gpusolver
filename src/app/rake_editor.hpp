// C3' app core, UA5 (unified_app.md §3.8, docs/design/ua5.md): the rake editor sheet's model, one sheet for both
// setup tabs. On the left the rake library (built-in structures, then the user's); on the right the structure being
// edited: name, rake %, cap (empty: none), no flop no drop, and a tier table (players >= N -> cap, counted as players
// dealt in or players who saw the flop), with a live line in words. Everything is in big blinds.
//
// Opened from the preflop tab's Rake choice ("Custom..."), "Use" writes the structure into the document's game.rake
// (the controller calls PreflopTabModel::apply_rake); opened from the heads-up tree tab it manages the library (Save,
// Delete) for the tab's "from structure" picker. Save puts the draft in the library under its name and writes the
// library file at once. Toolkit-free; UI thread only.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "app/rake_library.hpp"

namespace gs::app {

class RakeEditorModel {
 public:
  explicit RakeEditorModel(RakeLibrary& library);

  enum class Purpose : uint8_t { kLibrary, kPreflop };  // kPreflop: the sheet offers Use (the document's rake)
  // Opens on `start` (selected in the list when the library has the same rake under that name or another).
  void open(const RakeStructure& start, Purpose purpose);
  void close() { open_ = false; ++revision_; }
  bool is_open() const { return open_; }
  Purpose purpose() const { return purpose_; }

  // ---- The library list (built-ins first).
  const std::vector<RakeStructure>& entries() const { return entries_; }
  int selected() const { return selected_; }  // -1: the draft is no entry (edited, or new)
  void select(int index);                    // loads the entry into the draft
  void library_changed();                   // another window saved or deleted: the list again, the draft kept

  // ---- The draft. Text fields: kName, kPct ("5"), kCap ("4", empty = no cap). A field keeps what was typed;
  // message() says what is wrong with it ("" when valid).
  enum Field : int { kName = 0, kPct, kCap, kFieldCount };
  const std::string& text(int field) const;
  std::string message(int field) const;
  void set_text(int field, const std::string& text);
  bool no_flop_no_drop() const { return no_flop_no_drop_; }
  void set_no_flop_no_drop(bool on);
  int tier_by() const { return by_saw_flop_ ? 1 : 0; }  // 0 players dealt in, 1 players who saw the flop
  void set_tier_by(int by);
  struct TierRow {
    std::string players, cap;  // as typed: "3", "2"
    std::string message;       // what is wrong with the row ("" when valid)
  };
  const std::vector<TierRow>& tiers() const { return tiers_; }
  // A row below the last: one more player, the last cap (or the cap). False at kMaxRakeTierRows.
  bool add_tier();
  void remove_tier(int row);
  void set_tier_players(int row, const std::string& text);
  void set_tier_cap(int row, const std::string& text);

  // The draft as a structure when every field is valid (named as the name field), else nullopt.
  std::optional<RakeStructure> draft() const;
  std::string summary() const;  // the live line: rake_summary(draft), or the first problem
  std::string error() const;    // the first problem ("" when the rake is valid; the name is not needed for Use)
  bool can_use() const { return purpose_ == Purpose::kPreflop && error().empty(); }

  // ---- Library actions.
  bool can_save() const;          // a valid rake with a name that is not a built-in's
  std::string save_note() const;  // "Adds “Club 6-max” to the library", "Replaces “Club 6-max”", why not
  // Puts the draft in the library under its name (replacing the user's structure of that name; a rename is a save
  // under the new name, then Delete of the old one) and writes the library file. False with `error` when refused or
  // not written (the library keeps the structure in memory then). `note`: RakeLibrary::save's (an unreadable library
  // file moved aside first).
  bool save(std::string* error = nullptr, std::string* note = nullptr);
  bool can_delete() const;  // the selected entry is the user's
  bool remove_selected(std::string* error = nullptr, std::string* note = nullptr);

  RakeLibrary& library() { return lib_; }
  uint64_t revision() const { return revision_; }

 private:
  void load(const RakeStructure& s);
  void refresh_entries();
  void touch();  // the draft changed: the selection follows it
  std::string field_message(int field) const;

  RakeLibrary& lib_;
  bool open_ = false;
  Purpose purpose_ = Purpose::kLibrary;
  std::vector<RakeStructure> entries_;
  int selected_ = -1;
  std::string fields_[kFieldCount];
  bool no_flop_no_drop_ = true;
  bool by_saw_flop_ = false;
  std::vector<TierRow> tiers_;
  uint64_t revision_ = 0;
};

}  // namespace gs::app
