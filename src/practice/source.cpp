// TR1 (docs/design/trainer.md §4, §7.1): unified strategy & value source implementation over SolveBackend.
#include "practice/source.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "gpusolver/combos.hpp"
#include "gpusolver/hand_eval.hpp"
#include "gpusolver/mccfr/philox.hpp"
#include "gpusolver/mccfr/rules.hpp"
#include "gpusolver/showdown.hpp"
#include "spot/spot.hpp"
#include "spot/spot_key.hpp"

namespace gs::practice {

namespace {

using nlohmann::json;

std::string normalize_path(const std::string& p) {
  return p.empty() ? std::string("-") : p;
}

int sample_action(const std::vector<float>& probs, int num_actions, mccfr::RngStream& rng) {
  if (num_actions <= 1) return 0;
  double sum = 0.0;
  const int n = std::min<int>(num_actions, int(probs.size()));
  for (int i = 0; i < n; ++i) {
    if (probs[size_t(i)] > 0.0f && std::isfinite(probs[size_t(i)])) {
      sum += double(probs[size_t(i)]);
    }
  }
  if (!(sum > 0.0)) {
    return int(rng.below(uint32_t(num_actions)));
  }
  const double target = rng.uniform() * sum;
  double acc = 0.0;
  int last_pos = 0;
  for (int i = 0; i < n; ++i) {
    const double p = (probs[size_t(i)] > 0.0f && std::isfinite(probs[size_t(i)])) ? double(probs[size_t(i)]) : 0.0;
    if (p > 0.0) {
      last_pos = i;
      acc += p;
      if (target < acc) return i;
    }
  }
  return last_pos;
}

class BackendSource final : public Source {
 public:
  explicit BackendSource(SolutionHandle handle) : handle_(std::move(handle)) {
    if (handle_.retain) handle_.retain();
  }

  ~BackendSource() override {
    if (handle_.release) handle_.release();
  }

