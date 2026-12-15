// TR1 (docs/design/trainer.md §7.1, §8, Decision 5): JSON hand record (gs.hand/1) and plain-text hand history.
#include "practice/format.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"

namespace gs::practice {

namespace {

std::string mode_to_string(api::PracticeMode m) {
  switch (m) {
    case api::PracticeMode::kPostflopDrill:
      return "postflop_drill";
    case api::PracticeMode::kPreflopDrill:
      return "preflop_drill";
    case api::PracticeMode::kEndToEnd:
      return "end_to_end";
  }
  return "unknown";
}

std::string source_kind_to_string(api::SourceKind k) {
  switch (k) {
    case api::SourceKind::kPreflop:
      return "preflop";
    case api::SourceKind::kPushfold:
      return "pushfold";
    case api::SourceKind::kBlueprintPostflop:
      return "blueprint_postflop";
    case api::SourceKind::kExactHu:
      return "exact_hu";
    case api::SourceKind::kExactMw3:
      return "exact_mw3";
    case api::SourceKind::kAbstractMw3:
      return "abstract_mw3";
    case api::SourceKind::kEquitySettlement:
      return "equity_settlement";
  }
  return "unknown";
}

std::string action_kind_to_string(api::ActionKind k) {
  switch (k) {
    case api::ActionKind::kFold:
      return "fold";
    case api::ActionKind::kCheck:
      return "check";
    case api::ActionKind::kCall:
      return "call";
    case api::ActionKind::kBet:
      return "bet";
    case api::ActionKind::kRaise:
      return "raise";
    case api::ActionKind::kAllIn:
      return "all_in";
  }
  return "unknown";
}

std::string street_to_string(int32_t st) {
  switch (st) {
    case 0:
      return "preflop";
    case 1:
      return "flop";
    case 2:
      return "turn";
    default:
      return "river";
  }
}

std::string safe_card_str(int32_t c) {
  if (c < 0 || c >= kNumCards) return "";
  return card_string(Card(c));
}

std::string safe_combo_compact(int32_t combo) {
  if (combo < 0 || combo >= kNumCombos) return "";
  return hole_string(combo_hole(int(combo)));
}

std::string safe_combo_spaced(int32_t combo) {
  if (combo < 0 || combo >= kNumCombos) return "";
  const Hole h = canonical_hole(combo_hole(int(combo)));
  return card_string(h.c1) + " " + card_string(h.c2);
}

std::string seat_label_of(const api::PracticeHandRecord& rec, int32_t seat) {
  if (seat >= 0 && seat < int32_t(rec.seat_ids.size()) && !rec.seat_ids[size_t(seat)].empty()) {
    return rec.seat_ids[size_t(seat)];
  }
  return "Seat" + std::to_string(seat + 1);
}

std::string player_name_of(const api::PracticeHandRecord& rec, int32_t seat) {
  if (seat == rec.hero_seat) return "Hero";
  const std::string lbl = seat_label_of(rec, seat);
  if (lbl == "Hero") return "Bot_" + std::to_string(seat + 1);
  return lbl;
}

double finite_or_zero(double v) {
  return std::isfinite(v) ? v : 0.0;
}

nlohmann::json action_to_json(const api::Action& a) {
  return nlohmann::json{
      {"kind", action_kind_to_string(a.kind)},
      {"seat", a.seat},
      {"street_to", a.street_to},
      {"total_commit", a.total_commit},
      {"pot_fraction", finite_or_zero(double(a.pot_fraction))},
      {"token", a.token},
      {"label", a.label},
  };
}

std::string fmt_fixed2(double v) {
  v = finite_or_zero(v);
  if (std::abs(v) < 0.005) v = 0.0;
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.2f", v);
  return std::string(buf);
}

std::string fmt_signed2(double v) {
  v = finite_or_zero(v);
  if (std::abs(v) < 0.005) v = 0.0;
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%+.2f", v);
  return std::string(buf);
}

std::string fmt_chips_bb(int64_t chips, int64_t bb) {
  if (bb > 0) {
    return std::to_string(chips) + " (" + fmt_fixed2(double(chips) / double(bb)) + " bb)";
  }
  return std::to_string(chips);
}

std::string fmt_double_chips_bb(double chips, int64_t bb) {
  if (bb > 0) {
    return fmt_fixed2(chips) + " (" + fmt_fixed2(chips / double(bb)) + " bb)";
  }
  return fmt_fixed2(chips);
}

std::string fmt_board_range(const api::I32Vec& board, size_t from, size_t to) {
  std::string out;
  const size_t end = std::min(to, board.size());
  for (size_t i = from; i < end; ++i) {
    if (i > from) out.push_back(' ');
    out += safe_card_str(board[i]);
  }
  return out;
}

double estimate_total_pot(const api::PracticeHandRecord& rec) {
  const int n = std::max<int32_t>(0, rec.num_seats);
  std::vector<double> commit(size_t(n), 0.0);
  for (int s = 0; s < n; ++s) {
    if (s < int(rec.blinds_and_antes.size()) && rec.blinds_and_antes[size_t(s)] > 0) {
      commit[size_t(s)] = double(rec.blinds_and_antes[size_t(s)]);
    }
  }
  for (const auto& d : rec.decisions) {
    if (d.seat >= 0 && d.seat < n && d.chosen_action.total_commit > 0) {
      commit[size_t(d.seat)] = std::max(commit[size_t(d.seat)], double(d.chosen_action.total_commit));
    }
  }

  // Cap any strictly-highest uncalled commitment at the second-highest commitment.
  if (n >= 2) {
    int max_idx = -1;
    double max_val = -1.0;
    double second_val = 0.0;
    int max_count = 0;
    for (int s = 0; s < n; ++s) {
      if (commit[size_t(s)] > max_val) {
        second_val = std::max(0.0, max_val);
        max_val = commit[size_t(s)];
        max_idx = s;
        max_count = 1;
      } else if (commit[size_t(s)] == max_val) {
        ++max_count;
      } else if (commit[size_t(s)] > second_val) {
        second_val = commit[size_t(s)];
      }
    }
    if (max_count == 1 && max_idx >= 0 && max_val > second_val) {
      commit[size_t(max_idx)] = second_val;
    }
  }

  // A losing seat contributed at least -net_chips[s] non-returned chips (recovers dead antes if capped above).
  for (int s = 0; s < n && s < int(rec.net_chips.size()); ++s) {
    const double v = rec.net_chips[size_t(s)];
    if (std::isfinite(v) && v < 0.0) {
      commit[size_t(s)] = std::max(commit[size_t(s)], -v);
    }
  }

  double sum_commit = 0.0;
  for (double c : commit) sum_commit += c;

  double total_pos = 0.0;
  for (double v : rec.net_chips) {
    if (std::isfinite(v) && v > 0.0) {
      total_pos += v;
    }
  }
  const double rake = std::max(0.0, finite_or_zero(rec.rake_paid));
  return std::max(sum_commit, total_pos + rake);
}

}  // namespace

std::string record_to_json(const api::PracticeHandRecord& rec) {
  nlohmann::json j;
  j["schema"] = "gs.hand/1";
  j["hand_index"] = rec.hand_index;
  j["seed"] = rec.seed;
  j["mode"] = mode_to_string(rec.mode);
  j["start_path"] = rec.start_path;
  j["num_seats"] = rec.num_seats;
  j["hero_seat"] = rec.hero_seat;
  j["bb"] = rec.bb;
  j["pot_type"] = rec.pot_type;

  nlohmann::json seats = nlohmann::json::array();
  const int n = std::max<int32_t>(0, rec.num_seats);
  for (int s = 0; s < n; ++s) {
    const int32_t combo = (s < int(rec.hole_combos.size())) ? rec.hole_combos[size_t(s)] : -1;
    const int64_t stack = (s < int(rec.starting_stacks.size())) ? rec.starting_stacks[size_t(s)] : 0;
    const int64_t blind = (s < int(rec.blinds_and_antes.size())) ? rec.blinds_and_antes[size_t(s)] : 0;
    const double net = (s < int(rec.net_chips.size())) ? finite_or_zero(rec.net_chips[size_t(s)]) : 0.0;
    seats.push_back(nlohmann::json{
        {"index", s},
        {"id", seat_label_of(rec, s)},
        {"is_hero", s == rec.hero_seat},
        {"starting_stack", stack},
        {"blinds_and_antes", blind},
        {"combo", combo},
        {"hole", safe_combo_compact(combo)},
        {"net_chips", net},
    });
  }
  j["seats"] = std::move(seats);

  nlohmann::json board_cards = nlohmann::json::array();
  nlohmann::json board_indices = nlohmann::json::array();
  std::string board_text;
  for (int32_t c : rec.board) {
    const std::string cs = safe_card_str(c);
    board_cards.push_back(cs);
    board_indices.push_back(c);
    board_text += cs;
  }
  j["board"] = nlohmann::json{
      {"cards", std::move(board_cards)},
      {"indices", std::move(board_indices)},
      {"text", std::move(board_text)},
  };

  nlohmann::json decisions = nlohmann::json::array();
  for (const auto& d : rec.decisions) {
    nlohmann::json acts = nlohmann::json::array();
    for (const auto& a : d.actions) acts.push_back(action_to_json(a));
    nlohmann::json probs = nlohmann::json::array();
    for (float p : d.probs) probs.push_back(finite_or_zero(double(p)));

    const double ev_strategy = d.has_ev_loss ? finite_or_zero(d.ev_strategy) : 0.0;
    const double ev_chosen = d.has_ev_loss ? finite_or_zero(d.ev_chosen) : 0.0;
    const double ev_loss = d.has_ev_loss ? finite_or_zero(d.ev_loss) : 0.0;
    const double ev_se = d.has_ev_loss ? finite_or_zero(d.ev_se) : 0.0;

    decisions.push_back(nlohmann::json{
        {"street", street_to_string(d.street)},
        {"street_index", d.street},
        {"seat", d.seat},
        {"seat_id", seat_label_of(rec, d.seat)},
        {"is_hero", d.is_hero},
        {"path", d.path},
        {"source_label", d.source_label},
        {"source_kind", source_kind_to_string(d.source_kind)},
        {"chosen_index", d.chosen_index},
        {"chosen_action", action_to_json(d.chosen_action)},
        {"actions", std::move(acts)},
        {"probs", std::move(probs)},
        {"has_ev_loss", d.has_ev_loss},
        {"values_estimated", d.values_estimated},
        {"ev_strategy", ev_strategy},
        {"ev_chosen", ev_chosen},
        {"ev_loss", ev_loss},
        {"ev_se", ev_se},
    });
  }
  j["decisions"] = std::move(decisions);

  nlohmann::json settlement_nets = nlohmann::json::array();
  for (double v : rec.net_chips) settlement_nets.push_back(finite_or_zero(v));

  j["settlement"] = nlohmann::json{
      {"kind", rec.settlement_kind},
      {"rake_paid", finite_or_zero(rec.rake_paid)},
      {"net_chips", std::move(settlement_nets)},
  };

  j["score"] = nlohmann::json{
      {"actual_chips", finite_or_zero(rec.score.actual_chips)},
      {"actual_bb", finite_or_zero(rec.score.actual_bb)},
      {"allin_adj_chips", finite_or_zero(rec.score.allin_adj_chips)},
      {"allin_adj_bb", finite_or_zero(rec.score.allin_adj_bb)},
      {"was_allin_before_river", rec.score.was_allin_before_river},
      {"aivat_chips", finite_or_zero(rec.score.aivat_chips)},
      {"aivat_bb", finite_or_zero(rec.score.aivat_bb)},
      {"aivat_correction_chips", finite_or_zero(rec.score.aivat_correction_chips)},
      {"has_aivat", rec.score.has_aivat},
      {"aivat_estimated", rec.score.aivat_estimated},
      {"total_ev_loss_chips", rec.score.has_ev_loss ? finite_or_zero(rec.score.total_ev_loss_chips) : 0.0},
      {"total_ev_loss_bb", rec.score.has_ev_loss ? finite_or_zero(rec.score.total_ev_loss_bb) : 0.0},
      {"has_ev_loss", rec.score.has_ev_loss},
  };

  return j.dump();
}

std::string record_to_text_hh(const api::PracticeHandRecord& rec) {
  std::ostringstream os;
  const int n = std::max<int32_t>(0, rec.num_seats);

  // Table header
  os << "Hand #" << (rec.hand_index + 1) << " (seed " << rec.seed << "): Hold'em No Limit";
  if (rec.bb > 0) os << " (BB " << rec.bb << ")";
  os << " - " << n << "-max\n";
  os << "Table 'Practice' " << n << "-max";
  if (!rec.start_path.empty() && rec.start_path != "-") os << " (start " << rec.start_path << ")";
  os << "\n";

  // Seat lines
  for (int s = 0; s < n; ++s) {
    const int64_t stack = (s < int(rec.starting_stacks.size())) ? rec.starting_stacks[size_t(s)] : 0;
    os << "Seat " << (s + 1) << ": " << player_name_of(rec, s) << " (" << fmt_chips_bb(stack, rec.bb) << " in chips)";
    if (s == rec.hero_seat) os << " [" << seat_label_of(rec, s) << "]";
    os << "\n";
  }

  // Blinds and antes
  for (int s = 0; s < n; ++s) {
    if (s < int(rec.blinds_and_antes.size()) && rec.blinds_and_antes[size_t(s)] > 0) {
      os << player_name_of(rec, s) << ": posts " << fmt_chips_bb(rec.blinds_and_antes[size_t(s)], rec.bb) << "\n";
    }
  }

  // Hole cards
  os << "*** HOLE CARDS ***\n";
  if (rec.hero_seat >= 0 && rec.hero_seat < int32_t(rec.hole_combos.size())) {
    const std::string hero_cards = safe_combo_spaced(rec.hole_combos[size_t(rec.hero_seat)]);
    if (!hero_cards.empty()) {
      os << "Dealt to Hero [" << hero_cards << "]\n";
    }
  }

  int shown_street = 0;
  auto advance_street = [&](int target_street) {
    if (shown_street < 1 && target_street >= 1 && rec.board.size() >= 3) {
      os << "*** FLOP *** [" << fmt_board_range(rec.board, 0, 3) << "]\n";
      shown_street = 1;
    }
    if (shown_street < 2 && target_street >= 2 && rec.board.size() >= 4) {
      os << "*** TURN *** [" << fmt_board_range(rec.board, 0, 3) << "] [" << fmt_board_range(rec.board, 3, 4) << "]\n";
      shown_street = 2;
    }
    if (shown_street < 3 && target_street >= 3 && rec.board.size() >= 5) {
      os << "*** RIVER *** [" << fmt_board_range(rec.board, 0, 4) << "] [" << fmt_board_range(rec.board, 4, 5) << "]\n";
      shown_street = 3;
    }
  };

  std::vector<uint8_t> folded(size_t(n), 0);
  for (const auto& d : rec.decisions) {
    if (d.street > shown_street) advance_street(d.street);
    const std::string pname = player_name_of(rec, d.seat);
    os << pname << ": ";
    switch (d.chosen_action.kind) {
      case api::ActionKind::kFold:
        os << "folds";
        if (d.seat >= 0 && d.seat < n) folded[size_t(d.seat)] = 1;
        break;
      case api::ActionKind::kCheck:
        os << "checks";
        break;
      case api::ActionKind::kCall:
        os << "calls";
        if (d.chosen_action.street_to > 0) os << " " << fmt_chips_bb(d.chosen_action.street_to, rec.bb);
        break;
      case api::ActionKind::kBet:
        os << "bets " << fmt_chips_bb(d.chosen_action.street_to, rec.bb);
        break;
      case api::ActionKind::kRaise:
        os << "raises to " << fmt_chips_bb(d.chosen_action.street_to, rec.bb);
        break;
      case api::ActionKind::kAllIn:
        os << "is all-in for " << fmt_chips_bb(d.chosen_action.street_to, rec.bb);
        break;
    }
    if (!d.source_label.empty()) os << " [" << d.source_label << "]";
    os << "\n";
  }

  // Emit any remaining runout streets (e.g. post-all-in runout).
  if (rec.board.size() >= 5) {
    advance_street(3);
  } else if (rec.board.size() == 4) {
    advance_street(2);
  } else if (rec.board.size() == 3) {
    advance_street(1);
  }

  // Showdown / non-fold settlement
  if (rec.settlement_kind == "showdown" || rec.settlement_kind == "equity" || rec.settlement_kind == "blueprint_leaf") {
    if (rec.settlement_kind == "showdown") {
      os << "*** SHOW DOWN ***\n";
    } else {
      os << "*** SETTLEMENT (" << rec.settlement_kind << ") ***\n";
    }
    for (int s = 0; s < n; ++s) {
      if (folded[size_t(s)]) continue;
      if (s < int(rec.hole_combos.size())) {
        const std::string cards = safe_combo_spaced(rec.hole_combos[size_t(s)]);
        if (!cards.empty()) {
          os << player_name_of(rec, s) << ": shows [" << cards << "]\n";
        }
      }
    }
  }

  // Summary
  os << "*** SUMMARY ***\n";
  const double total_pot = estimate_total_pot(rec);
  os << "Total pot " << fmt_double_chips_bb(total_pot, rec.bb) << " | Rake "
     << fmt_double_chips_bb(rec.rake_paid, rec.bb);
  if (!rec.pot_type.empty()) os << " | Pot type: " << rec.pot_type;
  if (!rec.settlement_kind.empty()) os << " | Settlement: " << rec.settlement_kind;
  os << "\n";

  if (!rec.board.empty()) {
    os << "Board [" << fmt_board_range(rec.board, 0, rec.board.size()) << "]\n";
  }

  for (int s = 0; s < n; ++s) {
    os << "Seat " << (s + 1) << ": " << player_name_of(rec, s);
    if (s == rec.hero_seat) os << " (" << seat_label_of(rec, s) << ")";
    if (s < int(rec.hole_combos.size())) {
      const std::string cards = safe_combo_spaced(rec.hole_combos[size_t(s)]);
      if (!cards.empty()) os << " [" << cards << "]";
    }
    const double net = (s < int(rec.net_chips.size())) ? finite_or_zero(rec.net_chips[size_t(s)]) : 0.0;
    os << " net " << fmt_signed2(net);
    if (rec.bb > 0) os << " (" << fmt_signed2(net / double(rec.bb)) << " bb)";
    if (folded[size_t(s)]) os << " (folded)";
    os << "\n";
  }

  os << "Score: actual " << fmt_signed2(rec.score.actual_bb) << " bb | all-in adj "
     << fmt_signed2(rec.score.allin_adj_bb) << " bb";
  if (rec.score.has_aivat) {
    os << " | AIVAT " << fmt_signed2(rec.score.aivat_bb) << " bb";
    if (rec.score.aivat_estimated) os << " (estimated)";
  }
  if (rec.score.has_ev_loss) {
    os << " | EV loss " << fmt_fixed2(rec.score.total_ev_loss_bb) << " bb";
  }
  os << "\n";

  return os.str();
}

}  // namespace gs::practice
