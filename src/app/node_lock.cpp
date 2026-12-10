#include "app/node_lock.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <nlohmann/json.hpp>
#include <sstream>

#include "app/cards.hpp"
#include "app/hand_math.hpp"
#include "app/line_view.hpp"
#include "app/live_fields.hpp"
#include "gpusolver/api/poker.hpp"

namespace gs::app {

using nlohmann::json;

namespace {

constexpr int kCombos = kNumCombos;
constexpr int kClasses = kNumClasses;

std::vector<std::string> split_steps(std::string_view p) {
  std::vector<std::string> out;
  if (p.empty() || p == "-") return out;
  size_t i = 0;
  while (i < p.size()) {
    const size_t slash = p.find('/', i);
    const size_t end = slash == std::string_view::npos ? p.size() : slash;
    if (end > i) out.emplace_back(p.substr(i, end - i));
    if (slash == std::string_view::npos) break;
    i = slash + 1;
  }
  return out;
}

bool is_deal_step(std::string_view s) { return s.size() >= 2 && s[0] == 'D'; }

bool step_matches(std::string_view box_step, std::string_view lock_step, bool all_runouts) {
  if (box_step == lock_step) return true;
  if (all_runouts && is_deal_step(box_step) && is_deal_step(lock_step)) return true;
  if (lock_step == "D*" && is_deal_step(box_step)) return true;
  return false;
}

int parse_suit_char(char ch) {
  switch (ch) {
    case 'c':
    case 'C':
      return 0;
    case 'd':
    case 'D':
      return 1;
    case 'h':
    case 'H':
      return 2;
    case 's':
    case 'S':
      return 3;
    default:
      return -1;
  }
}

// Infers a suit bijection mapping suits in `from_path` to suits in `to_path` from differing single-card deal
// steps (e.g. "X/B18/C/D8d" -> "X/B18/C/D8c" produces d <-> c). Returns identity if paths are equal or no
// differing deal steps exist.
std::array<int, 4> suit_perm_between_paths(std::string_view from_path, std::string_view to_path) {
  std::array<int, 4> perm = {-1, -1, -1, -1};
  std::array<bool, 4> used = {false, false, false, false};
  const auto a = split_steps(from_path);
  const auto b = split_steps(to_path);
  if (a.size() == b.size()) {
    for (size_t i = 0; i < a.size(); ++i) {
      if (a[i] == b[i]) continue;
      if (a[i].size() == 3 && b[i].size() == 3 && a[i][0] == 'D' && b[i][0] == 'D' && a[i][1] == b[i][1]) {
        const int sa = parse_suit_char(a[i][2]);
        const int sb = parse_suit_char(b[i][2]);
        if (sa >= 0 && sb >= 0 && sa != sb && perm[size_t(sa)] < 0 && !used[size_t(sb)]) {
          perm[size_t(sa)] = sb;
          used[size_t(sb)] = true;
          // Prefer a simple transposition when neither suit is otherwise constrained.
          if (perm[size_t(sb)] < 0 && !used[size_t(sa)]) {
            perm[size_t(sb)] = sa;
            used[size_t(sa)] = true;
          }
        }
      }
    }
  }
  for (int s = 0; s < 4; ++s) {
    if (perm[size_t(s)] >= 0) continue;
    if (!used[size_t(s)]) {
      perm[size_t(s)] = s;
      used[size_t(s)] = true;
    }
  }
  for (int s = 0; s < 4; ++s) {
    if (perm[size_t(s)] >= 0) continue;
    for (int t = 0; t < 4; ++t) {
      if (!used[size_t(t)]) {
        perm[size_t(s)] = t;
        used[size_t(t)] = true;
        break;
      }
    }
  }
  return perm;
}

int permute_combo_suits(int c, const std::array<int, 4>& perm) {
  if (perm[0] == 0 && perm[1] == 1 && perm[2] == 2 && perm[3] == 3) return c;
  const ComboCards cc = combo_table()[size_t(c)];
  const int c1 = make_card(card_rank(cc.lo), perm[size_t(card_suit(cc.lo))]);
  const int c2 = make_card(card_rank(cc.hi), perm[size_t(card_suit(cc.hi))]);
  return combo_index(c1, c2);
}

double round_compact(double v) {
  if (!std::isfinite(v) || std::abs(v) < 1e-9) return 0.0;
  return v;
}

std::string seat_full(const gs::api::SeatVec& seats, int seat) {
  if (seat >= 0 && size_t(seat) < seats.size()) {
    const auto& s = seats[size_t(seat)];
    if (!s.role.empty() && !s.id.empty() && s.role != s.id) return s.role + " (" + s.id + ")";
    if (!s.role.empty()) return s.role;
    if (!s.id.empty()) return s.id;
  }
  return "Seat " + std::to_string(seat);
}

}  // namespace

std::string canonical_template_path(std::string_view canonical_path) {
  const auto steps = split_steps(canonical_path);
  if (steps.empty()) return "-";
  std::string out;
  for (size_t i = 0; i < steps.size(); ++i) {
    if (i) out += '/';
    out += is_deal_step(steps[i]) ? std::string("D*") : steps[i];
  }
  return out;
}

bool path_has_deal_step(std::string_view canonical_path) {
  for (const auto& s : split_steps(canonical_path))
    if (is_deal_step(s)) return true;
  return false;
}

bool lock_entry_matches_path(const LockEntry& e, std::string_view node_path,
                             std::string_view node_resolved_path, bool apply_to_class) {
  if (!e.lock) return false;
  if (e.all_runouts) return canonical_template_path(e.path) == canonical_template_path(node_path);
  const auto a = split_steps(e.path);
  const auto b = split_steps(node_path);
  if (a == b) return true;
  if (apply_to_class && !node_resolved_path.empty()) {
    const std::string_view e_res = !e.resolved_path.empty() ? std::string_view(e.resolved_path) : std::string_view(e.path);
    if (split_steps(e_res) == split_steps(node_resolved_path)) return true;
  }
  return false;
}

LineBoxLockState line_box_lock_state(const LockDoc& doc, std::string_view box_path,
                                     std::string_view box_resolved_path) {
  LineBoxLockState st;
  const auto b_steps = split_steps(box_path);
  const bool apply_class = doc.isomorphism == "apply_to_class";
  const auto br_steps = (apply_class && !box_resolved_path.empty()) ? split_steps(box_resolved_path) : std::vector<std::string>{};
  auto check_pair = [&](const std::vector<std::string>& box_s, const std::vector<std::string>& lock_s,
                        bool all_runouts) {
    if (lock_s.size() == box_s.size()) {
      bool eq = true;
      for (size_t i = 0; i < box_s.size(); ++i)
        if (!step_matches(box_s[i], lock_s[i], all_runouts)) {
          eq = false;
          break;
        }
      if (eq) st.locked_here = true;
    } else if (lock_s.size() > box_s.size()) {
      bool prefix = true;
      for (size_t i = 0; i < box_s.size(); ++i)
        if (!step_matches(box_s[i], lock_s[i], all_runouts)) {
          prefix = false;
          break;
        }
      if (prefix) st.subtree_locked = true;
    }
  };
  for (const auto& e : doc.locks) {
    if (!e.lock) continue;
    check_pair(b_steps, split_steps(e.path), e.all_runouts);
    if (apply_class && !e.all_runouts && !br_steps.empty()) {
      const std::string_view e_res = !e.resolved_path.empty() ? std::string_view(e.resolved_path) : std::string_view(e.path);
      check_pair(br_steps, split_steps(e_res), false);
    }
  }
  return st;
}

std::optional<LockDoc> parse_locks_json(std::string_view json_text, std::string* error) {
  LockDoc doc;
  if (json_text.empty()) return doc;
  const json j = json::parse(json_text, nullptr, false);
  if (j.is_discarded() || !j.is_object()) {
    if (error) *error = "locks document is not a JSON object";
    return std::nullopt;
  }
  if (j.contains("schema") && (!j["schema"].is_string() || j["schema"].get<std::string>() != "gs.locks/1")) {
    if (error) *error = "unsupported locks schema";
    return std::nullopt;
  }
  if (j.contains("isomorphism") && j["isomorphism"].is_string())
    doc.isomorphism = j["isomorphism"].get<std::string>();
  const auto it = j.find("locks");
  if (it == j.end()) return doc;
  if (!it->is_array()) {
    if (error) *error = "locks must be a JSON array";
    return std::nullopt;
  }
  for (const auto& item : *it) {
    if (!item.is_object()) continue;
    LockEntry e;
    e.path = item.value("path", std::string("-"));
    e.all_runouts = item.value("all_runouts", false);
    e.lock = item.value("lock", true);
    if (const auto acts = item.find("actions"); acts != item.end() && acts->is_array()) {
      for (const auto& a : *acts)
        if (a.is_string()) e.actions.push_back(a.get<std::string>());
    }
    if (const auto strat = item.find("strategy"); strat != item.end() && strat->is_array()) {
      const size_t k = strat->size();
      e.strategy.assign(k * size_t(kCombos), 0.0f);
      for (size_t a = 0; a < k; ++a) {
        const auto& row = (*strat)[a];
        if (!row.is_array()) continue;
        const size_t n = std::min(row.size(), size_t(kCombos));
        for (size_t c = 0; c < n; ++c)
          if (row[c].is_number()) e.strategy[a * size_t(kCombos) + c] = float(row[c].get<double>());
      }
    }
    if (const auto cmb = item.find("combos"); cmb != item.end() && cmb->is_array()) {
      e.combos.assign(size_t(kCombos), 0);
      const size_t n = std::min(cmb->size(), size_t(kCombos));
      for (size_t c = 0; c < n; ++c) {
        if (cmb->at(c).is_boolean())
          e.combos[c] = cmb->at(c).get<bool>() ? 1 : 0;
        else if (cmb->at(c).is_number())
          e.combos[c] = cmb->at(c).get<double>() != 0.0 ? 1 : 0;
      }
    }
    doc.locks.push_back(std::move(e));
  }
  return doc;
}

std::string format_locks_json(const LockDoc& doc) {
  json j = json::object();
  j["schema"] = "gs.locks/1";
  j["isomorphism"] = doc.isomorphism.empty() ? "reject" : doc.isomorphism;
  json arr = json::array();
  for (const auto& e : doc.locks) {
    json item = json::object();
    item["path"] = e.path.empty() ? "-" : e.path;
    if (e.all_runouts) item["all_runouts"] = true;
    if (!e.lock) item["lock"] = false;
    if (!e.actions.empty()) item["actions"] = e.actions;
    const size_t k = e.strategy.size() / size_t(kCombos);
    json strat = json::array();
    for (size_t a = 0; a < k; ++a) {
      json row = json::array();
      for (size_t c = 0; c < size_t(kCombos); ++c)
        row.push_back(round_compact(double(e.strategy[a * size_t(kCombos) + c])));
      strat.push_back(std::move(row));
    }
    item["strategy"] = std::move(strat);
    if (e.combos.size() == size_t(kCombos)) {
      json cm = json::array();
      for (uint8_t b : e.combos) cm.push_back(b ? 1 : 0);
      item["combos"] = std::move(cm);
    }
    arr.push_back(std::move(item));
  }
  j["locks"] = std::move(arr);
  return j.dump();
}

NodeLockSummary summarize_node_locks(const LockDoc& doc, const gs::api::NodeView& node) {
  NodeLockSummary s;
  s.locked_mask.assign(size_t(kCombos), 0);
  if (node.header.kind != gs::api::NodeKind::kDecision || node.header.actor < 0) return s;
  const int actor = node.header.actor;
  const int k = int(node.header.actions.size());
  if (k <= 0 || node.reach.size() < size_t(actor + 1) * size_t(kCombos)) return s;
  const float* reach = node.reach.data() + size_t(actor) * size_t(kCombos);
  const uint8_t* pres = node.present.size() >= size_t(actor + 1) * size_t(kCombos)
                            ? node.present.data() + size_t(actor) * size_t(kCombos)
                            : nullptr;

  const bool apply_class = doc.isomorphism == "apply_to_class";
  for (const auto& e : doc.locks) {
    if (!lock_entry_matches_path(e, node.header.path, node.resolved_path, apply_class)) continue;
    const int ek = int(e.strategy.size() / size_t(kCombos));
    if (ek != k) continue;
    if (e.all_runouts) s.all_runouts = true;
    const bool has_mask = e.combos.size() == size_t(kCombos);
    const bool exact_path = e.all_runouts || split_steps(e.path) == split_steps(node.header.path);
    const std::array<int, 4> perm = exact_path ? std::array<int, 4>{0, 1, 2, 3}
                                               : suit_perm_between_paths(e.path, node.header.path);
    for (int ec = 0; ec < kCombos; ++ec) {
      if (has_mask && !e.combos[size_t(ec)]) continue;
      double sum = 0;
      for (int a = 0; a < k; ++a) sum += double(e.strategy[size_t(a) * size_t(kCombos) + size_t(ec)]);
      if (sum <= 0.0) continue;
      const int nc = permute_combo_suits(ec, perm);
      if (pres && !pres[nc]) continue;
      if (reach[nc] <= 0.0f) continue;
      s.locked_mask[size_t(nc)] = 1;
    }
  }

  std::array<bool, kClasses> cls_locked{};
  int in_range_count = 0, locked_in_range_count = 0;
  for (int c = 0; c < kCombos; ++c) {
    if ((pres && !pres[c]) || reach[c] <= 0.0f) continue;
    ++in_range_count;
    s.total_combos += double(reach[c]);
    if (s.locked_mask[size_t(c)]) {
      ++locked_in_range_count;
      s.locked_combos += double(reach[c]);
      const int cls = class_of_combo()[size_t(c)];
      if (cls >= 0 && cls < kClasses) cls_locked[size_t(cls)] = true;
    }
  }
  for (int cls = 0; cls < kClasses; ++cls)
    if (cls_locked[size_t(cls)]) s.locked_classes.push_back(cls);

  s.any_locked = locked_in_range_count > 0;
  s.all_locked = in_range_count > 0 && locked_in_range_count == in_range_count;
  if (s.any_locked) {
    const std::string prefix = s.all_runouts ? "Locked (all runouts): " : "Locked: ";
    if (s.all_locked)
      s.note = prefix + "all hands";
    else
      s.note = prefix + NumberFormat::fixed(s.locked_combos, 1) + " / " + NumberFormat::fixed(s.total_combos, 1) +
               " combos";
  }
  return s;
}

LockDoc remove_lock_entries(const LockDoc& doc, const std::vector<int32_t>& bad_indices) {
  LockDoc out;
  out.isomorphism = doc.isomorphism;
  for (size_t i = 0; i < doc.locks.size(); ++i) {
    if (std::find(bad_indices.begin(), bad_indices.end(), int32_t(i)) == bad_indices.end())
      out.locks.push_back(doc.locks[i]);
  }
  return out;
}

LockConflictSheet lock_conflict_sheet(const gs::api::LockResult& r, const gs::api::LockResult& cls_check,
                                      bool class_mode, bool all_runouts) {
  LockConflictSheet s;
  s.class_mode = class_mode;
  bool any_all_runouts = all_runouts;
  for (const auto& c : r.conflicts) {
    LockConflictSheet::Row row;
    row.path = c.path;
    for (size_t i = 0; i < c.runouts.size(); ++i) row.runouts += (i ? ", " : "") + c.runouts[i];
    row.reason = c.reason;
    if (c.reason.find("all_runouts") != std::string::npos) any_all_runouts = true;
    s.rows.push_back(std::move(row));
  }
  if (class_mode) {
    // MC18: the engine's infoset is the actor's hand class. A lock must treat every combo of a class alike; the
    // reason names the class. Neither the whole-class apply nor a rebuild helps (rebuild_offer is false).
    s.title = "Hand Class Conflict";
    s.intro = "Preflop locks hold per hand class: every combo of a class must be locked alike, with the same "
              "strategy. These locks split a class:";
    s.can_apply_class = false;
    s.can_rebuild = false;
    return s;
  }
  s.title = "Suit Isomorphism Conflict";
  s.intro = "One or more locks target a suit-isomorphic runout or differ across symmetric cards:";
  s.can_apply_class = cls_check.status.ok() && cls_check.errors.empty();
  s.can_rebuild = r.rebuild_offer;
  if (any_all_runouts) s.note = "With 'All runouts', concrete runouts may differ.";
  s.rebuild_label = "Rebuild Without Isomorphism";
  if (r.rebuild_offer) {
    auto mb = [](uint64_t bytes) {
      const double m = double(bytes) / (1024.0 * 1024.0);
      return m >= 1024.0 ? NumberFormat::fixed(m / 1024.0, 2) + " GB" : NumberFormat::fixed(m, 1) + " MB";
    };
    const uint64_t delta = r.bytes_without_isomorphism > r.bytes ? r.bytes_without_isomorphism - r.bytes : 0;
    s.memory_text = "Rebuilding without suit isomorphism changes tree memory from " + mb(r.bytes) + " to " +
                    mb(r.bytes_without_isomorphism) + " (+" + mb(delta) +
                    "). The current solve restarts from iteration 0 (you are asked to save it first), then the "
                    "locks are applied.";
    s.rebuild_label = "Rebuild Without Isomorphism (+" + mb(delta) + ")";
  }
  return s;
}

// ============================================================================================================
// NodeLockModel
// ============================================================================================================

bool NodeLockModel::open(const gs::api::NodeView& node, const std::string& existing_locks_json, bool read_only,
                         bool solving, const CustomGroups& custom_groups, const ActionPalette& palette,
                         BandOrder band_order, const NumberFormat& format, const std::vector<int>& preselect_classes) {
  return open(node, parse_locks_json(existing_locks_json).value_or(LockDoc{}), read_only, solving, custom_groups,
              palette, band_order, format, preselect_classes);
}

bool NodeLockModel::open(const gs::api::NodeView& node, const LockDoc& existing_doc, bool read_only,
                         bool solving, const CustomGroups& custom_groups, const ActionPalette& palette,
                         BandOrder band_order, const NumberFormat& format, const std::vector<int>& preselect_classes) {
  const int k = int(node.header.actions.size());
  if (node.header.kind != gs::api::NodeKind::kDecision || node.header.actor < 0 || k <= 0) {
    open_ = false;
    return false;
  }
  if (node.strategy.size() < size_t(k) * size_t(kCombos) ||
      node.reach.size() < size_t(node.header.actor + 1) * size_t(kCombos)) {
    open_ = false;
    return false;
  }

  node_ = node;
  class_mode_ = node.header.board.empty();  // MC18: a preflop node (the heads-up engines' nodes have a board)
  read_only_ = read_only;
  solving_ = solving;
  custom_groups_ = custom_groups;
  palette_ = palette;
  band_order_ = band_order;
  format_ = format;
  presentation_ = LockPresentation::kAdjusted;
  criterion_ = LockSelectCriterion::kAll;
  hl_selected_ = true;
  hl_locked_ = true;
  hl_unlocked_ = false;
  mixing_threshold_pct_ = 1.0;
  expr_text_.clear();
  expr_error_.clear();
  ev_loss_ = 0;
  ev_gain_ = 0;

  display_order_ = band_permutation(node_.header.actions, band_order_);
  original_.assign(node_.strategy.begin(), node_.strategy.begin() + ptrdiff_t(size_t(k) * size_t(kCombos)));
  adjusted_ = original_;
  dont_touch_.assign(size_t(k), 0);
  target_freq_.assign(size_t(k), 0.0f);
  achieved_freq_.assign(size_t(k), 0.0f);

  existing_doc_ = existing_doc;
  const NodeLockSummary sum = summarize_node_locks(existing_doc_, node_);
  locked_ = sum.locked_mask;
  all_runouts_ = sum.all_runouts && path_has_deal_step(node_.header.path);

  // If the existing lock doc already has locked rows for this exact path, initialize `adjusted_` from them
  // (normally `node_.strategy` already equals them; on an isomorphic sibling `node_.strategy` is already
  // suit-permuted by the engine). Sync `original_` to `adjusted_` so unlocking without edits does not mark
  // combos as unlocked-modified.
  for (const auto& e : existing_doc_.locks) {
    if (!lock_entry_matches_path(e, node_.header.path)) continue;
    if (int(e.strategy.size() / size_t(kCombos)) != k) continue;
    const bool has_mask = e.combos.size() == size_t(kCombos);
    for (int c = 0; c < kCombos; ++c) {
      if (!in_range(c)) continue;
      if (has_mask && !e.combos[size_t(c)]) continue;
      double s = 0;
      for (int a = 0; a < k; ++a) s += double(e.strategy[size_t(a) * size_t(kCombos) + size_t(c)]);
      if (s <= 0) continue;
      for (int a = 0; a < k; ++a)
        adjusted_[size_t(a) * size_t(kCombos) + size_t(c)] =
            float(e.strategy[size_t(a) * size_t(kCombos) + size_t(c)] / s);
    }
  }
  original_ = adjusted_;
  initial_locked_ = locked_;
  initial_all_runouts_ = all_runouts_;

  selected_.assign(size_t(kCombos), 0);
  open_ = true;

  if (!preselect_classes.empty()) {
    for (int c = 0; c < kCombos; ++c) {
      if (!in_range(c)) continue;
      const int cls = class_of_combo()[size_t(c)];
      if (std::find(preselect_classes.begin(), preselect_classes.end(), cls) != preselect_classes.end())
        selected_[size_t(c)] = 1;
    }
  }
  if (selected_combos() <= 0.0) select_all();
  else
    reset_slider_base();
  return true;
}

std::string NodeLockModel::actor_label() const { return seat_full(node_.seats, node_.header.actor); }

std::string NodeLockModel::seat_note() const {
  if (!open_ || !class_mode_) return {};
  // Seats are numbered as the spot lists them; the solution's seat index is the actor (N-seat preflop).
  int pos = 0;
  for (size_t i = 0; i < node_.seats.size(); ++i)
    if (node_.seats[i].index == node_.header.actor) pos = int(i);
  return actor_label() + " to act · seat " + std::to_string(pos + 1) + " of " + std::to_string(node_.seats.size()) +
         " · locks hold per hand class";
}

void NodeLockModel::expand_to_classes(std::vector<uint8_t>& mask) const {
  if (!class_mode_ || mask.size() != size_t(kCombos)) return;
  const auto& coc = class_of_combo();
  std::array<bool, kClasses> any{};
  for (int c = 0; c < kCombos; ++c)
    if (mask[size_t(c)] && in_range(c)) any[coc[size_t(c)]] = true;
  for (int c = 0; c < kCombos; ++c)
    if (in_range(c)) mask[size_t(c)] = any[coc[size_t(c)]] ? 1 : 0;
}

void NodeLockModel::symmetrize_classes(std::vector<float>& rows) const {
  const int k = num_actions();
  if (!class_mode_ || rows.size() < size_t(k) * size_t(kCombos)) return;
  // The in-range combos of a class share the actor's reach preflop, so the plain mean keeps the class's
  // reach-weighted frequencies (what the sliders show).
  const auto& tab = class_table();
  std::vector<double> mean(static_cast<size_t>(k));
  for (int cl = 0; cl < kClasses; ++cl) {
    const auto& info = tab[size_t(cl)];
    std::fill(mean.begin(), mean.end(), 0.0);
    int n = 0;
    for (int i = 0; i < info.count; ++i) {
      const int c = info.combos[size_t(i)];
      if (!in_range(c)) continue;
      ++n;
      for (int a = 0; a < k; ++a) mean[size_t(a)] += double(rows[size_t(a) * size_t(kCombos) + size_t(c)]);
    }
    double sum = 0;
    for (double m : mean) sum += m;
    if (n == 0 || sum <= 0) continue;
    for (int i = 0; i < info.count; ++i) {
      const int c = info.combos[size_t(i)];
      if (!in_range(c)) continue;
      for (int a = 0; a < k; ++a) rows[size_t(a) * size_t(kCombos) + size_t(c)] = float(mean[size_t(a)] / sum);
    }
  }
}

void NodeLockModel::write_whole_classes(std::vector<float>& rows, std::vector<uint8_t>& mask) const {
  const int k = num_actions();
  if (!class_mode_ || mask.size() != size_t(kCombos) || rows.size() < size_t(k) * size_t(kCombos)) return;
  // hand_class_combos: the class's row goes into each of its 4, 6 or 12 combos (in range or not), so the
  // document passes the engine's class check whatever the actor's range holds of the class.
  for (const auto& info : class_table()) {
    int src = -1;
    for (int i = 0; i < info.count && src < 0; ++i)
      if (mask[size_t(info.combos[size_t(i)])]) src = info.combos[size_t(i)];
    if (src < 0) continue;
    for (int i = 0; i < info.count; ++i) {
      const int c = info.combos[size_t(i)];
      mask[size_t(c)] = 1;
      for (int a = 0; a < k; ++a)
        rows[size_t(a) * size_t(kCombos) + size_t(c)] = rows[size_t(a) * size_t(kCombos) + size_t(src)];
    }
  }
}

int NodeLockModel::class_count(const std::vector<uint8_t>& mask) const {
  std::array<bool, kClasses> any{};
  const auto& coc = class_of_combo();
  for (int c = 0; c < kCombos && size_t(c) < mask.size(); ++c)
    if (mask[size_t(c)] && in_range(c)) any[coc[size_t(c)]] = true;
  return int(std::count(any.begin(), any.end(), true));
}

bool NodeLockModel::in_range(int c) const {
  if (c < 0 || c >= kCombos || node_.header.actor < 0) return false;
  const size_t idx = size_t(node_.header.actor) * size_t(kCombos) + size_t(c);
  if (idx < node_.present.size() && !node_.present[idx]) return false;
  return idx < node_.reach.size() && node_.reach[idx] > 0.0f;
}

bool NodeLockModel::passes_criterion(int c) const {
  if (!in_range(c)) return false;
  if (criterion_ == LockSelectCriterion::kLocked) return locked_[size_t(c)] != 0;
  if (criterion_ == LockSelectCriterion::kUnlocked) return locked_[size_t(c)] == 0;
  return true;
}

bool NodeLockModel::combo_modified(int c) const {
  if (!in_range(c)) return false;
  const int k = num_actions();
  for (int a = 0; a < k; ++a) {
    const size_t i = size_t(a) * size_t(kCombos) + size_t(c);
    if (std::abs(adjusted_[i] - original_[i]) > 1e-4f) return true;
  }
  return false;
}

bool NodeLockModel::has_edits() const {
  if (!open_) return false;
  if (locked_ != initial_locked_ || all_runouts_ != initial_all_runouts_) return true;
  for (int c = 0; c < kCombos; ++c)
    if (combo_modified(c)) return true;
  return false;
}

void NodeLockModel::set_all_runouts(bool on) {
  if (!can_all_runouts())
    all_runouts_ = false;
  else
    all_runouts_ = on;
}

void NodeLockModel::set_mixing_threshold_pct(double pct) {
  if (!std::isfinite(pct)) return;
  mixing_threshold_pct_ = std::clamp(pct, 0.0, 100.0);
}

void NodeLockModel::set_highlights(bool selected, bool locked, bool unlocked) {
  hl_selected_ = selected;
  hl_locked_ = locked;
  hl_unlocked_ = unlocked;
}

void NodeLockModel::set_criterion(LockSelectCriterion c) {
  criterion_ = c;
  // Filter current selection to respect the new criterion.
  for (int i = 0; i < kCombos; ++i)
    if (selected_[size_t(i)] && !passes_criterion(i)) selected_[size_t(i)] = 0;
  reset_slider_base();
}

void NodeLockModel::select_all() {
  for (int c = 0; c < kCombos; ++c) selected_[size_t(c)] = passes_criterion(c) ? 1 : 0;
  reset_slider_base();
}

void NodeLockModel::clear_selection() {
  std::fill(selected_.begin(), selected_.end(), 0);
  reset_slider_base();
}

void NodeLockModel::invert_selection() {
  for (int c = 0; c < kCombos; ++c) {
    if (!passes_criterion(c)) {
      selected_[size_t(c)] = 0;
    } else {
      selected_[size_t(c)] = selected_[size_t(c)] ? 0 : 1;
    }
  }
  reset_slider_base();
}

void NodeLockModel::select_locked() {
  for (int c = 0; c < kCombos; ++c) selected_[size_t(c)] = (in_range(c) && locked_[size_t(c)]) ? 1 : 0;
  reset_slider_base();
}

void NodeLockModel::select_unlocked() {
  for (int c = 0; c < kCombos; ++c) selected_[size_t(c)] = (in_range(c) && !locked_[size_t(c)]) ? 1 : 0;
  reset_slider_base();
}

void NodeLockModel::click_class(int cls, bool toggle) {
  if (cls < 0 || cls >= kClasses) return;
  const auto& coc = class_of_combo();
  if (!toggle) {
    std::fill(selected_.begin(), selected_.end(), 0);
    for (int c = 0; c < kCombos; ++c)
      if (coc[size_t(c)] == cls && passes_criterion(c)) selected_[size_t(c)] = 1;
  } else {
    bool any_sel = false;
    for (int c = 0; c < kCombos; ++c)
      if (coc[size_t(c)] == cls && selected_[size_t(c)]) any_sel = true;
    for (int c = 0; c < kCombos; ++c)
      if (coc[size_t(c)] == cls && passes_criterion(c)) selected_[size_t(c)] = any_sel ? 0 : 1;
  }
  reset_slider_base();
}

void NodeLockModel::toggle_mini_class(int cls) { click_class(cls, true); }

void NodeLockModel::toggle_combo(int combo) {
  if (combo < 0 || combo >= kCombos || !passes_criterion(combo)) return;
  if (class_mode_) {  // a combo tile stands for its class (one infoset)
    click_class(class_of_combo()[size_t(combo)], true);
    return;
  }
  selected_[size_t(combo)] = selected_[size_t(combo)] ? 0 : 1;
  reset_slider_base();
}

std::string NodeLockModel::apply_expression(const std::string& expr) {
  expr_text_ = expr;
  expr_error_.clear();
  if (expr.empty()) {
    select_all();
    return {};
  }
  FilterSet fs;
  fs.typed = expr;
  const HandFilter hf = HandFilter::compile(fs, custom_groups_);
  if (!hf.error().empty()) {
    expr_error_ = hf.error();
    if (hf.error_pos() >= 0) expr_error_ = "Column " + std::to_string(hf.error_pos() + 1) + ": " + expr_error_;
    return expr_error_;
  }
  const std::vector<uint8_t> m = hf.mask(node_, node_.header.actor);
  apply_mask(m);
  return {};
}

void NodeLockModel::apply_mask(const std::vector<uint8_t>& mask) {
  if (mask.size() != size_t(kCombos)) return;
  for (int c = 0; c < kCombos; ++c) selected_[size_t(c)] = (mask[size_t(c)] && passes_criterion(c)) ? 1 : 0;
  expand_to_classes(selected_);  // class mode: a filter matching one combo of a class selects the class
  reset_slider_base();
}

double NodeLockModel::selected_combos() const {
  if (!open_) return 0;
  const float* reach = node_.reach.data() + size_t(node_.header.actor) * size_t(kCombos);
  double s = 0;
  for (int c = 0; c < kCombos; ++c)
    if (selected_[size_t(c)] && in_range(c)) s += double(reach[c]);
  return s;
}

double NodeLockModel::total_combos() const {
  if (!open_) return 0;
  const float* reach = node_.reach.data() + size_t(node_.header.actor) * size_t(kCombos);
  double s = 0;
  for (int c = 0; c < kCombos; ++c)
    if (in_range(c)) s += double(reach[c]);
  return s;
}

double NodeLockModel::locked_combos() const {
  if (!open_) return 0;
  const float* reach = node_.reach.data() + size_t(node_.header.actor) * size_t(kCombos);
  double s = 0;
  for (int c = 0; c < kCombos; ++c)
    if (locked_[size_t(c)] && in_range(c)) s += double(reach[c]);
  return s;
}

int NodeLockModel::unlocked_modified_combos() const {
  if (!open_) return 0;
  int n = 0;
  for (int c = 0; c < kCombos; ++c)
    if (in_range(c) && !locked_[size_t(c)] && combo_modified(c)) ++n;
  return n;
}

std::string NodeLockModel::selection_summary() const {
  const double sel = selected_combos();
  const double tot = total_combos();
  const double pct = tot > 0 ? 100.0 * sel / tot : 0.0;
  const int ncls = class_mode_ ? class_count(selected_) : 0;
  return (class_mode_ ? std::to_string(ncls) + (ncls == 1 ? " class · " : " classes · ") : std::string()) +
         NumberFormat::fixed(sel, 1) + " / " + NumberFormat::fixed(tot, 1) + " combos (" + NumberFormat::fixed(pct, 1) +
         "%)";
}

std::string NodeLockModel::status_summary() const {
  const double lk = locked_combos();
  const int unlk = unlocked_modified_combos();
  std::string s = "Locked: " + NumberFormat::fixed(lk, 1) + "c";
  if (class_mode_) {
    const int n = class_count(locked_);
    s = "Locked: " + std::to_string(n) + (n == 1 ? " class (" : " classes (") + NumberFormat::fixed(lk, 1) + "c)";
  }
  if (unlk > 0) s += " · Changed (unlocked): " + std::to_string(unlk) + " combos";
  return s;
}

void NodeLockModel::reset_slider_base() {
  slider_base_ = adjusted_;
  ev_loss_ = 0;
  ev_gain_ = 0;
  recompute_targets_from_selection();
}

void NodeLockModel::recompute_targets_from_selection() {
  const int k = num_actions();
  target_freq_.assign(size_t(k), 0.0f);
  achieved_freq_.assign(size_t(k), 0.0f);
  if (!open_ || k <= 0) return;
  const float* reach = node_.reach.data() + size_t(node_.header.actor) * size_t(kCombos);
  double tot = 0;
  std::vector<double> sum(size_t(k), 0.0);
  for (int c = 0; c < kCombos; ++c) {
    if (!selected_[size_t(c)] || !in_range(c)) continue;
    const double w = double(reach[c]);
    tot += w;
    for (int a = 0; a < k; ++a) sum[size_t(a)] += w * double(adjusted_[size_t(a) * size_t(kCombos) + size_t(c)]);
  }
  if (tot > 0) {
    for (int a = 0; a < k; ++a) {
      target_freq_[size_t(a)] = float(sum[size_t(a)] / tot);
      achieved_freq_[size_t(a)] = target_freq_[size_t(a)];
    }
  }
}

std::vector<LockSliderRow> NodeLockModel::slider_rows() const {
  std::vector<LockSliderRow> rows;
  if (!open_) return rows;
  const auto colors = palette_.colors(node_.header.actions);
  const auto inks = palette_.label_inks(node_.header.actions);
  for (int eng : display_order_) {
    LockSliderRow r;
    r.engine_action = eng;
    r.label = sized_action_label(node_.header.actions[size_t(eng)], format_);
    r.color = size_t(eng) < colors.size() ? colors[size_t(eng)] : Rgb{};
    r.ink = size_t(eng) < inks.size() ? inks[size_t(eng)] : Rgb{};
    r.pct = size_t(eng) < achieved_freq_.size() ? double(achieved_freq_[size_t(eng)]) * 100.0 : 0.0;
    r.dont_touch = size_t(eng) < dont_touch_.size() && dont_touch_[size_t(eng)] != 0;
    rows.push_back(std::move(r));
  }
  return rows;
}

bool NodeLockModel::set_dont_touch(int display_index, bool on) {
  if (!can_edit() || display_index < 0 || size_t(display_index) >= display_order_.size()) return false;
  const int eng = display_order_[size_t(display_index)];
  dont_touch_[size_t(eng)] = on ? 1 : 0;
  reset_slider_base();
  return true;
}

bool NodeLockModel::move_slider(int display_index, double pct_0_to_100) {
  if (!can_edit() || display_index < 0 || size_t(display_index) >= display_order_.size()) return false;
  if (selected_combos() <= 0.0) return false;
  const int eng = display_order_[size_t(display_index)];
  if (dont_touch_[size_t(eng)]) return false;
  const int k = num_actions();
  if (k <= 1) return false;

  // Compute locked (dont_touch) mass over the selection from slider_base_.
  const float* reach = node_.reach.data() + size_t(node_.header.actor) * size_t(kCombos);
  double sel_tot = 0, fixed_mass = 0;
  std::vector<double> base_freq(size_t(k), 0.0);
  for (int c = 0; c < kCombos; ++c) {
    if (!selected_[size_t(c)] || !in_range(c)) continue;
    const double w = double(reach[c]);
    sel_tot += w;
    for (int a = 0; a < k; ++a) base_freq[size_t(a)] += w * double(slider_base_[size_t(a) * size_t(kCombos) + size_t(c)]);
  }
  if (sel_tot <= 0) return false;
  for (int a = 0; a < k; ++a) {
    base_freq[size_t(a)] /= sel_tot;
    if (dont_touch_[size_t(a)]) fixed_mass += base_freq[size_t(a)];
  }
  const double movable_budget = std::max(0.0, 1.0 - fixed_mass);
  int movable_others = 0;
  for (int a = 0; a < k; ++a)
    if (a != eng && !dont_touch_[size_t(a)]) ++movable_others;
  if (movable_others == 0) return false;  // only one movable action: cannot move alone

  const double want = std::clamp(pct_0_to_100 / 100.0, 0.0, movable_budget);
  const double rem = std::max(0.0, movable_budget - want);

  // Distribute `rem` among other movable actions proportionally to their current target_freq_ (or base_freq).
  double other_sum = 0;
  for (int a = 0; a < k; ++a)
    if (a != eng && !dont_touch_[size_t(a)]) other_sum += double(target_freq_[size_t(a)]);
  const bool use_target = other_sum > 1e-9;
  if (!use_target) {
    for (int a = 0; a < k; ++a)
      if (a != eng && !dont_touch_[size_t(a)]) other_sum += base_freq[size_t(a)];
  }

  std::vector<float> new_target(size_t(k), 0.0f);
  for (int a = 0; a < k; ++a) {
    if (dont_touch_[size_t(a)]) {
      new_target[size_t(a)] = float(base_freq[size_t(a)]);
    } else if (a == eng) {
      new_target[size_t(a)] = float(want);
    } else if (other_sum > 1e-9) {
      const double ref = use_target ? double(target_freq_[size_t(a)]) : base_freq[size_t(a)];
      new_target[size_t(a)] = float(rem * (ref / other_sum));
    } else {
      new_target[size_t(a)] = float(rem / double(movable_others));
    }
  }

  // Call the engine's EV-aware strategy redistribution helper (E10).
  gs::api::LockAdjust req;
  req.strategy = slider_base_;
  req.action_ev = node_.action_ev;
  req.weights.assign(reach, reach + kCombos);
  req.selected = selected_;
  req.target = new_target;
  req.dont_touch = dont_touch_;
  req.mixing_threshold = (mixing_threshold_pct_ / 100.0) * std::max(0.0, double(node_.header.pot));

  const gs::api::LockAdjustResult res = gs::api::adjust_lock_strategy(req);
  if (!res.status.ok()) return false;

  adjusted_ = res.strategy;
  // Class mode: the combos of a class share reach and action values, so the moves already agree within a class
  // (mc18_frequency_lock); the mean removes float drift and any tie the mixing threshold split.
  symmetrize_classes(adjusted_);
  target_freq_ = new_target;
  achieved_freq_ = res.achieved;
  ev_loss_ = res.ev_loss;
  ev_gain_ = res.ev_gain;
  return true;
}

void NodeLockModel::set_selection_to_action(int engine_action) {
  if (!can_edit()) return;
  const int k = num_actions();
  if (engine_action < 0 || engine_action >= k) return;
  for (int c = 0; c < kCombos; ++c) {
    if (!selected_[size_t(c)] || !in_range(c)) continue;
    for (int a = 0; a < k; ++a)
      adjusted_[size_t(a) * size_t(kCombos) + size_t(c)] = (a == engine_action) ? 1.0f : 0.0f;
  }
  reset_slider_base();
}

void NodeLockModel::lock_selected() {
  if (!can_edit()) return;
  for (int c = 0; c < kCombos; ++c)
    if (selected_[size_t(c)] && in_range(c)) locked_[size_t(c)] = 1;
  reset_slider_base();
}

void NodeLockModel::unlock_selected() {
  if (!can_edit()) return;
  for (int c = 0; c < kCombos; ++c)
    if (selected_[size_t(c)] && in_range(c)) locked_[size_t(c)] = 0;
  reset_slider_base();
}

void NodeLockModel::revert_selected() {
  if (!can_edit()) return;
  const int k = num_actions();
  for (int c = 0; c < kCombos; ++c) {
    if (!selected_[size_t(c)] || !in_range(c)) continue;
    for (int a = 0; a < k; ++a) {
      const size_t i = size_t(a) * size_t(kCombos) + size_t(c);
      adjusted_[i] = original_[i];
    }
  }
  reset_slider_base();
}

void NodeLockModel::revert_all() {
  if (!can_edit()) return;
  const int k = num_actions();
  for (int c = 0; c < kCombos; ++c) {
    if (!in_range(c)) continue;
    for (int a = 0; a < k; ++a) {
      const size_t i = size_t(a) * size_t(kCombos) + size_t(c);
      adjusted_[i] = original_[i];
    }
  }
  reset_slider_base();
}

void NodeLockModel::lock_all() {
  if (!can_edit()) return;
  for (int c = 0; c < kCombos; ++c)
    if (in_range(c)) locked_[size_t(c)] = 1;
  reset_slider_base();
}

void NodeLockModel::unlock_all() {
  if (!can_edit()) return;
  std::fill(locked_.begin(), locked_.end(), 0);
  reset_slider_base();
}

std::string NodeLockModel::ev_cost_text() const {
  if (!has_action_ev()) return "EV cost: no per-action EVs yet (Refresh values to enable EV-aware moves)";
  const double net = ev_gain_ - ev_loss_;
  const double pot = double(node_.header.pot);
  const std::string sign = net > 1e-6 ? "+" : "";
  return "Net EV: " + sign + format_.ev(net, pot) + " (loss " + format_.ev(ev_loss_, pot) + ", gain " +
         format_.ev(ev_gain_, pot) + ")";
}

std::string NodeLockModel::copy_strategy_json() const {
  if (!open_) return {};
  LockDoc d;
  LockEntry e;
  e.path = all_runouts_ ? canonical_template_path(node_.header.path) : node_.header.path;
  e.all_runouts = all_runouts_;
  e.lock = true;
  for (const auto& a : node_.header.actions) e.actions.push_back(a.token);
  e.strategy = adjusted_;
  e.combos.assign(size_t(kCombos), 0);
  for (int c = 0; c < kCombos; ++c) e.combos[size_t(c)] = in_range(c) ? 1 : 0;
  d.locks.push_back(std::move(e));
  return format_locks_json(d);
}

std::string NodeLockModel::paste_strategy(std::string_view text) {
  if (!can_edit()) return "Node locking is read-only";
  const int k = num_actions();
  // Trim leading whitespace
  size_t pos = 0;
  while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\r' || text[pos] == '\n')) ++pos;
  if (pos >= text.size()) return "Clipboard is empty";

  if (text[pos] == '{') {
    std::string err;
    const auto parsed = parse_locks_json(text.substr(pos), &err);
    if (!parsed) return "Invalid strategy JSON: " + err;
    if (parsed->locks.empty()) return "Strategy JSON contains no lock entries";
    const LockEntry& e = parsed->locks.front();
    const int ek = int(e.strategy.size() / size_t(kCombos));
    if (ek != k)
      return "Action count mismatch: pasted " + std::to_string(ek) + ", node has " + std::to_string(k);
    // `actions` guards against a strategy written for another tree (gui_contracts.md §4.13): X/B33 pasted on
    // X/B75 has as many actions but other sizes.
    if (!e.actions.empty()) {
      std::vector<std::string> tokens;
      for (const auto& a : node_.header.actions) tokens.push_back(a.token);
      if (e.actions != tokens) {
        auto join = [](const std::vector<std::string>& v) {
          std::string out;
          for (const auto& t : v) out += (out.empty() ? "" : " ") + t;
          return out;
        };
        return "Actions do not match: pasted " + join(e.actions) + ", node has " + join(tokens);
      }
    }
    const bool has_mask = e.combos.size() == size_t(kCombos);
    for (int c = 0; c < kCombos; ++c) {
      if (!in_range(c)) continue;
      if (has_mask && !e.combos[size_t(c)]) continue;
      double sum = 0;
      for (int a = 0; a < k; ++a) {
        const double v = double(e.strategy[size_t(a) * size_t(kCombos) + size_t(c)]);
        if (!std::isfinite(v) || v < 0) return "Strategy contains negative or non-finite values";
        sum += v;
      }
      if (sum <= 0) continue;
      for (int a = 0; a < k; ++a)
        adjusted_[size_t(a) * size_t(kCombos) + size_t(c)] =
            float(double(e.strategy[size_t(a) * size_t(kCombos) + size_t(c)]) / sum);
    }
    symmetrize_classes(adjusted_);  // class mode: a per-combo paste becomes its classes' means
    reset_slider_base();
    return {};
  }

  // Fallback: whitespace-separated set_strategy floats (optional leading "set_strategy <node>" tokens).
  std::istringstream iss(std::string(text.substr(pos)));
  std::vector<double> vals;
  std::string tok;
  while (iss >> tok) {
    char* end = nullptr;
    const double v = std::strtod(tok.c_str(), &end);
    if (end && *end == '\0' && std::isfinite(v)) vals.push_back(v);
  }
  if (vals.size() != size_t(k) * size_t(kCombos))
    return "Expected " + std::to_string(k * kCombos) + " numbers (or gs.locks/1 JSON), got " +
           std::to_string(vals.size());
  for (int c = 0; c < kCombos; ++c) {
    if (!in_range(c)) continue;
    double sum = 0;
    for (int a = 0; a < k; ++a) {
      const double v = vals[size_t(a) * size_t(kCombos) + size_t(c)];
      if (v < 0) return "Strategy contains negative values";
      sum += v;
    }
    if (sum <= 0) continue;
    for (int a = 0; a < k; ++a)
      adjusted_[size_t(a) * size_t(kCombos) + size_t(c)] =
          float(vals[size_t(a) * size_t(kCombos) + size_t(c)] / sum);
  }
  symmetrize_classes(adjusted_);
  reset_slider_base();
  return {};
}

LockDoc NodeLockModel::build_locks_doc(std::string_view isomorphism_policy) const {
  LockDoc out;
  out.isomorphism = std::string(isomorphism_policy.empty() ? "reject" : isomorphism_policy);
  if (!open_) return out;

  // Keep locks for OTHER nodes unchanged; replace any existing lock matching this node (or its isomorphic class).
  // "This card" on a runout an all-runouts lock covers keeps that lock (the other runouts stay locked) and adds
  // this runout's own entry after it: later entries win on their instance (gui_contracts.md §4.13).
  const bool apply_class = existing_doc_.isomorphism == "apply_to_class";
  for (const auto& e : existing_doc_.locks) {
    if (!e.lock) continue;
    if (!all_runouts_ && e.all_runouts) {
      out.locks.push_back(e);
      continue;
    }
    if (lock_entry_matches_path(e, node_.header.path, node_.resolved_path, apply_class)) continue;
    if (all_runouts_ && canonical_template_path(e.path) == canonical_template_path(node_.header.path)) continue;
    out.locks.push_back(e);
  }

  const int k = num_actions();
  std::vector<std::string> tokens;
  tokens.reserve(size_t(k));
  for (const auto& a : node_.header.actions) tokens.push_back(a.token);

  const std::string target_path = all_runouts_ ? canonical_template_path(node_.header.path) : node_.header.path;

  std::vector<uint8_t> lock_combos(size_t(kCombos), 0);
  std::vector<uint8_t> unlock_combos(size_t(kCombos), 0);
  int n_locked = 0, n_unlocked_mod = 0;
  for (int c = 0; c < kCombos; ++c) {
    if (!in_range(c)) continue;
    if (locked_[size_t(c)]) {
      lock_combos[size_t(c)] = 1;
      ++n_locked;
    } else if (combo_modified(c)) {
      unlock_combos[size_t(c)] = 1;
      ++n_unlocked_mod;
    }
  }

  std::vector<float> lock_rows = adjusted_;
  if (all_runouts_) n_locked += extend_all_runouts_rows(lock_rows, lock_combos);
  std::vector<float> unlock_rows = adjusted_;
  write_whole_classes(lock_rows, lock_combos);
  write_whole_classes(unlock_rows, unlock_combos);

  if (n_locked > 0) {
    LockEntry e;
    e.path = target_path;
    e.all_runouts = all_runouts_;
    e.lock = true;
    e.actions = tokens;
    e.strategy = std::move(lock_rows);
    e.combos = std::move(lock_combos);
    out.locks.push_back(std::move(e));
  }
  if (n_unlocked_mod > 0) {
    LockEntry e;
    e.path = target_path;
    e.all_runouts = all_runouts_;
    e.lock = false;  // E10b: change strategy without locking
    e.actions = tokens;
    e.strategy = std::move(unlock_rows);
    e.combos = std::move(unlock_combos);
    out.locks.push_back(std::move(e));
  }
  return out;
}

int NodeLockModel::extend_all_runouts_rows(std::vector<float>& rows, std::vector<uint8_t>& mask) const {
  // An all-runouts lock is edited on one runout, where some combos are dead (they hold a card dealt on this
  // path, or the actor never reaches here with them) but live on other runouts. Without this, Lock All would
  // leave them unlocked everywhere and every save from another runout would shrink the lock.
  const int k = num_actions();
  int added = 0;
  auto set_row = [&](int c, const float* src, size_t stride) {
    double sum = 0;
    for (int a = 0; a < k; ++a) sum += double(src[size_t(a) * stride]);
    if (sum <= 0) return false;
    for (int a = 0; a < k; ++a) rows[size_t(a) * size_t(kCombos) + size_t(c)] = float(double(src[size_t(a) * stride]) / sum);
    mask[size_t(c)] = 1;
    ++added;
    return true;
  };
  // 1. Keep what the existing all-runouts lock holds for combos that are not live here.
  const std::string tmpl = canonical_template_path(node_.header.path);
  for (const auto& e : existing_doc_.locks) {
    if (!e.lock || !e.all_runouts || canonical_template_path(e.path) != tmpl) continue;
    if (int(e.strategy.size() / size_t(kCombos)) != k) continue;
    const bool has_mask = e.combos.size() == size_t(kCombos);
    for (int c = 0; c < kCombos; ++c) {
      if (in_range(c) || mask[size_t(c)] || (has_mask && !e.combos[size_t(c)])) continue;
      set_row(c, e.strategy.data() + size_t(c), size_t(kCombos));
    }
  }
  // 2. Combos dead here only because they hold a card dealt on this path: take the locked row of the combo with
  // that card's suit swapped for another (the same hand on this runout, up to suits).
  std::vector<int> dealt;
  for (const auto& step : split_steps(node_.header.path))
    if (is_deal_step(step) && step != "D*")
      if (const auto card = parse_card(std::string_view(step).substr(1))) dealt.push_back(*card);
  if (dealt.empty()) return added;
  for (int c = 0; c < kCombos; ++c) {
    if (in_range(c) || mask[size_t(c)]) continue;
    const ComboCards cc = combo_table()[size_t(c)];
    int blocker = -1;
    for (const int d : dealt)
      if (cc.lo == d || cc.hi == d) blocker = d;
    if (blocker < 0) continue;
    const int from = card_suit(blocker);
    for (int to = 0; to < 4; ++to) {
      if (to == from) continue;
      std::array<int, 4> perm = {0, 1, 2, 3};
      perm[size_t(from)] = to;
      perm[size_t(to)] = from;
      const int twin = permute_combo_suits(c, perm);
      if (!in_range(twin) || !mask[size_t(twin)]) continue;
      if (set_row(c, rows.data() + size_t(twin), size_t(kCombos))) break;
    }
  }
  return added;
}

std::string NodeLockModel::save_problem() const {
  // "This card" cannot release, on one runout, combos an all-runouts lock holds (the engine refuses an unlock
  // entry under a lock): say so instead of writing a document the engine rejects.
  if (!open_ || all_runouts_) return {};
  const int k = num_actions();
  const std::string tmpl = canonical_template_path(node_.header.path);
  int held = 0;
  for (const auto& e : existing_doc_.locks) {
    if (!e.lock || !e.all_runouts || canonical_template_path(e.path) != tmpl) continue;
    if (int(e.strategy.size() / size_t(kCombos)) != k) continue;
    const bool has_mask = e.combos.size() == size_t(kCombos);
    for (int c = 0; c < kCombos; ++c)
      if (in_range(c) && !locked_[size_t(c)] && (!has_mask || e.combos[size_t(c)])) ++held;
  }
  if (held == 0) return {};
  return std::to_string(held) + " unlocked combo(s) are locked on all runouts. Turn on All runouts to unlock "
         "them everywhere, or keep them locked on this card.";
}

std::string NodeLockModel::build_locks_json(std::string_view isomorphism_policy) const {
  return format_locks_json(build_locks_doc(isomorphism_policy));
}

std::string NodeLockModel::build_current_node_locks_json(std::string_view isomorphism_policy) const {
  LockDoc out;
  out.isomorphism = std::string(isomorphism_policy.empty() ? "reject" : isomorphism_policy);
  if (!open_) return format_locks_json(out);

  const int k = num_actions();
  std::vector<std::string> tokens;
  tokens.reserve(size_t(k));
  for (const auto& a : node_.header.actions) tokens.push_back(a.token);

  const std::string target_path = all_runouts_ ? canonical_template_path(node_.header.path) : node_.header.path;
  std::vector<uint8_t> lock_combos(size_t(kCombos), 0);
  std::vector<uint8_t> unlock_combos(size_t(kCombos), 0);
  int n_locked = 0, n_unlocked_mod = 0;
  for (int c = 0; c < kCombos; ++c) {
    if (!in_range(c)) continue;
    if (locked_[size_t(c)]) {
      lock_combos[size_t(c)] = 1;
      ++n_locked;
    } else if (combo_modified(c)) {
      unlock_combos[size_t(c)] = 1;
      ++n_unlocked_mod;
    }
  }
  std::vector<float> lock_rows = adjusted_, unlock_rows = adjusted_;
  write_whole_classes(lock_rows, lock_combos);
  write_whole_classes(unlock_rows, unlock_combos);
  if (n_locked > 0) {
    LockEntry e;
    e.path = target_path;
    e.all_runouts = all_runouts_;
    e.lock = true;
    e.actions = tokens;
    e.strategy = std::move(lock_rows);
    e.combos = std::move(lock_combos);
    out.locks.push_back(std::move(e));
  }
  if (n_unlocked_mod > 0) {
    LockEntry e;
    e.path = target_path;
    e.all_runouts = all_runouts_;
    e.lock = false;
    e.actions = tokens;
    e.strategy = std::move(unlock_rows);
    e.combos = std::move(unlock_combos);
    out.locks.push_back(std::move(e));
  }
  return format_locks_json(out);
}

gs::api::NodeView NodeLockModel::adjusted_node_view() const {
  gs::api::NodeView v = node_;
  if (!open_) return v;
  v.strategy = adjusted_;
  // Recompute actor range-level action frequencies & combos for the adjusted strategy.
  const int k = num_actions();
  const int actor = node_.header.actor;
  const float* reach = node_.reach.data() + size_t(actor) * size_t(kCombos);
  v.action_combos.assign(size_t(k), 0.0);
  v.action_freq.assign(size_t(k), 0.0);
  v.action_freq_real.clear();
  double tot = 0;
  for (int c = 0; c < kCombos; ++c) {
    if (!in_range(c)) continue;
    const double w = double(reach[c]);
    tot += w;
    for (int a = 0; a < k; ++a)
      v.action_combos[size_t(a)] += w * double(adjusted_[size_t(a) * size_t(kCombos) + size_t(c)]);
  }
  for (int a = 0; a < k; ++a) v.action_freq[size_t(a)] = tot > 0 ? v.action_combos[size_t(a)] / tot : 0.0;
  // The actor's EVs under the adjusted strategy (Compare's EV / EV Diff modes): each combo's EV is its
  // per-action EVs weighted by the new frequencies; the range EV moves by the reach-weighted change. The
  // opponents' EVs are left as they are (they need a new value pass).
  const size_t base = size_t(actor) * size_t(kCombos);
  if (node_.action_ev.size() >= size_t(k) * size_t(kCombos) && v.ev.size() >= base + size_t(kCombos)) {
    double wsum = 0, dsum = 0;
    for (int c = 0; c < kCombos; ++c) {
      if (!in_range(c)) continue;
      double ev = 0;
      for (int a = 0; a < k; ++a) {
        const size_t i = size_t(a) * size_t(kCombos) + size_t(c);
        ev += double(adjusted_[i]) * double(node_.action_ev[i]);
      }
      const double w = double(reach[c]);
      dsum += w * (ev - double(v.ev[base + size_t(c)]));
      wsum += w;
      v.ev[base + size_t(c)] = float(ev);
    }
    if (wsum > 0 && size_t(actor) < v.seat_ev.size()) v.seat_ev[size_t(actor)] += dsum / wsum;
  }
  return v;
}

std::vector<float> NodeLockModel::ev_mistakes() const {
  std::vector<float> m(size_t(kCombos), 0.0f);
  if (!open_ || node_.action_ev.empty()) return m;
  const int k = num_actions();
  if (node_.action_ev.size() < size_t(k) * size_t(kCombos)) return m;
  for (int c = 0; c < kCombos; ++c) {
    if (!in_range(c)) continue;
    double best = -1e300;
    double cur = 0;
    for (int a = 0; a < k; ++a) {
      const size_t i = size_t(a) * size_t(kCombos) + size_t(c);
      const double ev = double(node_.action_ev[i]);
      if (ev > best) best = ev;
      cur += double(adjusted_[i]) * ev;
    }
    if (best > -1e200) m[size_t(c)] = float(std::max(0.0, best - cur));
  }
  return m;
}

bool NodeLockModel::shows_heat() const {
  return presentation_ == LockPresentation::kEquity || presentation_ == LockPresentation::kEv ||
         presentation_ == LockPresentation::kEvMistakes;
}

HeatScale NodeLockModel::active_heat_scale() const {
  if (!open_) return {};
  if (presentation_ == LockPresentation::kEvMistakes) {
    const auto m = ev_mistakes();
    double hi = 0;
    for (int c = 0; c < kCombos; ++c)
      if (in_range(c)) hi = std::max(hi, double(m[size_t(c)]));
    if (hi < 1e-4) hi = std::max(1.0, double(node_.header.pot) * 0.05);
    // Diverging scale mapped inverted in build_grid() and active_heat_legend(): 0 mistake -> t=1 (green),
    // hi mistake -> t=0 (red in Light / purple in Dark).
    HeatScale sc;
    sc.kind = HeatScale::Kind::kDiverging;
    sc.palette = palette_.heat;
    sc.lower = 0.0;
    sc.centre = hi * 0.5;
    sc.upper = hi;
    return sc;
  }
  const ViewMode vm = presentation_ == LockPresentation::kEquity ? ViewMode::kEquity : ViewMode::kEv;
  const int actor = node_.header.actor;
  const auto cls = class_grid(node_, actor);
  std::vector<double> vals;
  for (const auto& c : cls) {
    if (c.combos <= 0) continue;
    if (vm == ViewMode::kEquity && c.equity) vals.push_back(*c.equity);
    if (vm == ViewMode::kEv && c.ev) vals.push_back(*c.ev);
  }
  const double range_ev =
      size_t(actor) < node_.seat_ev.size() ? node_.seat_ev[size_t(actor)] : double(node_.header.pot) * 0.5;
  return value_heat_scale(vm, vals, range_ev, double(node_.header.pot), palette_.heat);
}

HeatLegend NodeLockModel::active_heat_legend(const NumberFormat& format) const {
  if (!open_) return {};
  const HeatScale sc = active_heat_scale();
  const double pot = double(node_.header.pot);
  if (presentation_ == LockPresentation::kEvMistakes) {
    HeatLegend l;
    l.stops.reserve(size_t(kLegendStops));
    // Match build_grid()'s inverted mapping: 0.00 (left) -> t = 1 (green), hi (right) -> t = 0 (red / purple).
    for (int i = 0; i < kLegendStops; ++i)
      l.stops.push_back(sc.color_at(1.0 - double(i) / double(kLegendStops - 1)));
    l.low = format.ev(sc.lower, pot);
    l.mid = format.ev(sc.centre, pot);
    l.high = format.ev(sc.upper, pot);
    l.description = "EV mistakes (max action EV minus adjusted strategy EV)";
    return l;
  }
  const ViewMode vm = presentation_ == LockPresentation::kEquity ? ViewMode::kEquity : ViewMode::kEv;
  return heat_legend(sc, vm, format, pot);
}

GridModel NodeLockModel::build_grid() const {
  if (!open_) return {};
  GridOptions opt;
  opt.seat = node_.header.actor;
  opt.band_order = band_order_;
  opt.fill_by_weight = fill_by_weight_;
  opt.palette = palette_;
  opt.format = format_;

  if (presentation_ == LockPresentation::kAdjusted) {
    opt.mode = ViewMode::kStrategy;
    return gs::app::build_grid(adjusted_node_view(), opt);
  }
  if (presentation_ == LockPresentation::kOriginal) {
    opt.mode = ViewMode::kStrategy;
    return gs::app::build_grid(node_, opt);
  }
  if (presentation_ == LockPresentation::kEquity) {
    opt.mode = ViewMode::kEquity;
    return gs::app::build_grid(node_, opt);
  }
  if (presentation_ == LockPresentation::kEv) {
    opt.mode = ViewMode::kEv;
    return gs::app::build_grid(node_, opt);
  }

  // kEvMistakes: build a custom heat grid over per-combo EV mistakes (max_a EV_a - sum_a s_a EV_a).
  gs::api::NodeView mv = adjusted_node_view();
  const auto mistakes = ev_mistakes();
  const int actor = node_.header.actor;
  const float* reach = node_.reach.data() + size_t(actor) * size_t(kCombos);
  const auto classes = class_grid(mv, actor);
  const HeatScale sc = active_heat_scale();

  GridModel g;
  g.columns = kGridSize;
  g.seat = actor;
  g.actor_shown = true;
  g.iteration = node_.iteration;
  g.title = actor_label() + "   EV mistakes";
  g.combos = total_combos();
  g.actions = whole_range_chips();
  g.cells.resize(kClasses);

  std::array<double, kClasses> cls_mistake{}, cls_w{};
  const auto& coc = class_of_combo();
  for (int c = 0; c < kCombos; ++c) {
    if (!in_range(c)) continue;
    const int cl = coc[size_t(c)];
    if (cl < 0 || cl >= kClasses) continue;
    cls_mistake[size_t(cl)] += double(reach[c]) * double(mistakes[size_t(c)]);
    cls_w[size_t(cl)] += double(reach[c]);
  }
  const double pot = double(node_.header.pot);
  const auto& ctab = class_table();
  for (int cl = 0; cl < kClasses; ++cl) {
    GridCell& cell = g.cells[size_t(cl)];
    cell.cls = cl;
    cell.label = ctab[size_t(cl)].name;
    cell.light_backdrop = (cl / kGridSize) == (cl % kGridSize);
    cell.combos = classes[size_t(cl)].combos;
    if (classes[size_t(cl)].live_combos == 0) {
      cell.state = CellState::kBlocked;
      cell.text_color = {0, 0, 0};
    } else if (cls_w[size_t(cl)] <= 0.0) {
      cell.state = CellState::kNotInRange;
      cell.text_color = {0, 0, 0};
    } else {
      cell.state = CellState::kInRange;
      cell.fill = 1.0f;
      const double avg = cls_mistake[size_t(cl)] / cls_w[size_t(cl)];
      if (!node_.action_ev.empty()) {
        // Higher mistake -> t = 0 (red / purple); 0 mistake -> t = 1 (green), matching active_heat_legend().
        const double t =
            sc.upper > sc.lower ? std::clamp(1.0 - (avg - sc.lower) / (sc.upper - sc.lower), 0.0, 1.0) : 1.0;
        cell.background = sc.color_at(t);
        cell.text_color = cell.background.legible_text();
        cell.corner = format_.ev(avg, pot);
      } else {
        cell.background = {140, 140, 140};
        cell.text_color = {0, 0, 0};
      }
    }
  }
  return g;
}

std::vector<int> NodeLockModel::selected_classes() const {
  std::vector<int> out;
  if (!open_ || !hl_selected_) return out;
  std::array<bool, kClasses> has{};
  const auto& coc = class_of_combo();
  for (int c = 0; c < kCombos; ++c)
    if (selected_[size_t(c)] && in_range(c)) has[coc[size_t(c)]] = true;
  for (int i = 0; i < kClasses; ++i)
    if (has[size_t(i)]) out.push_back(i);
  return out;
}

std::vector<int> NodeLockModel::locked_classes() const {
  std::vector<int> out;
  if (!open_ || !hl_locked_) return out;
  std::array<bool, kClasses> has{};
  const auto& coc = class_of_combo();
  for (int c = 0; c < kCombos; ++c)
    if (locked_[size_t(c)] && in_range(c)) has[coc[size_t(c)]] = true;
  for (int i = 0; i < kClasses; ++i)
    if (has[size_t(i)]) out.push_back(i);
  return out;
}

std::vector<int> NodeLockModel::unlocked_classes() const {
  std::vector<int> out;
  if (!open_ || !hl_unlocked_) return out;
  std::array<bool, kClasses> has{};
  const auto& coc = class_of_combo();
  for (int c = 0; c < kCombos; ++c)
    if (!locked_[size_t(c)] && in_range(c)) has[coc[size_t(c)]] = true;
  for (int i = 0; i < kClasses; ++i)
    if (has[size_t(i)]) out.push_back(i);
  return out;
}

std::vector<float> NodeLockModel::mini_grid_weights() const {
  std::vector<float> w(kClasses, 0.0f);
  if (!open_) return w;
  std::array<int, kClasses> tot{}, sel{};
  const auto& coc = class_of_combo();
  for (int c = 0; c < kCombos; ++c) {
    if (!in_range(c)) continue;
    const int cl = coc[size_t(c)];
    ++tot[size_t(cl)];
    if (selected_[size_t(c)]) ++sel[size_t(cl)];
  }
  for (int cl = 0; cl < kClasses; ++cl)
    if (tot[size_t(cl)] > 0) w[size_t(cl)] = float(sel[size_t(cl)]) / float(tot[size_t(cl)]);
  return w;
}

std::vector<ActionChip> NodeLockModel::whole_range_chips() const {
  if (!open_) return {};
  GridOptions opt;
  opt.mode = ViewMode::kStrategy;
  opt.seat = node_.header.actor;
  opt.band_order = band_order_;
  opt.palette = palette_;
  opt.format = format_;
  return action_chips(adjusted_node_view(), opt);
}

std::vector<ActionChip> NodeLockModel::selection_preview_chips() const {
  if (!open_) return {};
  GridOptions opt;
  opt.mode = ViewMode::kStrategy;
  opt.seat = node_.header.actor;
  opt.band_order = band_order_;
  opt.palette = palette_;
  opt.format = format_;
  return action_chips(adjusted_node_view(), opt, &selected_);
}

LockTileView NodeLockModel::combo_tiles(int cls) const {
  LockTileView tv;
  if (!open_ || cls < 0 || cls >= kClasses) {
    tv.tiles.empty_text = "Hover a hand in the grid (click a tile to select)";
    return tv;
  }
  ComboTileOptions opt;
  opt.band_order = band_order_;
  opt.palette = palette_;
  opt.format = format_;
  opt.scale = active_heat_scale();
  const gs::api::NodeView v =
      presentation_ == LockPresentation::kOriginal ? node_ : adjusted_node_view();
  if (presentation_ == LockPresentation::kEquity)
    opt.mode = ViewMode::kEquity;
  else if (presentation_ == LockPresentation::kEv)
    opt.mode = ViewMode::kEv;
  else
    opt.mode = ViewMode::kStrategy;

  tv.tiles = gs::app::combo_tiles(v, node_.header.actor, cls, opt);
  tv.combos.reserve(tv.tiles.tiles.size());
  tv.selected.reserve(tv.tiles.tiles.size());
  tv.locked.reserve(tv.tiles.tiles.size());
  const auto mistakes = presentation_ == LockPresentation::kEvMistakes ? ev_mistakes() : std::vector<float>{};
  const double pot = double(node_.header.pot);
  for (auto& tile : tv.tiles.tiles) {
    const int c = tile.combo;
    tv.combos.push_back(c);
    tv.selected.push_back(c >= 0 && c < kCombos ? selected_[size_t(c)] : 0);
    tv.locked.push_back(c >= 0 && c < kCombos ? locked_[size_t(c)] : 0);
    if (presentation_ == LockPresentation::kEvMistakes && tile.state == 0 && c >= 0 && c < kCombos &&
        !node_.action_ev.empty()) {
      const std::string v = format_.ev(double(mistakes[size_t(c)]), pot);  // an EV loss: never negative
      tile.lines.push_back({"Mistake", v, false, {}, "Err", live::widest_like(v, false)});
    }
  }
  return tv;
}

RangeExplorer NodeLockModel::explorer_for_selection(const ExplorerSettings& settings) const {
  if (!open_) return {};
  ExplorerInput in;
  in.settings = settings;
  in.settings.custom = custom_groups_;
  in.palette = palette_;
  in.band_order = band_order_;
  const gs::api::NodeView v = adjusted_node_view();
  return range_explorer(&v, in);
}

void NodeLockModel::set_appearance(const ActionPalette& palette, BandOrder band_order, const NumberFormat& format) {
  palette_ = palette;
  band_order_ = band_order;
  format_ = format;
  if (open_) display_order_ = band_permutation(node_.header.actions, band_order_);
}

void NodeLockModel::update_node_values(const gs::api::NodeView& refreshed) {
  if (!open_ || refreshed.header.path != node_.header.path) return;
  if (!refreshed.ev.empty()) node_.ev = refreshed.ev;
  if (!refreshed.equity.empty()) node_.equity = refreshed.equity;
  if (!refreshed.eqr.empty()) node_.eqr = refreshed.eqr;
  if (!refreshed.action_ev.empty()) node_.action_ev = refreshed.action_ev;
  if (!refreshed.seat_ev.empty()) node_.seat_ev = refreshed.seat_ev;
  if (!refreshed.seat_equity.empty()) node_.seat_equity = refreshed.seat_equity;
  if (!refreshed.made_category.empty()) node_.made_category = refreshed.made_category;
  if (!refreshed.draw_flags.empty()) node_.draw_flags = refreshed.draw_flags;
  node_.values_iteration = refreshed.values_iteration;
  node_.values_stale = refreshed.values_stale;
}

}  // namespace gs::app