  bool init(api::Status& out) {
    out = {};
    if (!handle_.run) {
      out = {api::Code::kInvalidArgument, "missing backend runner", ""};
      return false;
    }

    // Parse spot JSON.
    json spot;
    try {
      spot = json::parse(handle_.spot_json);
    } catch (const std::exception& e) {
      out = {api::Code::kParseError, std::string("invalid spot_json: ") + e.what(), ""};
      return false;
    }
    if (!spot.is_object()) {
      out = {api::Code::kInvalidArgument, "spot_json must be a JSON object", ""};
      return false;
    }
    if (spot.value("schema", "") == "gs.spotdoc/2" && spot.contains("spot") && spot["spot"].is_object()) {
      spot = spot["spot"];
    }

    if (!spot.contains("seats") || !spot["seats"].is_array()) {
      out = {api::Code::kInvalidArgument, "spot_json missing seats array", "/seats"};
      return false;
    }
    const auto& seats = spot["seats"];
    num_seats_ = int(seats.size());
    if (num_seats_ < 2 || num_seats_ > 10) {
      out = {api::Code::kInvalidArgument, "spot_json seat count must be in [2, 10]", "/seats"};
      return false;
    }

    seat_ids_.resize(size_t(num_seats_));
    starting_stacks_.fill(0);
    blinds_and_antes_.fill(0);
    dead_antes_.fill(0);
    start_committed_.fill(0);
    root_raw_committed_.fill(0);

    for (int s = 0; s < num_seats_; ++s) {
      const auto& se = seats[size_t(s)];
      seat_ids_[size_t(s)] = se.value("id", "S" + std::to_string(s));
      starting_stacks_[size_t(s)] = int64_t(std::llround(se.value("stack", 0.0)));
    }

    double chip_unit = 1.0;
    double game_bb = 1.0;
    double game_sb = 0.0;
    bool has_sb = false;
    std::string ante_mode = "none";
    double ante_amount = 0.0;

    if (spot.contains("game") && spot["game"].is_object()) {
      const auto& g = spot["game"];
      if (g.contains("chip_unit") && g["chip_unit"].is_number()) {
        chip_unit = g["chip_unit"].get<double>();
        if (!std::isfinite(chip_unit) || !(chip_unit > 0.0)) {
          out = {api::Code::kInvalidArgument, "game.chip_unit must be positive", "/game/chip_unit"};
          return false;
        }
        if (chip_unit < 1.0 - 1e-9) {
          out = {api::Code::kUnsupported,
                 "fractional game.chip_unit < 1 is not supported in practice mode", "/game/chip_unit"};
          return false;
        }
      }
      game_bb = g.value("bb", 1.0);
      if (g.contains("sb") && g["sb"].is_number()) {
        game_sb = g["sb"].get<double>();
        has_sb = true;
      }
      if (g.contains("ante") && g["ante"].is_object()) {
        const auto& a = g["ante"];
        ante_mode = a.value("mode", "none");
        if (a.contains("amount") && a["amount"].is_number()) {
          ante_amount = a["amount"].get<double>();
        }
      }
      if (g.contains("rake") && g["rake"].is_object()) {
        try {
          rake_ = spot::rake_rule(g["rake"].dump(), 1.0);
        } catch (const std::exception& e) {
          out = {api::Code::kInvalidArgument, std::string("invalid game.rake: ") + e.what(), "/game/rake"};
          return false;
        }
      }
    } else if (spot.contains("rake") && spot["rake"].is_object()) {
      try {
        rake_ = spot::rake_rule(spot["rake"].dump(), 1.0);
      } catch (const std::exception& e) {
        out = {api::Code::kInvalidArgument, std::string("invalid rake: ") + e.what(), "/rake"};
        return false;
      }
    }

    chip_unit_ = chip_unit;
    if (!has_sb) {
      game_sb = std::floor((game_bb * 0.5) / chip_unit) * chip_unit;
    }
    bb_ = std::max<int64_t>(1, int64_t(std::llround(game_bb)));

    // Parse start street, board, pot.
    std::string street_str = "preflop";
    double start_pot_d = 0.0;
    if (spot.contains("start") && spot["start"].is_object()) {
      const auto& st = spot["start"];
      street_str = st.value("street", "preflop");
      if (st.contains("pot") && st["pot"].is_number()) {
        start_pot_d = st["pot"].get<double>();
      }
      if (st.contains("board") && st["board"].is_string()) {
        const std::string bstr = st["board"].get<std::string>();
        if (!bstr.empty()) {
          auto parsed = parse_cards(bstr);
          if (!parsed) {
            out = {api::Code::kParseError, "invalid start.board: " + bstr, "/start/board"};
            return false;
          }
          initial_board_ = std::move(*parsed);
        }
      }
    }

    if (street_str == "preflop") {
      initial_street_ = 0;
    } else if (street_str == "flop") {
      initial_street_ = 1;
    } else if (street_str == "turn") {
      initial_street_ = 2;
    } else if (street_str == "river") {
      initial_street_ = 3;
    } else {
      out = {api::Code::kInvalidArgument, "unknown start.street: " + street_str, "/start/street"};
      return false;
    }

    if (initial_street_ == 0) {
      starting_pot_ = 0;
      std::array<int64_t, 10> behind = starting_stacks_;
      const int64_t ante_chips = std::max<int64_t>(0, int64_t(std::llround(ante_amount)));
      const int sb_s = mccfr::rules::sb_seat(num_seats_);
      const int bb_s = mccfr::rules::bb_seat(num_seats_);
      if (ante_mode == "each" && ante_chips > 0) {
        for (int s = 0; s < num_seats_; ++s) {
          dead_antes_[size_t(s)] = std::min(ante_chips, behind[size_t(s)]);
          behind[size_t(s)] -= dead_antes_[size_t(s)];
        }
      } else if (ante_mode == "bb" && ante_chips > 0) {
        dead_antes_[size_t(bb_s)] = std::min(ante_chips, behind[size_t(bb_s)]);
        behind[size_t(bb_s)] -= dead_antes_[size_t(bb_s)];
      }
      const int64_t sb_chips = std::max<int64_t>(0, int64_t(std::llround(game_sb)));
      const int64_t bb_chips = std::max<int64_t>(0, int64_t(std::llround(game_bb)));
      const int64_t sb_post = std::min(sb_chips, behind[size_t(sb_s)]);
      behind[size_t(sb_s)] -= sb_post;
      const int64_t bb_post = std::min(bb_chips, behind[size_t(bb_s)]);
      behind[size_t(bb_s)] -= bb_post;
      for (int s = 0; s < num_seats_; ++s) {
        blinds_and_antes_[size_t(s)] = dead_antes_[size_t(s)];
      }
      blinds_and_antes_[size_t(sb_s)] += sb_post;
      blinds_and_antes_[size_t(bb_s)] += bb_post;
    } else {
      starting_pot_ = std::max<int64_t>(0, int64_t(std::llround(start_pot_d)));
      bool any_explicit = false;
      int64_t sum_comm = 0;
      for (int s = 0; s < num_seats_; ++s) {
        const auto& se = seats[size_t(s)];
        if (se.contains("committed") && se["committed"].is_number()) {
          any_explicit = true;
          start_committed_[size_t(s)] = std::max<int64_t>(0, int64_t(std::llround(se["committed"].get<double>())));
          sum_comm += start_committed_[size_t(s)];
        }
      }
      if (!any_explicit) {
        const int64_t base = starting_pot_ / num_seats_;
        const int64_t rem = starting_pot_ % num_seats_;
        sum_comm = 0;
        for (int s = 0; s < num_seats_; ++s) {
          start_committed_[size_t(s)] = base + (s < rem ? 1 : 0);
          sum_comm += start_committed_[size_t(s)];
        }
      }
      // Place the entire starting_pot_ in dead_antes_ (normalized/capped so sum(dead_antes_) == starting_pot_
      // exactly). build_pots() then puts 100% of starting_pot_ in the main pot (never returned as an uncalled
      // bet or split into fake side pots) while settle_pots() still debits each seat's exact pre-root share.
      if (sum_comm > starting_pot_ && sum_comm > 0) {
        int64_t assigned = 0;
        for (int s = 0; s < num_seats_; ++s) {
          int64_t scaled = int64_t(
              std::floor(double(start_committed_[size_t(s)]) * (double(starting_pot_) / double(sum_comm))));
          scaled = std::clamp<int64_t>(scaled, 0, starting_pot_ - assigned);
          dead_antes_[size_t(s)] = scaled;
          assigned += scaled;
        }
        int64_t rem = starting_pot_ - assigned;
        for (int s = 0; s < num_seats_ && rem > 0; ++s) {
          if (dead_antes_[size_t(s)] < start_committed_[size_t(s)]) {
            ++dead_antes_[size_t(s)];
            --rem;
          }
        }
        for (int s = 0; s < num_seats_ && rem > 0; ++s) {
          ++dead_antes_[size_t(s)];
          --rem;
        }
      } else {
        const int64_t extra = starting_pot_ - sum_comm;
        const int64_t dbase = extra / num_seats_;
        const int64_t drem = extra % num_seats_;
        for (int s = 0; s < num_seats_; ++s) {
          dead_antes_[size_t(s)] = start_committed_[size_t(s)] + dbase + (s < drem ? 1 : 0);
        }
      }
      for (int s = 0; s < num_seats_; ++s) {
        blinds_and_antes_[size_t(s)] = dead_antes_[size_t(s)];
      }
    }

    // Parse provenance JSON to determine SourceKind and label.
    std::string prov_engine;
    std::string prov_game;
    bool prov_has_abs = false;
    if (!handle_.provenance_json.empty()) {
      const json prov = json::parse(handle_.provenance_json, nullptr, false);
      if (prov.is_object()) {
        if (prov.contains("engine") && prov["engine"].is_string()) {
          prov_engine = prov["engine"].get<std::string>();
        }
        if (prov.contains("game") && prov["game"].is_string()) {
          prov_game = prov["game"].get<std::string>();
        }
        if (prov.contains("abstraction") && !prov["abstraction"].is_null()) {
          prov_has_abs = true;
        }
      }
    }

    if (prov_engine == "pushfold_exact" || prov_game == "pushfold_exact") {
      kind_ = api::SourceKind::kPushfold;
      label_ = "pushfold";
    } else if (prov_engine == "mw3_postflop" || prov_game == "mw3_postflop") {
      kind_ = api::SourceKind::kExactMw3;
      label_ = "3-way, exact";
    } else if (prov_game == "nlhe_postflop3" ||
               (initial_street_ >= 1 && num_seats_ == 3 &&
                (handle_.capabilities.card_abstraction || handle_.capabilities.sampled ||
                 prov_engine == "nlhe_mccfr"))) {
      kind_ = api::SourceKind::kAbstractMw3;
      label_ = "3-way, abstracted";
    } else if (prov_engine == "hu_postflop" || prov_game == "hu_postflop" ||
               (initial_street_ >= 1 && num_seats_ == 2)) {
      kind_ = api::SourceKind::kExactHu;
      label_ = "exact";
    } else if (initial_street_ >= 1 && num_seats_ == 3) {
      kind_ = api::SourceKind::kExactMw3;
      label_ = "3-way, exact";
    } else if (prov_game == "nlhe_blueprint" ||
               (initial_street_ == 0 && (handle_.capabilities.card_abstraction || prov_has_abs))) {
      kind_ = api::SourceKind::kBlueprintPostflop;
      label_ = "blueprint";
    } else {
      kind_ = api::SourceKind::kPreflop;
      label_ = "preflop";
    }

    // Compute canonical spot_key (version 3) with fallback hash for synthetic stubs.
    const spot::SpotKeyResult skr = spot::spot_key(handle_.spot_json);
    if (skr.status.ok() && !skr.spot_key.empty()) {
      spot_key_ = skr.spot_key;
    } else {
      spot_key_ = "3:" + spot::sha256_hex(handle_.spot_json).substr(0, 32);
    }

    // Probe root NodeHeader to calibrate chip_scale_ (hu_postflop Navigator uses engine chips) and
    // record root_raw_committed_ for postflop delta tracking.
    api::LineResult root_line;
    const api::Code rc = handle_.run(0, [&](session::SolveBackend& b) { root_line = b.line("-"); });
    if (rc == api::Code::kOk && root_line.status.ok() && !root_line.nodes.empty()) {
      const api::NodeHeader& rh = root_line.nodes.back();
      if (kind_ == api::SourceKind::kExactHu && initial_street_ >= 1 && chip_unit > 0.0 &&
          std::abs(chip_unit - 1.0) > 1e-9) {
        if (rh.pot > 0 && std::abs(double(rh.pot) * chip_unit - double(starting_pot_)) <= 0.5 * chip_unit + 1.0) {
          chip_scale_ = chip_unit;
        }
      }
      for (int s = 0; s < num_seats_; ++s) {
        if (size_t(s) < rh.committed.size()) {
          root_raw_committed_[size_t(s)] = scale_chips(rh.committed[size_t(s)]);
        }
      }
    }

    return true;
  }

