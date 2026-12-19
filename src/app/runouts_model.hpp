// C3' app core: U10 runout analysis models (gui.md §2.8, §6.3 U10; ui_layout_plan.md §3.2, §3.5, §4;
// gui_contracts.md §4.3). Toolkit-free C++ over gs::api::RunoutReport and NodeView.
//
// Provides:
//  * runout_template_for(): maps a Browser path + NodeKind to its D* runout template;
//  * format_line_freq(): compact percentage formatting for View ▸ Line Frequency Overlay;
//  * combo_vs_frequencies(): Browser top-right box #1 ("Frequencies vs one combo", card-removal-adjusted
//    acting frequencies against a hovered/pinned hand class or exact combo);
//  * runout_avg_frequencies(): Browser top-right box #2 ("Frequency across runouts", weighted average);
//  * build_runout_grid(): 13-rank (2..A) x 4-suit (♣ ♦ ♥ ♠) heat/strategy matrix, suit & overall averages,
//    board-relative + text filters, heat legend and highest/lowest shortlists;
//  * build_runout_table(): sortable report table with pinned Average row and TSV export;
//  * build_picker_metrics(): card-picker colouring by a metric (52 cards in card-index order);
//  * build_runout_strip(): compact horizontal runout strip;
//  * RunoutsModel: async QueryWorker + UiPoster fetcher with caching and navigation-preemption retry;
//  * PL7e group focus: RunoutFocusTarget, query_runout_focus(), focused_runout_report(), RunoutFocusModel.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "app/format.hpp"
#include "app/grid_model.hpp"
#include "app/job_model.hpp"
#include "app/palette.hpp"
#include "app/pk_grid.hpp"
#include "app/query_worker.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/hand_query.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

// Resolved runout template for a Browser node (gui_contracts.md §4.3).
struct RunoutTemplate {
  std::string template_path;  // canonical path with one "D*" step, e.g. "X/B18/C/D*/X"
  std::string chance_path;    // prefix before "D*", e.g. "X/B18/C"
  int current_card = -1;      // dealt card at the D* step on the current line (-1 at a chance node)
  size_t deal_step = 0;       // step index of the D* step
  bool operator==(const RunoutTemplate&) const = default;
};

// Maps a canonical Browser path + its NodeKind to a runout template:
//  * at a chance node (kChance): appends "/D*" (current_card = -1);
//  * below one or more deal steps: replaces the last deal step with "D*" (current_card = that dealt card);
//  * before any deal (e.g. flop root or flop decision): nullopt.
std::optional<RunoutTemplate> runout_template_for(std::string_view path, gs::api::NodeKind kind);

// Compact cumulative line frequency text (e.g. "100%", "34.2%", "0.42%", "<0.01%", "0%"). "" when f < 0.
std::string format_line_freq(double f);

// ---- Browser top-right boxes (ui_layout_plan.md §3.2) ----------------------------------------------------

struct FreqBoxRow {
  std::string label;        // "Bet 18 (32.7%)" / "Check"
  std::string short_label;  // "Bet 18" / "Check"
  std::string freq_text;    // "48.4%"
  std::string delta_text;   // "+2.1%" / "-1.4%" / ""
  std::string tip;          // tooltip with full comparison
  double freq = 0;          // 0..1
  double delta = 0;         // vs whole-range frequency (Box 1 only)
  Rgb color;
};

struct FreqBoxModel {
  std::string subtitle;  // "vs AKs", "vs A♠K♠", "Avg · Turn (49)"
  std::string note;      // empty when has_data is true; else helpful hint ("Hover a hand", "No deal yet")
  std::vector<FreqBoxRow> rows;
  std::vector<GridBand> mix;  // horizontal mix bar (x0..x1)
  bool has_data = false;
};

// Box 1 ("Frequencies vs one combo"): acting seat's action frequencies with card removal against a specific
// combo (`combo_index >= 0`, 0..1325) or a hand class (`hand_class >= 0`, 0..168; averaged over live combos
// of that class, weighted by the opponent's reach when > 0, else uniform over live combos).
FreqBoxModel combo_vs_frequencies(const gs::api::NodeView& node, int hand_class, int combo_index,
                                  const NumberFormat& fmt, const ActionPalette& pal, BandOrder order);

