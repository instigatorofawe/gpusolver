// C3' app core, UA2 (docs/design/unified_app.md §3.5, docs/design/ua2.md): "Solve this flop exactly". The pieces of
// the link between a blueprint's heads-up flop and the exact solve of its projection that need no window:
//  * where the command applies (a postflop node of a preflop-rooted solution with two live seats) and the flop
//    decision above a node;
//  * provenance.derived_from (gsol_format.md §3.1) read back from a solution, and carried to another, suit-isomorphic
//    flop of the same line (a cache hit by spot_key) with its suit map;
//  * a NodeView's per-combo rows and board under a suit permutation (Compare Nodes across a permuted hit);
//  * the library lookup of saved exact solves by spot_key (gs::api::Store, blocking: run it off the UI thread);
//  * root values side by side (blueprint vs exact) and the link bar's text and buttons.
// AppModel (app_model.hpp) runs the command, the back link and the in-session table on top of these.
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "app/format.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

class Workspace;

// The flop decision "<prefix>/D<flop>" of a path at or below one (the first deal step dealing three cards ends
// it; seat prefixes are kept as written). nullopt for a preflop path, a flop root without its flop, or a path whose
// first deal is not a flop.
std::optional<std::string> flop_decision_of(const std::string& path);

// Whether Solve This Flop Exactly applies at `node` of a preflop-rooted solution: an answered postflop node (the
// flop decision or below it) in a 2-way or 3-way pot, and a flop on the path. Never at standalone postflop solves
// (no flop deal step on the path) or 4+ way pots. The projection itself may still refuse (a root without a postflop
// tree, an empty range): the command reports that.
bool exact_solve_applies(const gs::api::NodeView& node);

// provenance.derived_from of a provenance JSON ("" without one or for malformed text), compact.
std::string derived_from_of(const std::string& provenance_json);

// The parts of a derived_from object the app shows (gsol_format.md §3.1).
struct ExactLinkInfo {
  std::string kind;             // "hu_flop_projection" or "mw3_flop_projection"
  std::string solution_id;      // the blueprint file's solution id ("" when projected from a live job)
  std::string source_spot_key;  // the blueprint's spot key
  std::string path;             // the blueprint flop decision "<prefix>/D<flop>"
  std::string root;             // the flop root (preflop line)
  std::string board;            // the flop as dealt in `path`
  std::vector<std::string> seat_ids;  // [OOP, IP] or [OOP, MID, IP] in the blueprint
  std::array<uint8_t, 4> suit_map{0, 1, 2, 3};  // translation.suit_map: blueprint suit -> projected suit
  bool is_three_way() const { return kind == "mw3_flop_projection" || seat_ids.size() == 3; }
};
std::optional<ExactLinkInfo> parse_exact_link(const std::string& derived_from_json);

// derived_from carried to `flop_decision` (another flop of the same line, suit-isomorphic to derived_from's board):
// path, board and translation {prefix, suit_map} rewritten, the rest kept. `suit_map`: blueprint suit (of
// flop_decision's flop) -> the solve's suit. Path translation with the result (to_projected_path /
// to_blueprint_path with an empty map) then works from and to that flop. "" for malformed input.
std::string relink(const std::string& derived_from_json, const std::string& flop_decision,
                   const std::array<uint8_t, 4>& suit_map);

using SuitPerm = std::array<uint8_t, 4>;
SuitPerm identity_suits();
SuitPerm inverse_suits(const SuitPerm& p);
std::optional<SuitPerm> suit_perm_of(const gs::api::U8Vec& v);  // 4 entries forming a permutation
bool is_identity(const SuitPerm& p);
// `v` with every suit s replaced by p[s]: the per-combo rows (present, reach, strategy, ev, equity, eqr, action_ev,
// matchups, made_category, draw_flags, bucket) moved to their permuted combos, and the board cards. Paths, actions
// and range-level numbers are kept (they do not depend on suits).
gs::api::NodeView permute_node_suits(const gs::api::NodeView& v, const SuitPerm& p);

