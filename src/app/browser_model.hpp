// C3' app core: BrowserModel, the Browser tab of one Spot window (gui.md §2.5-§2.8, §3.5 "Navigation
// pipeline", D7, D35).
//
// Lives on the UI thread. A navigation is ONE Solution::navigate() round trip (line headers + node view),
// run on the model's QueryWorker; the derived GridModel is built there too, then the result is posted back
// with the UiPoster and applied only if it is still the newest request (latest wins). A newer request
// raises the epoch watermark and calls Solution::cancel_before(), so a query waiting for a batch boundary is
// woken and answered kCancelled at once (D7). View changes (mode, grid seat, units, palette) re-derive the
// grid from the current snapshot on the UI thread without a query (D6: microseconds to a millisecond); an
// answer that was in flight across such a change has its grid re-derived on the UI thread when applied, so
// the grid always matches view() and appearance().
//
// v0.1 history: Back / Forward over paths, each entry keeping its last snapshot (gui.md D8): Back / Forward
// show the entry's snapshot at once (its grid re-derived for the current view) and re-query the node, so
// the answer replaces it with current data. The NodeCache and prefetch are v0.2.
//
// U4a (S2): card navigation (vertical browsing with ⌘ / ⇧⌘ arrows, the line view's card picker, typing a
// card at a chance node; card_nav.hpp) and the progress-bar-and-dim rule (gui.md §3.6: busy()).
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "app/card_nav.hpp"
#include "app/grid_model.hpp"
#include "app/job_model.hpp"
#include "app/line_view.hpp"
#include "app/node_cache.hpp"
#include "app/query_worker.hpp"
#include "app/strategy_react.hpp"
#include "app/view_state.hpp"
#include "gpusolver/api/engine.hpp"

namespace gs::app {

struct BrowserSnapshot {
  std::shared_ptr<const gs::api::NavResult> nav;  // line (root .. node) and the node view; never null
  GridModel grid;                                 // derived for the current view and appearance
  std::vector<GridModel> seat_grids;              // U8: the two Double Grid grids (double_grid_seats())
  uint32_t fields = 0;                            // gs::api::Fields the node was queried with
  uint64_t epoch = 0;
  double latency_ms = 0;  // request -> applied on the UI thread
  bool from_cache = false;
  bool has_react = false;
  std::vector<std::shared_ptr<const gs::api::NodeView>> react_children;
  std::shared_ptr<const ReactData> react;
  // PL7b: hand-space & capability metadata (NLHE defaults: cards=2, is_omaha=false, show_bucket=false).
  gs::api::HandSpace hand_space;
  bool is_omaha = false;
  bool show_bucket = false;
  const gs::api::NodeView& node() const { return nav->node; }
};

// U8: the two seats Double Grid shows: seats 0 and 1 heads-up; with more seats (MC7 preflop) the actor and
// one opponent (`selected_seat`, View ▸ Grid ▸ Seat, when it is another seat, else the next seat in the hand).
std::array<int, 2> double_grid_seats(const gs::api::NodeView& node, int selected_seat);

// Presentation settings the grid needs besides the ViewState (from Settings ▸ Appearance / Data).
struct GridAppearance {
  ActionPalette palette;
  BandOrder band_order = BandOrder::kAggressiveFirst;
  bool fill_by_weight = true;
  std::optional<CellFill> cell_fill;  // when set, overrides legacy fill_by_weight
  bool normalize_weights = false;
  FrequencyMode frequency_mode = FrequencyMode::kCombo;
  std::vector<double> bucket_edges = default_bucket_edges();
  double big_blind = 2;  // chips per bb for Units::kBigBlinds; set_source() takes it from the spot's game.bb

  CellFill effective_cell_fill() const {
    return cell_fill ? *cell_fill : (fill_by_weight ? CellFill::kRangeHeight : CellFill::kFull);
  }
};

class BrowserModel {
 public:
  explicit BrowserModel(UiPoster post_to_ui);
  ~BrowserModel();  // cancels the outstanding query and joins the query thread
  BrowserModel(const BrowserModel&) = delete;
  BrowserModel& operator=(const BrowserModel&) = delete;