// Box 2 ("Frequency across runouts"): weighted average action frequencies from RunoutReport::average.
FreqBoxModel runout_avg_frequencies(const gs::api::RunoutReport& report, const NumberFormat& fmt,
                                    const ActionPalette& pal, BandOrder order);

// ---- Runout metrics & filters ----------------------------------------------------------------------------

enum class RunoutMetricKind : uint8_t {
  kStrategy = 0,
  kActionFreq = 1,
  kSeatEv = 2,
  kSeatEquity = 3,
  kSeatCombos = 4,
};

struct RunoutMetricChoice {
  std::string id;           // "strategy", "action:0", "ev:0", "eq:0", "combos:0"
  std::string label;        // "Strategy", "Bet 68", "Eq OOP", "EV OOP", "Range OOP"
  std::string short_label;  // compact label for buttons/chips
  RunoutMetricKind kind = RunoutMetricKind::kStrategy;
  int index = 0;            // engine action index (kActionFreq) or seat index (kSeat*)
  bool needs_values = false;
  bool needs_equity = false;
  bool operator==(const RunoutMetricChoice&) const = default;
};

// Dynamic metric list for a report (seats and actions from the model; never assumes 2 seats).
std::vector<RunoutMetricChoice> runout_metric_choices(const gs::api::RunoutReport& report,
                                                      const NumberFormat& fmt, BandOrder order);
// The seat metrics (eq, ev, combos) a report on `node` will offer, before it arrives: the same ids and labels as
// runout_metric_choices gives them. A report lists the seats in its own rows: the two live seats [OOP, IP] at a
// postflop node of an N-seat solution (gs::api::live_seat_view, UA1), so "ev:0" there is OOP, not solution seat 0.
std::vector<RunoutMetricChoice> runout_seat_choices(const gs::api::NodeView& node);

// Board-relative card tags for quick runout filters.
enum RunoutCardTag : uint8_t {
  kTagPairsBoard = 1 << 0,  // card rank matches any board card
  kTagFlushCard = 1 << 1,   // card suit appears >= 2 times on the board (completes/extends flush)
  kTagOvercard = 1 << 2,    // card rank > highest board card rank
  kTagBroadway = 1 << 3,    // T, J, Q, K, A
  kTagLow = 1 << 4,         // 2..6
};

uint8_t runout_card_tags(std::span<const int32_t> board, int card);

struct RunoutFilter {
  uint8_t required_tags = 0;  // bitmask of RunoutCardTag (all set bits must match)
  std::string text;           // optional quick filter: ranks ("A K"), suits ("h"), cards ("8d"), keywords ("pair")
  bool active() const { return required_tags != 0 || !text.empty(); }
  bool operator==(const RunoutFilter&) const = default;
};

bool matches_runout_filter(std::span<const int32_t> board, int card, const RunoutFilter& filter);

// ---- Runout 13x4 grid, table, picker colouring & strip ---------------------------------------------------

struct RunoutCell {
  int card = -1;           // 0..51, or -1 for Average / Suit Average
  int col = 0;             // 0..12 = rank 2..A (standard 2..A x ♣..♠ runout orientation, ui_layout_plan.md §2.2, §3.5)
  int row = 0;             // 0..3 = suit ♣ ♦ ♥ ♠
  std::string label;       // "8♦", "Avg", "♣"
  std::string value_text;  // "52.1%", "45.20", "47.8c"
  std::string detail;      // hover summary line
  std::string path;        // target canonical path to navigate on click ("" for dead/average)
  bool available = false;
  bool isomorphic = false;
  bool current = false;
  bool matched = true;     // passes active RunoutFilter
  bool has_value = false;
  double value = 0;
  Rgb background;
  Rgb text_color;
  Rgb suit_color;
  std::vector<GridBand> bands;  // non-empty in Strategy mode
};

struct RunoutShortlistItem {
  int card = -1;
  std::string label;       // "K♠"
  std::string value_text;  // "65.6%"
  std::string path;
  double value = 0;
  Rgb background;
  Rgb text_color;
};

// ---- PL7e group focus (docs/design/pl7e.md §3) -----------------------------------------------------------
//
// "Focus: <pinned row>": each next card shows the metrics of one hand group of one seat instead of the seat's
// whole range. PLO: the pinned HandClassTable row, Top two / Made x draw cell or Key cards cell, whose
// query_hands row key is the `within` of one query_hands (group_by [], one aggregate) per next card at the
// card's target. NLHE: the pinned grid cell (a hand class), aggregated from the target's 1,326-combo view
// (the hold'em engine serves no hand tables).