  api::SourceKind kind() const override { return kind_; }
  std::string label() const override { return label_; }
  int num_seats() const override { return num_seats_; }
  std::vector<std::string> seat_ids() const override { return seat_ids_; }
  std::array<int64_t, 10> starting_stacks() const override { return starting_stacks_; }
  std::array<int64_t, 10> blinds_and_antes() const override { return blinds_and_antes_; }
  std::array<int64_t, 10> dead_antes() const override { return dead_antes_; }
  int64_t bb() const override { return bb_; }
  int64_t odd_chip_unit() const override {
    return std::max<int64_t>(1, int64_t(std::llround(chip_unit_)));
  }
  int64_t starting_pot() const override { return starting_pot_; }
  int initial_street() const override { return initial_street_; }
  std::vector<Card> initial_board() const override { return initial_board_; }
  RakeRule rake() const override { return rake_; }
  std::string spot_key() const override { return spot_key_; }
  std::string spot_json() const override { return handle_.spot_json; }

  std::vector<float> seat_reach_at(const std::string& path, int seat) const override {
    if (seat < 0 || seat >= num_seats_) return {};
    const std::string key = normalize_path(path);

    api::NodeView nv;
    const api::Code rc = handle_.run(0, [&](session::SolveBackend& b) {
      api::NodeQuery q;
      q.path = key;
      q.fields = api::kReach;
      q.epoch = 0;
      q.allow_stale_values = true;
      q.with_line = false;
      nv = b.node(q);
    });

    const size_t n_combos = size_t(api::kNumCombos);
    if (rc == api::Code::kOk && nv.status.ok() && nv.reach.size() >= size_t(seat + 1) * n_combos) {
      const auto begin = nv.reach.begin() + std::ptrdiff_t(size_t(seat) * n_combos);
      return std::vector<float>(begin, begin + std::ptrdiff_t(n_combos));
    }

    // Fallback: uniform unblocked weights.
    CardMask bm = mask_of(initial_board_);
    if (nv.status.ok()) {
      for (int32_t c : nv.header.board) {
        if (c >= 0 && c < kNumCards) bm |= card_bit(Card(c));
      }
    }
    std::vector<float> out(n_combos, 0.0f);
    for (int c = 0; c < kNumCombos; ++c) {
      if ((combo_mask(c) & bm) == 0) out[size_t(c)] = 1.0f;
    }
    return out;
  }

