// C3' app core, UA3 (unified_app.md §3.6, docs/design/ua3.md): one way to start any solve.
//
// * The games of File ▸ New, listed by game first: "NLHE preflop / blueprint" (seats, stacks, rake, postflop on or
//   off: the preflop setup tab) and "NLHE heads-up postflop" (board, ranges, tree: the tree-building tab). The
//   catalogue also holds "NLHE 3-way postflop" (UA4, after MC14) behind Feature::kThreeWayPostflop: hidden until
//   that package builds its document and flips the switch (the hide-unbuilt rule, features.hpp).
// * The chooser sheet's state (GameChooser): the visible games, the selection (arrow keys, clicks), Return.
// * The kind used last ("files.last_new_game" in the window-state file, UiStateStore): the chooser preselects it,
//   so Return at launch goes straight to it.
// * The launch decision (plan_launch): what a launch with nothing to reopen opens.
//
// No new file kinds: gs.spot/2 covers every game (start.street and the seats decide the kind). Toolkit-free; UI
// thread only (the chooser), any thread (the rest).
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "app/features.hpp"
#include "app/spot_document.hpp"
#include "app/ui_state.hpp"

namespace gs::app {

enum class GameKind : uint8_t {
  kPreflop = 0,            // NLHE preflop or blueprint (an N-seat preflop-rooted spot; MC7, MC7b)
  kHeadsUpPostflop = 1,    // NLHE heads-up postflop (the HU engine's flop / turn / river spots)
  kThreeWayPostflop = 2,   // UA4: NLHE 3-way postflop (after MC14)
  kPloHeadsUpPostflop = 3, // PL7a: PLO heads-up postflop (hu_postflop_omaha)
  kPloPreflop = 4,         // PL7a: PLO preflop or blueprint (nlhe_mccfr variant backend)
};

// PL7a (plo_ui.md §3.1): structural helpers so setup controllers are shared across variant families.
constexpr bool is_preflop(GameKind kind) {
  return kind == GameKind::kPreflop || kind == GameKind::kPloPreflop;
}
constexpr std::string_view variant_family(GameKind kind) {
  return (kind == GameKind::kPloHeadsUpPostflop || kind == GameKind::kPloPreflop) ? "omaha" : "nlhe";
}

struct GameEntry {
  GameKind kind;
  std::string_view key;     // stored as the last kind and named by --new-game: "preflop", "hu_postflop", ...
  std::string_view title;   // "NLHE preflop / blueprint"
  std::string_view detail;  // what its setup holds: "Seats, stacks, rake; postflop on or off"
  std::string_view opens;   // what the new window starts with
  Feature feature;          // kAlways, or the package switch that shows it
};

// Every game in File ▸ New's order, offered or not (the extension point: UA4 fills in its entry's document and
// flips Feature::kThreeWayPostflop).
std::span<const GameEntry> game_catalog();
// The games File ▸ New offers now (feature_available).
std::vector<GameEntry> available_games();
const GameEntry* find_game(GameKind kind);
const GameEntry* find_game(std::string_view key);  // by key; also "hu" and "heads_up_postflop" for the HU game
bool game_offered(GameKind kind);
std::string_view game_key(GameKind kind);
// The deterministic default (--no-restore, the gates, a first launch): heads-up postflop.
inline constexpr GameKind kDefaultGame = GameKind::kHeadsUpPostflop;

// The kind of a spot (gs.spot/2 text or a gs.spotdoc/2 holding one): inspects game.variant first (missing = "nlhe"),
// then preflop-rooted, then seat count (3 -> kThreeWayPostflop for NLHE, else heads-up postflop).
GameKind game_kind_of_spot(std::string_view spot_or_doc_json);

// The untitled document a game starts with: preflop -> the first preflop preset (6-max 100bb, the user's game;
// preflop_presets()); heads-up postflop -> default_spot_document(templates_dir) (the first template). nullopt for a
// game not offered.
std::optional<SpotDocument> new_game_document(GameKind kind, const std::filesystem::path& templates_dir = {});

// ---- The kind used last (UiStateStore::last_new_game, "files.last_new_game" in state.json) ----------------------
// The stored kind when it names a game that is offered, else nullopt (an unknown key from a newer build, or UA4's
// kind while it is hidden, falls back to the default).
std::optional<GameKind> last_game(const UiStateStore& s);
void set_last_game(UiStateStore& s, GameKind kind);

// ---- The chooser sheet ----------------------------------------------------------------------------------------
class GameChooser {
 public:
  // Rows are available_games(); `preselect` is selected when offered, else kDefaultGame.
  explicit GameChooser(GameKind preselect = kDefaultGame);
  const std::vector<GameEntry>& rows() const { return rows_; }
  int selected() const { return selected_; }
  GameKind selected_kind() const { return rows_[size_t(selected_)].kind; }
  bool select(int row);         // false when out of range
  bool select(GameKind kind);   // false when not offered
  void move(int delta);         // the arrow keys: clamped to the list
  std::string title() const { return "New"; }
  std::string message() const;  // the line under the title

 private:
  std::vector<GameEntry> rows_;
  int selected_ = 0;
};

// ---- The launch window (unified_app.md §3.6, added by the user 2026-12-09) -------------------------------------
struct LaunchInputs {
  bool files_or_urls = false;      // files or isolver:// links on the command line (or handed over by the OS)
  bool restored = false;           // session restore reopened at least one document
  bool restore_state = true;       // false: --no-restore (and the smoke, e2e and perf runs)
  std::optional<GameKind> forced;  // --new-game KIND
  std::optional<GameKind> last;    // last_game() of the window state
  bool show_chooser = true;        // Settings ▸ Files ▸ "Show the game chooser when nothing is reopened"
  bool recovery_offered = false;   // the crash-recovery question is asked (answered later, by the user)
};
struct LaunchPlan {
  bool untitled = false;  // open an untitled window (nothing else was opened)
  bool chooser = false;   // ...showing File ▸ New's game chooser over it
  GameKind kind = kDefaultGame;  // the untitled window's kind (and the chooser's preselection)
  // The untitled window waits for the crash-recovery answer: documents it restores count as restored (no untitled
  // window); Discard, Cancel or a restore that opened nothing go on with the plan.
  bool after_recovery = false;
};
// Files, links or a restored session: nothing more (unchanged by UA3). Otherwise an untitled window: of the forced
// kind without the chooser; without window state (--no-restore) of the default kind without the chooser; else of the
// last kind (default when none), with the chooser over it, that kind preselected, unless the setting turns the
// chooser off. With the crash-recovery question asked, the untitled window waits for its answer.
LaunchPlan plan_launch(const LaunchInputs& in);

}  // namespace gs::app