struct RunoutFocusTarget {
  std::string key;       // PLO: the pinned row's key ("made:top_set/draw:nut_fd", "holds:Ah"); NLHE: ""
  int hand_class = -1;   // NLHE: the pinned class (0..168, grid order); PLO: -1
  std::string label;     // "Top set · Nut FD", "A♥", "AKs"
  int seat = 0;          // the solution seat whose hands the group holds
  std::string filter;    // PLO: the hand view's filter the row was pinned under ("" = none)
  // PLO: the node the row was pinned at (the Browser's). The group's hands are the ones `key` and `filter`
  // select there (query_hands within_at): board categories, equity and EV buckets keep the pinned node's
  // meaning, so each card only loses the hands holding it. "" = each target's own (the categories re-read on
  // every card's board).
  std::string at_path;
  gs::api::CustomHandGroupVec custom_groups;  // PLO: the definitions a custom key needs
  bool valid() const { return !key.empty() || hand_class >= 0; }
  bool same(const RunoutFocusTarget& o) const;  // every field
};

// The window's caption for a target: "Focus: Top set · Nut FD".
std::string runout_focus_caption(const RunoutFocusTarget& t);
// The tooltip of the focus control and of the per-card hand count.
std::string runout_focus_tip(bool is_omaha);

// One next card's focus aggregate (at the card's target node).
struct RunoutFocusCard {
  bool done = false;      // answered (ok or not)
  gs::api::Status status;  // kNotFound from query_hands = no hand of the group left after the card (hands 0)
  uint32_t hands = 0;     // the group's hands present at the target (PLO hands, NLHE combos)
  double reach = 0;       // their summed reach
  gs::api::DoubleVec freq;       // per action, when the seat acts at the target
  gs::api::DoubleVec action_ev;  // per action, with values
  double ev = std::numeric_limits<double>::quiet_NaN();      // NaN: not asked or not available
  double equity = std::numeric_limits<double>::quiet_NaN();  // NaN: not asked or not available
};

// The query behind one card: PLO (target.key) one query_hands at `path` with group_by [], within = key,
// within_at = at_path, the seat, filter and custom groups, limit 1 (the page's totals); NLHE (target.hand_class)
// one navigate of `path`. `fields`:
// gs::api::Fields bits of the report (kValues / kEquity add EV / equity). `epoch` as NodeQuery::epoch.
RunoutFocusCard query_runout_focus(gs::api::Solution& sol, const RunoutFocusTarget& target, const std::string& path,
                                   uint32_t fields, uint64_t epoch);

// The report with the focus group's metrics in place of the range's, for the grid, table and strip builders:
// per available row the group's action frequencies and action EVs, and in the focus seat's column its EV,
// equity and reach (the other seat's are NaN, shown "–"); weight = the card's weight x the group's share of the
// seat's reach at the target, renormalized over the answered cards; target_freq 1 (folded into the weight). A
// card not answered yet keeps no metrics (and weight 0). The average row is recomputed over the answered cards.
// A focus seat that does not act at the target has no frequencies of its own: the rows keep the acting seat's
// whole-range action frequencies and action EVs (under the group's weights), and `actor_actions` (if given) is
// set true so the window can say so (runout_focus_actor_note).
gs::api::RunoutReport focused_runout_report(const gs::api::RunoutReport& base, const RunoutFocusTarget& target,
                                            const std::vector<RunoutFocusCard>& cards,
                                            bool* actor_actions = nullptr);
// The caption part for a focus whose seat does not act at the target.
std::string runout_focus_actor_note();

