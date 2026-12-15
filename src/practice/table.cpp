// TR1 (docs/design/trainer.md §2, §4, §5, §7.1): practice table state machine over strategy sources.
#include "practice/table.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <numeric>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "gpusolver/combos.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/mccfr/philox.hpp"
#include "gpusolver/showdown.hpp"
#include "spot/spot_key.hpp"

namespace gs::practice {

namespace {

int count_live_seats(uint32_t folded_mask, int num_seats) {
  int live = 0;
  for (int s = 0; s < num_seats; ++s) {
    if ((folded_mask & (1u << s)) == 0) ++live;
  }
  return live;
}

// Natural flop multiplicity weight under S_4 (24 suit permutations): 4, 12, or 24.
int flop_orbit_weight(const std::array<Card, 3>& flop) {
  std::array<uint8_t, 4> perm{0, 1, 2, 3};
  std::array<CardMask, 24> masks{};
  int count = 0;
  do {
    CardMask m = 0;
    for (int i = 0; i < 3; ++i) {
      m |= card_bit(permute_suit(flop[size_t(i)], perm));
    }
    masks[size_t(count++)] = m;
  } while (std::next_permutation(perm.begin(), perm.end()));
  std::sort(masks.begin(), masks.begin() + count);
  return int(std::unique(masks.begin(), masks.begin() + count) - masks.begin());
}

// Parses any D<cards> steps from `path` on top of `initial_board`.
std::vector<Card> board_from_path(const std::vector<Card>& initial_board, const std::string& path) {
  std::vector<Card> out = initial_board;
  if (path.empty() || path == "-") return out;
  size_t pos = 0;
  while (pos < path.size()) {
    const size_t slash = path.find('/', pos);
    const std::string step = path.substr(pos, slash == std::string::npos ? std::string::npos : slash - pos);
    if (step.size() >= 3 && step[0] == 'D') {
      if (auto parsed = parse_cards(std::string_view(step).substr(1))) {
        for (Card c : *parsed) {
          if (std::find(out.begin(), out.end(), c) == out.end()) out.push_back(c);
        }
      }
    }
    if (slash == std::string::npos) break;
    pos = slash + 1;
  }
  return out;
}

// True iff every seat has identical positive weight on all combos not blocked by `board_mask`.
bool all_seats_uniform_full(const std::vector<std::vector<float>>& seat_weights, CardMask board_mask) {
  if (seat_weights.empty()) return true;
  for (const auto& w : seat_weights) {
    if (w.size() != size_t(kNumCombos)) return false;
    float ref = -1.0f;
    for (int c = 0; c < kNumCombos; ++c) {
      if ((combo_mask(c) & board_mask) != 0) continue;
      const float v = w[size_t(c)];
      if (!(v > 0.0f)) return false;
      if (ref < 0.0f) {
        ref = v;
      } else if (std::abs(v - ref) > 1e-5f * std::max(1.0f, ref)) {
        return false;
      }
    }
    if (!(ref > 0.0f)) return false;
  }
  return true;
}

std::vector<float> normalize_probs(const std::vector<float>& raw, size_t num_actions) {
  std::vector<float> out(num_actions, 0.0f);
  if (num_actions == 0) return out;
  double sum = 0.0;
  const size_t n = std::min(num_actions, raw.size());
  for (size_t i = 0; i < n; ++i) {
    if (raw[i] > 0.0f && std::isfinite(raw[i])) {
      out[i] = raw[i];
      sum += double(raw[i]);
    }
  }
  if (sum > 0.0) {
    const double inv = 1.0 / sum;
    for (size_t i = 0; i < num_actions; ++i) out[i] = float(double(out[i]) * inv);
  } else {
    const float u = 1.0f / float(num_actions);
    for (size_t i = 0; i < num_actions; ++i) out[i] = u;
  }
  return out;
}

int sample_from_probs(const std::vector<float>& probs, mccfr::RngStream& rng) {
  if (probs.size() <= 1) return 0;
  double sum = 0.0;
  for (float p : probs) {
    if (p > 0.0f && std::isfinite(p)) sum += double(p);
  }
  if (!(sum > 0.0)) return int(rng.below(uint32_t(probs.size())));
  const double target = rng.uniform() * sum;
  double acc = 0.0;
  int last_pos = 0;
  for (size_t i = 0; i < probs.size(); ++i) {
    if (probs[i] > 0.0f && std::isfinite(probs[i])) {
      last_pos = int(i);
      acc += double(probs[i]);
      if (target < acc) return int(i);
    }
  }
  return last_pos;
}

std::string format_deal_step(std::span<const Card> cards) {
  std::vector<Card> sorted(cards.begin(), cards.end());
  std::sort(sorted.begin(), sorted.end(), std::greater<Card>());
  std::string s = "D";
  s.reserve(1 + sorted.size() * 2);
  for (Card c : sorted) s += card_string(c);
  return s;
}

std::string append_step(const std::string& path, const std::string& step) {
  if (path.empty() || path == "-") return step;
  return path + "/" + step;
}

// Finds a 4-suit permutation mapping `dealt_flop` (table suits) onto `target_flop` (matched source suits).
// Prefers the exact stabilizer-consistent map via spot_key canonicalization when available.
bool find_flop_suit_map(const std::array<Card, 3>& dealt_flop, const std::vector<Card>& target_flop,
                        const std::string& proj_spot_json, const std::string& target_spot_json,
                        std::array<uint8_t, 4>& out_map) {
  if (target_flop.size() != 3) return false;
  const CardMask target_mask = mask_of(target_flop);

  auto matches_flop = [&](const std::array<uint8_t, 4>& perm) -> bool {
    CardMask m = 0;
    for (int i = 0; i < 3; ++i) m |= card_bit(permute_suit(dealt_flop[size_t(i)], perm));
    return m == target_mask;
  };

  if (!proj_spot_json.empty() && !target_spot_json.empty()) {
    const spot::SpotKeyResult k1 = spot::spot_key(proj_spot_json);
    const spot::SpotKeyResult k2 = spot::spot_key(target_spot_json);
    if (k1.status.ok() && k2.status.ok()) {
      std::array<uint8_t, 4> inv2{};
      for (uint8_t s = 0; s < 4; ++s) inv2[k2.suit_perm[s]] = s;
      std::array<uint8_t, 4> cand{};
      for (uint8_t s = 0; s < 4; ++s) cand[s] = inv2[k1.suit_perm[s]];
      if (matches_flop(cand)) {
        out_map = cand;
        return true;
      }
    }
  }

  std::array<uint8_t, 4> perm{0, 1, 2, 3};
  do {
    if (matches_flop(perm)) {
      out_map = perm;
      return true;
    }
  } while (std::next_permutation(perm.begin(), perm.end()));
  return false;
}

bool is_sampled_source_kind(api::SourceKind k) {
  return k == api::SourceKind::kPreflop || k == api::SourceKind::kBlueprintPostflop ||
         k == api::SourceKind::kAbstractMw3;
}

std::string extract_spot_tree_json(const std::string& spot_json) {
  if (spot_json.empty()) return {};
  const nlohmann::json doc = nlohmann::json::parse(spot_json, nullptr, false);
  if (!doc.is_object()) return {};
  const nlohmann::json* spot = &doc;
  if (doc.value("schema", "") == "gs.spotdoc/2" && doc.contains("spot") && doc["spot"].is_object()) {
    spot = &doc["spot"];
  }
  if (!spot->contains("tree") || !(*spot)["tree"].is_object()) return {};
  return (*spot)["tree"].dump();
}

}  // namespace

api::Status Table::init(std::shared_ptr<Source> primary, std::vector<std::shared_ptr<Source>> postflop_sources,
                        const api::PracticeOptions& opts) {
  if (!primary) {
    return {api::Code::kInvalidArgument, "primary source is null", ""};
  }
  const int n_seats = primary->num_seats();
  if (n_seats < 2 || n_seats > 10) {
    return {api::Code::kInvalidArgument, "source num_seats must be in [2, 10]", ""};
  }
  if (opts.hero_seat < 0 || opts.hero_seat >= n_seats) {
    return {api::Code::kInvalidArgument, "hero_seat out of range", ""};
  }

  opts_ = opts;
  if (opts_.start_path.empty()) opts_.start_path = "-";
  primary_ = std::move(primary);
  postflop_list_.clear();
  postflop_by_key_.clear();
  candidate_postflop_trees_.clear();
  flop_dealers_.clear();
  has_hole_baseline_ = false;
  root_ev_cache_.clear();
  expected_root_ev_cache_.clear();

  has_active_hand_ = false;
  next_hand_index_ = 0;
  current_hand_index_ = 0;
  current_hand_seed_ = 0;
  bot_step_counter_ = 0;
  current_hero_seat_ = opts_.hero_seat;
  active_source_.reset();
  in_projected_postflop_ = false;
  suit_map_ = {0, 1, 2, 3};
  for (int i = 0; i < 10; ++i) {
    source_to_table_[size_t(i)] = i;
    table_to_source_[size_t(i)] = i;
  }
  pre_root_committed_.fill(0);
  pre_root_dead_.fill(0);
  active_path_.clear();
  combined_path_.clear();
  current_node_ = SourceNode{};
  visible_board_cards_ = 0;
  hand_over_ = false;
  went_allin_before_river_ = false;
  allin_board_cards_ = 0;
  pot_type_ = "unopened";
  cached_state_ = api::PracticeState{};
  last_decision_ = api::PracticeDecision{};
  decisions_.clear();
  last_record_ = api::PracticeHandRecord{};
  scoring_in_ = HandScoringInput{};
  accumulator_.reset();

  std::string err;

  if (opts_.mode == api::PracticeMode::kPostflopDrill) {
    if (primary_->initial_street() < 1) {
      return {api::Code::kInvalidArgument, "postflop drill requires a postflop-rooted primary solution", ""};
    }

    postflop_list_.push_back(primary_);
    postflop_by_key_[primary_->spot_key()] = primary_;
    for (const auto& s : postflop_sources) {
      if (!s || s.get() == primary_.get()) continue;
      const std::string skey = s->spot_key();
      if (postflop_by_key_.find(skey) != postflop_by_key_.end()) continue;
      if (s->num_seats() != n_seats) {
        return {api::Code::kInvalidArgument, "postflop source seat count does not match primary", ""};
      }
      if (s->initial_street() != primary_->initial_street()) {
        return {api::Code::kInvalidArgument, "postflop source initial street does not match primary", ""};
      }
      postflop_list_.push_back(s);
      postflop_by_key_[skey] = s;
    }

    if (postflop_list_.size() == 1) {
      const SourceNode start_node = primary_->inspect(opts_.start_path);
      if (!start_node.status.ok()) return start_node.status;

      const std::vector<Card> start_board = board_from_path(primary_->initial_board(), opts_.start_path);
      std::vector<std::vector<float>> weights(static_cast<size_t>(n_seats));
      for (int s = 0; s < n_seats; ++s) {
        weights[size_t(s)] = primary_->seat_reach_at(opts_.start_path, s);
      }
      const bool full = all_seats_uniform_full(weights, mask_of(start_board));
      if (!dealer_.init(n_seats, full ? std::vector<std::vector<float>>{} : weights, start_board, {}, opts_.flop_draw,
                        err)) {
        return {api::Code::kInvalidArgument, err, ""};
      }

      if (primary_->has_exact_root_ev()) {
        std::vector<std::vector<double>> evs(static_cast<size_t>(n_seats));
        std::vector<double> exp_evs(size_t(n_seats), 0.0);
        bool ok = true;
        for (int s = 0; s < n_seats; ++s) {
          evs[size_t(s)] = primary_->root_ev_by_combo(opts_.start_path, s);
          const std::vector<double> marg = dealer_.seat_marginal_probs(s);
          if (evs[size_t(s)].size() != size_t(kNumCombos) || marg.size() != size_t(kNumCombos)) {
            ok = false;
            break;
          }
          double e = 0.0;
          for (int c = 0; c < kNumCombos; ++c) e += marg[size_t(c)] * evs[size_t(s)][size_t(c)];
          exp_evs[size_t(s)] = e;
        }
        if (ok) {
          root_ev_cache_ = std::move(evs);
          expected_root_ev_cache_ = std::move(exp_evs);
          has_hole_baseline_ = true;
        }
      }
    } else {
      // Multi-flop postflop drill: draw flop with S_4 natural orbit weights (or uniform), then deal
      // from that flop solution's own root reaches.
      std::vector<FlopEntry> flops;
      flops.reserve(postflop_list_.size());
      flop_dealers_.resize(postflop_list_.size());

      for (size_t i = 0; i < postflop_list_.size(); ++i) {
        const auto& src = postflop_list_[i];
        const std::vector<Card> b = src->initial_board();
        if (b.size() != 3) {
          return {api::Code::kInvalidArgument, "multi-flop drill requires 3-card flop solutions", ""};
        }
        const SourceNode rn = src->inspect("-");
        if (!rn.status.ok()) return rn.status;

        FlopEntry fe;
        fe.flop = {b[0], b[1], b[2]};
        fe.weight = double(flop_orbit_weight(fe.flop));
        flops.push_back(fe);

        std::vector<std::vector<float>> weights(static_cast<size_t>(n_seats));
        for (int s = 0; s < n_seats; ++s) {
          weights[size_t(s)] = src->seat_reach_at("-", s);
        }
        const bool full = all_seats_uniform_full(weights, mask_of(b));
        if (!flop_dealers_[i].init(n_seats, full ? std::vector<std::vector<float>>{} : weights, b, {}, opts_.flop_draw,
                                   err)) {
          return {api::Code::kInvalidArgument, err, ""};
        }
      }

      if (!dealer_.init(n_seats, {}, {}, flops, opts_.flop_draw, err)) {
        return {api::Code::kInvalidArgument, err, ""};
      }
    }
  } else {
    // kPreflopDrill or kEndToEnd: preflop-rooted primary solution.
    if (primary_->initial_street() != 0) {
      return {api::Code::kInvalidArgument, "preflop drill / end-to-end requires a preflop-rooted primary solution", ""};
    }

    const SourceNode start_node = primary_->inspect(opts_.start_path);
    if (!start_node.status.ok()) return start_node.status;

    if (opts_.mode == api::PracticeMode::kEndToEnd) {
      const std::string primary_key = primary_->spot_key();
      for (const auto& s : postflop_sources) {
        if (!s || s.get() == primary_.get()) continue;
        if (s->initial_street() == 1 && s->initial_board().size() == 3) {
          const std::string skey = s->spot_key();
          if (skey == primary_key || postflop_by_key_.find(skey) != postflop_by_key_.end()) continue;
          postflop_list_.push_back(s);
          postflop_by_key_[skey] = s;
          const std::string tree_str = extract_spot_tree_json(s->spot_json());
          if (!tree_str.empty()) {
            const std::pair<int, std::string> entry{s->num_seats(), tree_str};
            if (std::find(candidate_postflop_trees_.begin(), candidate_postflop_trees_.end(), entry) ==
                candidate_postflop_trees_.end()) {
              candidate_postflop_trees_.push_back(entry);
            }
          }
        }
      }
    }

    const std::vector<Card> start_board = board_from_path(primary_->initial_board(), opts_.start_path);
    std::vector<std::vector<float>> weights(static_cast<size_t>(n_seats));
    for (int s = 0; s < n_seats; ++s) {
      weights[size_t(s)] = primary_->seat_reach_at(opts_.start_path, s);
    }
    const bool full = all_seats_uniform_full(weights, mask_of(start_board));
    if (!dealer_.init(n_seats, full ? std::vector<std::vector<float>>{} : weights, start_board, {}, opts_.flop_draw,
                      err)) {
      return {api::Code::kInvalidArgument, err, ""};
    }

    if (primary_->has_exact_root_ev()) {
      std::vector<std::vector<double>> evs(static_cast<size_t>(n_seats));
      std::vector<double> exp_evs(size_t(n_seats), 0.0);
      bool ok = true;
      for (int s = 0; s < n_seats; ++s) {
        evs[size_t(s)] = primary_->root_ev_by_combo(opts_.start_path, s);
        const std::vector<double> marg = dealer_.seat_marginal_probs(s);
        if (evs[size_t(s)].size() != size_t(kNumCombos) || marg.size() != size_t(kNumCombos)) {
          ok = false;
          break;
        }
        double e = 0.0;
        for (int c = 0; c < kNumCombos; ++c) e += marg[size_t(c)] * evs[size_t(s)][size_t(c)];
        exp_evs[size_t(s)] = e;
      }
      if (ok) {
        root_ev_cache_ = std::move(evs);
        expected_root_ev_cache_ = std::move(exp_evs);
        has_hole_baseline_ = true;
      }
    }
  }

  return api::Status{};
}

api::PracticeState Table::deal() {
  if (!primary_) {
    api::PracticeState s;
    s.status = {api::Code::kInvalidArgument, "table not initialized", ""};
    return s;
  }
  // Derive a deterministic per-hand seed from (session_seed, hand_index) so deal_seed(record.seed)
  // replays the exact same cards, flop draw, and bot actions.
  mccfr::RngStream seed_rng(opts_.seed, next_hand_index_, 0, mccfr::RngPurpose::kTraversal);
  const uint64_t hand_seed = uint64_t(seed_rng.next_u32()) | (uint64_t(seed_rng.next_u32()) << 32);
  start_hand(hand_seed, /*advance_index=*/true);
  return cached_state_;
}

api::PracticeState Table::deal_seed(uint64_t hand_seed) {
  if (!primary_) {
    api::PracticeState s;
    s.status = {api::Code::kInvalidArgument, "table not initialized", ""};
    return s;
  }
  start_hand(hand_seed, /*advance_index=*/false);
  return cached_state_;
}

void Table::start_hand(uint64_t hand_seed, bool advance_index) {
  const int n_seats = primary_->num_seats();
  if (advance_index) {
    current_hand_index_ = next_hand_index_++;
    if (opts_.rotation == api::SeatRotation::kRotating) {
      current_hero_seat_ = (opts_.hero_seat + int(current_hand_index_ % uint64_t(n_seats))) % n_seats;
    } else {
      current_hero_seat_ = opts_.hero_seat;
    }
  } else {
    current_hand_index_ = next_hand_index_;
  }

  has_active_hand_ = true;
  current_hand_seed_ = hand_seed;
  bot_step_counter_ = 0;
  in_projected_postflop_ = false;
  suit_map_ = {0, 1, 2, 3};
  for (int i = 0; i < 10; ++i) {
    source_to_table_[size_t(i)] = i;
    table_to_source_[size_t(i)] = i;
  }
  pre_root_committed_.fill(0);
  pre_root_dead_.fill(0);
  hand_over_ = false;
  went_allin_before_river_ = false;
  allin_board_cards_ = 0;
  decisions_.clear();
  last_decision_ = api::PracticeDecision{};
  last_record_ = api::PracticeHandRecord{};

  if (opts_.mode == api::PracticeMode::kPostflopDrill && postflop_list_.size() > 1) {
    const DealResult flop_draw = dealer_.deal_with_seed(hand_seed);
    int fi = flop_draw.flop_index;
    if (fi < 0 || fi >= int(postflop_list_.size())) fi = 0;
    active_source_ = postflop_list_[size_t(fi)];
    current_deal_ = flop_dealers_[size_t(fi)].deal_with_seed(hand_seed ^ 0x9E3779B97F4A7C15ull);
    current_deal_.flop_index = fi;
    active_path_ = "-";
  } else {
    active_source_ = primary_;
    current_deal_ = dealer_.deal_with_seed(hand_seed);
    active_path_ = opts_.start_path;
  }

  combined_path_ = active_path_;
  current_node_ = active_source_->inspect(active_path_);
  if (!current_node_.status.ok()) {
    hand_over_ = true;
    cached_state_ = api::PracticeState{};
    cached_state_.status = current_node_.status;
    return;
  }

  visible_board_cards_ = current_deal_.initial_board_cards;
  pot_type_ = current_node_.pot_type.empty() ? "unopened" : current_node_.pot_type;

  const Source* meta_source = (in_projected_postflop_ || !active_source_) ? primary_.get() : active_source_.get();
  scoring_in_ = HandScoringInput{};
  scoring_in_.num_seats = n_seats;
  scoring_in_.hero_seat = current_hero_seat_;
  scoring_in_.bb = meta_source->bb();
  scoring_in_.odd_chip_unit = meta_source->odd_chip_unit();
  scoring_in_.rake = meta_source->rake();
  scoring_in_.hole_combos = current_deal_.combos;
  scoring_in_.board5 = current_deal_.board;
  scoring_in_.realized_board_cards = visible_board_cards_;
  scoring_in_.saw_flop = (visible_board_cards_ >= 3);
  scoring_in_.players_saw_flop = (visible_board_cards_ >= 3) ? count_live_seats(current_node_.folded_mask, n_seats) : 0;
  scoring_in_.aivat_estimated = is_sampled_source_kind(active_source_->kind());
  scoring_in_.aivat_samples = opts_.aivat_samples;
  scoring_in_.scoring_seed = hand_seed ^ 0xA0761D6478BD642Full;

  if (has_hole_baseline_ && size_t(current_hero_seat_) < root_ev_cache_.size()) {
    scoring_in_.has_hole_baseline = true;
    scoring_in_.hero_hole_ev_chips =
        root_ev_cache_[size_t(current_hero_seat_)][current_deal_.combos[size_t(current_hero_seat_)]];
    scoring_in_.expected_hole_ev_chips = expected_root_ev_cache_[size_t(current_hero_seat_)];
  }

  rebuild_state_view();
  step_to_hero();
}

api::PracticeState Table::state() const {
  if (!has_active_hand_) {
    api::PracticeState s;
    s.status = {api::Code::kInvalidArgument, "no active hand", ""};
    return s;
  }
  return cached_state_;
}

api::PracticeState Table::act(int32_t action_index) {
  if (!has_active_hand_ || hand_over_ || !cached_state_.hero_to_act) {
    api::PracticeState err_state = cached_state_;
    err_state.status = {api::Code::kInvalidArgument, "hero is not to act", combined_path_};
    return err_state;
  }
  if (action_index < 0 || size_t(action_index) >= current_node_.actions.size()) {
    api::PracticeState err_state = cached_state_;
    err_state.status = {api::Code::kInvalidArgument, "action index out of range", combined_path_};
    return err_state;
  }
  apply_decision(action_index, /*is_hero=*/true);
  rebuild_state_view();
  return cached_state_;
}

api::PracticeState Table::bot_step() {
  if (!has_active_hand_) {
    api::PracticeState s;
    s.status = {api::Code::kInvalidArgument, "no active hand", ""};
    return s;
  }
  if (hand_over_ || cached_state_.hero_to_act) {
    return cached_state_;
  }
  advance_one_step();
  rebuild_state_view();
  return cached_state_;
}

api::PracticeState Table::step_to_hero() {
  if (!has_active_hand_) {
    api::PracticeState s;
    s.status = {api::Code::kInvalidArgument, "no active hand", ""};
    return s;
  }
  constexpr int kMaxSteps = 1024;
  int steps = 0;
  while (!hand_over_ && !cached_state_.hero_to_act) {
    if (++steps > kMaxSteps) {
      hand_over_ = true;
      cached_state_.hand_over = true;
      cached_state_.status = {api::Code::kInternal, "step_to_hero exceeded step limit", combined_path_};
      break;
    }
    advance_one_step();
    rebuild_state_view();
  }
  return cached_state_;
}

void Table::advance_one_step() {
  if (hand_over_) return;

  if (current_node_.kind == api::NodeKind::kChance) {
    handle_chance_node();
    return;
  }
  if (current_node_.kind == api::NodeKind::kTerminalFold) {
    settle_hand("fold");
    return;
  }
  if (current_node_.kind == api::NodeKind::kTerminalShowdown) {
    settle_hand("showdown");
    return;
  }

  if (current_node_.kind == api::NodeKind::kDecision) {
    const int tbl_actor = source_to_table_seat(current_node_.actor);
    if (tbl_actor == current_hero_seat_) return;
    if (tbl_actor < 0 || tbl_actor >= primary_->num_seats() || current_node_.actions.empty()) {
      hand_over_ = true;
      cached_state_.status = {api::Code::kInternal, "invalid bot actor at decision node", combined_path_};
      return;
    }

    const uint16_t src_combo = map_combo_to_source(current_deal_.combos[size_t(tbl_actor)]);
    const SourceRow row = active_source_->query_row(active_path_, src_combo, /*want_values=*/false);
    const std::vector<float> probs = normalize_probs(row.probs, current_node_.actions.size());
    mccfr::RngStream rng(current_hand_seed_, ++bot_step_counter_, uint32_t(tbl_actor), mccfr::RngPurpose::kTraversal);
    const int32_t chosen = int32_t(sample_from_probs(probs, rng));
    apply_decision(chosen, /*is_hero=*/false, &row);
  }
}

void Table::apply_decision(int32_t action_index, bool is_hero, const SourceRow* prefetched_row) {
  const int src_seat = current_node_.actor;
  const int tbl_seat = source_to_table_seat(src_seat);
  const int n_seats = primary_->num_seats();
  const uint16_t tbl_combo = current_deal_.combos[size_t(tbl_seat)];
  const uint16_t src_combo = map_combo_to_source(tbl_combo);

  const bool want_values = is_hero && opts_.score_ev_loss;
  SourceRow queried_row;
  const SourceRow* row_ptr = prefetched_row;
  if (!row_ptr || (want_values && !row_ptr->has_action_ev)) {
    queried_row = active_source_->query_row(active_path_, src_combo, want_values);
    row_ptr = &queried_row;
  }
  const SourceRow& row = *row_ptr;
  const std::vector<float> probs = normalize_probs(row.probs, current_node_.actions.size());

  const auto [skind, slabel] = active_source_->node_source_info(current_node_);
  if (is_sampled_source_kind(skind)) scoring_in_.aivat_estimated = true;

  api::PracticeDecision dec;
  dec.street = current_node_.street;
  dec.seat = tbl_seat;
  dec.is_hero = is_hero;
  dec.path = combined_path_;
  dec.source_kind = skind;
  dec.source_label = slabel;
  dec.chosen_index = action_index;
  dec.actions = current_node_.actions;
  int64_t pre_commit = 0;
  if (in_projected_postflop_) {
    pre_commit = pre_root_committed_[size_t(tbl_seat)] + pre_root_dead_[size_t(tbl_seat)];
  } else if (active_source_->initial_street() >= 1) {
    pre_commit = current_node_.dead[size_t(tbl_seat)];
  }
  for (api::Action& a : dec.actions) {
    a.seat = tbl_seat;
    if (pre_commit > 0) a.total_commit += pre_commit;
  }
  dec.chosen_action = dec.actions[size_t(action_index)];
  dec.probs = probs;
  dec.values_estimated = row.values_estimated;

  if (want_values && row.status.ok() && (row.present || skind == api::SourceKind::kExactHu) && row.has_action_ev &&
      size_t(action_index) < row.action_ev.size()) {
    double ev_strat = 0.0;
    if (row.has_ev) {
      ev_strat = row.ev;
    } else {
      for (size_t a = 0; a < probs.size() && a < row.action_ev.size(); ++a) {
        if (probs[a] > 0.0f) {
          ev_strat += double(probs[a]) * row.action_ev[a];
        }
      }
    }
    const double ev_chosen = row.action_ev[size_t(action_index)];
    const bool has_act_se = size_t(action_index) < row.action_ev_se.size();
    const double chosen_se = has_act_se ? row.action_ev_se[size_t(action_index)] : row.ev_se;
    const bool se_provided = row.values_estimated || !row.action_ev_se.empty() || !std::isfinite(row.ev_se);
    const bool se_ok = !se_provided || (std::isfinite(row.ev_se) && std::isfinite(chosen_se));
    if (std::isfinite(ev_strat) && std::isfinite(ev_chosen) && se_ok) {
      dec.ev_strategy = ev_strat;
      dec.ev_chosen = ev_chosen;
      dec.ev_loss = ev_strat - ev_chosen;
      dec.ev_se = std::isfinite(chosen_se) ? chosen_se : 0.0;
      dec.has_ev_loss = true;
    }
  }

  last_decision_ = dec;
  decisions_.push_back(dec);

  if (is_hero) {
    scoring_in_.hero_decisions.push_back(dec);
  } else {
    uint32_t tbl_folded = 0;
    if (in_projected_postflop_) {
      for (int ts = 0; ts < n_seats; ++ts) {
        const int ss = table_to_source_seat(ts);
        if (ss < 0 || ((current_node_.folded_mask & (1u << ss)) != 0)) tbl_folded |= (1u << ts);
      }
    } else {
      tbl_folded = current_node_.folded_mask;
    }

    BotDecisionEvent bev;
    bev.street = current_node_.street;
    bev.table_seat = tbl_seat;
    bev.source_seat = src_seat;
    bev.path = active_path_;
    bev.board.assign(current_deal_.board.begin(), current_deal_.board.begin() + visible_board_cards_);
    bev.folded_mask = tbl_folded;
    bev.chosen_index = action_index;
    bev.probs = probs;
    bev.child_paths = current_node_.child_paths;
    bev.source = active_source_;
    bev.source_to_table_seat = source_to_table_;
    bev.source_seats = active_source_->num_seats();
    bev.pre_root_committed = pre_root_committed_;
    bev.dead = in_projected_postflop_ ? pre_root_dead_ : current_node_.dead;
    bev.is_projected_postflop = in_projected_postflop_;
    bev.suit_map = suit_map_;
    scoring_in_.bot_events.push_back(std::move(bev));
  }

  // Advance to chosen child.
  const std::string step_tok = current_node_.actions[size_t(action_index)].token;
  active_path_ = current_node_.child_paths[size_t(action_index)];
  combined_path_ = append_step(combined_path_, step_tok);
  current_node_ = active_source_->inspect(active_path_);
  if (!current_node_.status.ok()) {
    hand_over_ = true;
    cached_state_.status = current_node_.status;
    return;
  }

  if (!in_projected_postflop_ && !current_node_.pot_type.empty()) {
    pot_type_ = current_node_.pot_type;
  }

  // Detect all-in before river once betting for this street / hand has closed (non-decision, non-fold).
  if (!went_allin_before_river_ && current_node_.kind != api::NodeKind::kDecision &&
      current_node_.kind != api::NodeKind::kTerminalFold && visible_board_cards_ < 5) {
    int live_cnt = 0;
    int with_chips = 0;
    const int src_n = active_source_->num_seats();
    for (int ss = 0; ss < src_n; ++ss) {
      if ((current_node_.folded_mask & (1u << ss)) != 0) continue;
      ++live_cnt;
      if (current_node_.stacks[size_t(ss)] > 0) ++with_chips;
    }
    if (live_cnt >= 2 && with_chips <= 1) {
      went_allin_before_river_ = true;
      allin_board_cards_ = visible_board_cards_;
    }
  }

  if (current_node_.kind == api::NodeKind::kTerminalFold) {
    settle_hand("fold");
  } else if (current_node_.kind == api::NodeKind::kTerminalShowdown) {
    if (visible_board_cards_ < 5) {
      const int live_cnt = count_live_seats(current_node_.folded_mask, active_source_->num_seats());
      if (!went_allin_before_river_ && live_cnt >= 2) {
        went_allin_before_river_ = true;
        allin_board_cards_ = visible_board_cards_;
      }
      if (!scoring_in_.saw_flop) {
        scoring_in_.saw_flop = true;
        scoring_in_.players_saw_flop = live_cnt;
      }
      visible_board_cards_ = 5;
      scoring_in_.realized_board_cards = 5;
    }
    settle_hand("showdown");
  }
}

void Table::handle_chance_node() {
  if (current_node_.is_flop_root) {
    handle_flop_root_transition();
    return;
  }

  // Turn or river chance node.
  if (visible_board_cards_ >= 5) {
    settle_hand("showdown");
    return;
  }

  const int n_seats = primary_->num_seats();
  const Card table_card = current_deal_.board[size_t(visible_board_cards_)];
  const Card src_card = map_card_to_source(table_card);

  // Build table-level committed & folded mask before the deal.
  uint32_t tbl_folded = 0;
  std::array<int64_t, 10> tbl_committed{};
  if (in_projected_postflop_) {
    tbl_committed = pre_root_committed_;
    const SourceNode proj_root = active_source_->inspect("-");
    for (int ts = 0; ts < n_seats; ++ts) {
      const int ss = table_to_source_seat(ts);
      if (ss < 0) {
        tbl_folded |= (1u << ts);
      } else {
        if ((current_node_.folded_mask & (1u << ss)) != 0) tbl_folded |= (1u << ts);
        const int64_t post_delta = current_node_.committed[size_t(ss)] - proj_root.committed[size_t(ss)];
        tbl_committed[size_t(ts)] = pre_root_committed_[size_t(ts)] + post_delta;
      }
    }
  } else {
    tbl_folded = current_node_.folded_mask;
    tbl_committed = current_node_.committed;
  }

  ChanceEvent ce;
  ce.street_before = current_node_.street;
  ce.path_before = active_path_;
  ce.board_before.assign(current_deal_.board.begin(), current_deal_.board.begin() + visible_board_cards_);
  ce.dealt = {table_card};
  ce.folded_mask = tbl_folded;
  ce.committed = tbl_committed;
  ce.dead = in_projected_postflop_ ? pre_root_dead_ : current_node_.dead;
  ce.source = active_source_;
  ce.source_to_table_seat = source_to_table_;
  ce.source_seats = active_source_->num_seats();
  ce.pre_root_committed = pre_root_committed_;
  ce.is_projected_postflop = in_projected_postflop_;
  ce.suit_map = suit_map_;
  scoring_in_.chance_events.push_back(std::move(ce));

  const std::array<Card, 1> src_arr{src_card};
  active_path_ = active_source_->chance_child_path(active_path_, src_arr);
  combined_path_ = append_step(combined_path_, "D" + card_string(table_card));
  ++visible_board_cards_;
  scoring_in_.realized_board_cards = visible_board_cards_;

  current_node_ = active_source_->inspect(active_path_);
  if (!current_node_.status.ok()) {
    hand_over_ = true;
    cached_state_.status = current_node_.status;
    return;
  }

  if (!went_allin_before_river_ && current_node_.kind != api::NodeKind::kDecision &&
      current_node_.kind != api::NodeKind::kTerminalFold && visible_board_cards_ < 5) {
    int live_cnt = 0;
    int with_chips = 0;
    const int src_n = active_source_->num_seats();
    for (int ss = 0; ss < src_n; ++ss) {
      if ((current_node_.folded_mask & (1u << ss)) != 0) continue;
      ++live_cnt;
      if (current_node_.stacks[size_t(ss)] > 0) ++with_chips;
    }
    if (live_cnt >= 2 && with_chips <= 1) {
      went_allin_before_river_ = true;
      allin_board_cards_ = visible_board_cards_;
    }
  }

  if (current_node_.kind == api::NodeKind::kTerminalFold) {
    settle_hand("fold");
  } else if (current_node_.kind == api::NodeKind::kTerminalShowdown) {
    if (visible_board_cards_ < 5) {
      const int live_cnt = count_live_seats(current_node_.folded_mask, active_source_->num_seats());
      if (!went_allin_before_river_ && live_cnt >= 2) {
        went_allin_before_river_ = true;
        allin_board_cards_ = visible_board_cards_;
      }
      visible_board_cards_ = 5;
      scoring_in_.realized_board_cards = 5;
    }
    settle_hand("showdown");
  }
}

void Table::handle_flop_root_transition() {
  const int n_seats = primary_->num_seats();
  const int live_cnt = count_live_seats(current_node_.folded_mask, n_seats);
  if (live_cnt >= 3) {
    pot_type_ = "multiway";
  } else if (!current_node_.pot_type.empty()) {
    pot_type_ = current_node_.pot_type;
  }

  scoring_in_.saw_flop = true;
  scoring_in_.players_saw_flop = live_cnt;

  if (opts_.mode == api::PracticeMode::kPreflopDrill) {
    if (primary_->kind() == api::SourceKind::kBlueprintPostflop && current_node_.has_postflop_child) {
      settle_hand("blueprint_leaf");
    } else {
      settle_hand("equity");
    }
    return;
  }

  // kEndToEnd: try exact / 3-way postflop override via projection -> blueprint fallback -> equity settlement.
  const std::array<Card, 3> flop3{current_deal_.board[0], current_deal_.board[1], current_deal_.board[2]};
  const std::string flop_step = format_deal_step(flop3);

  ChanceEvent ce;
  ce.street_before = 0;
  ce.path_before = active_path_;
  ce.board_before = {};
  ce.dealt = {flop3[0], flop3[1], flop3[2]};
  ce.folded_mask = current_node_.folded_mask;
  ce.committed = current_node_.committed;
  ce.dead = current_node_.dead;
  ce.source = primary_;
  ce.source_to_table_seat = source_to_table_;
  ce.source_seats = n_seats;
  ce.pre_root_committed = pre_root_committed_;
  ce.is_projected_postflop = false;
  ce.suit_map = {0, 1, 2, 3};

  // Only push the preflop->flop ChanceEvent when entering postflop does NOT depend on the realized flop
  // (blueprint fallback covers all flops, or all 1755 canonical flops are attached). With a partial flop
  // subset and no blueprint fallback, pushing only on matched flops would introduce conditional AIVAT bias.
  const bool push_flop_chance_event =
      (opts_.allow_blueprint_fallback && current_node_.has_postflop_child) ||
      (postflop_by_key_.size() >= 1755);

  // 1. Try projected postflop source match (2-way or 3-way).
  if ((live_cnt == 2 || live_cnt == 3) && !postflop_by_key_.empty() && primary_->supports_projection()) {
    const std::string proj_query_path = primary_->chance_child_path(active_path_, flop3);
    api::Projection proj;
    std::shared_ptr<Source> matched;

    auto try_match = [&](const std::string& tree_json) -> bool {
      api::Projection cand = primary_->project_flop_root(proj_query_path, tree_json);
      if (!cand.status.ok()) return false;
      auto it = postflop_by_key_.find(cand.spot_key);
      if (it == postflop_by_key_.end()) return false;
      proj = std::move(cand);
      matched = it->second;
      return true;
    };

    bool found = false;
    if (current_node_.has_postflop_child) {
      found = try_match("");
    }
    if (!found) {
      for (const auto& [cand_seats, tree_str] : candidate_postflop_trees_) {
        if (cand_seats != live_cnt) continue;
        if (try_match(tree_str)) {
          found = true;
          break;
        }
      }
    }

    if (found && matched) {
      std::array<uint8_t, 4> smap{0, 1, 2, 3};
      if (find_flop_suit_map(flop3, matched->initial_board(), proj.spot_json, matched->spot_json(), smap)) {
        const SourceNode next_node = matched->inspect("-");
        if (next_node.status.ok()) {
          suit_map_ = smap;
          source_to_table_.fill(-1);
          table_to_source_.fill(-1);
          const int m_seats = matched->num_seats();
          if (int(proj.seats.size()) == m_seats) {
            for (int ss = 0; ss < m_seats; ++ss) {
              const int ts = proj.seats[size_t(ss)];
              source_to_table_[size_t(ss)] = ts;
              if (ts >= 0 && ts < 10) table_to_source_[size_t(ts)] = ss;
            }
          } else {
            int ss = 0;
            for (int ts = 0; ts < n_seats && ss < m_seats; ++ts) {
              if ((current_node_.folded_mask & (1u << ts)) == 0) {
                source_to_table_[size_t(ss)] = ts;
                table_to_source_[size_t(ts)] = ss;
                ++ss;
              }
            }
          }

          pre_root_committed_ = current_node_.committed;
          pre_root_dead_ = current_node_.dead;
          active_source_ = std::move(matched);
          in_projected_postflop_ = true;
          active_path_ = "-";
          combined_path_ = append_step(combined_path_, flop_step);
          visible_board_cards_ = 3;
          scoring_in_.realized_board_cards = 3;
          if (is_sampled_source_kind(active_source_->kind())) scoring_in_.aivat_estimated = true;
          if (push_flop_chance_event) scoring_in_.chance_events.push_back(std::move(ce));
          current_node_ = next_node;

          if (current_node_.kind == api::NodeKind::kTerminalFold) {
            settle_hand("fold");
          } else if (current_node_.kind == api::NodeKind::kTerminalShowdown) {
            const int live_now = count_live_seats(current_node_.folded_mask, active_source_->num_seats());
            if (!went_allin_before_river_ && live_now >= 2) {
              went_allin_before_river_ = true;
              allin_board_cards_ = visible_board_cards_;
            }
            visible_board_cards_ = 5;
            scoring_in_.realized_board_cards = 5;
            settle_hand("showdown");
          }
          return;
        }
      }
    }
  }

  // 2. Blueprint postflop fallback.
  if (opts_.allow_blueprint_fallback && current_node_.has_postflop_child) {
    const std::string next_path = primary_->chance_child_path(active_path_, flop3);
    const SourceNode next_node = primary_->inspect(next_path);
    if (next_node.status.ok()) {
      active_path_ = next_path;
      combined_path_ = next_path;
      visible_board_cards_ = 3;
      scoring_in_.realized_board_cards = 3;
      scoring_in_.aivat_estimated = true;
      if (push_flop_chance_event) scoring_in_.chance_events.push_back(std::move(ce));
      current_node_ = next_node;

      if (current_node_.kind == api::NodeKind::kTerminalFold) {
        settle_hand("fold");
      } else if (current_node_.kind == api::NodeKind::kTerminalShowdown) {
        const int live_now = count_live_seats(current_node_.folded_mask, active_source_->num_seats());
        if (!went_allin_before_river_ && live_now >= 2) {
          went_allin_before_river_ = true;
          allin_board_cards_ = visible_board_cards_;
        }
        visible_board_cards_ = 5;
        scoring_in_.realized_board_cards = 5;
        settle_hand("showdown");
      }
      return;
    }
  }

  // 3. No postflop source available: settle at exact equity.
  settle_hand("equity");
}

void Table::settle_hand(const std::string& kind) {
  const int n_seats = primary_->num_seats();

  // Reconstruct table-level committed, dead, and folded mask.
  uint32_t tbl_folded = 0;
  std::array<int64_t, 10> tbl_committed{};
  std::array<int64_t, 10> tbl_dead{};
  if (in_projected_postflop_) {
    tbl_committed = pre_root_committed_;
    tbl_dead = pre_root_dead_;
    const SourceNode proj_root = active_source_->inspect("-");
    for (int ts = 0; ts < n_seats; ++ts) {
      const int ss = table_to_source_seat(ts);
      if (ss < 0) {
        tbl_folded |= (1u << ts);
      } else {
        if ((current_node_.folded_mask & (1u << ss)) != 0) tbl_folded |= (1u << ts);
        const int64_t post_delta = current_node_.committed[size_t(ss)] - proj_root.committed[size_t(ss)];
        tbl_committed[size_t(ts)] = pre_root_committed_[size_t(ts)] + post_delta;
      }
    }
  } else {
    tbl_folded = current_node_.folded_mask;
    tbl_committed = current_node_.committed;
    tbl_dead = current_node_.dead;
  }

  std::string final_kind = kind;
  std::vector<double> net_chips(size_t(n_seats), 0.0);
  double rake_paid = 0.0;

  const Source* meta_source = (in_projected_postflop_ || !active_source_) ? primary_.get() : active_source_.get();
  const RakeRule rake = meta_source->rake();
  const int64_t odd_unit = meta_source->odd_chip_unit();
  scoring_in_.bb = meta_source->bb();
  scoring_in_.odd_chip_unit = odd_unit;
  scoring_in_.rake = rake;

  if (final_kind == "blueprint_leaf") {
    std::array<double, 10> leaf_net{};
    double leaf_se = 0.0;
    const bool ok = primary_->evaluate_blueprint_leaf(
        active_path_, std::span<const uint16_t>(current_deal_.combos.data(), size_t(n_seats)), current_deal_.board,
        tbl_folded, current_hand_seed_ ^ 0x517CC1B727220A95ull, leaf_net, leaf_se);
    if (ok) {
      visible_board_cards_ = 5;
      scoring_in_.realized_board_cards = 5;
      scoring_in_.aivat_estimated = true;
      double net_sum = 0.0;
      for (int s = 0; s < n_seats; ++s) {
        net_chips[size_t(s)] = leaf_net[size_t(s)];
        net_sum += leaf_net[size_t(s)];
      }
      rake_paid = std::max(0.0, -net_sum);
    } else {
      final_kind = "equity";
    }
  }

  if (final_kind == "equity") {
    const int live_cnt = count_live_seats(tbl_folded, n_seats);
    PotInput pi;
    pi.num_seats = n_seats;
    pi.committed = tbl_committed;
    pi.dead = tbl_dead;
    pi.folded = tbl_folded;
    pi.saw_flop = true;
    pi.players_saw_flop = live_cnt;
    pi.odd_chip_unit = odd_unit;

    const Pots pots = build_pots(pi);
    const double cap = rake.cap_for(n_seats, live_cnt);
    rake_paid =
        (rake.raked() && (pi.saw_flop || !rake.no_flop_no_drop)) ? std::min(rake.rate * double(pots.total), cap) : 0.0;

    const std::span<const Card> board_span(current_deal_.board.data(), size_t(visible_board_cards_));
    const std::array<double, 10> exp_net =
        compute_exact_expected_net(n_seats, current_deal_.combos, board_span, pi, rake);
    for (int s = 0; s < n_seats; ++s) {
      net_chips[size_t(s)] = exp_net[size_t(s)];
    }
  } else if (final_kind == "fold" || final_kind == "showdown") {
    PotInput pi;
    pi.num_seats = n_seats;
    pi.committed = tbl_committed;
    pi.dead = tbl_dead;
    pi.folded = tbl_folded;
    pi.saw_flop = (final_kind == "showdown") ? true : scoring_in_.saw_flop;
    const int live_cnt = count_live_seats(tbl_folded, n_seats);
    pi.players_saw_flop = pi.saw_flop ? std::max(live_cnt, scoring_in_.players_saw_flop) : 0;
    scoring_in_.saw_flop = pi.saw_flop;
    scoring_in_.players_saw_flop = pi.players_saw_flop;
    pi.odd_chip_unit = odd_unit;

    std::array<HandRank, kMaxSeats> ranks{};
    if (final_kind == "showdown") {
      visible_board_cards_ = 5;
      scoring_in_.realized_board_cards = 5;
      const BoardEval eval(std::span<const Card>(current_deal_.board.data(), 5));
      for (int s = 0; s < n_seats; ++s) {
        if ((tbl_folded & (1u << s)) == 0) {
          ranks[size_t(s)] = eval.rank_or_none(combo_hole(current_deal_.combos[size_t(s)]));
        }
      }
    }

    const Settlement st = settle_pots(pi, std::span<const HandRank>(ranks.data(), size_t(n_seats)), rake);
    for (int s = 0; s < n_seats; ++s) net_chips[size_t(s)] = st.net[size_t(s)];
    rake_paid = st.rake;
  }

  hand_over_ = true;

  scoring_in_.final_folded_mask = tbl_folded;
  scoring_in_.final_committed = tbl_committed;
  scoring_in_.final_dead = tbl_dead;
  scoring_in_.went_allin_before_river = went_allin_before_river_;
  scoring_in_.allin_board_cards = allin_board_cards_;
  scoring_in_.actual_hero_chips = net_chips[size_t(current_hero_seat_)];

  const api::PracticeHandScore score = score_hand(scoring_in_, opts_.score_aivat);

  last_record_ = api::PracticeHandRecord{};
  last_record_.status = api::Status{};
  last_record_.hand_index = current_hand_index_;
  last_record_.seed = current_hand_seed_;
  last_record_.mode = opts_.mode;
  last_record_.start_path = opts_.start_path;
  last_record_.num_seats = n_seats;
  last_record_.hero_seat = current_hero_seat_;
  last_record_.seat_ids = meta_source->seat_ids();
  const auto ss = meta_source->starting_stacks();
  const auto ba = meta_source->blinds_and_antes();
  last_record_.starting_stacks.assign(ss.begin(), ss.begin() + n_seats);
  last_record_.blinds_and_antes.assign(ba.begin(), ba.begin() + n_seats);
  last_record_.bb = meta_source->bb();
  last_record_.rake_paid = rake_paid;
  last_record_.hole_combos.assign(current_deal_.combos.begin(), current_deal_.combos.begin() + n_seats);
  last_record_.board.reserve(size_t(visible_board_cards_));
  for (int i = 0; i < visible_board_cards_; ++i) {
    last_record_.board.push_back(int32_t(current_deal_.board[size_t(i)]));
  }
  last_record_.decisions = decisions_;
  last_record_.settlement_kind = final_kind;
  last_record_.pot_type = pot_type_;
  last_record_.net_chips = std::move(net_chips);
  last_record_.score = score;

  accumulator_.add(last_record_);
  rebuild_state_view();
}

void Table::rebuild_state_view() {
  if (!primary_ || !active_source_) return;

  const int n_seats = primary_->num_seats();
  const Source* meta_source = (in_projected_postflop_ || !active_source_) ? primary_.get() : active_source_.get();
  api::PracticeState st;
  st.status = current_node_.status;
  st.hand_index = current_hand_index_;
  st.hand_seed = current_hand_seed_;
  st.num_seats = n_seats;
  st.hero_seat = current_hero_seat_;
  st.button_seat = n_seats - 1;
  st.seat_ids = meta_source->seat_ids();
  st.stacks.assign(size_t(n_seats), 0);
  st.committed.assign(size_t(n_seats), 0);
  st.street_committed.assign(size_t(n_seats), 0);
  st.dead.assign(size_t(n_seats), 0);
  st.folded.assign(size_t(n_seats), 0);
  st.all_in.assign(size_t(n_seats), 0);
  st.pot = current_node_.pot;
  st.bb = meta_source->bb();

  if (in_projected_postflop_) {
    const SourceNode proj_root = active_source_->inspect("-");
    const auto start_stacks = meta_source->starting_stacks();
    for (int ts = 0; ts < n_seats; ++ts) {
      const int ss = table_to_source_seat(ts);
      st.dead[size_t(ts)] = pre_root_dead_[size_t(ts)];
      if (ss < 0) {
        st.folded[size_t(ts)] = 1;
        st.committed[size_t(ts)] = pre_root_committed_[size_t(ts)];
        st.street_committed[size_t(ts)] = 0;
        st.stacks[size_t(ts)] =
            std::max<int64_t>(0, start_stacks[size_t(ts)] - pre_root_committed_[size_t(ts)] - pre_root_dead_[size_t(ts)]);
        st.all_in[size_t(ts)] = 0;
      } else {
        const bool is_f = (current_node_.folded_mask & (1u << ss)) != 0;
        const int64_t post_delta = current_node_.committed[size_t(ss)] - proj_root.committed[size_t(ss)];
        st.folded[size_t(ts)] = is_f ? 1 : 0;
        st.committed[size_t(ts)] = pre_root_committed_[size_t(ts)] + post_delta;
        st.street_committed[size_t(ts)] = current_node_.street_committed[size_t(ss)];
        st.stacks[size_t(ts)] = current_node_.stacks[size_t(ss)];
        st.all_in[size_t(ts)] = (!is_f && st.stacks[size_t(ts)] <= 0) ? 1 : 0;
      }
    }
  } else {
    for (int s = 0; s < n_seats; ++s) {
      const bool is_f = (current_node_.folded_mask & (1u << s)) != 0;
      st.stacks[size_t(s)] = current_node_.stacks[size_t(s)];
      st.committed[size_t(s)] = current_node_.committed[size_t(s)];
      st.street_committed[size_t(s)] = current_node_.street_committed[size_t(s)];
      st.dead[size_t(s)] = current_node_.dead[size_t(s)];
      st.folded[size_t(s)] = is_f ? 1 : 0;
      st.all_in[size_t(s)] = (!is_f && st.stacks[size_t(s)] <= 0) ? 1 : 0;
    }
  }

  st.board.reserve(size_t(visible_board_cards_));
  for (int i = 0; i < visible_board_cards_; ++i) {
    st.board.push_back(int32_t(current_deal_.board[size_t(i)]));
  }
  st.hole_combos.reserve(size_t(n_seats));
  for (int s = 0; s < n_seats; ++s) {
    st.hole_combos.push_back(int32_t(current_deal_.combos[size_t(s)]));
  }

  st.street = (visible_board_cards_ >= 5) ? 3 : current_node_.street;
  st.hand_over = hand_over_;
  if (!hand_over_ && current_node_.kind == api::NodeKind::kDecision) {
    st.actor = source_to_table_seat(current_node_.actor);
    st.hero_to_act = (st.actor == current_hero_seat_);
    st.legal.reserve(current_node_.actions.size());
    for (size_t i = 0; i < current_node_.actions.size(); ++i) {
      api::PracticeAction pa;
      pa.index = int32_t(i);
      pa.action = current_node_.actions[i];
      pa.action.seat = st.actor;
      pa.step = pa.action.token;
      st.legal.push_back(std::move(pa));
    }
  } else {
    st.actor = -1;
    st.hero_to_act = false;
  }

  st.path = combined_path_;
  if (hand_over_ && last_record_.settlement_kind == "equity") {
    st.active_source = api::SourceKind::kEquitySettlement;
    st.active_source_label = "settled at equity";
  } else {
    const auto [sk, sl] = active_source_->node_source_info(current_node_);
    st.active_source = sk;
    st.active_source_label = sl;
  }

  cached_state_ = std::move(st);
}

api::PracticeDecision Table::last_decision() const {
  return last_decision_;
}

api::HandRow Table::hero_row(bool want_values) const {
  api::HandRow hr;
  if (!has_active_hand_ || hand_over_ || !cached_state_.hero_to_act || !active_source_) {
    hr.status = {api::Code::kInvalidArgument, "hero is not to act", combined_path_};
    return hr;
  }

  const uint16_t tbl_combo = current_deal_.combos[size_t(current_hero_seat_)];
  const uint16_t src_combo = map_combo_to_source(tbl_combo);
  const SourceRow row = active_source_->query_row(active_path_, src_combo, want_values);

  hr.status = row.status;
  hr.path = combined_path_;
  hr.combo = int32_t(tbl_combo);
  hr.actor = current_hero_seat_;
  hr.present = row.present;
  hr.actions = current_node_.actions;
  for (api::Action& a : hr.actions) a.seat = current_hero_seat_;
  hr.probs = row.probs;
  hr.ev = float(row.ev);
  hr.ev_se = float(row.ev_se);
  hr.has_ev = row.has_ev;
  hr.has_action_ev = row.has_action_ev;
  hr.values_estimated = row.values_estimated;

  if (!row.action_ev.empty()) {
    hr.action_ev.resize(row.action_ev.size());
    for (size_t i = 0; i < row.action_ev.size(); ++i) hr.action_ev[i] = float(row.action_ev[i]);
  }
  if (!row.action_ev_se.empty()) {
    hr.action_ev_se.resize(row.action_ev_se.size());
    for (size_t i = 0; i < row.action_ev_se.size(); ++i) hr.action_ev_se[i] = float(row.action_ev_se[i]);
  }
  return hr;
}

api::PracticeHandRecord Table::record() const {
  if (!has_active_hand_ || !hand_over_) {
    api::PracticeHandRecord r;
    r.status = {api::Code::kInvalidArgument, "hand is not over", combined_path_};
    return r;
  }
  return last_record_;
}

api::PracticeSessionStats Table::stats() const {
  return accumulator_.summarize();
}

api::Status Table::reset_stats() {
  accumulator_.reset();
  return api::Status{};
}

uint16_t Table::map_combo_to_source(uint16_t table_combo) const {
  return uint16_t(combo_index(permute_suit(combo_hole(table_combo), suit_map_)));
}

Card Table::map_card_to_source(Card table_card) const {
  return permute_suit(table_card, suit_map_);
}

int Table::table_to_source_seat(int table_seat) const {
  if (table_seat < 0 || table_seat >= 10) return -1;
  return table_to_source_[size_t(table_seat)];
}

int Table::source_to_table_seat(int source_seat) const {
  if (source_seat < 0 || source_seat >= 10) return -1;
  return source_to_table_[size_t(source_seat)];
}

}  // namespace gs::practice
