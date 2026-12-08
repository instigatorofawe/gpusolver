#include "app/browser_model.hpp"

#include <condition_variable>
#include <limits>
#include <mutex>
#include <thread>

namespace gs::app {

using gs::api::Code;
using Clock = std::chrono::steady_clock;

struct BrowserModel::Shared {
  std::atomic<uint64_t> watermark{0};  // newest epoch; older queued work returns at once
  BrowserModel* self = nullptr;        // UI thread only
  bool alive = true;                   // UI thread only
  std::mutex hold_mu;                  // the gate's query hold (set_test_hold_queries)
  std::condition_variable hold_cv;
  bool hold = false;  // guarded by hold_mu
};

void BrowserModel::set_test_hold_queries(bool hold) {
  {
    std::lock_guard lk(shared_->hold_mu);
    shared_->hold = hold;
  }
  shared_->hold_cv.notify_all();
}

std::string parent_path(const std::string& path) {
  const size_t slash = path.rfind('/');
  return slash == std::string::npos ? "-" : path.substr(0, slash);
}

std::string child_path(const std::string& path, const std::string& token) {
  return path.empty() || path == "-" ? token : path + "/" + token;
}

std::vector<GridModel> build_seat_grids(const gs::api::NodeView& node, const GridOptions& base, bool double_grid) {
  std::vector<GridModel> out;
  if (!double_grid) return out;
  out.reserve(node.seats.size());
  for (const auto& s : node.seats) {
    GridOptions o = base;
    o.seat = s.index;
    o.mode = double_grid_seat_mode(base.mode, s.index, node.header.actor);
    out.push_back(build_grid(node, o));
  }
  return out;
}

uint32_t BrowserModel::fields_for(ViewMode mode, uint32_t extra) {
  using namespace gs::api;
  // kValues in every mode: the NODE panel (U4b's node_values, gui.md §2.5) shows the seats' range EV whatever
  // the grid shows. A live engine fills seat_ev only when kValues is asked for (stale values allowed: no
  // value pass is forced; S2 integration). kCategories in every mode (U7: the Range Explorer's rows and the
  // filter; 7-40 µs per node, v02_e6.md §2).
  uint32_t f = kStrategy | kReach | kValues | kCategories | extra;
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
    case ViewMode::kRange:
      break;
  }
  return f;
}

BrowserModel::BrowserModel(UiPoster post_to_ui)
    : post_(std::move(post_to_ui)),
      shared_(std::make_shared<Shared>()),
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
  o.palette = appearance_.palette;
  o.format.units = view_.units;
  o.format.big_blind = appearance_.big_blind;
  o.filter = filter_;
  return o;
}

uint32_t BrowserModel::query_fields() const {
  uint32_t extra = extra_fields_ | filter_->fields();
  if (view_.line_freq_overlay) extra |= gs::api::kLineFreq;
  return fields_for(view_.mode, extra);
}

void BrowserModel::compile_filter() {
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
  source_ = std::move(source);
  if (source_) appearance_.big_blind = spot_big_blind(source_->spot_json(), appearance_.big_blind);
  history_.assign(1, path.empty() ? "-" : path);
  history_snaps_.assign(1, nullptr);
  pos_ = 0;
  chance_.reset();
  notice_.clear();
  snapshot_.reset();
  error_ = {};
  latest_pending_ = false;
  if (source_)
    request(history_[0], false);
  else
    notify();
}