  SourceNode inspect(const std::string& path) const override {
    const std::string key = normalize_path(path);
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (auto it = node_cache_.find(key); it != node_cache_.end()) {
        return it->second;
      }
    }

    api::NavResult nav;
    const api::Code rc = handle_.run(0, [&](session::SolveBackend& b) {
      api::NodeQuery q;
      q.path = key;
      q.fields = api::kStrategy;
      q.epoch = 0;
      q.allow_stale_values = true;
      q.with_line = true;
      nav = b.navigate(q);
      if (nav.status.ok() && nav.line.empty()) {
        api::LineResult lr = b.line(key);
        if (lr.status.ok()) nav.line = std::move(lr.nodes);
      }
    });

    SourceNode sn;
    if (rc != api::Code::kOk) {
      sn.status = {rc, "backend query failed", key};
      return sn;
    }
    if (!nav.status.ok()) {
      sn.status = nav.status;
      return sn;
    }

    const api::NodeHeader& h = nav.node.header;
    sn.status = nav.status;
    sn.path = h.path.empty() ? key : h.path;
    sn.kind = h.kind;
    sn.street = int(h.street);
    sn.actor = h.actor;
    sn.is_flop_root = (h.kind == api::NodeKind::kChance && h.street == api::Street::kPreflop) ||
                      (nav.node.flags.postflop != api::PostflopState::kNone);
    sn.has_postflop_child =
        sn.is_flop_root &&
        (nav.node.flags.postflop == api::PostflopState::kAvailable || nav.node.flags.postflop_available);
    sn.pot = scale_chips(h.pot);
    sn.dead = dead_antes_;

