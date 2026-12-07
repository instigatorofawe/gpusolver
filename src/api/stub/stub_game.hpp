// Synthetic HU postflop game for the W0 stub facade (no solver): a small S3-like betting tree over the
// spot's board, pot and stack, with deterministic pseudo-random strategies and values that converge with
// the iteration count. It serves C1 queries so SolverKit, the fixtures dumper and UI work can run before the
// real engine is wired in (E5). Nothing here is used by the real engine.
//
// Tree rules (S3-like): flop bet 33% pot, no flop raise; turn and river bet 75% pot, raise 3x, one raise
// per street; a size that does not leave chips behind becomes all-in; after an all-in call the remaining
// cards are dealt as runout chance nodes. Suit isomorphism follows the engine (isomorphism.hpp,
// node_paths.md §2): two suits are interchangeable when the root (spot) board holds the same ranks in both
// and no card dealt after the root has either suit (ranges are treated as suit-symmetric); a dealt card is
// solved through the card of the same rank with the smallest interchangeable suit.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "gpusolver/api/types.hpp"

namespace gs::api::stub {

struct StubSpot {
  std::vector<int> board;  // display cards (cards.hpp numbering)
  int64_t pot = 55, stack = 975;
  std::array<std::string, 2> seat_ids{"BB", "BTN"};
  std::array<std::string, 2> ranges;          // range text per seat
  std::array<std::vector<float>, 2> weights;  // 1326 per seat
  std::string spot_json;
};
// Reads board, pot, stacks, player ids and ranges from gs.spot/1 text (or a gs.spotdoc/1 document holding
// one) with a tolerant scanner (the real parser is E4's); missing fields fall back to S3 QsJh2h with the SRP
// ranges (empty text = the default spot). Throws std::invalid_argument when non-empty text is not a
// well-formed JSON object with a "schema": "gs.spot/1" member, or on a bad board, pot, stack or range, so
// Build reaches Failed with Progress.error set.
StubSpot parse_stub_spot(const std::string& spot_json);

struct GameState {
  NodeKind kind = NodeKind::kDecision;
  Street street = Street::kFlop;
  std::vector<int> board;               // display cards
  std::array<int64_t, 2> street_commit{};  // this street
  std::array<int64_t, 2> total_commit{};   // since the spot root
  int actor = 0;
  int raises = 0;
  bool oop_checked = false;
  bool allin_called = false;
  int folder = -1;
};

struct Step {  // one path step from a node
  std::string token, pio_token;
  Action action;  // decision steps
  int card = -1;  // chance steps
};

class StubGame {
 public:
  explicit StubGame(StubSpot spot);
  const StubSpot& spot() const { return spot_; }

  GameState root() const;
  std::vector<Action> actions(const GameState& s) const;  // decision node actions, engine order
  GameState apply(const GameState& s, const Action& a) const;
  GameState deal(const GameState& s, int card) const;  // chance node
  int64_t pot(const GameState& s) const { return spot_.pot + s.total_commit[0] + s.total_commit[1]; }

  // Parses a canonical path ("-", "X/B18/C/D8d") or a Pio id ("r:0:c:b18:c:8d"). Returns the visited states
  // (root first) and the steps between them; nullopt with `err` naming the bad token.
  struct Walk {
    std::vector<GameState> states;
    std::vector<Step> steps;
  };
  std::optional<Walk> walk(const std::string& path, Status& err) const;
  std::string canonical(const Walk& w) const;
  std::string pio_id(const Walk& w) const;
  std::string resolved(const Walk& w) const;  // dealt cards replaced by their solved representatives
  // The display -> solved suit permutation of resolved(w) (identity when no dealt card is isomorphic): the
  // node at `w` is served from its solved instance, display combo c reading the solved combo with every
  // suit s replaced by perm[s] (as the engine's navigator does).
  std::array<uint8_t, 4> suit_perm(const Walk& w) const;

  // `board` starts with the spot board (the root); later cards were dealt after it.
  int representative(const std::vector<int>& board, int card) const;

  // Pseudo-random strategy of the actor at the node reached by `prefix` (canonical path), per combo.
  // Converges from uniform (iteration 0) to a fixed target as the iteration grows.
  void strategy(const std::string& prefix, int num_actions, uint32_t iteration, int combo, float* out) const;

 private:
  StubSpot spot_;
};

// Counts of the template tree (decision nodes per street) and boards per street with isomorphism.
struct StubCounts {
  std::array<int64_t, 4> decisions{}, boards{};
  uint64_t bytes = 0;
};
StubCounts stub_counts(const StubGame& g, bool isomorphism);

}  // namespace gs::api::stub