void BrowserModel::request(const std::string& path, bool with_values, int fallback_step) {
  if (!source_) return;
  pending_since_ = Clock::now();
  const uint64_t epoch = ++next_epoch_;
  shared_->watermark.store(epoch);
  source_->cancel_before(epoch);  // D7: an older query waiting in the engine returns kCancelled now
  ++outstanding_;
  ++sent_;
  gs::api::NodeQuery q;
  q.path = path;
  q.fields = query_fields();
  latest_pending_ = true;
  latest_fields_ = q.fields;
  q.epoch = epoch;
  q.allow_stale_values = !with_values;
  q.with_line = true;
  const GridOptions opts = grid_options();
  const bool double_grid = view_.is_double_grid();
  const uint64_t view_gen = view_gen_;
  const auto t0 = Clock::now();
  worker_->submit([src = source_, sh = shared_, post = post_, q, opts, double_grid, view_gen, t0, fallback_step] {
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
        snap->grid = build_grid(nav->node, opts);
        snap->seat_grids = build_seat_grids(nav->node, opts, double_grid);
      }
      snap->nav = std::move(nav);
    }
    post([sh, snap, status, view_gen, t0, fallback_step, path = q.path, with_values = !q.allow_stale_values] {
      if (!sh->alive) return;
      BrowserModel& m = *sh->self;
      --m.outstanding_;
      if (snap->epoch == m.next_epoch_) {
        m.latest_pending_ = false;
        if (status.ok()) {
          // The view or appearance changed while the query was in flight (set_view() without new fields
          // takes no new epoch): the grid built on the query thread used stale options, so re-derive it.
          if (view_gen != m.view_gen_) {
            const GridOptions cur = m.grid_options();
            snap->grid = build_grid(snap->node(), cur);
            snap->seat_grids = build_seat_grids(snap->node(), cur, m.view_.is_double_grid());
          }
          snap->latency_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
          m.snapshot_ = snap;
          m.error_ = {};
          // Only the newest kKeptSnapshots entries keep one: an older entry reached with Back re-queries.
          if (m.pos_ < m.history_.size() && m.history_[m.pos_] == path &&
              m.pos_ + kKeptSnapshots >= m.history_.size())
            m.history_snaps_[m.pos_] = snap;
        } else if (status.code == Code::kNotFound && fallback_step >= 0 && m.pos_ < m.history_.size() &&
                   m.history_[m.pos_] == path) {
          // A card change the line does not survive (gui.md §2.8): stop at the deepest common node.
          if (const auto cut = cut_at_token(path, size_t(fallback_step), status.location)) {
            m.history_[m.pos_] = *cut;
            m.notice_ = "The line does not continue under this card (" + status.location + "); stopped at " +
                        *cut;
            m.request(*cut, with_values);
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

void BrowserModel::navigate_to(const std::string& path, int fallback_step, std::string notice) {
  const std::string p = path.empty() ? "-" : path;
  chance_.reset();
  notice_ = std::move(notice);
  if (!history_.empty() && history_[pos_] == p) return refresh();
  if (!history_.empty()) {
    history_.resize(pos_ + 1);
    history_snaps_.resize(pos_ + 1);
  }
  history_.push_back(p);
  history_snaps_.push_back(nullptr);
  pos_ = history_.size() - 1;
  // Bounded memory: only the newest kKeptSnapshots entries keep their snapshot (older ones re-query).
  if (history_snaps_.size() > kKeptSnapshots) history_snaps_[history_snaps_.size() - kKeptSnapshots - 1].reset();
  request(p, false, fallback_step);
}

void BrowserModel::refresh(bool with_values) {
  if (history_.empty()) history_.assign(1, "-"), history_snaps_.assign(1, nullptr), pos_ = 0;
  request(history_[pos_], with_values);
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
  if (const auto& kept = history_snaps_[pos_]) {
    // D8: the entry's last snapshot at once (no dimmed wait), then the query brings current data.
    auto s = std::make_shared<BrowserSnapshot>(*kept);
    const GridOptions cur = grid_options();
    s->grid = build_grid(s->node(), cur);
    s->seat_grids = build_seat_grids(s->node(), cur, view_.is_double_grid());
    snapshot_ = std::move(s);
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
  return source_ && vertical_path(path(), root_board(), m, outer).has_value();
}

void BrowserModel::move_card(CardMove m, bool outer) {
  if (!source_) return;
  const auto r = vertical_path(path(), root_board(), m, outer);
  if (!r) return;
  navigate_to(r->path, int(r->step), r->note);
}

std::optional<std::string> BrowserModel::choose_card_target() const {
  return gs::app::choose_card_target(path(), at_chance_node());
}

void BrowserModel::open_chance_pick(const std::string& chance_path) {
  if (!source_) return;
  auto pick = std::make_unique<ChancePick>();
  pick->chance_path = chance_path.empty() ? "-" : chance_path;
  const size_t at = path_steps(pick->chance_path).size();
  for (const DealStep& d : deal_steps(path()))
    if (d.step == at) pick->current = d.card;
  // The street from the line, when the chance node is on it (the view's street replaces it when loaded).
  pick->title = "Card";
  if (snapshot_)
    for (const auto& h : snapshot_->nav->line)
      if (h.path == pick->chance_path && h.kind == gs::api::NodeKind::kChance)
        pick->title = h.board.size() <= 3 ? "Turn card" : "River card";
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
      if (v.status.ok()) {
        m.chance_->title = v.street == gs::api::Street::kRiver ? "River card" : "Turn card";
        // "after X B18 C": the actions since the last deal (or the root).
        const auto steps = path_steps(m.chance_->chance_path);
        std::string after;
        for (size_t i = steps.size(); i-- > 0;) {
          if (!steps[i].empty() && steps[i][0] == 'D') break;
          after = steps[i] + (after.empty() ? "" : " " + after);
        }
        if (!after.empty()) m.chance_->title += " (after " + after + ")";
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
  if (!chance_->loading && chance_->view.status.ok() && card >= 0 && size_t(card) < chance_->view.cards.size() &&
      chance_->view.cards[size_t(card)].state == gs::api::CardState::kDead)
    return false;
  const auto r = deal_path(path(), chance_->chance_path, root_board(), card);
  if (!r) return false;
  navigate_to(r->path, int(r->step), r->note);
  return true;
}

bool BrowserModel::deal_typed_card(int card) {
  if (!source_) return false;
  if (chance_) return pick_card(card);  // an open picker (perhaps of an earlier chance box) takes it
  if (at_chance_node()) {
    const auto r = deal_path(path(), path(), root_board(), card);
    if (!r) return false;
    navigate_to(r->path, int(r->step), r->note);
    return true;
  }
  return false;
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
  // The newest query's answer replaces the snapshot when it lands, so while it is in flight its fields
  // are what the view will get; otherwise the snapshot's.
  if (latest_pending_) return (fields & ~latest_fields_) != 0;
  return snapshot_ && (fields & ~snapshot_->fields) != 0;
}

void BrowserModel::set_view(const ViewState& v) {
  view_ = v;
  compile_filter();
  const bool needs_query = this->needs_query(query_fields());
  ++view_gen_;
  if (needs_query) return refresh();
  if (snapshot_) {
    auto s = std::make_shared<BrowserSnapshot>(*snapshot_);
    const GridOptions cur = grid_options();
    s->grid = build_grid(s->node(), cur);
    s->seat_grids = build_seat_grids(s->node(), cur, view_.is_double_grid());
    snapshot_ = std::move(s);
  }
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
  const std::string p = rebranch_path(snapshot_->nav->line, box, action);
  if (!p.empty()) go_to(p);
}

void BrowserModel::set_mode(ViewMode m) {
  ViewState v = view_;
  v.mode = m;
  set_view(v);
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

void BrowserModel::cycle_grid() {
  using K = GridSelection::Kind;
  const GridSelection g = view_.grid;
  if (g.kind == K::kActor)
    set_grid({K::kSeat, 0});
  else if (g.kind == K::kSeat && g.seat == 0)
    set_grid({K::kSeat, 1});
  else
    set_grid({K::kActor, 0});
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

std::vector<LineBox> BrowserModel::line_boxes() const {
  if (!snapshot_) return {};
  LineOptions o;
  o.format = number_format();
  o.palette = appearance_.palette;
  o.band_order = appearance_.band_order;
  o.seats = snapshot_->node().seats;
  o.resolved_path = snapshot_->node().resolved_path;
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