// One saved (or in-session) exact solve.
struct ExactSolveRecord {
  std::string spot_key;           // the exact spot's key (version 3)
  std::string spot_json;          // its spot, in its own suits
  std::string derived_from_json;  // its provenance.derived_from ("" when it has none)
  std::filesystem::path file;     // the .isol ("" until saved)
  std::string solution_id;
  std::string save_mode;  // "full", "standard", ... ("" until saved)
  std::optional<double> exploitability_pct;
  int64_t iterations = 0;
  Workspace* window = nullptr;  // the window showing it in this session (nullptr: closed, or from the library)
  bool resumable() const { return save_mode == "full"; }
};
// The library's saved solves of `spot_key` on the exact engine (`hu_postflop` for 2 seats, `mw3_postflop` for 3
// seats) whose files exist, the least exploitable first (unknown last), then the newest. Blocking (SQLite; call it
// off the UI thread). Empty on any error.
std::vector<ExactSolveRecord> library_exact_solves(gs::api::Store& store, const std::string& spot_key,
                                                   int seat_count = 2);

// Root values side by side ([OOP, IP] or [OOP, MID, IP], chips won from the pot as it stands, matching NodeView).
struct RootValues {
  std::vector<std::string> seats;  // [OOP, IP] or [OOP, MID, IP] ids
  double pot = 0;
  gs::api::DoubleVec blueprint_ev, blueprint_equity;  // empty until known
  gs::api::DoubleVec exact_ev, exact_equity;
  uint32_t exact_iteration = 0;     // the job's values iteration when the exact half was asked for
  bool exact_queried = false;       // the exact half was asked for (AppModel::refresh_exact_root)
  bool blueprint_estimated = true;  // sampled values (MC10 blueprints)
  bool has_blueprint() const {
    return (seats.size() == 2 || seats.size() == 3) && blueprint_ev.size() == seats.size();
  }
  bool has_exact() const { return (seats.size() == 2 || seats.size() == 3) && exact_ev.size() == seats.size(); }
};
// Fills the blueprint half from the blueprint's flop decision (any seat count: [OOP, IP] or [OOP, MID, IP]).
void set_blueprint_root(RootValues& r, const gs::api::NodeView& blueprint_flop_decision);
// Fills the exact half from the exact solve's root (2-seat or 3-seat).
void set_exact_root(RootValues& r, const gs::api::NodeView& exact_root);
// "Root EV, blueprint → exact: BB 4.1 → 3.9 · SB 5.9 → 6.1 (bb)"; the missing half as "–"; "" when neither is known.
std::string root_values_text(const RootValues& r, const NumberFormat& f);

// The heads-up exact spot's document name: "<board> exact (<line>)".
std::string exact_document_name(const std::string& board, const std::string& root_path);

// Whether an mw3_postflop memory estimate should enable 16-bit compressed storage: true whenever the default
// f32 arena does not fit (including when c16 also exceeds RAM, so c16's smaller requirement is attempted/reported).
bool mw3_estimate_prefers_c16(const gs::api::Estimate& est);

// What an exact solve's window knows about its blueprint (Workspace::exact_link).
struct ExactLink {
  std::string derived_from_json;  // the solve's own provenance.derived_from (the projection it was made from)
  // derived_from carried to the blueprint flop this window is linked to (relink): the same text unless the window
  // was opened for a suit-isomorphic flop of the same line. Path translation uses this one.
  std::string link_json;
  SuitPerm suit_map{0, 1, 2, 3};  // blueprint suit -> this solve's suit
  Workspace* blueprint = nullptr;  // the blueprint window it was opened from (cleared when that window closes)
  std::string blueprint_title;     // that window's title when linked
  RootValues root;                 // root values side by side
  // A saved solve found for this flop that is less accurate than the target (unified_app.md §3.5 "solve further").
  bool offer_solve_further = false;
  std::optional<double> hit_exploitability_pct;
  double target_pct = 0;
};

// The link bar of a window (UA2): in a blueprint window at a heads-up flop node, and in an exact solve's window.
struct LinkBarButton {
  std::string title, id;  // id: a command (analysis.solve_exact, analysis.from_blueprint, ...)
};
struct LinkBar {
  bool visible = false;
  std::string text;    // what the window is linked to
  std::string detail;  // root values; a less accurate saved solve
  std::string tip;     // the text's tooltip
  std::vector<LinkBarButton> buttons;
};

}  // namespace gs::app