  // A live solution (JobModel::solution()) or a loaded one; nullptr clears. Resets the history and goes to
  // `path` (default: the root). Sets appearance().big_blind from the source's spot (game.bb).
  void set_source(SolutionRef source, const std::string& path = "-");
  const SolutionRef& source() const { return source_; }
  // PL7b: hand space & game metadata of the attached solution (capability/hand-space driven, never engine id).
  const gs::api::HandSpace& hand_space() const { return hand_space_; }
  bool is_omaha() const { return is_omaha_; }
  bool supports_hand_tables() const { return supports_hand_tables_; }
  const std::string& game_label() const { return game_label_; }
  // Run a grouped/paged hand-table query off the UI thread on this BrowserModel's QueryWorker and deliver
  // the HandTablePage back through UiPoster (safe no-op if the BrowserModel is destroyed first).
  // Stamps `query.epoch` with the current navigation epoch so it is never cancelled by prior navigation
  // watermarks, and skips execution on the worker if superseded by a newer navigation or optional lane epoch.
  void query_hands_async(gs::api::HandTableQuery query, std::function<void(gs::api::HandTablePage)> on_done);
  void query_hands_async(gs::api::HandTableQuery query, std::shared_ptr<std::atomic<uint64_t>> lane_epoch,
                         uint64_t expected_epoch, std::function<void(gs::api::HandTablePage)> on_done);
  // Run an arbitrary off-thread task against the current Solution on this BrowserModel's QueryWorker
  // (e.g. async PLO Copy Range paging) and post the completion callback to the UI thread.
  void run_solution_async(std::function<void(const SolutionRef&)> work, std::function<void()> on_done);

  // Navigation (each one query; the previous outstanding one is cancelled).
  void go_to(const std::string& path);     // new history entry (drops the forward entries)
  void refresh(bool with_values = false);  // re-query the current node (new iteration / Refresh)
  void take_action(int engine_index);      // child through action `engine_index` of the current node
  void up();                               // parent node ("X/B18" -> "X"; root stays)
  void root();
  void back();
  void forward();
  bool can_back() const { return pos_ > 0; }
  bool can_forward() const { return pos_ + 1 < history_.size(); }
  // The node field (D20, gui.md §2.5): a canonical path or a Pio id ("r:0:c:b18", "r:0" optional), parsed
  // locally (node_path.hpp; the root stacks turn a Pio all-in back into A); then go_to(). False, with
  // error() set and nothing sent, when the text is neither form.
  bool go_to_input(const std::string& text);
  // Line view: take `action` at the node of line box `box` (v0.1 cuts the rest of the line, D15).
  void rebranch(size_t box, int action);
  const std::vector<std::string>& history() const { return history_; }
  size_t history_pos() const { return pos_; }

  // View and appearance changes re-derive the grid without a query unless the new mode needs fields the
  // snapshot lacks (values), in which case the node is re-queried.
  void set_view(const ViewState& v);
  const ViewState& view() const { return view_; }
  void set_appearance(const GridAppearance& a);
  const GridAppearance& appearance() const { return appearance_; }
  // Convenience view changes (each one set_view()).
  void set_mode(ViewMode m);
  void set_units(Units u);
  void cycle_units();  // chips -> % pot -> bb -> chips (D14: ⌃⌘U, Space in the browser)
  void set_grid(GridSelection g);
  void set_double_grid(bool on);  // U8: View ▸ Double Grid (⌥⌘G)
  void toggle_double_grid();
  void set_size_grouping(SizeGrouping g);
  // U15: Compare view action pair (engine action indices; -1 = auto top 2). Re-derives grid without querying.
  void set_compare_actions(int a, int b);
  int compare_a() const { return compare_a_; }
  int compare_b() const { return compare_b_; }
  // U15: Line memory (D15: keep downstream line where still legal when re-branching to another action).
  void set_line_memory(bool on) { line_memory_ = on; }
  bool line_memory() const { return line_memory_; }
  // U15: NodeCache + prefetch (D8). Prefetch runs only while enabled (stopped / loaded; off while solving).
  void set_prefetch_enabled(bool on);
  bool prefetch_enabled() const;
  void invalidate_cache();
  uint64_t cache_hits() const { return cache_->hits(); }
  size_t cache_size() const { return cache_->size(); }
  uint64_t prefetched_count() const;

  // ---- Read model (UI thread).
  const std::string& path() const;          // the requested path (the snapshot may still show the previous)
  const BrowserSnapshot* snapshot() const;  // nullptr before the first answer
  bool loading() const { return outstanding_ > 0; }
  const gs::api::Status& error() const { return error_; }  // last failed navigation (kOk otherwise)
  uint64_t queries_sent() const { return sent_; }
  // Display data derived from the snapshot in the current units (empty / default before the first answer).
  std::vector<LineBox> line_boxes(const LockDoc* locks = nullptr) const;
  NodePanel node_panel(NodeIdForm form) const;
  std::string node_id(NodeIdForm form) const;  // of path() (the requested node), Pio or canonical
  std::vector<int64_t> root_stacks() const;    // chips behind at the root, per seat (from the line)
  NumberFormat number_format() const;          // units of view(), big blind of appearance()
  GridOptions grid_options() const;            // what the grid is built with (the heat legend's scale)

