// TR5 (docs/design/trainer.md §8; docs/design/tr2_tr5.md): toolkit-free app-core model for the iSolver Trainer
// window. Strict app include rules: std headers, gpusolver/api/*.hpp, and app/*.hpp only.
#include "app/trainer_model.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "app/cards.hpp"
#include "app/format.hpp"
#include "app/palette.hpp"
#include "app/pk_cards.hpp"

namespace gs::app {

namespace {

double safe_bb(int64_t bb) { return bb > 0 ? static_cast<double>(bb) : 1.0; }

double finite_or_zero(double v) { return std::isfinite(v) ? v : 0.0; }

std::string strip_trailing_zero_decimal(std::string s) {
  if (s.size() >= 2 && s.substr(s.size() - 2) == ".0") {
    s.resize(s.size() - 2);
  }
  return s;
}

std::string format_compact_num(double v, int decimals = 1) {
  v = finite_or_zero(v);
  std::string s = NumberFormat::fixed(v, decimals);
  if (decimals == 1) s = strip_trailing_zero_decimal(std::move(s));
  return s;
}

std::string format_bb(double chips, int64_t bb) {
  return format_compact_num(chips / safe_bb(bb), 1) + " bb";
}

std::string format_bb_tight(double chips, int64_t bb) {
  return format_compact_num(chips / safe_bb(bb), 1) + "bb";
}

std::string format_signed_fixed(double v, int decimals) {
  v = finite_or_zero(v);
  const double threshold = 0.5 * std::pow(10.0, -decimals);
  if (std::fabs(v) < threshold) {
    return NumberFormat::fixed(0.0, decimals);
  }
  std::string s = NumberFormat::fixed(std::fabs(v), decimals);
  return (v > 0.0 ? "+" : "-") + s;
}

std::string format_signed_bb(double bb_val, int decimals = 1) {
  return format_signed_fixed(bb_val, decimals) + " bb";
}

std::string mode_display_label(api::PracticeMode mode) {
  switch (mode) {
    case api::PracticeMode::kPostflopDrill:
      return "Postflop Drill";
    case api::PracticeMode::kPreflopDrill:
      return "Preflop Drill";
    case api::PracticeMode::kEndToEnd:
      return "End-to-End";
  }
  return "Trainer";
}

std::string street_display_label(int32_t street) {
  switch (street) {
    case 0:
      return "Preflop";
    case 1:
      return "Flop";
    case 2:
      return "Turn";
    default:
      return "River";
  }
}

size_t visible_board_for_street(int32_t street) {
  if (street <= 0) return 0;
  if (street == 1) return 3;
  if (street == 2) return 4;
  return 5;
}

std::string action_color_key(const api::Action& a) {
  switch (ActionPalette::key(a)) {
    case PaletteKey::kFold:
      return "fold";
    case PaletteKey::kCheck:
      return "check";
    case PaletteKey::kCall:
      return "call";
    case PaletteKey::kBetLE25:
      return "bet-le25";
    case PaletteKey::kBetLE50:
      return "bet-le50";
    case PaletteKey::kBetLE80:
      return "bet-le80";
    case PaletteKey::kBetLE125:
      return "bet-le125";
    case PaletteKey::kBetOver:
      return "bet-over";
    case PaletteKey::kAllIn:
      return "allin";
  }
  return "check";
}

std::string format_action_label(const api::Action& a, int64_t bb, int32_t street, int64_t actor_street_commit,
                                int64_t max_street_commit, int64_t actor_stack) {
  switch (a.kind) {
    case api::ActionKind::kFold:
      return "Fold";
    case api::ActionKind::kCheck:
      return "Check";
    case api::ActionKind::kCall: {
      int64_t to_call = 0;
      if (max_street_commit > actor_street_commit) {
        to_call = max_street_commit - actor_street_commit;
        if (actor_stack >= 0) to_call = std::min(to_call, actor_stack);
      }
      if (to_call > 0) return "Call " + format_bb_tight(static_cast<double>(to_call), bb);
      return "Call";
    }
    case api::ActionKind::kBet: {
      std::string out = "Bet " + format_bb_tight(static_cast<double>(a.street_to), bb);
      if (std::isfinite(a.pot_fraction) && a.pot_fraction > 0.0) {
        const long long pct = std::llround(a.pot_fraction * 100.0);
        if (pct > 0) out += " \xC2\xB7 " + std::to_string(pct) + "%";
      }
      return out;
    }
    case api::ActionKind::kRaise: {
      std::string out = "Raise " + format_bb_tight(static_cast<double>(a.street_to), bb);
      if (street == 0 && max_street_commit > 0 && a.street_to > max_street_commit) {
        const double mult = static_cast<double>(a.street_to) / static_cast<double>(max_street_commit);
        if (std::isfinite(mult) && mult >= 1.5) {
          out += " \xC2\xB7 " + format_compact_num(mult, 1) + "x";
          return out;
        }
      }
      if (std::isfinite(a.pot_fraction) && a.pot_fraction > 0.0) {
        const long long pct = std::llround(a.pot_fraction * 100.0);
        if (pct > 0) out += " \xC2\xB7 " + std::to_string(pct) + "%";
      }
      return out;
    }
    case api::ActionKind::kAllIn: {
      if (a.street_to > 0) return "All-in " + format_bb_tight(static_cast<double>(a.street_to), bb);
      return "All-in";
    }
  }
  return a.label.empty() ? a.token : a.label;
}

std::string format_action_verb(const api::Action& a, int64_t bb, int64_t to_call = 0) {
  switch (a.kind) {
    case api::ActionKind::kFold:
      return "folds";
    case api::ActionKind::kCheck:
      return "checks";
    case api::ActionKind::kCall:
      if (to_call > 0) return "calls " + format_bb_tight(static_cast<double>(to_call), bb);
      return "calls";
    case api::ActionKind::kBet:
      return "bets " + format_bb_tight(static_cast<double>(a.street_to), bb);
    case api::ActionKind::kRaise:
      return "raises to " + format_bb_tight(static_cast<double>(a.street_to), bb);
    case api::ActionKind::kAllIn:
      if (a.street_to > 0) return "all-in " + format_bb_tight(static_cast<double>(a.street_to), bb);
      return "all-in";
  }
  return a.label.empty() ? a.token : a.label;
}

std::string combo_face_text(int32_t combo) {
  if (combo < 0 || combo >= kNumCombos) return "";
  const ComboCards cc = combo_table()[static_cast<size_t>(combo)];
  return card_face(cc.hi) + card_face(cc.lo);
}

std::vector<TrainerBoardCard> build_board_slots(const api::I32Vec& board, size_t visible_count) {
  std::vector<TrainerBoardCard> slots(5);
  const size_t n = std::min<size_t>({board.size(), visible_count, size_t(5)});
  for (size_t i = 0; i < n; ++i) {
    const int32_t c = board[i];
    if (c >= 0 && c < kNumCards) {
      slots[i].text = card_face(c);
      slots[i].rank = std::string(1, rank_char(card_rank(c)));
      slots[i].suit = card_suit(c);
      slots[i].present = true;
    }
  }
  return slots;
}

std::string format_board_text(const api::I32Vec& board, size_t visible_count) {
  const size_t n = std::min(board.size(), visible_count);
  std::string out;
  for (size_t i = 0; i < n; ++i) {
    const int32_t c = board[i];
    if (c < 0 || c >= kNumCards) continue;
    if (!out.empty()) out.push_back(' ');
    out += card_face(c);
  }
  return out;
}

void fill_seat_cards(TrainerSeatView& sv, int32_t combo, bool reveal) {
  if (reveal && combo >= 0 && combo < kNumCombos) {
    const ComboCards cc = combo_table()[static_cast<size_t>(combo)];
    sv.card1 = card_face(cc.hi);
    sv.card2 = card_face(cc.lo);
    sv.suit1 = card_suit(cc.hi);
    sv.suit2 = card_suit(cc.lo);
    sv.cards_visible = true;
  } else {
    sv.card1.clear();
    sv.card2.clear();
    sv.suit1 = -1;
    sv.suit2 = -1;
    sv.cards_visible = false;
  }
}

std::string seat_label_for(const api::StringVec& seat_ids, int32_t seat) {
  if (seat >= 0 && static_cast<size_t>(seat) < seat_ids.size() && !seat_ids[static_cast<size_t>(seat)].empty()) {
    return seat_ids[static_cast<size_t>(seat)];
  }
  return "Seat " + std::to_string(seat + 1);
}

TrainerFeedbackView build_feedback_view(const api::PracticeDecision& dec, int64_t bb, const std::string& solution_path,
                                        const std::string& actor_name, int64_t actor_street_commit = 0,
                                        int64_t max_street_commit = 0, int64_t actor_stack = -1) {
  TrainerFeedbackView fb;
  fb.visible = true;
  fb.has_ev_loss = dec.has_ev_loss;
  fb.values_estimated = dec.values_estimated;
  fb.source_label = dec.source_label;
  fb.browser_solution_path = solution_path;
  fb.browser_node_path = dec.path.empty() ? "-" : dec.path;

  const double bb_d = safe_bb(bb);
  if (dec.has_ev_loss) {
    const double ev_loss_bb = finite_or_zero(dec.ev_loss) / bb_d;
    fb.ev_loss_text = (dec.values_estimated ? "~" : "") + NumberFormat::fixed(ev_loss_bb, 2) + " bb";
  }

  const std::string chosen_lbl = format_action_label(dec.chosen_action, bb, dec.street, actor_street_commit,
                                                     max_street_commit, actor_stack);
  const std::string who = actor_name.empty() ? (dec.is_hero ? "Hero" : "Seat " + std::to_string(dec.seat + 1)) : actor_name;
  fb.header = who + " chose " + chosen_lbl;

  fb.probs.reserve(dec.actions.size());
  for (size_t i = 0; i < dec.actions.size(); ++i) {
    TrainerProbEntry e;
    e.label = format_action_label(dec.actions[i], bb, dec.street, actor_street_commit, max_street_commit, actor_stack);
    e.prob = (i < dec.probs.size() && std::isfinite(dec.probs[i])) ? static_cast<double>(dec.probs[i]) : 0.0;
    e.chosen = (static_cast<int32_t>(i) == dec.chosen_index);
    e.color_key = action_color_key(dec.actions[i]);
    if (e.chosen && dec.has_ev_loss) {
      e.has_ev = true;
      e.ev_bb = finite_or_zero(dec.ev_chosen) / bb_d;
    }
    fb.probs.push_back(std::move(e));
  }
  return fb;
}

std::string format_metric_bb100(const api::MetricSummary& m, uint64_t hands) {
  if (hands == 0) return "0.0 bb/100";
  const std::string mean = format_signed_fixed(m.mean_bb100, 1);
  if (hands >= 2 && std::isfinite(m.ci95_bb100) && m.ci95_bb100 > 0.0) {
    return mean + " \xC2\xB1 " + NumberFormat::fixed(m.ci95_bb100, 1) + " bb/100";
  }
  return mean + " bb/100";
}

std::string format_metric_bb100_compact(const api::MetricSummary& m, uint64_t hands) {
  if (hands == 0) return "0.0";
  const std::string mean = format_signed_fixed(m.mean_bb100, 1);
  if (hands >= 2 && std::isfinite(m.ci95_bb100) && m.ci95_bb100 > 0.0) {
    return mean + " \xC2\xB1 " + NumberFormat::fixed(m.ci95_bb100, 1);
  }
  return mean;
}

std::vector<TrainerBreakdownItem> convert_breakdown(const api::BreakdownRowVec& rows) {
  std::vector<TrainerBreakdownItem> out;
  out.reserve(rows.size());
  for (const auto& r : rows) {
    TrainerBreakdownItem item;
    item.key = r.key;
    item.hands = r.hands;
    item.actual_text = format_metric_bb100_compact(r.actual, r.hands);
    item.allin_text = format_metric_bb100_compact(r.allin_adj, r.hands);
    item.aivat_text = format_metric_bb100_compact(r.aivat, r.hands);
    item.ev_loss_text = NumberFormat::fixed(finite_or_zero(r.ev_loss_bb100), 2);
    out.push_back(std::move(item));
  }
  return out;
}

api::PracticeOptions build_practice_options(const TrainerSessionConfig& cfg) {
  api::PracticeOptions opts;
  opts.mode = cfg.mode;
  opts.start_path = cfg.start_path.empty() ? "-" : cfg.start_path;
  opts.rotation = cfg.rotation;
  opts.hero_seat = cfg.hero_seat;
  opts.seed = cfg.seed;
  opts.flop_draw = cfg.flop_draw;
  opts.allow_blueprint_fallback = cfg.allow_blueprint_fallback;
  opts.score_aivat = true;
  opts.score_ev_loss = true;
  return opts;
}

std::string generate_session_id(uint64_t seed) {
  static std::atomic<uint64_t> g_counter{1};
  const auto now = std::chrono::system_clock::now();
  const auto us = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
  const uint64_t seq = g_counter.fetch_add(1, std::memory_order_relaxed);
  char buf[96];
  std::snprintf(buf, sizeof(buf), "tr-%lld-%llu-%08llx", static_cast<long long>(us),
                static_cast<unsigned long long>(seq), static_cast<unsigned long long>(seed & 0xFFFFFFFFull));
  return std::string(buf);
}

std::string utc_now_rfc3339() {
  const auto now = std::chrono::system_clock::now();
  const int64_t secs = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
  int64_t days = secs / 86400;
  int64_t rem = secs % 86400;
  if (rem < 0) {
    rem += 86400;
    --days;
  }
  const int hour = static_cast<int>(rem / 3600);
  const int minute = static_cast<int>((rem % 3600) / 60);
  const int second = static_cast<int>(rem % 60);
  // Proleptic Gregorian civil date from days since 1970-01-01 (Howard Hinnant).
  const int64_t z = days + 719468;
  const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const uint64_t doe = static_cast<uint64_t>(z - era * 146097);
  const uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const int64_t y = static_cast<int64_t>(yoe) + era * 400;
  const uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const uint64_t mp = (5 * doy + 2) / 153;
  const int day = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
  const int month = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
  const int year = static_cast<int>(y + (month <= 2 ? 1 : 0));
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ", year, month, day, hour, minute, second);
  return std::string(buf);
}

api::TrainerSessionMeta build_session_meta(const std::string& session_id, const std::string& created,
                                           const TrainerSessionConfig& cfg, const api::PracticeSessionStats& stats) {
  api::TrainerSessionMeta meta;
  meta.session_id = session_id;
  meta.created = created;
  meta.name = cfg.name.empty() ? mode_display_label(cfg.mode) : cfg.name;
  meta.mode = cfg.mode;
  meta.primary_path = cfg.primary_path;
  meta.postflop_paths = cfg.postflop_paths;
  meta.start_path = cfg.start_path.empty() ? "-" : cfg.start_path;
  meta.rotation = cfg.rotation;
  meta.hero_seat = cfg.hero_seat;
  meta.seed = cfg.seed;
  meta.feedback_mode = (cfg.feedback == TrainerFeedbackMode::kPlay) ? "play" : "practice";
  meta.flop_draw = cfg.flop_draw;
  meta.hands = stats.hands;
  meta.actual_bb = finite_or_zero(stats.actual.total_bb);
  meta.allin_adj_bb = finite_or_zero(stats.allin_adj.total_bb);
  meta.aivat_bb = finite_or_zero(stats.aivat.total_bb);
  meta.ev_loss_bb = finite_or_zero(stats.total_ev_loss_bb);
  return meta;
}

struct HeroActContext {
  int64_t actor_street_commit = 0;
  int64_t max_street_commit = 0;
  int64_t actor_stack = -1;
};

std::mutex& hero_act_context_mutex() {
  static std::mutex mu;
  return mu;
}

std::unordered_map<const TrainerModel*, HeroActContext>& hero_act_contexts() {
  static std::unordered_map<const TrainerModel*, HeroActContext> map;
  return map;
}

void set_hero_act_context(const TrainerModel* model, const HeroActContext& ctx) {
  std::lock_guard<std::mutex> lock(hero_act_context_mutex());
  hero_act_contexts()[model] = ctx;
}

void clear_hero_act_context(const TrainerModel* model) {
  std::lock_guard<std::mutex> lock(hero_act_context_mutex());
  hero_act_contexts().erase(model);
}

HeroActContext get_hero_act_context(const TrainerModel* model) {
  std::lock_guard<std::mutex> lock(hero_act_context_mutex());
  const auto it = hero_act_contexts().find(model);
  if (it != hero_act_contexts().end()) return it->second;
  return HeroActContext{};
}

}  // namespace

TrainerModel::TrainerModel() = default;

TrainerModel::~TrainerModel() {
  clear_hero_act_context(this);
  if (table_) {
    gs_api_practice_release(table_);
    table_ = nullptr;
  }
  if (store_) {
    gs_api_trainer_store_release(store_);
    store_ = nullptr;
  }
}

api::Status TrainerModel::open_store(const std::string& db_path) {
  if (db_path.empty()) {
    return {api::Code::kInvalidArgument, "db_path is empty", ""};
  }
  api::Status st;
  api::TrainerStore* next = api::trainer_store_open(db_path, st);
  if (!st.ok() || !next) {
    return !st.ok() ? st : api::Status{api::Code::kInternal, "failed to open trainer store", db_path};
  }
  if (store_) {
    gs_api_trainer_store_release(store_);
  }
  store_ = next;

  if (!session_id_.empty()) {
    const api::TrainerSessionMeta meta = build_session_meta(session_id_, utc_now_rfc3339(), cfg_, stats_);
    api::Status pst = store_->save_session(meta);
    if (pst.ok()) {
      for (const auto& rec : hands_) {
        pst = store_->append_hand(session_id_, rec);
        if (!pst.ok()) break;
      }
    }
    if (!pst.ok()) {
      session_id_.clear();
      return pst;
    }
  }
  return api::Status{};
}

api::Status TrainerModel::start_session(const TrainerSessionConfig& cfg) {
  if (cfg.primary_path.empty()) {
    return {api::Code::kInvalidArgument, "primary_path is empty", ""};
  }
  const api::PracticeOptions opts = build_practice_options(cfg);
  api::Status st;
  api::PracticeTable* next = api::practice_open_files(cfg.primary_path, cfg.postflop_paths, opts, st);
  if (!st.ok() || !next) {
    return !st.ok() ? st : api::Status{api::Code::kInternal, "failed to open practice table", cfg.primary_path};
  }

  const api::PracticeState first = next->deal();
  if (!first.status.ok()) {
    gs_api_practice_release(next);
    return first.status;
  }

  TrainerSessionConfig next_cfg = cfg;
  if (next_cfg.start_path.empty()) next_cfg.start_path = "-";
  const std::string next_session_id = generate_session_id(next_cfg.seed);
  const api::PracticeSessionStats empty_stats{};

  if (store_) {
    const api::TrainerSessionMeta meta = build_session_meta(next_session_id, utc_now_rfc3339(), next_cfg, empty_stats);
    const api::Status sst = store_->save_session(meta);
    if (!sst.ok()) {
      gs_api_practice_release(next);
      return sst;
    }
  }

  if (table_) {
    gs_api_practice_release(table_);
  }
  table_ = next;
  cfg_ = std::move(next_cfg);
  session_id_ = next_session_id;
  hands_.clear();
  stats_ = empty_stats;
  state_ = api::PracticeState{};
  last_hero_decision_ = api::PracticeDecision{};
  has_last_hero_decision_ = false;
  clear_hero_act_context(this);
  replayer_open_ = false;
  replayer_hand_index_ = 0;
  replayer_step_ = 0;

  sync_after_state(first);
  return api::Status{};
}

api::Status TrainerModel::start_session_with_solutions(const TrainerSessionConfig& cfg, api::Solution* primary,
                                                       const api::SolutionPtrVec& postflop) {
  if (!primary) {
    return {api::Code::kInvalidArgument, "primary solution is null", ""};
  }
  const api::PracticeOptions opts = build_practice_options(cfg);
  api::Status st;
  api::PracticeTable* next = api::practice_open(primary, postflop, opts, st);
  if (!st.ok() || !next) {
    return !st.ok() ? st : api::Status{api::Code::kInternal, "failed to open practice table", ""};
  }

  const api::PracticeState first = next->deal();
  if (!first.status.ok()) {
    gs_api_practice_release(next);
    return first.status;
  }

  TrainerSessionConfig next_cfg = cfg;
  if (next_cfg.start_path.empty()) next_cfg.start_path = "-";
  const std::string next_session_id = generate_session_id(next_cfg.seed);
  const api::PracticeSessionStats empty_stats{};

  if (store_) {
    const api::TrainerSessionMeta meta = build_session_meta(next_session_id, utc_now_rfc3339(), next_cfg, empty_stats);
    const api::Status sst = store_->save_session(meta);
    if (!sst.ok()) {
      gs_api_practice_release(next);
      return sst;
    }
  }

  if (table_) {
    gs_api_practice_release(table_);
  }
  table_ = next;
  cfg_ = std::move(next_cfg);
  session_id_ = next_session_id;
  hands_.clear();
  stats_ = empty_stats;
  state_ = api::PracticeState{};
  last_hero_decision_ = api::PracticeDecision{};
  has_last_hero_decision_ = false;
  clear_hero_act_context(this);
  replayer_open_ = false;
  replayer_hand_index_ = 0;
  replayer_step_ = 0;

  sync_after_state(first);
  return api::Status{};
}

api::Status TrainerModel::next_hand() {
  if (!table_) {
    return {api::Code::kInvalidArgument, "no active practice session", ""};
  }
  if (cfg_.target_hands > 0 && hands_.size() >= static_cast<size_t>(cfg_.target_hands)) {
    return {api::Code::kInvalidArgument, "session target hands reached", ""};
  }
  has_last_hero_decision_ = false;
  last_hero_decision_ = api::PracticeDecision{};
  clear_hero_act_context(this);
  const api::PracticeState st = table_->deal();
  if (!st.status.ok()) {
    return st.status;
  }
  sync_after_state(st);
  return api::Status{};
}

api::Status TrainerModel::hero_act(int32_t action_index) {
  if (!table_) {
    return {api::Code::kInvalidArgument, "no active practice session", ""};
  }
  HeroActContext act_ctx;
  for (int64_t c : state_.street_committed) {
    if (c > act_ctx.max_street_commit) act_ctx.max_street_commit = c;
  }
  if (state_.hero_seat >= 0 && static_cast<size_t>(state_.hero_seat) < state_.street_committed.size()) {
    act_ctx.actor_street_commit = state_.street_committed[static_cast<size_t>(state_.hero_seat)];
  }
  if (state_.hero_seat >= 0 && static_cast<size_t>(state_.hero_seat) < state_.stacks.size()) {
    act_ctx.actor_stack = state_.stacks[static_cast<size_t>(state_.hero_seat)];
  }

  api::PracticeState st = table_->act(action_index);
  if (!st.status.ok()) {
    return st.status;
  }
  last_hero_decision_ = table_->last_decision();
  has_last_hero_decision_ = true;
  set_hero_act_context(this, act_ctx);

  if (!st.hand_over && cfg_.bot_speed_ms <= 0) {
    st = table_->step_to_hero();
    if (!st.status.ok()) {
      sync_after_state(st);
      return st.status;
    }
  }
  sync_after_state(st);
  return api::Status{};
}

int32_t TrainerModel::action_for_key(const std::string& key) const {
  if (!table_ || state_.hand_over || !state_.hero_to_act || state_.legal.empty() || key.size() != 1) {
    return -1;
  }
  const char c = key[0];
  if (c >= '1' && c <= '9') {
    const size_t pos = static_cast<size_t>(c - '1');
    if (pos < state_.legal.size()) return state_.legal[pos].index;
    return -1;
  }

  auto find_kind = [&](api::ActionKind kind) -> int32_t {
    for (const auto& pa : state_.legal) {
      if (pa.action.kind == kind) return pa.index;
    }
    return -1;
  };

  if (c == 'f' || c == 'F') return find_kind(api::ActionKind::kFold);
  if (c == 'k' || c == 'K') return find_kind(api::ActionKind::kCheck);
  if (c == 'c' || c == 'C') {
    const int32_t call_idx = find_kind(api::ActionKind::kCall);
    return call_idx >= 0 ? call_idx : find_kind(api::ActionKind::kCheck);
  }
  return -1;
}

bool TrainerModel::tick_bot() {
  if (!table_ || state_.hand_over || state_.hero_to_act) return false;
  const api::PracticeState st = table_->bot_step();
  if (!st.status.ok()) {
    state_.status = st.status;
    state_.hand_over = true;
    state_.hero_to_act = false;
    return false;
  }
  sync_after_state(st);
  return true;
}

api::Status TrainerModel::finish_bots() {
  if (!table_) {
    return {api::Code::kInvalidArgument, "no active practice session", ""};
  }
  if (state_.hand_over || state_.hero_to_act) {
    return api::Status{};
  }
  const api::PracticeState st = table_->step_to_hero();
  if (!st.status.ok()) {
    return st.status;
  }
  sync_after_state(st);
  return api::Status{};
}

api::Status TrainerModel::open_replayer(uint64_t hand_index) {
  if (find_hand(hand_index) == nullptr) {
    return {api::Code::kNotFound, "hand not found in session", std::to_string(hand_index)};
  }
  replayer_open_ = true;
  replayer_hand_index_ = hand_index;
  replayer_step_ = 0;
  return api::Status{};
}

void TrainerModel::close_replayer() {
  replayer_open_ = false;
  replayer_hand_index_ = 0;
  replayer_step_ = 0;
}

void TrainerModel::replayer_first() {
  if (!replayer_open_) return;
  replayer_step_ = 0;
}

void TrainerModel::replayer_prev() {
  if (!replayer_open_) return;
  if (replayer_step_ > 0) --replayer_step_;
}

void TrainerModel::replayer_next() {
  if (!replayer_open_) return;
  const api::PracticeHandRecord* rec = find_hand(replayer_hand_index_);
  if (!rec || rec->decisions.empty()) {
    replayer_step_ = 0;
    return;
  }
  const int32_t last = static_cast<int32_t>(rec->decisions.size()) - 1;
  if (replayer_step_ < last) ++replayer_step_;
}

void TrainerModel::replayer_last() {
  if (!replayer_open_) return;
  const api::PracticeHandRecord* rec = find_hand(replayer_hand_index_);
  if (!rec || rec->decisions.empty()) {
    replayer_step_ = 0;
    return;
  }
  replayer_step_ = static_cast<int32_t>(rec->decisions.size()) - 1;
}

void TrainerModel::replayer_jump(int32_t step_index) {
  if (!replayer_open_) return;
  const api::PracticeHandRecord* rec = find_hand(replayer_hand_index_);
  if (!rec || rec->decisions.empty()) {
    replayer_step_ = 0;
    return;
  }
  const int32_t last = static_cast<int32_t>(rec->decisions.size()) - 1;
  replayer_step_ = std::clamp<int32_t>(step_index, 0, last);
}

TrainerBrowserTarget TrainerModel::replayer_browser_target() const {
  if (!replayer_open_) return {};
  const api::PracticeHandRecord* rec = find_hand(replayer_hand_index_);
  if (!rec) return {};
  std::string node_path;
  if (!rec->decisions.empty()) {
    const int32_t idx = std::clamp<int32_t>(replayer_step_, 0, static_cast<int32_t>(rec->decisions.size()) - 1);
    node_path = rec->decisions[static_cast<size_t>(idx)].path;
  } else {
    node_path = rec->start_path;
  }
  if (node_path.empty()) node_path = "-";
  return TrainerBrowserTarget{cfg_.primary_path, std::move(node_path)};
}

TrainerBrowserTarget TrainerModel::feedback_browser_target() const {
  if (!has_last_hero_decision_) return {};
  if (cfg_.feedback == TrainerFeedbackMode::kPlay && !state_.hand_over) return {};
  std::string node_path = last_hero_decision_.path.empty() ? "-" : last_hero_decision_.path;
  return TrainerBrowserTarget{cfg_.primary_path, std::move(node_path)};
}

api::TrainerSessionMetaVec TrainerModel::saved_sessions(api::Status& out) const {
  if (!store_) {
    out = {api::Code::kInvalidArgument, "trainer store is not open", ""};
    return {};
  }
  return store_->list_sessions(out);
}

api::Status TrainerModel::load_saved_session(const std::string& session_id) {
  if (!store_) {
    return {api::Code::kInvalidArgument, "trainer store is not open", ""};
  }
  if (session_id.empty()) {
    return {api::Code::kInvalidArgument, "session_id is empty", ""};
  }
  api::Status st;
  const api::TrainerSessionMetaVec all = store_->list_sessions(st);
  if (!st.ok()) return st;

  const api::TrainerSessionMeta* found = nullptr;
  for (const auto& m : all) {
    if (m.session_id == session_id) {
      found = &m;
      break;
    }
  }
  if (!found) {
    return {api::Code::kNotFound, "saved session not found", session_id};
  }

  api::Status hst;
  api::PracticeHandRecordVec loaded = store_->load_hands(session_id, hst);
  if (!hst.ok()) return hst;

  std::sort(loaded.begin(), loaded.end(), [](const api::PracticeHandRecord& a, const api::PracticeHandRecord& b) {
    return a.hand_index < b.hand_index;
  });

  if (table_) {
    gs_api_practice_release(table_);
    table_ = nullptr;
  }

  cfg_ = TrainerSessionConfig{};
  cfg_.name = found->name;
  cfg_.mode = found->mode;
  cfg_.primary_path = found->primary_path;
  cfg_.postflop_paths = found->postflop_paths;
  cfg_.start_path = found->start_path.empty() ? "-" : found->start_path;
  cfg_.rotation = found->rotation;
  cfg_.hero_seat = found->hero_seat;
  cfg_.seed = found->seed;
  cfg_.feedback = (found->feedback_mode == "play") ? TrainerFeedbackMode::kPlay : TrainerFeedbackMode::kPractice;
  cfg_.flop_draw = found->flop_draw;

  session_id_ = found->session_id;
  hands_ = std::move(loaded);
  stats_ = api::practice_aggregate(hands_);
  state_ = api::PracticeState{};
  last_hero_decision_ = api::PracticeDecision{};
  has_last_hero_decision_ = false;
  clear_hero_act_context(this);
  replayer_open_ = false;
  replayer_hand_index_ = 0;
  replayer_step_ = 0;
  return api::Status{};
}

api::Status TrainerModel::delete_saved_session(const std::string& session_id) {
  if (!store_) {
    return {api::Code::kInvalidArgument, "trainer store is not open", ""};
  }
  if (session_id.empty()) {
    return {api::Code::kInvalidArgument, "session_id is empty", ""};
  }
  const api::Status st = store_->delete_session(session_id);
  if (st.ok() && session_id == session_id_) {
    session_id_.clear();
    if (!table_) {
      hands_.clear();
      stats_ = api::PracticeSessionStats{};
      close_replayer();
    }
  }
  return st;
}

api::Status TrainerModel::export_jsonl(const std::string& out_file) const {
  if (out_file.empty()) {
    return {api::Code::kInvalidArgument, "output file path is empty", ""};
  }
  if (hands_.empty() && store_ && !session_id_.empty()) {
    const api::Status st = store_->export_jsonl(session_id_, out_file);
    if (st.ok() || st.code != api::Code::kNotFound) return st;
  }
  std::ofstream ofs(out_file, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    return {api::Code::kIo, "failed to open output file", out_file};
  }
  for (const auto& rec : hands_) {
    ofs << api::practice_record_json(rec) << '\n';
  }
  ofs.flush();
  if (!ofs.good()) {
    return {api::Code::kIo, "failed to write JSONL export", out_file};
  }
  return api::Status{};
}

api::Status TrainerModel::export_hh(const std::string& out_file) const {
  if (out_file.empty()) {
    return {api::Code::kInvalidArgument, "output file path is empty", ""};
  }
  if (hands_.empty() && store_ && !session_id_.empty()) {
    const api::Status st = store_->export_hh(session_id_, out_file);
    if (st.ok() || st.code != api::Code::kNotFound) return st;
  }
  std::ofstream ofs(out_file, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    return {api::Code::kIo, "failed to open output file", out_file};
  }
  for (size_t i = 0; i < hands_.size(); ++i) {
    if (i > 0) ofs << '\n';
    ofs << api::practice_record_text(hands_[i]) << '\n';
  }
  ofs.flush();
  if (!ofs.good()) {
    return {api::Code::kIo, "failed to write hand-history export", out_file};
  }
  return api::Status{};
}

TrainerTableView TrainerModel::table_view() const {
  TrainerTableView v;
  v.active = (table_ != nullptr);
  v.session_name = cfg_.name.empty() ? mode_display_label(cfg_.mode) : cfg_.name;
  v.mode_label = mode_display_label(cfg_.mode);
  v.feedback_label = (cfg_.feedback == TrainerFeedbackMode::kPlay) ? "Play" : "Practice";

  if (!table_) {
    v.board.resize(5);
    v.pot_text = "0 bb";
    v.status_line = "No active session";
    return v;
  }

  v.hand_over = state_.hand_over;
  v.hero_to_act = state_.hero_to_act;
  v.hand_index = state_.hand_index;
  v.source_label = state_.active_source_label;
  v.pot_text = format_bb(static_cast<double>(state_.pot), state_.bb);
  v.board = build_board_slots(state_.board, state_.board.size());

  const api::PracticeHandRecord* finished_rec = state_.hand_over ? find_hand(state_.hand_index) : nullptr;
  const bool showdown_reveal =
      state_.hand_over && finished_rec != nullptr && finished_rec->settlement_kind != "fold";

  int64_t max_street_commit = 0;
  for (int64_t c : state_.street_committed) {
    if (c > max_street_commit) max_street_commit = c;
  }

  const int32_t n_seats = std::max<int32_t>(0, state_.num_seats);
  v.seats.reserve(static_cast<size_t>(n_seats));
  for (int32_t s = 0; s < n_seats; ++s) {
    const size_t idx = static_cast<size_t>(s);
    TrainerSeatView sv;
    sv.seat = s;
    sv.seat_id = seat_label_for(state_.seat_ids, s);
    const int64_t stack = idx < state_.stacks.size() ? state_.stacks[idx] : 0;
    const int64_t bet = idx < state_.street_committed.size() ? state_.street_committed[idx] : 0;
    sv.stack_text = format_bb(static_cast<double>(stack), state_.bb);
    sv.bet_text = bet > 0 ? format_bb(static_cast<double>(bet), state_.bb) : "";
    sv.is_hero = (s == state_.hero_seat);
    sv.is_button = (s == state_.button_seat);
    sv.is_actor = (!state_.hand_over && s == state_.actor);
    sv.folded = (idx < state_.folded.size() && state_.folded[idx] != 0);
    sv.all_in = (idx < state_.all_in.size() && state_.all_in[idx] != 0);

    const int32_t combo = idx < state_.hole_combos.size() ? state_.hole_combos[idx] : -1;
    const bool reveal = sv.is_hero || (showdown_reveal && !sv.folded);
    fill_seat_cards(sv, combo, reveal);
    v.seats.push_back(std::move(sv));
  }

  if (!state_.hand_over && state_.hero_to_act) {
    const int64_t hero_commit =
        (state_.hero_seat >= 0 && static_cast<size_t>(state_.hero_seat) < state_.street_committed.size())
            ? state_.street_committed[static_cast<size_t>(state_.hero_seat)]
            : 0;
    const int64_t hero_stack =
        (state_.hero_seat >= 0 && static_cast<size_t>(state_.hero_seat) < state_.stacks.size())
            ? state_.stacks[static_cast<size_t>(state_.hero_seat)]
            : -1;
    v.actions.reserve(state_.legal.size());
    for (const auto& pa : state_.legal) {
      TrainerActionButton btn;
      btn.index = pa.index;
      btn.label = format_action_label(pa.action, state_.bb, state_.street, hero_commit, max_street_commit, hero_stack);
      btn.color_key = action_color_key(pa.action);
      if (pa.action.kind == api::ActionKind::kFold) {
        btn.shortcut = "F";
      } else if (pa.action.kind == api::ActionKind::kCheck) {
        btn.shortcut = "K";
      } else if (pa.action.kind == api::ActionKind::kCall) {
        btn.shortcut = "C";
      } else if (pa.index >= 0 && pa.index < 9) {
        btn.shortcut = std::to_string(pa.index + 1);
      }
      v.actions.push_back(std::move(btn));
    }
  }

  std::string hand_prefix = "Hand #" + std::to_string(state_.hand_index + 1);
  if (cfg_.target_hands > 0) {
    hand_prefix += " / " + std::to_string(cfg_.target_hands);
  }
  if (state_.hand_over) {
    v.status_line = hand_prefix + " \xC2\xB7 Hand complete";
    if (finished_rec) {
      const double aivat_bb =
          finished_rec->score.has_aivat ? finished_rec->score.aivat_bb : finished_rec->score.actual_bb;
      v.hand_result_line = "Actual " + format_signed_bb(finished_rec->score.actual_bb, 2) + " \xC2\xB7 AIVAT " +
                           format_signed_bb(aivat_bb, 2);
      if (finished_rec->score.has_ev_loss) {
        v.hand_result_line += " \xC2\xB7 EV loss " +
                              NumberFormat::fixed(finite_or_zero(finished_rec->score.total_ev_loss_bb), 2) + " bb";
      }
      if (!finished_rec->settlement_kind.empty()) {
        v.hand_result_line += " (" + finished_rec->settlement_kind + ")";
      }
    }
  } else if (state_.hero_to_act) {
    v.status_line = hand_prefix + " \xC2\xB7 Your turn";
  } else {
    v.status_line = hand_prefix + " \xC2\xB7 Waiting for bots\xE2\x80\xA6";
  }

  const bool show_feedback =
      has_last_hero_decision_ && (cfg_.feedback == TrainerFeedbackMode::kPractice || state_.hand_over);
  if (show_feedback) {
    const HeroActContext act_ctx = get_hero_act_context(this);
    v.feedback = build_feedback_view(last_hero_decision_, state_.bb, cfg_.primary_path, "Hero",
                                     act_ctx.actor_street_commit, act_ctx.max_street_commit, act_ctx.actor_stack);
  }

  return v;
}

TrainerGraphView TrainerModel::build_graph(const api::PracticeHandRecordVec& hands, double view_width,
                                           double view_height) {
  TrainerGraphView g;
  g.view_width = (std::isfinite(view_width) && view_width > 20.0) ? view_width : 360.0;
  g.view_height = (std::isfinite(view_height) && view_height > 20.0) ? view_height : 140.0;

  if (hands.empty()) {
    g.has_data = false;
    g.zero_y = g.view_height * 0.5;
    g.min_label = "0.0 bb";
    g.max_label = "0.0 bb";
    return g;
  }

  const size_t n = hands.size();
  std::vector<double> cum_actual(n + 1, 0.0);
  std::vector<double> cum_allin(n + 1, 0.0);
  std::vector<double> cum_aivat(n + 1, 0.0);

  double min_y = 0.0;
  double max_y = 0.0;
  for (size_t i = 0; i < n; ++i) {
    const auto& sc = hands[i].score;
    const double da = finite_or_zero(sc.actual_bb);
    const double di = std::isfinite(sc.allin_adj_bb) ? sc.allin_adj_bb : da;
    const double dv = (sc.has_aivat && std::isfinite(sc.aivat_bb)) ? sc.aivat_bb : da;
    cum_actual[i + 1] = cum_actual[i] + da;
    cum_allin[i + 1] = cum_allin[i] + di;
    cum_aivat[i + 1] = cum_aivat[i] + dv;
    min_y = std::min({min_y, cum_actual[i + 1], cum_allin[i + 1], cum_aivat[i + 1]});
    max_y = std::max({max_y, cum_actual[i + 1], cum_allin[i + 1], cum_aivat[i + 1]});
  }

  if (max_y - min_y < 1e-6) {
    min_y -= 1.0;
    max_y += 1.0;
  }

  const double pad_x = std::min(4.0, g.view_width * 0.05);
  const double pad_y = std::min(8.0, g.view_height * 0.15);
  const double plot_w = std::max(1.0, g.view_width - 2.0 * pad_x);
  const double plot_h = std::max(1.0, g.view_height - 2.0 * pad_y);
  const double span_y = max_y - min_y;

  auto map_x = [&](size_t i) { return pad_x + (static_cast<double>(i) / static_cast<double>(n)) * plot_w; };
  auto map_y = [&](double y) { return pad_y + ((max_y - y) / span_y) * plot_h; };

  constexpr size_t kMaxPlotPoints = 512;
  std::vector<size_t> sample_indices;
  if (n <= kMaxPlotPoints) {
    sample_indices.resize(n + 1);
    for (size_t i = 0; i <= n; ++i) sample_indices[i] = i;
  } else {
    sample_indices.reserve(kMaxPlotPoints);
    for (size_t k = 0; k < kMaxPlotPoints; ++k) {
      const size_t idx = static_cast<size_t>(
          (static_cast<uint64_t>(k) * static_cast<uint64_t>(n)) / static_cast<uint64_t>(kMaxPlotPoints - 1));
      if (sample_indices.empty() || idx != sample_indices.back()) {
        sample_indices.push_back(idx);
      }
    }
    if (sample_indices.back() != n) sample_indices.push_back(n);
  }

  auto make_svg_path = [&](const std::vector<double>& ys) {
    std::string out;
    out.reserve(sample_indices.size() * 18);
    char buf[64];
    for (size_t j = 0; j < sample_indices.size(); ++j) {
      const size_t idx = sample_indices[j];
      std::snprintf(buf, sizeof(buf), "%s%.2f %.2f", j == 0 ? "M " : " L ", map_x(idx), map_y(ys[idx]));
      out += buf;
    }
    return out;
  };

  g.has_data = true;
  g.actual_path = make_svg_path(cum_actual);
  g.allin_path = make_svg_path(cum_allin);
  g.aivat_path = make_svg_path(cum_aivat);
  g.zero_y = map_y(0.0);
  g.min_label = format_signed_bb(min_y, 1);
  g.max_label = format_signed_bb(max_y, 1);
  return g;
}

TrainerSessionView TrainerModel::session_view() const {
  TrainerSessionView sv;
  sv.hands = stats_.hands;
  sv.actual_summary = format_metric_bb100(stats_.actual, stats_.hands);
  sv.allin_summary = format_metric_bb100(stats_.allin_adj, stats_.hands);
  sv.aivat_summary = format_metric_bb100(stats_.aivat, stats_.hands);

  const double vf =
      (stats_.hands >= 2 && std::isfinite(stats_.aivat_variance_factor) && stats_.aivat_variance_factor > 0.0)
          ? stats_.aivat_variance_factor
          : 1.0;
  sv.variance_text = NumberFormat::fixed(vf, 1) + "x var reduction";
  sv.ev_loss_summary = NumberFormat::fixed(finite_or_zero(stats_.ev_loss_bb100), 1) + " bb/100";
  sv.aivat_estimated = stats_.aivat_estimated;
  sv.graph = build_graph(hands_);
  sv.by_seat = convert_breakdown(stats_.by_seat);
  sv.by_pot_type = convert_breakdown(stats_.by_pot_type);
  sv.by_street = convert_breakdown(stats_.by_street);
  sv.by_source = convert_breakdown(stats_.by_source);

  sv.hand_list.reserve(hands_.size());
  for (auto it = hands_.rbegin(); it != hands_.rend(); ++it) {
    const api::PracticeHandRecord& rec = *it;
    TrainerHandListItem item;
    item.hand_index = rec.hand_index;
    if (rec.hero_seat >= 0 && static_cast<size_t>(rec.hero_seat) < rec.hole_combos.size()) {
      item.hero_cards = combo_face_text(rec.hole_combos[static_cast<size_t>(rec.hero_seat)]);
    }
    item.board_text = format_board_text(rec.board, rec.board.size());
    item.pot_type = rec.pot_type;
    item.actual_text = format_signed_bb(rec.score.actual_bb, 2);
    const double aivat_bb = rec.score.has_aivat ? rec.score.aivat_bb : rec.score.actual_bb;
    item.aivat_text = format_signed_bb(aivat_bb, 2);
    if (rec.score.has_ev_loss) {
      item.ev_loss_text = NumberFormat::fixed(finite_or_zero(rec.score.total_ev_loss_bb), 2) + " bb";
      item.has_mistake = finite_or_zero(rec.score.total_ev_loss_bb) > 0.05;
    } else {
      item.ev_loss_text = "-";
      item.has_mistake = false;
    }
    sv.hand_list.push_back(std::move(item));
  }

  return sv;
}

TrainerReplayerView TrainerModel::replayer_view() const {
  TrainerReplayerView v;
  if (!replayer_open_) return v;
  const api::PracticeHandRecord* rec = find_hand(replayer_hand_index_);
  if (!rec) return v;

  v.active = true;
  v.hand_index = rec->hand_index;
  v.total_steps = static_cast<int32_t>(rec->decisions.size());
  v.current_step = v.total_steps > 0 ? std::clamp<int32_t>(replayer_step_, 0, v.total_steps - 1) : 0;

  v.header = "Hand #" + std::to_string(rec->hand_index + 1);
  if (!rec->pot_type.empty()) v.header += " \xC2\xB7 " + rec->pot_type;
  if (v.total_steps > 0) {
    v.header += " \xC2\xB7 Step " + std::to_string(v.current_step + 1) + "/" + std::to_string(v.total_steps);
  }

  const double aivat_bb = rec->score.has_aivat ? rec->score.aivat_bb : rec->score.actual_bb;
  v.settlement_text = "Settlement: " + (rec->settlement_kind.empty() ? "complete" : rec->settlement_kind) +
                      " \xC2\xB7 Actual " + format_signed_bb(rec->score.actual_bb, 2) + " \xC2\xB7 AIVAT " +
                      format_signed_bb(aivat_bb, 2);
  if (rec->score.has_ev_loss) {
    v.settlement_text +=
        " \xC2\xB7 EV loss " + NumberFormat::fixed(finite_or_zero(rec->score.total_ev_loss_bb), 2) + " bb";
  }

  const size_t vis_cards =
      v.total_steps > 0 ? visible_board_for_street(rec->decisions[static_cast<size_t>(v.current_step)].street)
                        : rec->board.size();
  v.board = build_board_slots(rec->board, vis_cards);
  v.board_text = format_board_text(rec->board, vis_cards);

  const int32_t n_seats = std::max<int32_t>(0, rec->num_seats);
  const bool is_postflop_drill = (rec->mode == api::PracticeMode::kPostflopDrill);
  std::vector<int64_t> init_dead(static_cast<size_t>(n_seats), 0);
  std::vector<int64_t> committed(static_cast<size_t>(n_seats), 0);
  std::vector<int64_t> street_committed(static_cast<size_t>(n_seats), 0);
  std::vector<uint8_t> folded(static_cast<size_t>(n_seats), 0);

  int32_t cur_street = (v.total_steps > 0) ? rec->decisions[0].street : (is_postflop_drill ? 1 : 0);
  for (int32_t s = 0; s < n_seats; ++s) {
    const size_t idx = static_cast<size_t>(s);
    const int64_t ba = idx < rec->blinds_and_antes.size() ? std::max<int64_t>(0, rec->blinds_and_antes[idx]) : 0;
    committed[idx] = ba;
    if (is_postflop_drill) {
      init_dead[idx] = ba;
    }
    if (cur_street == 0) {
      street_committed[idx] = ba;
    }
  }
  for (int32_t i = 0; i < v.current_step && i < v.total_steps; ++i) {
    const auto& d = rec->decisions[static_cast<size_t>(i)];
    if (d.street != cur_street) {
      std::fill(street_committed.begin(), street_committed.end(), int64_t(0));
      cur_street = d.street;
    }
    if (d.seat >= 0 && d.seat < n_seats) {
      const size_t sidx = static_cast<size_t>(d.seat);
      if (d.chosen_action.kind == api::ActionKind::kFold) {
        folded[sidx] = 1;
      }
      if (d.chosen_action.total_commit > committed[sidx]) {
        committed[sidx] = d.chosen_action.total_commit;
      }
      if (d.chosen_action.street_to > street_committed[sidx]) {
        street_committed[sidx] = d.chosen_action.street_to;
      }
    }
  }
  if (v.total_steps > 0) {
    const int32_t view_street = rec->decisions[static_cast<size_t>(v.current_step)].street;
    if (view_street != cur_street) {
      std::fill(street_committed.begin(), street_committed.end(), int64_t(0));
      cur_street = view_street;
    }
  }

  int64_t total_pot = 0;
  for (int64_t c : committed) {
    total_pot += std::max<int64_t>(0, c);
  }
  v.pot_text = format_bb(static_cast<double>(total_pot), rec->bb);

  std::vector<int64_t> seat_stacks(static_cast<size_t>(n_seats), 0);
  v.seats.reserve(static_cast<size_t>(n_seats));
  for (int32_t s = 0; s < n_seats; ++s) {
    const size_t idx = static_cast<size_t>(s);
    TrainerSeatView sv;
    sv.seat = s;
    sv.seat_id = seat_label_for(rec->seat_ids, s);
    const int64_t start_stack = idx < rec->starting_stacks.size() ? rec->starting_stacks[idx] : 0;
    const int64_t spent = std::max<int64_t>(0, committed[idx] - init_dead[idx]);
    const int64_t stack_now = std::max<int64_t>(0, start_stack - spent);
    seat_stacks[idx] = stack_now;
    sv.stack_text = format_bb(static_cast<double>(stack_now), rec->bb);
    sv.bet_text = street_committed[idx] > 0 ? format_bb(static_cast<double>(street_committed[idx]), rec->bb) : "";
    sv.is_hero = (s == rec->hero_seat);
    sv.is_button = (s == n_seats - 1);
    sv.is_actor = (v.total_steps > 0 && rec->decisions[static_cast<size_t>(v.current_step)].seat == s);
    sv.folded = (folded[idx] != 0);
    sv.all_in = (!sv.folded && stack_now <= 0);

    // Replayer is post-hand review: reveal every seat's hole cards.
    const int32_t combo = idx < rec->hole_combos.size() ? rec->hole_combos[idx] : -1;
    fill_seat_cards(sv, combo, /*reveal=*/true);
    v.seats.push_back(std::move(sv));
  }

  const double bb_d = safe_bb(rec->bb);
  std::vector<int64_t> step_committed(static_cast<size_t>(n_seats), 0);
  std::vector<int64_t> step_street_committed(static_cast<size_t>(n_seats), 0);
  int32_t step_street = (v.total_steps > 0) ? rec->decisions[0].street : (is_postflop_drill ? 1 : 0);
  for (int32_t s = 0; s < n_seats; ++s) {
    const size_t idx = static_cast<size_t>(s);
    const int64_t ba = idx < rec->blinds_and_antes.size() ? std::max<int64_t>(0, rec->blinds_and_antes[idx]) : 0;
    step_committed[idx] = ba;
    if (step_street == 0) step_street_committed[idx] = ba;
  }

  v.steps.reserve(rec->decisions.size());
  for (size_t i = 0; i < rec->decisions.size(); ++i) {
    const auto& d = rec->decisions[i];
    if (d.street != step_street) {
      std::fill(step_street_committed.begin(), step_street_committed.end(), int64_t(0));
      step_street = d.street;
    }
    int64_t step_to_call = 0;
    if (d.seat >= 0 && d.seat < n_seats) {
      const size_t sidx = static_cast<size_t>(d.seat);
      int64_t max_sc = 0;
      for (int64_t c : step_street_committed) {
        if (c > max_sc) max_sc = c;
      }
      if (max_sc > step_street_committed[sidx]) {
        const int64_t start_stack = sidx < rec->starting_stacks.size() ? rec->starting_stacks[sidx] : 0;
        const int64_t spent = std::max<int64_t>(0, step_committed[sidx] - init_dead[sidx]);
        const int64_t rem_stack = std::max<int64_t>(0, start_stack - spent);
        step_to_call = std::min(max_sc - step_street_committed[sidx], rem_stack);
      }
    }

    TrainerReplayerStep step;
    step.step_index = static_cast<int32_t>(i);
    step.source_label = d.source_label;
    step.node_path = d.path.empty() ? "-" : d.path;
    step.is_hero = d.is_hero;
    step.has_ev_loss = d.has_ev_loss;
    if (d.has_ev_loss) {
      step.ev_loss_text = NumberFormat::fixed(finite_or_zero(d.ev_loss) / bb_d, 2) + " bb";
    }
    const std::string actor = seat_label_for(rec->seat_ids, d.seat);
    step.summary = street_display_label(d.street) + ": " + actor + " " +
                   format_action_verb(d.chosen_action, rec->bb, step_to_call);
    if (!d.source_label.empty()) step.summary += " (" + d.source_label + ")";
    v.steps.push_back(std::move(step));

    if (d.seat >= 0 && d.seat < n_seats) {
      const size_t sidx = static_cast<size_t>(d.seat);
      if (d.chosen_action.total_commit > step_committed[sidx]) {
        step_committed[sidx] = d.chosen_action.total_commit;
      }
      if (d.chosen_action.street_to > step_street_committed[sidx]) {
        step_street_committed[sidx] = d.chosen_action.street_to;
      }
    }
  }

  v.browser_solution_path = cfg_.primary_path;
  if (v.total_steps > 0) {
    const auto& d = rec->decisions[static_cast<size_t>(v.current_step)];
    v.browser_node_path = d.path.empty() ? "-" : d.path;
    const std::string actor = d.is_hero ? "Hero" : seat_label_for(rec->seat_ids, d.seat);
    int64_t max_sc = 0;
    for (int64_t c : street_committed) {
      if (c > max_sc) max_sc = c;
    }
    const int64_t actor_sc =
        (d.seat >= 0 && d.seat < n_seats) ? street_committed[static_cast<size_t>(d.seat)] : 0;
    const int64_t actor_stack =
        (d.seat >= 0 && d.seat < n_seats) ? seat_stacks[static_cast<size_t>(d.seat)] : -1;
    v.decision_detail = build_feedback_view(d, rec->bb, cfg_.primary_path, actor, actor_sc, max_sc, actor_stack);
  } else {
    v.browser_node_path = rec->start_path.empty() ? "-" : rec->start_path;
  }

  return v;
}

void TrainerModel::finish_active_hand() {
  if (!table_ || !state_.hand_over) return;
  if (find_hand(state_.hand_index) != nullptr) return;

  const api::PracticeHandRecord rec = table_->record();
  if (!rec.status.ok()) return;

  hands_.push_back(rec);
  stats_ = table_->stats();
  if (store_ && !session_id_.empty()) {
    (void)store_->append_hand(session_id_, rec);
  }
}

void TrainerModel::sync_after_state(const api::PracticeState& st) {
  state_ = st;
  if (state_.hand_over) {
    finish_active_hand();
  }
}

const api::PracticeHandRecord* TrainerModel::find_hand(uint64_t hand_index) const {
  for (auto it = hands_.rbegin(); it != hands_.rend(); ++it) {
    if (it->hand_index == hand_index) return &(*it);
  }
  return nullptr;
}

}  // namespace gs::app
