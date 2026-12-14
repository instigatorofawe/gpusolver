#include "app/game_chooser.hpp"

#include <algorithm>
#include <array>

#include "app/preflop.hpp"
#include "app/spot_templates.hpp"
#include "app/three_way.hpp"

namespace gs::app {

namespace {

// File ▸ New's games, in menu order. The titles name the game first (unified_app.md §3.6); the details say what its
// setup tab holds.
constexpr std::array kGames = {
    GameEntry{GameKind::kPreflop, "preflop", "NLHE preflop / blueprint",
              "Seats, stacks, rake; postflop on or off (an abstracted blueprint)",
              "Opens the preflop setup with the 6-max 100bb game; its presets and fields change the rest.",
              Feature::kAlways},
    GameEntry{GameKind::kHeadsUpPostflop, "hu_postflop", "NLHE heads-up postflop", "Board, ranges, tree",
              "Opens the tree-building setup with the first template's flop, ranges and sizes.", Feature::kAlways},
    // UA4 (after MC14): the 3-way postflop game (three_way.hpp), solved by nlhe_mccfr over card buckets.
    GameEntry{GameKind::kThreeWayPostflop, "3way_postflop", "NLHE 3-way postflop",
              "Board, three ranges, stacks, bet menu (abstracted)",
              "Opens the 3-way setup with SB, BB and the button on QsJh2h; nlhe_mccfr solves it over card buckets.",
              Feature::kThreeWayPostflop},
    // PL7a (plo_ui.md §3.1): PLO heads-up postflop (hu_postflop_omaha) and PLO preflop / blueprint (nlhe_mccfr).
    GameEntry{GameKind::kPloHeadsUpPostflop, "plo_hu_postflop", "PLO heads-up postflop",
              "Board, four-card ranges, pot-limit tree",
              "Opens the tree-building setup with a PLO4 pot-limit turn root, ranges and sizes.",
              Feature::kPloHeadsUp},
    GameEntry{GameKind::kPloPreflop, "plo_preflop", "PLO preflop / blueprint",
              "Seats, stacks, rake, pot-limit rules; postflop on or off",
              "Opens the preflop setup with a heads-up PLO4 100bb pot-limit game.",
              Feature::kPloPreflop},
};

}  // namespace

std::span<const GameEntry> game_catalog() { return kGames; }

std::vector<GameEntry> available_games() {
  std::vector<GameEntry> out;
  for (const auto& g : kGames)
    if (feature_available(g.feature)) out.push_back(g);
  return out;
}

const GameEntry* find_game(GameKind kind) {
  for (const auto& g : kGames)
    if (g.kind == kind) return &g;
  return nullptr;
}

const GameEntry* find_game(std::string_view key) {
  if (key == "hu" || key == "heads_up_postflop" || key == "postflop") key = "hu_postflop";
  if (key == "blueprint") key = "preflop";
  for (const auto& g : kGames)
    if (g.key == key) return &g;
  return nullptr;
}

bool game_offered(GameKind kind) {
  const GameEntry* g = find_game(kind);
  return g && feature_available(g->feature);
}

std::string_view game_key(GameKind kind) {
  const GameEntry* g = find_game(kind);
  return g ? g->key : std::string_view();
}

GameKind game_kind_of_spot(std::string_view spot_or_doc_json) {
  const bool omaha = is_omaha_spot(spot_or_doc_json);
  if (is_preflop_spot(spot_or_doc_json)) return omaha ? GameKind::kPloPreflop : GameKind::kPreflop;
  if (omaha) return GameKind::kPloHeadsUpPostflop;
  return spot_seat_count(spot_or_doc_json) == 3 ? GameKind::kThreeWayPostflop : GameKind::kHeadsUpPostflop;
}

std::optional<SpotDocument> new_game_document(GameKind kind, const std::filesystem::path& templates_dir) {
  if (!game_offered(kind)) return std::nullopt;
  switch (kind) {
    case GameKind::kPreflop: {
      const auto& presets = preflop_presets();
      if (presets.empty()) return std::nullopt;
      return preflop_document(presets.front().setup);
    }
    case GameKind::kHeadsUpPostflop:
      return default_spot_document(templates_dir);
    case GameKind::kThreeWayPostflop:  // UA4: the 3-way setup tab's default game
      return three_way_document();
    case GameKind::kPloHeadsUpPostflop:  // PL7a: PLO4 pot-limit turn root on hu_postflop_omaha
      return default_plo_spot_document();
    case GameKind::kPloPreflop: {  // PL7a: HU PLO4 100bb pot-limit preflop / blueprint on nlhe_mccfr
      const auto& presets = plo_preflop_presets();
      if (presets.empty()) return std::nullopt;
      return preflop_document(presets.front().setup);
    }
  }
  return std::nullopt;
}

std::optional<GameKind> last_game(const UiStateStore& s) {
  const GameEntry* g = find_game(std::string_view(s.last_new_game()));
  if (!g || !feature_available(g->feature)) return std::nullopt;
  return g->kind;
}

void set_last_game(UiStateStore& s, GameKind kind) { s.set_last_new_game(std::string(game_key(kind))); }

// ---- GameChooser ----------------------------------------------------------------------------------------------

GameChooser::GameChooser(GameKind preselect) : rows_(available_games()) {
  if (!select(preselect)) select(kDefaultGame);
}

bool GameChooser::select(int row) {
  if (row < 0 || size_t(row) >= rows_.size()) return false;
  selected_ = row;
  return true;
}

bool GameChooser::select(GameKind kind) {
  for (size_t i = 0; i < rows_.size(); ++i)
    if (rows_[i].kind == kind) {
      selected_ = int(i);
      return true;
    }
  return false;
}

void GameChooser::move(int delta) {
  if (rows_.empty()) return;
  selected_ = std::clamp(selected_ + delta, 0, int(rows_.size()) - 1);
}

std::string GameChooser::message() const {
  return "Choose the game to set up. Return opens the selected one; Escape keeps this window as it is.";
}

// ---- The launch window ----------------------------------------------------------------------------------------

LaunchPlan plan_launch(const LaunchInputs& in) {
  LaunchPlan p;
  if (in.files_or_urls || in.restored) return p;
  p.untitled = true;
  p.after_recovery = in.recovery_offered;
  if (in.forced && game_offered(*in.forced)) {
    p.kind = *in.forced;
    return p;
  }
  if (!in.restore_state) return p;  // --no-restore: the deterministic default, no question
  p.chooser = in.show_chooser;
  if (in.last && game_offered(*in.last)) p.kind = *in.last;
  return p;
}

}  // namespace gs::app
