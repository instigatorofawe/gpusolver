#include "app/browser_model.hpp"
#include "app/plo_browser.hpp"
#include "app/views.hpp"

#include <algorithm>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <thread>

namespace gs::app {

using gs::api::Code;
using Clock = std::chrono::steady_clock;

struct BrowserModel::Shared {
  std::atomic<uint64_t> watermark{0};  // newest epoch; older queued work returns at once
  std::atomic<bool> prefetch_enabled{false};
  std::atomic<uint64_t> prefetched{0};
  BrowserModel* self = nullptr;        // UI thread only
  bool alive = true;                   // UI thread only
  std::mutex hold_mu;                  // the gate's query hold (set_test_hold_queries)
  std::condition_variable hold_cv;
  bool hold = false;  // guarded by hold_mu
};

void BrowserModel::set_test_hold_queries(bool hold) {
  test_hold_ = hold;
  {
    std::lock_guard lk(shared_->hold_mu);
    shared_->hold = hold;
  }
  shared_->hold_cv.notify_all();
}

void BrowserModel::set_prefetch_enabled(bool on) { shared_->prefetch_enabled.store(on); }
bool BrowserModel::prefetch_enabled() const { return shared_->prefetch_enabled.load(); }
uint64_t BrowserModel::prefetched_count() const { return shared_->prefetched.load(); }

void BrowserModel::invalidate_cache() {
  if (cache_) cache_->invalidate();
}

std::string parent_path(const std::string& path) {
  const size_t slash = path.rfind('/');
  return slash == std::string::npos ? "-" : path.substr(0, slash);
}

std::string child_path(const std::string& path, const std::string& token) {
  return path.empty() || path == "-" ? token : path + "/" + token;
}

std::array<int, 2> double_grid_seats(const gs::api::NodeView& node, int selected_seat) {
  const int n = int(node.seats.size());
  if (n <= 2) return {n > 0 ? node.seats[0].index : 0, n > 1 ? node.seats[1].index : 1};
  // Multiway (MC7 preflop): the acting seat first, then one opponent: the seat chosen with View ▸ Grid ▸ Seat
  // when it is another seat, else the next seat after the actor still in the hand.
  const int actor = node.header.actor;
  const int first = actor >= 0 ? actor : (selected_seat >= 0 ? selected_seat : 0);
  if (selected_seat >= 0 && selected_seat < n && selected_seat != first) return {first, selected_seat};
  auto in_hand = [&](int seat) {
    return size_t(seat) >= node.seat_combos.size() || node.seat_combos[size_t(seat)] > 0.0;
  };
  for (int k = 1; k < n; ++k) {
    const int seat = (first + k) % n;
    if (in_hand(seat)) return {first, seat};
  }
  return {first, (first + 1) % n};
}

std::vector<GridModel> build_seat_grids(const gs::api::NodeView& node, const GridOptions& base, bool double_grid) {
  std::vector<GridModel> out;
  if (!double_grid || node.seats.empty()) return out;
  // Only the two grids the Double Grid shows are built (a 6-max node would otherwise build six).
  out.reserve(2);
  for (const int seat : double_grid_seats(node, base.seat)) {
    GridOptions o = base;
    o.seat = seat;
    o.mode = double_grid_seat_mode(base.mode, seat, node.header.actor);
    out.push_back(build_grid(node, o));
  }
  return out;
}

uint32_t BrowserModel::fields_for(ViewMode mode, uint32_t extra) {
  using namespace gs::api;
  // kValues in every mode: the NODE panel shows range EV; kCategories in every mode (Range Explorer & filters);
  // kMatchups in every mode (E2b real frequencies & card-removal weights).
  uint32_t f = kStrategy | kReach | kValues | kCategories | kMatchups | extra;
  switch (mode) {
    case ViewMode::kStrategyEv:
      f |= kValues | kActionValues;
      break;
    case ViewMode::kEv:
      f |= kValues;
      break;
    case ViewMode::kEquity:
      f |= kEquity;
      break;
    case ViewMode::kEqr:
      f |= kValues | kEquity;
      break;
    case ViewMode::kCompareEv:
      f |= kValues | kActionValues;
      break;
    case ViewMode::kStrategy:
    case ViewMode::kStrategyReact:
    case ViewMode::kRange:
      break;
  }
  return f;
}

BrowserModel::BrowserModel(UiPoster post_to_ui)
    : post_(std::move(post_to_ui)),
      shared_(std::make_shared<Shared>()),
      cache_(std::make_shared<NodeCache>(128)),
      worker_(std::make_unique<QueryWorker>()) {
  shared_->self = this;
  view_.tab = Tab::kBrowser;
}

BrowserModel::~BrowserModel() {
  shared_->alive = false;
  shared_->watermark.store(std::numeric_limits<uint64_t>::max());
  if (source_) source_->cancel_before(next_epoch_ + 1);  // wake a query waiting for a batch boundary
  set_test_hold_queries(false);
  worker_.reset();
}

const std::string& BrowserModel::path() const {
  static const std::string root = "-";
  return history_.empty() ? root : history_[pos_];
}

const BrowserSnapshot* BrowserModel::snapshot() const { return snapshot_.get(); }

GridOptions BrowserModel::grid_options() const {
  GridOptions o;
  o.mode = view_.mode;
  o.seat = -1;
  if (view_.grid.kind == GridSelection::Kind::kSeat) o.seat = view_.grid.seat;
  o.band_order = appearance_.band_order;
  o.fill_by_weight = appearance_.fill_by_weight;
  o.cell_fill = appearance_.effective_cell_fill();
  o.normalize_weights = appearance_.normalize_weights;
  o.frequency_mode = appearance_.frequency_mode;
  o.size_grouping = view_.size_grouping;
  o.bucket_edges = appearance_.bucket_edges;
  o.compare_a = compare_a_;
  o.compare_b = compare_b_;
  o.palette = appearance_.palette;
  o.format.units = view_.units;
  o.format.big_blind = appearance_.big_blind;
  o.filter = filter_;
  if (snapshot_ && snapshot_->react) o.react = snapshot_->react;
  return o;
}

uint32_t BrowserModel::query_fields() const {
  uint32_t extra = extra_fields_ | filter_->fields();
  if (view_.line_freq_overlay) extra |= gs::api::kLineFreq;
  return fields_for(view_.mode, extra);
}

void BrowserModel::compile_filter() {
  if (is_omaha_) {
    filter_ = std::make_shared<HandFilter>();
    return;
  }
  filter_ = std::make_shared<HandFilter>(HandFilter::compile(view_.filter, custom_));
}

void BrowserModel::set_custom_groups(const CustomGroups& groups) {
  if (groups == custom_) return;
  custom_ = groups;
  set_view(view_);
}

void BrowserModel::set_extra_fields(uint32_t fields) {
  if (fields == extra_fields_) return;
  extra_fields_ = fields;
  if (needs_query(query_fields())) refresh();
}

void BrowserModel::notify() {
  if (on_changed) on_changed();
}

void BrowserModel::set_source(SolutionRef source, const std::string& path) {
  if (source_) source_->cancel_before(next_epoch_ + 1);
  shared_->watermark.store(++next_epoch_);
  cache_->invalidate();
  source_ = std::move(source);
  if (source_) {
    const std::string sp = source_->spot_json();
    appearance_.big_blind = spot_big_blind(sp, appearance_.big_blind);
    hand_space_ = hand_space_for_spot(sp);
    source_caps_ = source_->capabilities();
    has_source_caps_ = true;
    is_omaha_ = is_omaha_node(hand_space_, &source_caps_);
    supports_hand_tables_ = source_caps_.hand_tables;
    game_label_ = game_label_for_spot(sp);
  } else {
    hand_space_ = {};
    source_caps_ = {};
    has_source_caps_ = false;
    is_omaha_ = false;
    supports_hand_tables_ = false;
    game_label_.clear();
  }
  history_.assign(1, path.empty() ? "-" : path);
  history_snaps_.assign(1, nullptr);
  pos_ = 0;
  compare_a_ = -1;
  compare_b_ = -1;
  chance_.reset();
  notice_.clear();
  snapshot_.reset();
  error_ = {};
  latest_pending_ = false;
  latest_react_ = false;
  if (source_)
    request(history_[0], false);
  else
    notify();
}

void BrowserModel::query_hands_async(gs::api::HandTableQuery query,
                                     std::function<void(gs::api::HandTablePage)> on_done) {
  query_hands_async(std::move(query), nullptr, 0, std::move(on_done));
}

void BrowserModel::query_hands_async(gs::api::HandTableQuery query,
                                     std::shared_ptr<std::atomic<uint64_t>> lane_epoch, uint64_t expected_epoch,
                                     std::function<void(gs::api::HandTablePage)> on_done) {
  if (!source_ || !on_done) return;
  const uint64_t nav_epoch = next_epoch_;
  query.epoch = nav_epoch;
  worker_->submit([src = source_, sh = shared_, post = post_, lane = std::move(lane_epoch), expected_epoch,
                   nav_epoch, q = std::move(query), cb = std::move(on_done)]() mutable {
    if (!sh->alive) return;
    if (nav_epoch != 0 && sh->watermark.load() > nav_epoch) return;
    if (lane && lane->load() > expected_epoch) return;
    gs::api::HandTablePage page = src->query_hands(q);
    if (lane && lane->load() > expected_epoch) return;
    post([sh, lane = std::move(lane), expected_epoch, page = std::move(page), cb = std::move(cb)]() mutable {
      if (!sh->alive) return;
      if (lane && lane->load() > expected_epoch) return;
      cb(std::move(page));
    });
  });
}

void BrowserModel::run_solution_async(std::function<void(const SolutionRef&)> work, std::function<void()> on_done) {
  if (!source_ || !work) return;
  worker_->submit([src = source_, sh = shared_, post = post_, w = std::move(work), cb = std::move(on_done)]() mutable {
    if (!sh->alive) return;
    w(src);
    if (cb) {
      post([sh, cb = std::move(cb)]() mutable {
        if (!sh->alive) return;
        cb();
      });
    }
  });
}

void BrowserModel::rederive_snapshot() {
  if (!snapshot_) return;
  auto s = std::make_shared<BrowserSnapshot>(*snapshot_);
  GridOptions opts = grid_options();
  if (view_.mode == ViewMode::kStrategyReact && s->has_react) {
    auto react = std::make_shared<ReactData>(
        compute_strategy_react(s->node(), s->react_children, opts.palette, opts.band_order, opts.format));
    s->react = react;
    opts.react = react;
  } else if (view_.mode != ViewMode::kStrategyReact) {
    opts.react.reset();
  }
  s->grid = build_grid(s->node(), opts);
  s->seat_grids = build_seat_grids(s->node(), opts, view_.is_double_grid());
  snapshot_ = std::move(s);
}

void BrowserModel::schedule_prefetch(const gs::api::NavResult& nav, uint64_t epoch) {
  if (!source_ || test_hold_ || !shared_->prefetch_enabled.load()) return;
  const std::string& cur = nav.node.header.path;
  std::vector<std::string> targets;
  // Direct decision children (up to 6 in display order).
  if (nav.node.header.kind == gs::api::NodeKind::kDecision && !nav.node.header.actions.empty()) {
    const auto order = band_permutation(nav.node.header.actions, appearance_.band_order);
    for (size_t i = 0; i < order.size() && targets.size() < 6; ++i) {
      const std::string& tok = nav.node.header.actions[size_t(order[i])].token;
      if (!tok.empty()) targets.push_back(child_path(cur, tok));
    }
  }
  // ±1 rank and ±1 suit vertical neighbours (when on turn/river).
  const auto rb = !nav.line.empty() ? nav.line.front().board : std::vector<int32_t>{};
  for (const CardMove mv : {CardMove::kRankUp, CardMove::kRankDown, CardMove::kSuitNext, CardMove::kSuitPrev}) {
    if (const auto r = vertical_path(cur, rb, mv, false)) targets.push_back(r->path);
  }
  if (targets.empty()) return;
  uint32_t fields = query_fields();
  // Flop kEquity takes ~100 ms/node on hu_postflop and cannot be preempted mid-computation, so strip it from
  // background flop prefetch to avoid stalling interactive clicks on the single QueryWorker.
  if (nav.node.header.street == gs::api::Street::kFlop) fields &= ~gs::api::kEquity;
  const uint64_t gen = cache_->generation();
  worker_->submit([src = source_, sh = shared_, cache = cache_, targets = std::move(targets), fields, gen, epoch] {
    for (const std::string& p : targets) {
      if (sh->watermark.load() != epoch || !sh->prefetch_enabled.load() || cache->generation() != gen) return;
      if (cache->contains(gen, p, fields)) continue;
      gs::api::NodeQuery pq;
      pq.path = p;
      pq.fields = fields;
      pq.epoch = epoch;
      pq.allow_stale_values = true;
      pq.with_line = true;
      auto res = std::make_shared<gs::api::NavResult>(src->navigate(pq));
      if (sh->watermark.load() != epoch || cache->generation() != gen) return;
      if (res->status.ok() && res->node.status.ok()) {
        CachedNode entry;
        entry.nav = std::move(res);
        entry.fields = fields;
        cache->put(gen, p, std::move(entry));
        sh->prefetched.fetch_add(1);
      }
    }
  });
}

void BrowserModel::request(const std::string& path, bool with_values, int fallback_step, std::string fallback_base,
                           bool bypass_cache) {
  if (!source_) return;
  const uint32_t fields = query_fields();
  const bool need_react = view_.mode == ViewMode::kStrategyReact;
  if (with_values) cache_->invalidate();

  // D8: serve from NodeCache immediately when valid and not explicitly bypassed or held for test.
  if (!with_values && !bypass_cache && !test_hold_) {
    if (auto hit = cache_->get(path, fields, need_react)) {
      const uint64_t epoch = ++next_epoch_;
      shared_->watermark.store(epoch);
      source_->cancel_before(epoch);
      latest_pending_ = false;
      latest_fields_ = hit->fields;
      latest_react_ = hit->has_react;
      auto snap = std::make_shared<BrowserSnapshot>();
      snap->nav = hit->nav;
      snap->fields = hit->fields;
      snap->epoch = epoch;
      snap->from_cache = true;
      snap->has_react = hit->has_react;
      snap->react_children = hit->react_children;
      GridOptions opts = grid_options();
      if (need_react && snap->has_react) {
        auto react = std::make_shared<ReactData>(
            compute_strategy_react(snap->node(), snap->react_children, opts.palette, opts.band_order, opts.format));
        snap->react = react;
        opts.react = react;
      } else {
        opts.react.reset();
      }
      snap->grid = build_grid(snap->node(), opts);
      snap->seat_grids = build_seat_grids(snap->node(), opts, view_.is_double_grid());
      snap->hand_space = hand_space_;
      snap->is_omaha = is_omaha_;
      snap->show_bucket = show_bucket_column(has_source_caps_ ? &source_caps_ : nullptr, snap->node());
      snapshot_ = snap;
      error_ = {};
      if (pos_ < history_.size() && history_[pos_] == path && pos_ + kKeptSnapshots >= history_.size())
        history_snaps_[pos_] = snap;
      schedule_prefetch(*snap->nav, epoch);
      notify();
      return;
    }
  }

  pending_since_ = Clock::now();
  const uint64_t epoch = ++next_epoch_;
  shared_->watermark.store(epoch);
  source_->cancel_before(epoch);  // D7: an older query waiting in the engine returns kCancelled now
  ++outstanding_;
  ++sent_;
  gs::api::NodeQuery q;
  q.path = path;
  // Monotonically accumulate already-cached fields on a cache miss so incomparable field sets
  // (e.g. kEquity vs kActionValues) converge to their union rather than thrashing the cache.
  q.fields = fields | (!with_values && !bypass_cache ? cache_->cached_fields(path) : 0u);
  latest_pending_ = true;
  latest_fields_ = q.fields;
  latest_react_ = need_react;
  q.epoch = epoch;
  q.allow_stale_values = !with_values;
  q.with_line = true;
  GridOptions opts = grid_options();
  opts.react.reset();
  const bool double_grid = view_.is_double_grid();
  const uint64_t view_gen = view_gen_;
  const uint64_t cache_gen = cache_->generation();
  const auto t0 = Clock::now();
  worker_->submit([src = source_, sh = shared_, cache = cache_, post = post_, q, opts, double_grid, view_gen, cache_gen,
                   t0, fallback_step, fallback_base = std::move(fallback_base), need_react]() mutable {
    {
      std::unique_lock lk(sh->hold_mu);
      sh->hold_cv.wait(lk, [&] { return !sh->hold; });
    }
    auto snap = std::make_shared<BrowserSnapshot>();
    snap->epoch = q.epoch;
    snap->fields = q.fields;
    gs::api::Status status;
    if (q.epoch < sh->watermark.load()) {
      status = {Code::kCancelled, "superseded", ""};
    } else {
      auto nav = std::make_shared<gs::api::NavResult>(src->navigate(q));
      status = nav->status.ok() ? nav->node.status : nav->status;
      if (status.ok()) {
        if (need_react) {
          std::vector<std::shared_ptr<const gs::api::NodeView>> children;
          bool cancelled = false;
          if (nav->node.header.kind == gs::api::NodeKind::kDecision) {
            children.reserve(nav->node.header.actions.size());
            for (const auto& act : nav->node.header.actions) {
              if (q.epoch < sh->watermark.load()) {
                cancelled = true;
                break;
              }
              gs::api::NodeQuery cq;
              cq.path = child_path(nav->node.header.path, act.token);
              cq.fields = gs::api::kStrategy | gs::api::kReach;
              cq.epoch = q.epoch;
              cq.allow_stale_values = true;
              cq.with_line = false;
              auto cn = std::make_shared<gs::api::NodeView>(src->node(cq));
              if (cn->status.code == Code::kCancelled || q.epoch < sh->watermark.load()) {
                cancelled = true;
                break;
              }
              children.push_back(cn->status.ok() ? std::move(cn) : nullptr);
            }
          }
          if (cancelled || q.epoch < sh->watermark.load()) {
            status = {Code::kCancelled, "superseded", ""};
          } else {
            snap->has_react = true;
            snap->react_children = std::move(children);
            auto react = std::make_shared<ReactData>(
                compute_strategy_react(nav->node, snap->react_children, opts.palette, opts.band_order, opts.format));
            snap->react = react;
            opts.react = react;
          }
        }
        if (status.ok()) {
          snap->grid = build_grid(nav->node, opts);
          snap->seat_grids = build_seat_grids(nav->node, opts, double_grid);
          if (q.epoch >= sh->watermark.load()) {
            CachedNode entry;
            entry.nav = nav;
            entry.fields = q.fields;
            entry.has_react = snap->has_react;
            entry.react_children = snap->react_children;
            cache->put(cache_gen, q.path, std::move(entry));
          }
        }
      }
      snap->nav = std::move(nav);
    }
    post([sh, snap, status, view_gen, t0, fallback_step, fallback_base = std::move(fallback_base), path = q.path,
          with_values = !q.allow_stale_values] {
      if (!sh->alive) return;
      BrowserModel& m = *sh->self;
      --m.outstanding_;
      if (snap->epoch == m.next_epoch_) {
        m.latest_pending_ = false;
        if (status.ok()) {
          // The view or appearance changed while the query was in flight (set_view() without new fields
          // takes no new epoch): the grid built on the query thread used stale options, so re-derive it.
          if (view_gen != m.view_gen_) {
            GridOptions cur_opts = m.grid_options();
            if (m.view_.mode == ViewMode::kStrategyReact && snap->has_react) {
              auto react = std::make_shared<ReactData>(compute_strategy_react(
                  snap->node(), snap->react_children, cur_opts.palette, cur_opts.band_order, cur_opts.format));
              snap->react = react;
              cur_opts.react = react;
            } else {
              cur_opts.react.reset();
            }
            snap->grid = build_grid(snap->node(), cur_opts);
            snap->seat_grids = build_seat_grids(snap->node(), cur_opts, m.view_.is_double_grid());
          }
          snap->latency_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
          snap->hand_space = m.hand_space_;
          snap->is_omaha = m.is_omaha_;
          snap->show_bucket = show_bucket_column(m.has_source_caps_ ? &m.source_caps_ : nullptr, snap->node());
          m.snapshot_ = snap;
          m.error_ = {};
          // Only the newest kKeptSnapshots entries keep one: an older entry reached with Back re-queries.
          if (m.pos_ < m.history_.size() && m.history_[m.pos_] == path &&
              m.pos_ + kKeptSnapshots >= m.history_.size())
            m.history_snaps_[m.pos_] = snap;
          m.schedule_prefetch(*snap->nav, snap->epoch);
        } else if (status.code == Code::kNotFound && fallback_step >= 0 && m.pos_ < m.history_.size() &&
                   m.history_[m.pos_] == path) {
          // A card change or line-memory rebranch the line does not survive: stop at the deepest common node.
          if (const auto cut = cut_at_token(path, size_t(fallback_step), status.location)) {
            m.history_[m.pos_] = *cut;
            m.notice_ = fallback_base.empty()
                            ? "The line does not continue under this card (" + status.location + "); stopped at " + *cut
                            : "Line truncated at " + status.location + "; stopped at " + *cut;
            m.request(*cut, with_values);
            return;
          }
          if (!fallback_base.empty()) {
            m.history_[m.pos_] = fallback_base;
            m.notice_ = "Line did not continue after rebranching; stopped at " + fallback_base;
            m.request(fallback_base, with_values);
            return;
          }
          m.error_ = status;
        } else if (status.code != Code::kCancelled) {
          m.error_ = status;  // keep the previous grid visible (gui.md §3.6 UX rule)
        }
      }
      m.notify();
    });
  });
  notify();
}

void BrowserModel::go_to(const std::string& path) { navigate_to(path); }

void BrowserModel::navigate_to(const std::string& path, int fallback_step, std::string notice,
                               std::string fallback_base) {
  const std::string p = path.empty() ? "-" : path;
  chance_.reset();
  notice_ = std::move(notice);
  if (!history_.empty() && history_[pos_] == p) return refresh();
  compare_a_ = -1;
  compare_b_ = -1;
  if (!history_.empty()) {
    history_.resize(pos_ + 1);
    history_snaps_.resize(pos_ + 1);
  }
  history_.push_back(p);
  history_snaps_.push_back(nullptr);
  pos_ = history_.size() - 1;
  // Bounded memory: only the newest kKeptSnapshots entries keep their snapshot (older ones re-query).
  if (history_snaps_.size() > kKeptSnapshots) history_snaps_[history_snaps_.size() - kKeptSnapshots - 1].reset();
  request(p, false, fallback_step, std::move(fallback_base));
}

void BrowserModel::refresh(bool with_values) {
  if (history_.empty()) history_.assign(1, "-"), history_snaps_.assign(1, nullptr), pos_ = 0;
  request(history_[pos_], with_values, -1, {}, true);
}

void BrowserModel::take_action(int engine_index) {
  if (!snapshot_) return;
  const auto& h = snapshot_->node().header;
  if (engine_index < 0 || size_t(engine_index) >= h.actions.size()) return;
  go_to(child_path(h.path, h.actions[size_t(engine_index)].token));
}

void BrowserModel::up() {
  if (path() != "-") go_to(parent_path(path()));
}

void BrowserModel::root() { go_to("-"); }

void BrowserModel::back() {
  if (!can_back()) return;
  --pos_;
  show_history_entry();
}

void BrowserModel::forward() {
  if (!can_forward()) return;
  ++pos_;
  show_history_entry();
}

void BrowserModel::show_history_entry() {
  chance_.reset();
  notice_.clear();
  compare_a_ = -1;
  compare_b_ = -1;
  if (const auto& kept = history_snaps_[pos_]) {
    // D8: the entry's last snapshot at once (no dimmed wait), then cache or engine supplies current data.
    snapshot_ = std::make_shared<BrowserSnapshot>(*kept);
    rederive_snapshot();
    error_ = {};
  }
  request(history_[pos_], false);
}

const BrowserSnapshot* BrowserModel::history_snapshot(size_t index) const {
  return index < history_snaps_.size() ? history_snaps_[index].get() : nullptr;
}

// ---- U4a: card navigation ----------------------------------------------------------------------------------

std::vector<int32_t> BrowserModel::root_board() const {
  if (!snapshot_ || snapshot_->nav->line.empty()) return {};
  return snapshot_->nav->line.front().board;
}

bool BrowserModel::at_chance_node() const {
  return snapshot_ && snapshot_->node().header.path == path() &&
         snapshot_->node().header.kind == gs::api::NodeKind::kChance;
}

bool BrowserModel::can_move_card(CardMove m, bool outer) const {
  return source_ && vertical_path(path(), root_board(), m, outer, flop_slot_).has_value();
}

void BrowserModel::move_card(CardMove m, bool outer) {
  if (!source_) return;
  const auto r = vertical_path(path(), root_board(), m, outer, flop_slot_);
  if (!r) return;
  // UA1: a flop card keeps moving with the next ⌘ arrow, wherever the canonical order puts it.
  for (const DealStep& d : deal_steps(r->path))
    if (d.step == r->step && d.flop())
      for (int k = 0; k < 3; ++k)
        if (d.cards[size_t(k)] == r->card) flop_slot_ = k;
  navigate_to(r->path, int(r->step), r->note);
}

std::optional<std::string> BrowserModel::choose_card_target() const {
  return gs::app::choose_card_target(path(), at_chance_node());
}

namespace {
// A flop root: a chance node that ends the preflop (its header carries the street it ends, gui_contracts.md §4.15).
bool is_flop_root(const gs::api::NodeHeader& h) {
  return h.kind == gs::api::NodeKind::kChance && h.street == gs::api::Street::kPreflop;
}
}  // namespace

void BrowserModel::open_chance_pick(const std::string& chance_path, int flop_slot) {
  if (!source_) return;
  auto pick = std::make_unique<ChancePick>();
  pick->chance_path = chance_path.empty() ? "-" : chance_path;
  const size_t at = path_steps(pick->chance_path).size();
  for (const DealStep& d : deal_steps(path()))
    if (d.step == at) {
      pick->current = d.card;
      pick->current_cards = d.cards;
    }
  // The street from the line, when the chance node is on it (the view's street replaces it when loaded).
  pick->title = "Card";
  if (snapshot_)
    for (const auto& h : snapshot_->nav->line)
      if (h.path == pick->chance_path && h.kind == gs::api::NodeKind::kChance)
        pick->title = is_flop_root(h) ? "Flop" : h.board.size() <= 3 ? "Turn card" : "River card";
  if (pick->current_cards.size() == 3 || pick->title == "Flop") {
    pick->cards_per_deal = 3;
    pick->title = "Flop";
    // A click on one flop card of the board: the other two stay picked, so the next pick replaces that card.
    if (pick->current_cards.size() == 3 && flop_slot >= 0 && flop_slot < 3)
      for (int k = 0; k < 3; ++k)
        if (k != flop_slot) pick->slots.push_back(pick->current_cards[size_t(k)]);
  }
  chance_ = std::move(pick);
  const uint64_t ticket = ++chance_ticket_;
  worker_->submit([src = source_, sh = shared_, post = post_, p = chance_->chance_path, ticket] {
    auto view = std::make_shared<gs::api::ChanceView>(src->chance(p));
    post([sh, view, ticket] {
      if (!sh->alive) return;
      BrowserModel& m = *sh->self;
      if (!m.chance_ || m.chance_ticket_ != ticket) return;
      m.chance_->view = std::move(*view);
      m.chance_->loading = false;
      const auto& v = m.chance_->view;
      if (v.cards_per_deal == 3 || v.postflop != gs::api::PostflopState::kNone) m.chance_->cards_per_deal = 3;
      if (v.status.ok()) {
        m.chance_->title = m.chance_->flop()                     ? "Flop"
                           : v.street == gs::api::Street::kRiver ? "River card"
                                                                 : "Turn card";
        // "after X B18 C": the actions since the last deal (or the root).
        const auto steps = path_steps(m.chance_->chance_path);
        std::string after;
        for (size_t i = steps.size(); i-- > 0;) {
          if (!steps[i].empty() && steps[i][0] == 'D') break;
          after = steps[i] + (after.empty() ? "" : " " + after);
        }
        if (!after.empty() && !m.chance_->flop()) m.chance_->title += " (after " + after + ")";
      } else if (v.postflop != gs::api::PostflopState::kNone) {
        // UA1: a flop root without postflop says why in the picker (every card is dead); not a navigation error.
        m.chance_->title = "Flop: " + (v.postflop_reason.empty() ? v.status.message : v.postflop_reason);
        m.chance_->slots.clear();
      } else {
        m.error_ = v.status;
      }
      m.notify();
    });
  });
  notify();
}

void BrowserModel::close_chance_pick() {
  if (!chance_) return;
  chance_.reset();
  notify();
}

bool BrowserModel::pick_card(int card) {
  if (!chance_ || !source_) return false;
  if (!chance_->loading && card >= 0 && size_t(card) < chance_->view.cards.size() &&
      chance_->view.cards[size_t(card)].state == gs::api::CardState::kDead)
    return false;
  if (chance_->flop()) {
    if (card < 0 || card >= kNumCards) return false;
    if (dead_before(path(), path_steps(chance_->chance_path).size(), root_board()) & (CardMask{1} << card))
      return false;
    auto& s = chance_->slots;
    if (const auto it = std::find(s.begin(), s.end(), card); it != s.end()) {
      s.erase(it);  // a picked card again: out of its slot
      notify();
      return true;
    }
    s.push_back(card);
    if (s.size() < 3) {
      notify();
      return true;
    }
    const std::array<int, 3> f = {s[0], s[1], s[2]};
    const std::string root = chance_->chance_path;
    if (deal_flop(root, f)) return true;
    s.pop_back();
    notify();
    return false;
  }
  const auto r = deal_path(path(), chance_->chance_path, root_board(), card);
  if (!r) return false;
  navigate_to(r->path, int(r->step), r->note);
  return true;
}

bool BrowserModel::deal_typed_card(int card) {
  if (!source_) return false;
  if (chance_) return pick_card(card);  // an open picker (perhaps of an earlier chance box) takes it
  if (at_flop_root()) {                 // UA1: the flop's three cards are typed into the picker's slots
    open_chance_pick(path());
    return pick_card(card);
  }
  if (at_chance_node()) {
    const auto r = deal_path(path(), path(), root_board(), card);
    if (!r) return false;
    navigate_to(r->path, int(r->step), r->note);
    return true;
  }
  return false;
}

// ---- UA1: the flop of a preflop-rooted tree ----------------------------------------------------------------

bool BrowserModel::at_flop_root() const { return at_chance_node() && is_flop_root(snapshot_->node().header); }

std::optional<std::string> BrowserModel::flop_root() const {
  if (at_flop_root()) return path();
  for (const DealStep& d : deal_steps(path()))
    if (d.flop()) return join_steps(path_steps(path()), d.step);
  return std::nullopt;
}

bool BrowserModel::deal_flop(const std::string& root, std::array<int, 3> cards) {
  if (!source_) return false;
  const auto r = deal_flop_path(path(), root, root_board(), cards);
  if (!r) return false;
  last_flop_ = cards;
  flop_slot_ = 2;
  navigate_to(r->path, int(r->step), r->note);
  return true;
}

bool BrowserModel::deal_random_flop(uint64_t seed) {
  const auto root = flop_root();
  if (!root) return false;
  const auto f = random_flop(seed, dead_before(path(), path_steps(*root).size(), root_board()));
  return f && deal_flop(*root, *f);
}

bool BrowserModel::deal_last_flop() {
  const auto root = flop_root();
  return root && last_flop_ && deal_flop(*root, *last_flop_);
}

BrowserModel::Busy BrowserModel::busy(Clock::time_point now) const {
  Busy b;
  if (!latest_pending_) return b;
  const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(now - pending_since_).count();
  if (waited < kSlowMs) {
    b.recheck_ms = int(kSlowMs - waited);
    return b;
  }
  b.progress = true;
  b.dim = snapshot_ && snapshot_->node().header.path != path();
  return b;
}

bool BrowserModel::needs_query(uint32_t fields) const {
  const bool need_react = view_.mode == ViewMode::kStrategyReact;
  // The newest query's answer replaces the snapshot when it lands, so while it is in flight its fields
  // are what the view will get; otherwise the snapshot's.
  if (latest_pending_) return (fields & ~latest_fields_) != 0 || (need_react && !latest_react_);
  return snapshot_ && ((fields & ~snapshot_->fields) != 0 || (need_react && !snapshot_->has_react));
}

void BrowserModel::set_view(const ViewState& v) {
  view_ = v;
  compile_filter();
  const bool pending = latest_pending_;
  const bool need = this->needs_query(query_fields());
  ++view_gen_;
  if (need) {
    if (history_.empty()) history_.assign(1, "-"), history_snaps_.assign(1, nullptr), pos_ = 0;
    request(history_[pos_], false, -1, {}, pending);
    return;
  }
  rederive_snapshot();
  notify();
}

bool BrowserModel::go_to_input(const std::string& text) {
  const std::vector<int64_t> stacks = root_stacks();
  const auto p = parse_node_input(text, stacks.empty() ? nullptr : &stacks);
  if (!p) {
    error_ = {Code::kInvalidArgument, "not a node id or path: " + text, ""};
    notify();
    return false;
  }
  go_to(*p);
  return true;
}

void BrowserModel::rebranch(size_t box, int action) {
  if (!snapshot_) return;
  const auto& line = snapshot_->nav->line;
  const std::string prefix = rebranch_path(line, box, action);
  if (prefix.empty()) return;
  // D15 (line memory): when changing an earlier decision to a different action, preserve the downstream
  // suffix where still legal, falling back cleanly to the deepest legal common node (or `prefix`).
  if (line_memory_ && box + 1 < line.size() && line[box].kind == gs::api::NodeKind::kDecision &&
      line[box].taken != action) {
    const auto cur_steps = path_steps(path());
    if (box + 1 < cur_steps.size()) {
      std::string candidate = prefix;
      for (size_t i = box + 1; i < cur_steps.size(); ++i) candidate += "/" + cur_steps[i];
      navigate_to(candidate, int(box), {}, prefix);
      return;
    }
  }
  go_to(prefix);
}

void BrowserModel::set_mode(ViewMode m) {
  ViewState v = view_;
  v.mode = m;
  set_view(v);
}

void BrowserModel::set_size_grouping(SizeGrouping g) {
  if (view_.size_grouping == g) return;
  ViewState v = view_;
  v.size_grouping = g;
  set_view(v);
}

void BrowserModel::set_compare_actions(int a, int b) {
  if (compare_a_ == a && compare_b_ == b) return;
  compare_a_ = a;
  compare_b_ = b;
  ++view_gen_;
  rederive_snapshot();
  notify();
}

void BrowserModel::set_units(Units u) {
  ViewState v = view_;
  v.units = u;
  set_view(v);
}

void BrowserModel::cycle_units() { set_units(Units((int(view_.units) + 1) % 3)); }

void BrowserModel::set_grid(GridSelection g) {
  ViewState v = view_;
  v.grid = g;
  set_view(v);
}

void BrowserModel::set_double_grid(bool on) {
  ViewState v = view_;
  v.double_grid = on;
  if (!on && v.grid.kind == GridSelection::Kind::kAll) v.grid = {};
  set_view(v);
}

void BrowserModel::toggle_double_grid() { set_double_grid(!view_.is_double_grid()); }

NumberFormat BrowserModel::number_format() const {
  NumberFormat f;
  f.units = view_.units;
  f.big_blind = appearance_.big_blind;
  return f;
}

std::vector<LineBox> BrowserModel::line_boxes(const LockDoc* locks) const {
  if (!snapshot_) return {};
  LineOptions o;
  o.format = number_format();
  o.palette = appearance_.palette;
  o.band_order = appearance_.band_order;
  o.seats = snapshot_->node().seats;
  o.resolved_path = snapshot_->node().resolved_path;
  o.locks = locks;
  return build_line(snapshot_->nav->line, o);
}

NodePanel BrowserModel::node_panel(NodeIdForm form) const {
  if (!snapshot_) return {};
  return build_node_panel(snapshot_->node(), number_format(), form);
}

std::string BrowserModel::node_id(NodeIdForm form) const {
  if (snapshot_ && snapshot_->node().header.path == path() && form == NodeIdForm::kPio &&
      !snapshot_->node().header.pio_id.empty())
    return snapshot_->node().header.pio_id;
  if (snapshot_) {
    const auto& n = snapshot_->node();
    return display_node_id(path(), form, has_pio_ids(path(), n.header.street, n.seats.size()));
  }
  return display_node_id(path(), form);
}

std::vector<int64_t> BrowserModel::root_stacks() const {
  if (!snapshot_ || snapshot_->nav->line.empty()) return {};
  return snapshot_->nav->line.front().stacks;
}

void BrowserModel::set_appearance(const GridAppearance& a) {
  appearance_ = a;
  set_view(view_);
}

}  // namespace gs::app