  // ---- U4a: card navigation (gui.md §2.5 chance boxes, §2.8; rules in card_nav.hpp).
  // ⌘↑/↓ (rank) and ⌘→/← (suit) of the card at the nearest chance node above path(); `outer` (⇧⌘) the one
  // above that. A new history entry; when the engine cannot follow the line under the new card it stops at
  // the deepest common node and notice() says so.
  bool can_move_card(CardMove m, bool outer) const;
  void move_card(CardMove m, bool outer);
  // The card picker of one chance node (a chance box in the line view, or ⌘K Choose Card…). Its ChanceView
  // is queried on the QueryWorker; the pick stays open until close_chance_pick(), a pick, or a navigation.
  struct ChancePick {
    std::string chance_path;   // the chance node
    int current = -1;          // the card dealt there on the current line, -1 = none yet (a flop: its last)
    bool loading = true;       // the ChanceView query is in flight
    gs::api::ChanceView view;  // 52 cards (dealt / isomorphic / dead) once loaded
    std::string title;         // "Turn card" / "River card", then "after X B18 C" once loaded; "Flop"
    // UA1 (unified_app.md §3.3): a flop root deals three cards in one step. The picker fills three slots: a
    // pick adds a card (a picked card again removes it) and the third pick deals the flop.
    int cards_per_deal = 1;          // from the line until the view is loaded, then ChanceView::cards_per_deal
    std::vector<int> current_cards;  // the cards dealt there on the current line (empty = none yet)
    std::vector<int> slots;          // the flop cards picked so far (in pick order)
    bool flop() const { return cards_per_deal == 3; }
  };
  std::optional<std::string> choose_card_target() const;  // ⌘K's chance node (card_nav.hpp)
  bool can_choose_card() const { return source_ && choose_card_target().has_value(); }
  // `flop_slot` (UA1, a flop's chance node with a flop on the line): that card (0-2, canonical order) is left out
  // of the slots, the other two are kept, so one pick replaces it (a click on a flop card of the board).
  void open_chance_pick(const std::string& chance_path, int flop_slot = -1);
  const ChancePick* chance_pick() const { return chance_.get(); }
  void close_chance_pick();
  // Deals `card` at the open pick's chance node, keeping the line below (card_nav.hpp deal_path); false (and
  // nothing sent) when the card is dead there or no pick is open. A flop pick adds (or removes) the card in its
  // slots and deals the flop with the third.
  bool pick_card(int card);
  // Typing a card in the browser ("8d"): with a picker open it picks there (perhaps an earlier chance box);
  // else at a chance node it deals the card (at a flop root: opens the picker with that card in its first slot).
  // False when the card cannot be dealt.
  bool deal_typed_card(int card);
  bool at_chance_node() const;  // the shown node is path() and a chance node

  // ---- UA1: the flop of a preflop-rooted tree (unified_app.md §3.3).
  // The flop root on the current line: path() itself when the shown node is a flop root (a chance node that ends
  // the preflop), else the node before the path's flop step; nullopt when there is none.
  std::optional<std::string> flop_root() const;
  bool at_flop_root() const;  // the shown node is path() and a flop root
  // Deals `cards` at the flop root `root` (keeping the line below a replaced flop); false when it cannot.
  bool deal_flop(const std::string& root, std::array<int, 3> cards);
  // A random flop at flop_root(), weighted over the 1,755 classes (card_nav.hpp random_flop); the last flop dealt
  // in this window (nullopt before one).
  bool deal_random_flop(uint64_t seed);
  const std::optional<std::array<int, 3>>& last_flop() const { return last_flop_; }
  bool deal_last_flop();
  // The flop card ⌘ arrows move (0-2, canonical order): the last card moved or picked, else the lowest.
  int flop_slot() const { return flop_slot_; }
  void set_flop_slot(int slot) { flop_slot_ = slot >= 0 && slot < 3 ? slot : 2; }
  const std::string& notice() const { return notice_; }  // the last card navigation's note ("" none)
  std::vector<int32_t> root_board() const;               // the spot board (from the line's root header)

  // ---- U4a: the progress-bar-and-dim rule (gui.md §3.6 "UX rule"): once the newest navigation has been
  // pending for kSlowMs, a thin progress bar shows in the line view and, when the grid still shows another
  // node, the grid is dimmed (never emptied). `recheck_ms` >= 0: ask again after that many ms.
  static constexpr int kSlowMs = 150;
  struct Busy {
    bool progress = false;
    bool dim = false;
    int recheck_ms = -1;
  };
  Busy busy(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) const;
  // The gate's slow engine (iSolver --gate): while held, every query waits on the query thread until
  // released, so the progress-bar-and-dim rule can be driven through the real window without a timing
  // window. Off always, outside the gate; releasing wakes the waiting query.
  void set_test_hold_queries(bool hold);
  // The history entry's kept snapshot (nullptr when none yet or older than the newest kKeptSnapshots).
  static constexpr size_t kKeptSnapshots = 64;
  const BrowserSnapshot* history_snapshot(size_t index) const;

