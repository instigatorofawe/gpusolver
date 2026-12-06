#include "app/browser_model.hpp"

#include <limits>

namespace gs::app {

using gs::api::Code;
using Clock = std::chrono::steady_clock;

struct BrowserModel::Shared {
  std::atomic<uint64_t> watermark{0};  // newest epoch; older queued work returns at once
  BrowserModel* self = nullptr;        // UI thread only
  bool alive = true;                   // UI thread only
};

std::string parent_path(const std::string& path) {
  const size_t slash = path.rfind('/');
  return slash == std::string::npos ? "-" : path.substr(0, slash);
}

std::string child_path(const std::string& path, const std::string& token) {
  return path.empty() || path == "-" ? token : path + "/" + token;
}

uint32_t BrowserModel::fields_for(ViewMode mode) {
  using namespace gs::api;
  uint32_t f = kStrategy | kReach;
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
  return o;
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
  pos_ = 0;
  snapshot_.reset();
  error_ = {};
  latest_pending_ = false;
  if (source_)
    request(history_[0], false);
  else
    notify();
}

void BrowserModel::request(const std::string& path, bool with_values) {
  if (!source_) return;
  const uint64_t epoch = ++next_epoch_;
  shared_->watermark.store(epoch);
  source_->cancel_before(epoch);  // D7: an older query waiting in the engine returns kCancelled now
  ++outstanding_;
  ++sent_;
  gs::api::NodeQuery q;
  q.path = path;
  q.fields = fields_for(view_.mode);
  latest_pending_ = true;
  latest_fields_ = q.fields;
  q.epoch = epoch;
  q.allow_stale_values = !with_values;
  q.with_line = true;
  const GridOptions opts = grid_options();
  const uint64_t view_gen = view_gen_;
  const auto t0 = Clock::now();
  worker_->submit([src = source_, sh = shared_, post = post_, q, opts, view_gen, t0] {
    auto snap = std::make_shared<BrowserSnapshot>();
    snap->epoch = q.epoch;
    snap->fields = q.fields;
    gs::api::Status status;
    if (q.epoch < sh->watermark.load()) {
      status = {Code::kCancelled, "superseded", ""};
    } else {
      auto nav = std::make_shared<gs::api::NavResult>(src->navigate(q));
      status = nav->status.ok() ? nav->node.status : nav->status;
      if (status.ok()) snap->grid = build_grid(nav->node, opts);
      snap->nav = std::move(nav);
    }
    post([sh, snap, status, view_gen, t0] {
      if (!sh->alive) return;
      BrowserModel& m = *sh->self;
      --m.outstanding_;
      if (snap->epoch == m.next_epoch_) {
        m.latest_pending_ = false;
        if (status.ok()) {
          // The view or appearance changed while the query was in flight (set_view() without new fields
          // takes no new epoch): the grid built on the query thread used stale options, so re-derive it.
          if (view_gen != m.view_gen_) snap->grid = build_grid(snap->node(), m.grid_options());
          snap->latency_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
          m.snapshot_ = snap;
          m.error_ = {};
        } else if (status.code != Code::kCancelled) {
          m.error_ = status;  // keep the previous grid visible (gui.md §3.6 UX rule)
        }
      }
      m.notify();
    });
  });
  notify();
}

void BrowserModel::go_to(const std::string& path) {
  const std::string p = path.empty() ? "-" : path;
  if (!history_.empty() && history_[pos_] == p) return refresh();
  if (!history_.empty()) history_.resize(pos_ + 1);
  history_.push_back(p);
  pos_ = history_.size() - 1;
  request(p, false);
}

void BrowserModel::refresh(bool with_values) {
  if (history_.empty()) history_.assign(1, "-"), pos_ = 0;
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
  request(history_[pos_], false);
}

void BrowserModel::forward() {
  if (!can_forward()) return;
  ++pos_;
  request(history_[pos_], false);
}

bool BrowserModel::needs_query(ViewMode mode) const {
  // The newest query's answer replaces the snapshot when it lands, so while it is in flight its fields
  // are what the view will get; otherwise the snapshot's.
  if (latest_pending_) return (fields_for(mode) & ~latest_fields_) != 0;
  return snapshot_ && (fields_for(mode) & ~snapshot_->fields) != 0;
}

void BrowserModel::set_view(const ViewState& v) {
  const bool needs_query = this->needs_query(v.mode);
  view_ = v;
  ++view_gen_;
  if (needs_query) return refresh();
  if (snapshot_) {
    auto s = std::make_shared<BrowserSnapshot>(*snapshot_);
    s->grid = build_grid(s->node(), grid_options());
    snapshot_ = std::move(s);
  }
  notify();
}

void BrowserModel::set_appearance(const GridAppearance& a) {
  appearance_ = a;
  set_view(view_);
}

}  // namespace gs::app