    for (int s = 0; s < num_seats_; ++s) {
      if (size_t(s) < h.stacks.size()) {
        sn.stacks[size_t(s)] = std::max<int64_t>(0, scale_chips(h.stacks[size_t(s)]));
      }
      const int64_t raw_c = (size_t(s) < h.committed.size()) ? scale_chips(h.committed[size_t(s)]) : 0;
      sn.committed[size_t(s)] = header_committed_to_bet(s, raw_c);
    }

    // Reconstruct folded_mask, street_committed, and pot_type from nav.line.
    uint32_t folded = 0;
    std::array<int64_t, 10> street_base{};

    int preflop_raises = 0;
    bool preflop_limped = false;

    for (size_t i = 0; i + 1 < nav.line.size(); ++i) {
      const api::NodeHeader& lh = nav.line[i];
      if (lh.kind == api::NodeKind::kDecision && lh.taken >= 0 && size_t(lh.taken) < lh.actions.size()) {
        const api::Action& act = lh.actions[size_t(lh.taken)];
        if (act.kind == api::ActionKind::kFold && lh.actor >= 0 && lh.actor < num_seats_) {
          folded |= (1u << lh.actor);
        }
        if (lh.street == api::Street::kPreflop) {
          if (act.kind == api::ActionKind::kRaise || act.kind == api::ActionKind::kAllIn) {
            ++preflop_raises;
          } else if (act.kind == api::ActionKind::kCall && preflop_raises == 0) {
            preflop_limped = true;
          }
        }
      }
      if (lh.kind == api::NodeKind::kChance) {
        const api::NodeHeader& next_h = nav.line[i + 1];
        for (int s = 0; s < num_seats_; ++s) {
          const int64_t next_raw =
              (size_t(s) < next_h.committed.size()) ? scale_chips(next_h.committed[size_t(s)]) : 0;
          street_base[size_t(s)] = header_committed_to_bet(s, next_raw);
        }
      }
    }

    sn.folded_mask = folded;
    sn.allin_mask = 0;
    int live_count = 0;
    for (int s = 0; s < num_seats_; ++s) {
      sn.street_committed[size_t(s)] = std::max<int64_t>(0, sn.committed[size_t(s)] - street_base[size_t(s)]);
      if ((folded & (1u << s)) == 0) {
        ++live_count;
        if (sn.stacks[size_t(s)] <= 0) {
          sn.allin_mask |= (1u << s);
        }
      }
    }