// Group focus fetcher: one query per available row of a report, one QueryWorker task each, results posted to
// the UI thread as they come (progressive fill). Each query takes the solution's cancel watermark when it
// starts (as RunoutsModel), so a Browser navigation preempts the card in flight only (QueryQueue epochs); a
// preempted card is not an answer: it is sent again (up to kFocusRetries times in a row) while its request is
// current, and past that stays loading until the next request() of the same focus sends it again. A new
// request or clear() supersedes the earlier one's tasks.
class RunoutFocusModel {
 public:
  static constexpr int kFocusRetries = 8;  // a card's preempted queries resent in a row
  using QueryFn = std::function<RunoutFocusCard(gs::api::Solution&, const RunoutFocusTarget&, const std::string&,
                                                uint32_t, uint64_t)>;
  explicit RunoutFocusModel(UiPoster post_to_ui, QueryFn query_fn = {});
  ~RunoutFocusModel();
  RunoutFocusModel(const RunoutFocusModel&) = delete;
  RunoutFocusModel& operator=(const RunoutFocusModel&) = delete;

  // Focus `report` (an ok report of `source`) on `target`. The same source, report, target and fields as the
  // current request keep its results and tasks.
  void request(SolutionRef source, std::shared_ptr<const gs::api::RunoutReport> report,
               const RunoutFocusTarget& target, uint32_t fields);
  void clear();

  bool active() const { return report_ != nullptr; }
  bool loading() const { return active() && done_ < total_; }
  int done() const { return done_; }
  int total() const { return total_; }
  const std::vector<RunoutFocusCard>& cards() const { return cards_; }  // 52, card-index order
  const RunoutFocusTarget& target() const { return target_; }
  const std::shared_ptr<const gs::api::RunoutReport>& report() const { return report_; }
  uint32_t fields() const { return fields_; }
  uint64_t queries_sent() const { return queries_sent_; }

  std::function<void()> on_changed;

 private:
  struct Shared;
  void submit(const SolutionRef& source, int card, const std::string& path, int retries_left);
  void notify();

  UiPoster post_;
  QueryFn query_fn_;
  std::shared_ptr<Shared> shared_;
  std::weak_ptr<gs::api::Solution> source_;
  std::shared_ptr<const gs::api::RunoutReport> report_;
  RunoutFocusTarget target_;
  uint32_t fields_ = 0;
  std::vector<RunoutFocusCard> cards_;
  std::vector<uint8_t> in_flight_;  // per card: a query of the current request is queued or running
  int done_ = 0, total_ = 0;
  uint64_t req_seq_ = 0;
  uint64_t queries_sent_ = 0;
  std::unique_ptr<QueryWorker> worker_;  // last: destroyed (joined) first
};

struct RunoutGridOptions {
  RunoutMetricChoice metric;
  RunoutFilter filter;
  std::vector<int32_t> board;  // board cards before the deal (chance node's board)
  int current_card = -1;       // card dealt on current Browser line (-1 = none)
  double pot = 0;              // target node pot (for % pot EV formatting)
  NumberFormat format;
  ActionPalette palette;
  BandOrder band_order = BandOrder::kAggressiveFirst;
  bool four_colour_deck = true;
  UiTheme theme = UiTheme::kLight;
  // PL7e: with group focus, the per-card answers (52, card-index order): the grid's hover details gain
  // "N hands" (or "loading"), the table a Hands column after Card. Null: no focus (the builders as before).
  const std::vector<RunoutFocusCard>* focus = nullptr;
  bool focus_omaha = true;  // the count's noun: hands (PLO) or combos (NLHE)
};

struct RunoutGridModel {
  std::vector<RunoutCell> cells;          // 52 cells in card-index order (col = card/4, row = card%4)
  std::array<RunoutCell, 4> suit_averages;  // per suit ♣ ♦ ♥ ♠ (weighted average of available matched cards)
  RunoutCell average;                     // overall weighted average (from report.average)
  RunoutCell filtered_average;            // weighted average over matched available cards
  HeatLegend legend;
  bool show_legend = false;
  bool is_strategy = false;
  int available_count = 0;
  int matched_count = 0;
  std::vector<RunoutShortlistItem> highest;  // top 5 matched available cards for scalar metric
  std::vector<RunoutShortlistItem> lowest;   // bottom 5 matched available cards for scalar metric
  std::string summary_line;                  // e.g. "49 cards · Avg: 50.8%" or "12 / 49 cards · Filtered avg: ..."
};

RunoutGridModel build_runout_grid(const gs::api::RunoutReport& report, const RunoutGridOptions& opts);

struct RunoutTableColumn {
  std::string title;
  std::string tip;
};