  // ---- U7: the hand filter and the panels' extra fields.
  // The custom groups the filter's expressions may name (Settings ▸ Data presentation; Customize…). Recompiles
  // the filter and re-derives the grid.
  void set_custom_groups(const CustomGroups& groups);
  const CustomGroups& custom_groups() const { return custom_; }
  // The compiled ViewState::filter (always set; inactive without a clause).
  const std::shared_ptr<const HandFilter>& hand_filter() const { return filter_; }
  // Fields the visible panels need besides the grid's (the graph's Equity box, the explorer's equity buckets:
  // gs::api::kEquity; ui_u7.md §0 step 1: equity costs ~100 ms at a flop node, so it is asked for only while
  // something shows it). A field the snapshot lacks re-queries the node once.
  void set_extra_fields(uint32_t fields);
  uint32_t extra_fields() const { return extra_fields_; }

  // Called on the UI thread after the snapshot, loading flag, error or view changed.
  std::function<void()> on_changed;

  // Fields a query asks for under `mode` (strategy + reach + categories; plus values / equity for value
  // views) and `extra` (the panels' and the filter's).
  static uint32_t fields_for(ViewMode mode, uint32_t extra = 0);
  uint32_t query_fields() const;  // fields_for(view mode, extra fields | the filter's)

 private:
  struct Shared;  // state the query thread may touch (watermark, alive flag)
  // `fallback_step` >= 0: a card navigation or line-memory rebranch that changed the step at that index; a
  // kNotFound answer cuts the path to the deepest common node (or `fallback_base` if given) and asks again.
  void request(const std::string& path, bool with_values, int fallback_step = -1, std::string fallback_base = {},
               bool bypass_cache = false);
  void navigate_to(const std::string& path, int fallback_step = -1, std::string notice = {},
                   std::string fallback_base = {});
  void show_history_entry();  // Back / Forward: the kept snapshot / cache at once, then a query if needed
  bool needs_query(uint32_t fields) const;  // fields or react data neither the pending query nor the snapshot has
  void schedule_prefetch(const gs::api::NavResult& nav, uint64_t epoch);
  void rederive_snapshot();
  void compile_filter();
  void notify();

  UiPoster post_;
  std::shared_ptr<Shared> shared_;
  std::shared_ptr<NodeCache> cache_;
  SolutionRef source_;
  gs::api::HandSpace hand_space_;
  gs::api::Capabilities source_caps_;
  bool has_source_caps_ = false;
  bool is_omaha_ = false;
  bool supports_hand_tables_ = false;
  std::string game_label_;
  std::vector<std::string> history_;
  std::vector<std::shared_ptr<const BrowserSnapshot>> history_snaps_;  // parallel to history_ (D8)
  size_t pos_ = 0;
  std::unique_ptr<ChancePick> chance_;
  uint64_t chance_ticket_ = 0;
  std::optional<std::array<int, 3>> last_flop_;  // UA1
  int flop_slot_ = 2;
  std::string notice_;
  std::chrono::steady_clock::time_point pending_since_{};  // when the newest request was sent
  ViewState view_;
  GridAppearance appearance_;
  int compare_a_ = -1, compare_b_ = -1;
  bool line_memory_ = true;
  bool test_hold_ = false;
  CustomGroups custom_;
  std::shared_ptr<const HandFilter> filter_ = std::make_shared<HandFilter>();
  uint32_t extra_fields_ = 0;
  std::shared_ptr<const BrowserSnapshot> snapshot_;
  gs::api::Status error_;
  uint64_t next_epoch_ = 0, sent_ = 0;
  uint64_t view_gen_ = 0;        // bumped by every set_view / set_appearance; an answer built under an
                                 // older generation has its grid re-derived when applied
  bool latest_pending_ = false;  // the newest query (epoch next_epoch_) is still in flight
  uint32_t latest_fields_ = 0;   // its fields
  bool latest_react_ = false;    // whether it also fetches Strategy+React children
  int outstanding_ = 0;
  std::unique_ptr<QueryWorker> worker_;  // last: destroyed (joined) first
};

// Parent of a canonical path ("-" for one step or the root).
std::string parent_path(const std::string& path);
std::string child_path(const std::string& path, const std::string& token);

}  // namespace gs::app