    if (initial_street_ >= 1) {
      sn.pot_type = (num_seats_ >= 3) ? "multiway" : "srp";
    } else if (nav.node.flags.pot_players >= 3 || (sn.is_flop_root && live_count >= 3)) {
      sn.pot_type = "multiway";
    } else if (preflop_raises == 0) {
      sn.pot_type = preflop_limped ? "limped" : "unopened";
    } else if (preflop_raises == 1) {
      sn.pot_type = "srp";
    } else if (preflop_raises == 2) {
      sn.pot_type = "3bp";
    } else if (preflop_raises == 3) {
      sn.pot_type = "4bp";
    } else {
      sn.pot_type = "5bp+";
    }

    sn.actions = h.actions;
    sn.child_paths.reserve(sn.actions.size());
    for (api::Action& a : sn.actions) {
      if (chip_scale_ != 1.0) {
        a.street_to = scale_chips(a.street_to);
        a.total_commit = scale_chips(a.total_commit);
      }
      if (sn.path == "-" || sn.path.empty()) {
        sn.child_paths.push_back(a.token);
      } else {
        sn.child_paths.push_back(sn.path + "/" + a.token);
      }
    }

    {
      std::lock_guard<std::mutex> lk(mu_);
      node_cache_[key] = sn;
      if (sn.path != key) node_cache_[sn.path] = sn;
      pot_players_by_path_[sn.path] = nav.node.flags.pot_players;
      if (sn.path != key) pot_players_by_path_[key] = nav.node.flags.pot_players;
    }
    return sn;
  }

  SourceRow query_row(const std::string& path, uint16_t combo, bool want_values) const override {
    const std::string key = normalize_path(path);
    api::HandRow hr;
    const api::Code rc = handle_.run(0, [&](session::SolveBackend& b) {
      hr = b.hand_row(key, int32_t(combo), want_values);
    });

    SourceRow row;
    if (rc != api::Code::kOk) {
      row.status = {rc, "backend hand_row failed", key};
      return row;
    }
    row.status = hr.status;
    row.probs = std::move(hr.probs);
    row.present = hr.present;
    row.ev = double(hr.ev) * chip_scale_;
    row.ev_se = double(hr.ev_se) * chip_scale_;
    row.has_ev = hr.has_ev;
    row.has_action_ev = hr.has_action_ev;
    row.values_estimated = hr.values_estimated;

    if (!hr.action_ev.empty()) {
      row.action_ev.resize(hr.action_ev.size());
      for (size_t i = 0; i < hr.action_ev.size(); ++i) {
        row.action_ev[i] = double(hr.action_ev[i]) * chip_scale_;
      }
    }
    if (!hr.action_ev_se.empty()) {
      row.action_ev_se.resize(hr.action_ev_se.size());
      for (size_t i = 0; i < hr.action_ev_se.size(); ++i) {
        row.action_ev_se[i] = double(hr.action_ev_se[i]) * chip_scale_;
      }
    }
    return row;
  }

  std::string chance_child_path(const std::string& chance_path, std::span<const Card> dealt_cards) const override {
    std::vector<Card> sorted(dealt_cards.begin(), dealt_cards.end());
    std::sort(sorted.begin(), sorted.end(), std::greater<Card>());
    std::string step = "D";
    step.reserve(1 + sorted.size() * 2);
    for (Card c : sorted) step += card_string(c);
    if (chance_path.empty() || chance_path == "-") return step;
    return chance_path + "/" + step;
  }

  bool supports_projection() const override {
    return initial_street_ == 0;
  }

  api::Projection project_flop_root(const std::string& flop_root_with_flop,
                                    const std::string& tree_json) const override {
    api::Projection proj;
    const api::Code rc = handle_.run(0, [&](session::SolveBackend& b) {
      proj = b.project(api::ProjectQuery{flop_root_with_flop, tree_json});
    });
    if (rc != api::Code::kOk) {
      proj.status = {rc, "backend project failed", flop_root_with_flop};
    }
    return proj;
  }