struct RunoutTableRow {
  int card = -1;
  bool is_average = false;
  bool isomorphic = false;
  bool current = false;
  std::string label;  // "Average" or "8♦"
  std::string path;
  Rgb suit_color;
  std::vector<std::string> values;  // one per column (excluding Card which is in `label`, or aligned to columns[1..])
  std::vector<double> sort_keys;    // aligned with columns[0..N-1] (col 0 = card index)
};

struct RunoutTableModel {
  std::vector<RunoutTableColumn> columns;  // col 0 = "Card", then Weight, [Reach], actions..., per-seat EV/Eq/Combos
  std::vector<RunoutTableRow> rows;        // row 0 = pinned Average, followed by sorted matched available cards
  int sort_column = 0;
  bool sort_descending = true;
  std::string to_tsv() const;
};

RunoutTableModel build_runout_table(const gs::api::RunoutReport& report, const RunoutGridOptions& opts,
                                    int sort_column = 0, bool descending = true);

// Card-picker colouring (52 entries in card-index order, ready for CardPicker).
struct PickerMetricData {
  bool active = false;
  std::vector<Rgb> colors;            // 52 background colours
  std::vector<Rgb> text_colors;       // 52 legible label colours
  std::vector<std::string> values;    // 52 compact values ("52%", "45.2")
  std::vector<std::string> suffixes;  // 52 hover description suffixes (" · EV OOP: 45.20")
};

PickerMetricData build_picker_metrics(const gs::api::RunoutReport& report, const RunoutGridOptions& opts);

// Compact horizontal Runout Strip (available cards only, sorted by card or by metric value).
struct RunoutStripModel {
  std::vector<RunoutCell> cards;
  std::string summary;
  bool has_data = false;
};

RunoutStripModel build_runout_strip(const gs::api::RunoutReport& report, const RunoutGridOptions& opts,
                                    bool sort_by_value = false);

// ---- Async RunoutsModel (QueryWorker + UiPoster + cache) -------------------------------------------------

class RunoutsModel {
 public:
  using QueryFn = std::function<gs::api::RunoutReport(gs::api::Solution&, const gs::api::RunoutQuery&)>;

  explicit RunoutsModel(UiPoster post_to_ui, QueryFn query_fn = {});
  ~RunoutsModel();
  RunoutsModel(const RunoutsModel&) = delete;
  RunoutsModel& operator=(const RunoutsModel&) = delete;

  // Request a runout report. Hits the cache immediately if `(source, template_path, cache_key)` already holds
  // all requested `fields` (unless `force_refresh` is true). `cache_key` identifies the solve state (e.g.
  // iteration + values_iteration) so vertical browsing within the same template costs zero engine queries.
  void request(SolutionRef source, const std::string& template_path, uint32_t fields, uint64_t cache_key = 0,
               bool allow_stale_values = true, bool force_refresh = false);
  void clear();

  bool loading() const { return loading_; }
  const gs::api::Status& error() const { return error_; }
  const std::string& template_path() const { return template_path_; }
  const std::string& cached_template_path() const { return cached_template_path_; }
  const std::shared_ptr<const gs::api::RunoutReport>& report() const { return report_; }
  uint32_t report_fields() const { return report_fields_; }
  uint64_t queries_sent() const { return queries_sent_; }

  std::function<void()> on_changed;

 private:
  struct Shared;
  void clear_in_flight();
  void submit(SolutionRef source, const std::string& template_path, uint32_t fields, uint64_t cache_key,
              bool allow_stale_values, int retries_left);
  void notify();

  UiPoster post_;
  QueryFn query_fn_;
  std::shared_ptr<Shared> shared_;
  std::weak_ptr<gs::api::Solution> cached_source_;
  uint64_t cached_key_ = 0;
  std::string cached_template_path_;
  std::string template_path_;
  std::shared_ptr<const gs::api::RunoutReport> report_;
  uint32_t report_fields_ = 0;
  std::weak_ptr<gs::api::Solution> in_flight_source_;
  std::string in_flight_template_;
  uint64_t in_flight_key_ = 0;
  uint32_t in_flight_fields_ = 0;
  bool in_flight_allow_stale_ = true;
  bool loading_ = false;
  gs::api::Status error_;
  uint64_t req_seq_ = 0;
  uint64_t queries_sent_ = 0;
  std::unique_ptr<QueryWorker> worker_;  // last: destroyed (joined) first
};

}  // namespace gs::app