  bool evaluate_blueprint_leaf(const std::string& flop_root_path, std::span<const uint16_t> combos,
                               std::span<const Card> board5, uint32_t folded_mask, uint64_t seed,
                               std::array<double, 10>& out_net, double& out_se) const override {
    out_net.fill(0.0);
    out_se = 0.0;
    if (board5.size() != 5 || int(combos.size()) < num_seats_) return false;

    const SourceNode fr = inspect(flop_root_path);
    if (!fr.status.ok() || !fr.has_postflop_child) return false;

    const std::string flop_start = chance_child_path(fr.path, board5.subspan(0, 3));
    const SourceNode fn = inspect(flop_start);
    if (!fn.status.ok()) return false;

    int players_saw_flop = 0;
    const BoardEval eval(board5);
    std::array<HandRank, kMaxSeats> ranks{};
    for (int s = 0; s < num_seats_; ++s) {
      if ((folded_mask & (1u << s)) == 0) {
        ++players_saw_flop;
        ranks[size_t(s)] = eval.rank_or_none(combo_hole(combos[size_t(s)]));
      }
    }
    if (players_saw_flop < 2) return false;

    constexpr int kRollouts = 16;
    std::array<double, 10> mean{};
    std::array<double, 10> m2{};

    for (int r = 0; r < kRollouts; ++r) {
      mccfr::RngStream rng(seed, uint64_t(r), 0, mccfr::RngPurpose::kTraversal);
      std::string p = flop_start;
      int board_shown = 3;
      int guard = 0;
      constexpr int kMaxSteps = 256;

      for (; guard < kMaxSteps; ++guard) {
        const SourceNode sn = inspect(p);
        if (!sn.status.ok()) return false;

        if (sn.kind == api::NodeKind::kTerminalFold || sn.kind == api::NodeKind::kTerminalShowdown) {
          PotInput pi;
          pi.num_seats = num_seats_;
          pi.committed = sn.committed;
          pi.dead = sn.dead;
          pi.folded = sn.folded_mask;
          pi.saw_flop = true;
          pi.players_saw_flop = players_saw_flop;
          pi.odd_chip_unit = odd_chip_unit();

          const Settlement st = settle_pots(pi, std::span<const HandRank>(ranks.data(), size_t(num_seats_)), rake_);
          const double inv_n = 1.0 / double(r + 1);
          for (int s = 0; s < num_seats_; ++s) {
            const double x = st.net[size_t(s)];
            const double delta = x - mean[size_t(s)];
            mean[size_t(s)] += delta * inv_n;
            const double delta2 = x - mean[size_t(s)];
            m2[size_t(s)] += delta * delta2;
          }
          break;
        }

        if (sn.kind == api::NodeKind::kChance) {
          if (board_shown >= 5) return false;
          p = chance_child_path(sn.path, board5.subspan(size_t(board_shown), 1));
          ++board_shown;
          continue;
        }

        if (sn.kind == api::NodeKind::kDecision) {
          if (sn.actor < 0 || sn.actor >= num_seats_ || sn.child_paths.empty()) return false;
          const SourceRow row = query_row(sn.path, combos[size_t(sn.actor)], /*want_values=*/false);
          const int a = sample_action(row.probs, int(sn.child_paths.size()), rng);
          p = sn.child_paths[size_t(a)];
          continue;
        }

        return false;
      }
      if (guard >= kMaxSteps) return false;
    }

    double max_se = 0.0;
    for (int s = 0; s < num_seats_; ++s) {
      out_net[size_t(s)] = mean[size_t(s)];
      if ((folded_mask & (1u << s)) == 0 && kRollouts > 1) {
        const double var = m2[size_t(s)] / double(kRollouts - 1);
        const double se = std::sqrt(std::max(0.0, var) / double(kRollouts));
        if (se > max_se) max_se = se;
      }
    }
    out_se = max_se;
    return true;
  }

  bool has_exact_root_ev() const override {
    return handle_.capabilities.exact_values && !handle_.capabilities.sampled;
  }

  std::vector<double> root_ev_by_combo(const std::string& start_path, int seat) const override {
    if (!has_exact_root_ev() || seat < 0 || seat >= num_seats_) return {};
    const std::string key = normalize_path(start_path);

    {
      std::lock_guard<std::mutex> lk(mu_);
      if (auto it = root_ev_cache_.find(key); it != root_ev_cache_.end()) {
        if (size_t(seat) < it->second.size()) return it->second[size_t(seat)];
        return {};
      }
    }

    api::NodeView nv;
    const api::Code rc = handle_.run(0, [&](session::SolveBackend& b) {
      api::NodeQuery q;
      q.path = key;
      q.fields = api::kValues;
      q.epoch = 0;
      q.allow_stale_values = true;
      q.with_line = false;
      nv = b.node(q);
    });

    const size_t n_combos = size_t(api::kNumCombos);
    if (rc != api::Code::kOk || !nv.status.ok() || nv.values_estimated ||
        nv.ev.size() < size_t(num_seats_) * n_combos) {
      return {};
    }

    std::vector<std::vector<double>> per_seat(size_t(num_seats_), std::vector<double>(n_combos, 0.0));
    for (int s = 0; s < num_seats_; ++s) {
      for (size_t c = 0; c < n_combos; ++c) {
        per_seat[size_t(s)][c] = double(nv.ev[size_t(s) * n_combos + c]) * chip_scale_;
      }
    }

    {
      std::lock_guard<std::mutex> lk(mu_);
      root_ev_cache_[key] = per_seat;
    }
    return per_seat[size_t(seat)];
  }

  std::pair<api::SourceKind, std::string> node_source_info(const SourceNode& node) const override {
    if (kind_ == api::SourceKind::kBlueprintPostflop) {
      if (node.street == 0) {
        return {api::SourceKind::kPreflop, "preflop"};
      }
      int pp = 0;
      {
        std::lock_guard<std::mutex> lk(mu_);
        if (auto it = pot_players_by_path_.find(node.path); it != pot_players_by_path_.end()) {
          pp = it->second;
        }
      }
      if (pp == 0) {
        int live = 0;
        for (int s = 0; s < num_seats_; ++s) {
          if ((node.folded_mask & (1u << s)) == 0) ++live;
        }
        pp = live;
      }
      if (pp >= 3) {
        return {api::SourceKind::kAbstractMw3, "3-way, abstracted"};
      }
      return {api::SourceKind::kBlueprintPostflop, "blueprint"};
    }
    return {kind_, label_};
  }

 private:
  int64_t scale_chips(int64_t v) const {
    return (chip_scale_ == 1.0) ? v : int64_t(std::llround(double(v) * chip_scale_));
  }

  int64_t header_committed_to_bet(int seat, int64_t raw_scaled_committed) const {
    if (initial_street_ == 0) {
      // Preflop backends report NodeHeader::committed = bet_commit + dead_ante.
      return std::max<int64_t>(0, raw_scaled_committed - dead_antes_[size_t(seat)]);
    }
    // Postflop backends report NodeHeader::committed = root_raw_committed + postflop_commit.
    // Put only postflop bets in sn.committed (0 at root); the entire starting_pot_ sits in sn.dead.
    return std::max<int64_t>(0, raw_scaled_committed - root_raw_committed_[size_t(seat)]);
  }

  SolutionHandle handle_;
  api::SourceKind kind_ = api::SourceKind::kPreflop;
  std::string label_ = "preflop";
  int num_seats_ = 0;
  std::vector<std::string> seat_ids_;
  std::array<int64_t, 10> starting_stacks_{};
  std::array<int64_t, 10> blinds_and_antes_{};
  std::array<int64_t, 10> dead_antes_{};
  std::array<int64_t, 10> start_committed_{};
  std::array<int64_t, 10> root_raw_committed_{};
  int64_t bb_ = 1;
  int64_t starting_pot_ = 0;
  int initial_street_ = 0;
  std::vector<Card> initial_board_;
  RakeRule rake_;
  std::string spot_key_;
  double chip_unit_ = 1.0;
  double chip_scale_ = 1.0;

  mutable std::mutex mu_;
  mutable std::unordered_map<std::string, SourceNode> node_cache_;
  mutable std::unordered_map<std::string, int> pot_players_by_path_;
  mutable std::unordered_map<std::string, std::vector<std::vector<double>>> root_ev_cache_;
};

}  // namespace

std::shared_ptr<Source> make_backend_source(SolutionHandle handle, api::Status& out) {
  auto src = std::make_shared<BackendSource>(std::move(handle));
  if (!src->init(out)) return nullptr;
  return src;
}

}  // namespace gs::practice
