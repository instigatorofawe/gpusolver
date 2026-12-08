#include "app/tree_editor_model.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <nlohmann/json.hpp>

#include "app/format.hpp"
#include "app/spot_setup.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"

namespace gs::app {

using Json = nlohmann::json;

namespace {

std::string trim(std::string_view s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return std::string(s.substr(a, b - a));
}

std::string street_title(gs::api::Street st) {
  switch (st) {
    case gs::api::Street::kPreflop: return "Preflop";
    case gs::api::Street::kFlop: return "Flop";
    case gs::api::Street::kTurn: return "Turn";
    case gs::api::Street::kRiver: return "River";
  }
  return "Street";
}

std::string chance_title(gs::api::Street st) {
  switch (st) {
    case gs::api::Street::kPreflop: return "FLOP";
    case gs::api::Street::kFlop: return "TURN";
    case gs::api::Street::kTurn: return "RIVER";
    case gs::api::Street::kRiver: return "DEAL";
  }
  return "DEAL";
}

std::string seat_full_label(const gs::api::SeatVec& seats, int seat) {
  if (seat >= 0 && size_t(seat) < seats.size()) {
    const auto& s = seats[size_t(seat)];
    if (!s.role.empty() && !s.id.empty() && s.role != s.id) return s.role + " (" + s.id + ")";
    if (!s.role.empty()) return s.role;
    if (!s.id.empty()) return s.id;
  }
  return seat >= 0 ? "Seat " + std::to_string(seat) : "";
}

bool is_removable_token(std::string_view tok) {
  return tok.size() >= 2 && (tok[0] == 'B' || tok[0] == 'R' || tok[0] == 'A');
}

std::string join_template_path(const std::string& parent, const std::string& step) {
  if (parent.empty() || parent == "-") return step;
  return parent + "/" + step;
}

std::string parent_of_template_path(std::string_view path) {
  if (path.empty() || path == "-") return "";
  const size_t slash = path.rfind('/');
  if (slash == std::string_view::npos) return "-";
  return std::string(path.substr(0, slash));
}

std::string format_chips(int64_t engine_chips, double chip_unit) {
  const double v = double(engine_chips) * (chip_unit > 0 ? chip_unit : 1.0);
  return format_number(v);
}

std::string format_signed_delta(int64_t before, int64_t after) {
  const int64_t d = after - before;
  if (d == 0) return "";
  return std::string(" (") + (d > 0 ? "+" : "-") + NumberFormat::thousands(std::abs(d)) + ")";
}

TreeEditEntry parse_edit_entry(int index, const Json& e) {
  TreeEditEntry out;
  out.index = index;
  out.raw_json = e.dump();
  out.op = e.is_object() ? e.value("op", std::string()) : std::string();
  out.at = e.is_object() ? e.value("at", std::string("-")) : std::string("-");
  const std::string where = format_template_path(out.at);
  const std::string note = e.is_object() && e.contains("note") && e["note"].is_string()
                               ? trim(e["note"].get<std::string>())
                               : std::string();

  if (out.op == "add_size") {
    out.kind = TreeEditKind::kAdd;
    const std::string sz = e.value("size", std::string());
    out.summary = "Add size " + sz + " at " + where;
  } else if (out.op == "remove_action") {
    out.kind = TreeEditKind::kRemove;
    const std::string act = e.value("action", std::string());
    out.summary = "Remove " + act + " at " + where;
  } else if (out.op == "replace_sizes") {
    out.kind = TreeEditKind::kReplace;
    std::string parts;
    if (e.contains("bet") && e["bet"].is_string()) {
      const std::string b = e["bet"].get<std::string>();
      parts += "bet: " + (b.empty() ? std::string("none") : b);
    }
    if (e.contains("raise") && e["raise"].is_string()) {
      const std::string r = e["raise"].get<std::string>();
      if (!parts.empty()) parts += ", ";
      parts += "raise: " + (r.empty() ? std::string("none") : r);
    }
    out.summary = "Replace sizes (" + parts + ") at " + where;
    std::string det;
    const std::string scope = e.value("scope", std::string("subtree"));
    det = scope == "node" ? "this node only" : "subtree";
    if (e.contains("seat") && e["seat"].is_string() && !e["seat"].get<std::string>().empty())
      det += " · seat " + e["seat"].get<std::string>();
    if (e.contains("streets") && e["streets"].is_array() && !e["streets"].empty()) {
      std::string sts;
      for (const auto& s : e["streets"])
        if (s.is_string()) sts += (sts.empty() ? "" : ", ") + s.get<std::string>();
      if (!sts.empty()) det += " · " + sts;
    }
    out.detail = det;
  } else if (out.op == "raise_cap") {
    out.kind = TreeEditKind::kCap;
    const int cap = e.contains("cap") && e["cap"].is_number_integer() ? e["cap"].get<int>() : 0;
    out.summary = "Raise cap " + std::to_string(cap) + " below " + where;
  } else {
    out.kind = TreeEditKind::kReplace;
    out.summary = (out.op.empty() ? std::string("Edit") : out.op) + " at " + where;
  }

  if (!note.empty()) {
    if (!out.detail.empty()) out.detail += " · ";
    out.detail += note;
  }
  return out;
}

std::vector<std::string> extract_edits_raw(const Json& spot) {
  std::vector<std::string> out;
  if (!spot.is_object()) return out;
  const auto ti = spot.find("tree");
  if (ti == spot.end() || !ti->is_object()) return out;
  const auto ei = ti->find("edits");
  if (ei == ti->end() || !ei->is_array()) return out;
  out.reserve(ei->size());
  for (const auto& e : *ei) out.push_back(e.dump());
  return out;
}

bool spot_node_is_facing(const gs::api::OutlineNode& n) {
  for (const auto& a : n.actions) {
    if (a.kind == gs::api::ActionKind::kFold || a.kind == gs::api::ActionKind::kCall ||
        a.kind == gs::api::ActionKind::kRaise)
      return true;
  }
  return false;
}

}  // namespace

std::string format_template_path(std::string_view path) {
  if (path.empty() || path == "-") return "Root";
  std::string out;
  out.reserve(path.size() + 8);
  for (size_t i = 0; i < path.size(); ++i) {
    if (path[i] == '/')
      out += " / ";
    else
      out += path[i];
  }
  return out;
}

std::string format_size_source_label(const gs::api::SizeSource& s, const gs::api::SeatVec& seats) {
  using K = gs::api::SizeSourceKind;
  const std::string st = street_title(s.street);
  const std::string seat = s.seat >= 0 ? seat_name(seats, s.seat) : std::string();
  const std::string st_seat = seat.empty() ? st : st + " " + seat;
  switch (s.kind) {
    case K::kConfigBet: return st_seat + " bet";
    case K::kConfigRaise: return st_seat + " raise";
    case K::kConfigDonk: return st + " donk";
    case K::kAfterRaiseBet: return "After-raise bet";
    case K::kAfterRaiseRaise: return "After-raise raise";
    case K::kAddAllIn: return "Add all-in (" + st_seat + ")";
    case K::kAddAllInSpr: return "Add all-in SPR";
    case K::kAllInThreshold: return "All-in threshold";
    case K::kForceAllInSpr: return "Force all-in SPR";
    case K::kRaiseCapAllIn:
      if (s.edit_index >= 0) return "Raise cap edit #" + std::to_string(s.edit_index + 1) + " (NL all-in)";
      return "Betting cap (NL all-in)";
    case K::kEditAddSize:
      return "Edit #" + std::to_string(s.edit_index + 1) + " (add size)";
    case K::kEditReplaceSizes:
      return "Edit #" + std::to_string(s.edit_index + 1) + " (replace sizes)";
  }
  return "Configured size";
}

std::string format_provenance_summary(const gs::api::ActionProvenance& prov, const gs::api::SeatVec& seats,
                                      double chip_unit) {
  if (prov.sources.empty()) return "";
  std::string out = "Added by: ";
  for (size_t i = 0; i < prov.sources.size(); ++i) {
    if (i > 0) out += ", ";
    const auto& s = prov.sources[i];
    const std::string label = format_size_source_label(s, seats);
    if (!s.expr.empty())
      out += s.expr + " (" + label;
    else
      out += label + " (";
    bool has_paren = !s.expr.empty();
    std::string notes;
    if (s.clamped_min) notes += "clamped to min";
    if (s.merged) {
      if (!notes.empty()) notes += "; ";
      notes += "merged from " + format_chips(s.original_amount, chip_unit);
      if (prov.merging_threshold > 0)
        notes += ", merging " + format_number(std::round(prov.merging_threshold * 100.0 * 1e6) / 1e6) + "%";
    }
    if (has_paren) {
      if (!notes.empty()) out += ", " + notes;
      out += ")";
    } else if (!notes.empty()) {
      out += notes + ")";
    } else {
      // Remove the trailing " (" added for rule-only sources without extra notes.
      out.resize(out.size() - 2);
    }
  }
  return out;
}

TreeEditorModel::TreeEditorModel(UiPoster post, const Settings& settings)
    : post_(std::move(post)), settings_(settings) {}

TreeEditorModel::~TreeEditorModel() {
  *alive_ = false;
  ++epoch_;
}

void TreeEditorModel::set_settings(const Settings& s) {
  if (s == settings_) return;
  settings_ = s;
  rebuild_line_view();
  ++revision_;
  if (on_changed) on_changed();
}

void TreeEditorModel::parse_spot_meta(const std::string& spot_json) {
  seats_.clear();
  chip_unit_ = 1.0;
  bb_ = spot_big_blind(spot_json, 10.0);
  start_street_ = 0;
  const Json j = Json::parse(spot_json, nullptr, false);
  if (!j.is_object()) return;
  if (const auto g = j.find("game"); g != j.end() && g->is_object()) {
    if (const auto cu = g->find("chip_unit"); cu != g->end() && cu->is_number() && cu->get<double>() > 0)
      chip_unit_ = cu->get<double>();
  }
  if (const auto st = j.find("start"); st != j.end() && st->is_object()) {
    const std::string s = st->value("street", std::string("flop"));
    if (s == "turn") start_street_ = 1;
    else if (s == "river") start_street_ = 2;
    else start_street_ = 0;
  }
  if (const auto sa = j.find("seats"); sa != j.end() && sa->is_array()) {
    const size_t n = sa->size();
    for (size_t i = 0; i < n; ++i) {
      gs::api::Seat seat;
      seat.index = int32_t(i);
      seat.id = (*sa)[i].is_object() ? (*sa)[i].value("id", "Seat " + std::to_string(i)) : "Seat " + std::to_string(i);
      if (n == 2)
        seat.role = i == 0 ? "OOP" : "IP";
      else
        seat.role = seat.id;
      seats_.push_back(std::move(seat));
    }
  }
}

void TreeEditorModel::open(const std::string& spot_json, const gs::api::EngineOptions& engine_opts, bool read_only) {
  read_only_ = read_only;
  engine_opts_ = engine_opts;
  base_spot_json_ = spot_json;
  parse_spot_meta(spot_json);

  const Json j = Json::parse(spot_json, nullptr, false);
  original_edits_ = extract_edits_raw(j);
  edits_ = original_edits_;
  rebuild_edit_entries();

  current_path_ = "-";
  outline_ = {};
  stats_ = {};
  base_stats_ = {};
  spot_key_.clear();
  line_boxes_.clear();
  selected_action_ = {};
  error_text_.clear();
  status_text_ = "Loading tree preview...";

  PendingRequest req;
  req.epoch = ++epoch_;
  req.candidate_spot = build_spot_with_edits(base_spot_json_, edits_);
  req.candidate_edits = edits_;
  req.desired_path = "-";
  req.success_status.clear();
  req.commit_on_success = false;
  req.set_as_base = true;
  submit_describe(std::move(req));
}

void TreeEditorModel::refresh_base(const std::string& latest_spot_json, const gs::api::EngineOptions& engine_opts) {
  engine_opts_ = engine_opts;
  base_spot_json_ = latest_spot_json;
  parse_spot_meta(latest_spot_json);

  const bool keep_draft = dirty();
  const Json j = Json::parse(latest_spot_json, nullptr, false);
  const auto doc_edits = extract_edits_raw(j);
  if (!keep_draft) {
    original_edits_ = doc_edits;
    edits_ = doc_edits;
    rebuild_edit_entries();
  }

  error_text_.clear();
  status_text_ = "Refreshing tree preview...";
  PendingRequest req;
  req.epoch = ++epoch_;
  req.candidate_spot = build_spot_with_edits(base_spot_json_, edits_);
  req.candidate_edits = edits_;
  req.desired_path = current_path_;
  req.success_status = "Preview refreshed";
  req.commit_on_success = false;
  req.set_as_base = !keep_draft;
  submit_describe(std::move(req));
}

std::string TreeEditorModel::build_spot_with_edits(const std::string& base_spot,
                                                   const std::vector<std::string>& edits_raw) const {
  Json j = Json::parse(base_spot, nullptr, false);
  if (!j.is_object()) return base_spot;
  if (!j.contains("tree") || !j["tree"].is_object()) j["tree"] = Json::object();
  Json arr = Json::array();
  for (const auto& s : edits_raw) {
    Json e = Json::parse(s, nullptr, false);
    if (e.is_object()) arr.push_back(std::move(e));
  }
  j["tree"]["edits"] = std::move(arr);
  return j.dump();
}

void TreeEditorModel::submit_describe(PendingRequest req) {
  busy_ = true;
  ++revision_;
  if (on_changed) on_changed();

  const auto alive = alive_;
  const auto post = post_;
  const auto opts = engine_opts_;
  worker_.submit([this, alive, post, opts, req = std::move(req)]() mutable {
    if (epoch_.load() != req.epoch) return;
    gs::api::TreeDescription desc = gs::api::describe_tree(req.candidate_spot, "-", -1);
    gs::api::Estimate est;
    bool has_est = false;
    if (desc.status.ok() && epoch_.load() == req.epoch) {
      est = gs::api::estimate(req.candidate_spot, opts);
      has_est = est.status.ok();
    }
    if (epoch_.load() != req.epoch) return;
    auto shared_req = std::make_shared<PendingRequest>(std::move(req));
    auto shared_desc = std::make_shared<gs::api::TreeDescription>(std::move(desc));
    auto shared_est = std::make_shared<gs::api::Estimate>(std::move(est));
    if (post) {
      post([this, alive, shared_req, shared_desc, shared_est, has_est] {
        if (!*alive) return;
        apply_describe_result(*shared_req, std::move(*shared_desc), std::move(*shared_est), has_est);
      });
    }
  });
}

void TreeEditorModel::apply_describe_result(const PendingRequest& req, gs::api::TreeDescription desc,
                                            gs::api::Estimate est, bool has_est) {
  if (req.epoch != epoch_.load()) return;
  busy_ = false;

  if (!desc.status.ok()) {
    std::string msg = desc.status.message;
    if (req.deleting_edit && desc.status.location.find("/tree/edits/") != std::string::npos) {
      msg = "Cannot remove edit #" + std::to_string(req.deleted_index + 1) + ": a later edit depends on it (" +
            desc.status.message + ")";
    } else if (!desc.status.location.empty()) {
      msg += " (" + desc.status.location + ")";
    }
    error_text_ = std::move(msg);
    status_text_.clear();
    ++revision_;
    if (on_changed) on_changed();
    return;
  }

  if (req.commit_on_success) {
    edits_ = req.candidate_edits;
    rebuild_edit_entries();
  }

  outline_ = std::move(desc.outline);
  spot_key_ = std::move(desc.spot_key);
  stats_.valid = true;
  stats_.total_nodes = desc.total_nodes;
  stats_.decision_nodes = desc.decision_nodes;
  stats_.chance_nodes = desc.chance_nodes;
  stats_.fold_nodes = desc.fold_nodes;
  stats_.showdown_nodes = desc.showdown_nodes;
  stats_.max_depth = desc.max_depth;
  stats_.streets = std::move(desc.streets);
  if (has_est) {
    stats_.est_bytes = est.bytes;
    stats_.est_fits_ram = est.fits_ram;
  }
  if (req.set_as_base) base_stats_ = stats_;

  current_path_ = deepest_existing_ancestor(req.desired_path);
  error_text_.clear();
  status_text_ = req.success_status;
  rebuild_line_view();
  ++revision_;
  if (on_changed) on_changed();
}

const gs::api::OutlineNode* TreeEditorModel::find_node(std::string_view path) const {
  const std::string_view target = path.empty() ? std::string_view("-") : path;
  for (const auto& n : outline_.nodes)
    if (n.path == target) return &n;
  return nullptr;
}

std::string TreeEditorModel::deepest_existing_ancestor(std::string_view path) const {
  if (outline_.nodes.empty()) return "-";
  std::string p = path.empty() ? std::string("-") : std::string(path);
  while (!p.empty()) {
    if (find_node(p) != nullptr) return p;
    if (p == "-") break;
    p = parent_of_template_path(p);
  }
  return outline_.nodes.front().path;
}

void TreeEditorModel::rebuild_edit_entries() {
  edit_entries_.clear();
  edit_entries_.reserve(edits_.size());
  for (size_t i = 0; i < edits_.size(); ++i) {
    const Json e = Json::parse(edits_[i], nullptr, false);
    edit_entries_.push_back(parse_edit_entry(int(i), e));
  }
}

void TreeEditorModel::rebuild_line_view() {
  line_boxes_.clear();
  selected_action_ = {};
  current_is_decision_ = false;
  current_is_chance_ = false;
  current_is_facing_ = false;

  if (outline_.nodes.empty()) return;

  // Walk parent indices from current_path_ back to root.
  int cur_idx = -1;
  for (size_t i = 0; i < outline_.nodes.size(); ++i) {
    if (outline_.nodes[i].path == current_path_) {
      cur_idx = int(i);
      break;
    }
  }
  if (cur_idx < 0) {
    cur_idx = 0;
    current_path_ = outline_.nodes[0].path;
  }

  std::vector<int> chain;
  for (int idx = cur_idx; idx >= 0; idx = outline_.nodes[size_t(idx)].parent) chain.push_back(idx);
  std::reverse(chain.begin(), chain.end());

  const auto& cur_node = outline_.nodes[size_t(cur_idx)];
  current_is_decision_ = cur_node.kind == gs::api::NodeKind::kDecision;
  current_is_chance_ = cur_node.kind == gs::api::NodeKind::kChance;
  current_is_facing_ = current_is_decision_ && spot_node_is_facing(cur_node);

  // Use chip units in the tree editor so every bet/raise chip displays both chip size and % of pot.
  const NumberFormat fmt{Units::kChips, bb_};
  const ActionPalette palette = settings_.action_palette();
  const BandOrder band_order = settings_.appearance.band_order;

  line_boxes_.reserve(chain.size());
  for (size_t ci = 0; ci < chain.size(); ++ci) {
    const auto& n = outline_.nodes[size_t(chain[ci])];
    const bool is_last = (ci + 1 == chain.size());
    const int taken_idx = (!is_last) ? outline_.nodes[size_t(chain[ci + 1])].index_in_parent : -1;

    LineBox b;
    b.path = n.path;
    b.current = is_last;
    const std::string pot = fmt.amount(double(n.pot), double(n.pot));

    switch (n.kind) {
      case gs::api::NodeKind::kDecision: {
        b.kind = LineBox::Kind::kDecision;
        b.title = seat_name(seats_, n.actor) + " " + pot;
        const auto colors = palette.colors(n.actions);
        std::string desc;
        for (const int a : band_permutation(n.actions, band_order)) {
          LineItem it;
          it.action = a;
          it.label = sized_action_label(n.actions[size_t(a)], fmt);
          it.help = action_help(n.actions[size_t(a)], fmt);
          it.taken = !is_last && taken_idx == a;
          it.color = size_t(a) < colors.size() ? colors[size_t(a)] : Rgb{};
          desc += (desc.empty() ? "" : ", ") + it.label + (it.taken ? " (taken)" : "");
          b.items.push_back(std::move(it));
        }
        b.description = b.title + (desc.empty() ? "" : ": " + desc);
        break;
      }
      case gs::api::NodeKind::kChance: {
        b.kind = LineBox::Kind::kChance;
        b.title = chance_title(n.street);
        b.card_index = -1;
        b.card = is_last ? "" : "D*";
        b.description = is_last ? (b.title + " card (click to continue)") : (b.title + " card (D*)");
        break;
      }
      case gs::api::NodeKind::kTerminalFold:
        b.kind = LineBox::Kind::kFold;
        b.title = "FOLD";
        b.description = "Fold (pot " + pot + ")";
        break;
      case gs::api::NodeKind::kTerminalShowdown:
        b.kind = LineBox::Kind::kShowdown;
        b.title = "SHOWDOWN";
        b.description = "Showdown (pot " + pot + ")";
        break;
    }
    line_boxes_.push_back(std::move(b));
  }

  // Selected action: the last decision-action step on the chain (ignoring trailing D* auto-step if any).
  for (size_t ci = chain.size(); ci-- > 1;) {
    const auto& child = outline_.nodes[size_t(chain[ci])];
    const auto& parent = outline_.nodes[size_t(chain[ci - 1])];
    if (parent.kind != gs::api::NodeKind::kDecision) continue;
    const int act_idx = child.index_in_parent;
    if (act_idx < 0 || size_t(act_idx) >= parent.actions.size()) break;

    const auto& act = parent.actions[size_t(act_idx)];
    selected_action_.has_action = true;
    selected_action_.parent_path = parent.path;
    selected_action_.token = act.token;
    selected_action_.label = sized_action_label(act, fmt);
    selected_action_.removable = is_removable_token(act.token);

    if (!selected_action_.removable) {
      selected_action_.provenance_known = true;
      selected_action_.provenance_summary = "Mandatory action (always present; cannot be removed)";
    } else if (size_t(act_idx) < parent.action_provenance.size()) {
      const auto& prov = parent.action_provenance[size_t(act_idx)];
      selected_action_.provenance_known = true;
      selected_action_.provenance_summary = format_provenance_summary(prov, seats_, 1.0);
      if (selected_action_.provenance_summary.empty())
        selected_action_.provenance_summary = "Size source unavailable";
      for (const auto& s : prov.sources) {
        ProvenanceEntry pe;
        pe.source_label = format_size_source_label(s, seats_);
        pe.expr = s.expr;
        pe.edit_index = s.edit_index;
        std::string det;
        if (s.clamped_min) det += "clamped to min";
        if (s.merged) {
          if (!det.empty()) det += " · ";
          det += "merged from " + format_chips(s.original_amount, 1.0);
          if (prov.merging_threshold > 0)
            det += " (merging " + format_number(std::round(prov.merging_threshold * 100.0 * 1e6) / 1e6) + "%)";
        }
        pe.detail = std::move(det);
        selected_action_.provenance_entries.push_back(std::move(pe));
      }
    } else {
      selected_action_.provenance_known = false;
      selected_action_.provenance_summary = "Size sources unavailable";
    }
    break;
  }
}

bool TreeEditorModel::select_box(size_t box_index) {
  if (box_index >= line_boxes_.size()) return false;
  const std::string target = line_boxes_[box_index].path;
  if (target == current_path_) return false;
  current_path_ = target;
  error_text_.clear();
  rebuild_line_view();
  ++revision_;
  if (on_changed) on_changed();
  return true;
}

bool TreeEditorModel::take_action(size_t box_index, int action_index) {
  if (box_index >= line_boxes_.size()) return false;
  const auto* node = find_node(line_boxes_[box_index].path);
  if (!node || node->kind != gs::api::NodeKind::kDecision) return false;
  if (action_index < 0 || size_t(action_index) >= node->actions.size()) return false;

  std::string next = join_template_path(node->path, node->actions[size_t(action_index)].token);
  const auto* child = find_node(next);
  if (!child) {
    if (outline_.truncated) error_text_ = "Subtree past " + format_template_path(next) + " was truncated in preview";
    ++revision_;
    if (on_changed) on_changed();
    return false;
  }
  // Auto-step through a single-child template chance node (D*) so the next street's actions appear immediately.
  if (child->kind == gs::api::NodeKind::kChance) {
    const std::string after_deal = join_template_path(child->path, "D*");
    if (find_node(after_deal) != nullptr) next = after_deal;
  }
  current_path_ = std::move(next);
  error_text_.clear();
  rebuild_line_view();
  ++revision_;
  if (on_changed) on_changed();
  return true;
}

bool TreeEditorModel::click_chance(size_t box_index) {
  if (box_index >= line_boxes_.size()) return false;
  const auto& box = line_boxes_[box_index];
  if (box.kind != LineBox::Kind::kChance) return false;
  if (box.current) {
    // At the chance node: step into D*.
    const std::string next = join_template_path(box.path, "D*");
    if (find_node(next) == nullptr) return false;
    current_path_ = next;
  } else {
    // Already past this chance node: select the chance node itself (e.g. for subtree replace_sizes).
    current_path_ = box.path;
  }
  error_text_.clear();
  rebuild_line_view();
  ++revision_;
  if (on_changed) on_changed();
  return true;
}

bool TreeEditorModel::navigate_to(const std::string& template_path) {
  const std::string target = deepest_existing_ancestor(template_path);
  if (target == current_path_) return false;
  current_path_ = target;
  error_text_.clear();
  rebuild_line_view();
  ++revision_;
  if (on_changed) on_changed();
  return true;
}

bool TreeEditorModel::add_size(const std::string& size_expr, const std::string& note) {
  if (read_only_ || busy_) return false;
  if (!current_is_decision_) {
    error_text_ = "Select a decision node to add a bet or raise size";
    ++revision_;
    if (on_changed) on_changed();
    return false;
  }
  const std::string sz = trim(size_expr);
  if (sz.empty()) {
    error_text_ = "Enter a bet or raise size (e.g. 50, 120c, 3x, e, a)";
    ++revision_;
    if (on_changed) on_changed();
    return false;
  }
  Json e = {{"op", "add_size"}, {"at", current_path_}, {"size", sz}};
  const std::string n = trim(note);
  if (!n.empty()) e["note"] = n;

  auto next_edits = edits_;
  next_edits.push_back(e.dump());

  PendingRequest req;
  req.epoch = ++epoch_;
  req.candidate_spot = build_spot_with_edits(base_spot_json_, next_edits);
  req.candidate_edits = std::move(next_edits);
  req.desired_path = current_path_;
  req.success_status = "Added size " + sz + " at " + format_template_path(current_path_);
  req.commit_on_success = true;
  submit_describe(std::move(req));
  return true;
}

bool TreeEditorModel::remove_selected_action(const std::string& note) {
  if (!selected_action_.removable) return false;
  return remove_action_at(selected_action_.parent_path, selected_action_.token, note);
}

bool TreeEditorModel::remove_action_at(const std::string& at_path, const std::string& action_token,
                                       const std::string& note) {
  if (read_only_ || busy_) return false;
  if (!is_removable_token(action_token)) {
    error_text_ = "Only bet, raise, or all-in actions can be removed";
    ++revision_;
    if (on_changed) on_changed();
    return false;
  }
  Json e = {{"op", "remove_action"}, {"at", at_path}, {"action", action_token}};
  const std::string n = trim(note);
  if (!n.empty()) e["note"] = n;

  auto next_edits = edits_;
  next_edits.push_back(e.dump());

  PendingRequest req;
  req.epoch = ++epoch_;
  req.candidate_spot = build_spot_with_edits(base_spot_json_, next_edits);
  req.candidate_edits = std::move(next_edits);
  req.desired_path = at_path;
  req.success_status = "Removed " + action_token + " at " + format_template_path(at_path);
  req.commit_on_success = true;
  submit_describe(std::move(req));
  return true;
}

bool TreeEditorModel::replace_sizes(const std::string& bet_sizes, const std::string& raise_sizes, bool node_scope,
                                    const std::string& seat_id, const std::vector<std::string>& streets,
                                    const std::string& note) {
  if (read_only_ || busy_) return false;
  if (!current_is_decision_ && !current_is_chance_) {
    error_text_ = "Select a decision or chance node to replace sizes";
    ++revision_;
    if (on_changed) on_changed();
    return false;
  }
  const std::string bet = trim(bet_sizes);
  const std::string raise = trim(raise_sizes);
  if (bet.empty() && raise.empty()) {
    error_text_ = "Enter bet sizes, raise sizes, or both";
    ++revision_;
    if (on_changed) on_changed();
    return false;
  }
  Json e = {{"op", "replace_sizes"}, {"at", current_path_}, {"scope", node_scope ? "node" : "subtree"}};
  if (!bet.empty()) e["bet"] = (bet == "none" ? std::string("") : bet);
  if (!raise.empty()) e["raise"] = (raise == "none" ? std::string("") : raise);
  const std::string sid = trim(seat_id);
  if (!sid.empty()) e["seat"] = sid;
  if (!streets.empty()) e["streets"] = streets;
  const std::string n = trim(note);
  if (!n.empty()) e["note"] = n;

  auto next_edits = edits_;
  next_edits.push_back(e.dump());

  PendingRequest req;
  req.epoch = ++epoch_;
  req.candidate_spot = build_spot_with_edits(base_spot_json_, next_edits);
  req.candidate_edits = std::move(next_edits);
  req.desired_path = current_path_;
  req.success_status = "Replaced sizes at " + format_template_path(current_path_);
  req.commit_on_success = true;
  submit_describe(std::move(req));
  return true;
}

bool TreeEditorModel::set_raise_cap(int cap, const std::string& note) {
  if (read_only_ || busy_) return false;
  if (!current_is_decision_) {
    error_text_ = "Select a decision node to set a raise cap";
    ++revision_;
    if (on_changed) on_changed();
    return false;
  }
  if (cap < 0 || cap > 1000) {
    error_text_ = "Raise cap must be between 0 and 1000";
    ++revision_;
    if (on_changed) on_changed();
    return false;
  }
  Json e = {{"op", "raise_cap"}, {"at", current_path_}, {"cap", cap}};
  const std::string n = trim(note);
  if (!n.empty()) e["note"] = n;

  auto next_edits = edits_;
  next_edits.push_back(e.dump());

  PendingRequest req;
  req.epoch = ++epoch_;
  req.candidate_spot = build_spot_with_edits(base_spot_json_, next_edits);
  req.candidate_edits = std::move(next_edits);
  req.desired_path = current_path_;
  req.success_status = "Set raise cap " + std::to_string(cap) + " below " + format_template_path(current_path_);
  req.commit_on_success = true;
  submit_describe(std::move(req));
  return true;
}

bool TreeEditorModel::delete_edit(size_t edit_index) {
  if (read_only_ || busy_ || edit_index >= edits_.size()) return false;
  auto next_edits = edits_;
  next_edits.erase(next_edits.begin() + std::ptrdiff_t(edit_index));

  PendingRequest req;
  req.epoch = ++epoch_;
  req.candidate_spot = build_spot_with_edits(base_spot_json_, next_edits);
  req.candidate_edits = std::move(next_edits);
  req.desired_path = current_path_;
  req.success_status = "Removed edit #" + std::to_string(edit_index + 1);
  req.commit_on_success = true;
  req.deleting_edit = true;
  req.deleted_index = edit_index;
  submit_describe(std::move(req));
  return true;
}

bool TreeEditorModel::clear_all_edits() {
  if (read_only_ || busy_ || edits_.empty()) return false;
  PendingRequest req;
  req.epoch = ++epoch_;
  req.candidate_spot = build_spot_with_edits(base_spot_json_, {});
  req.candidate_edits = {};
  req.desired_path = current_path_;
  req.success_status = "Cleared all tree edits";
  req.commit_on_success = true;
  submit_describe(std::move(req));
  return true;
}

bool TreeEditorModel::revert() {
  if (read_only_ || busy_ || !dirty()) return false;
  PendingRequest req;
  req.epoch = ++epoch_;
  req.candidate_spot = build_spot_with_edits(base_spot_json_, original_edits_);
  req.candidate_edits = original_edits_;
  req.desired_path = current_path_;
  req.success_status = "Reverted unsaved changes";
  req.commit_on_success = true;
  submit_describe(std::move(req));
  return true;
}

bool TreeEditorModel::dirty() const { return edits_ != original_edits_; }

std::vector<TreeEditEntry> TreeEditorModel::filtered_edits(TreeEditFilter f) const {
  if (f == TreeEditFilter::kAll) return edit_entries_;
  std::vector<TreeEditEntry> out;
  for (const auto& e : edit_entries_) {
    if (f == TreeEditFilter::kAdded && e.kind == TreeEditKind::kAdd)
      out.push_back(e);
    else if (f == TreeEditFilter::kRemoved && e.kind == TreeEditKind::kRemove)
      out.push_back(e);
    else if (f == TreeEditFilter::kOther && (e.kind == TreeEditKind::kReplace || e.kind == TreeEditKind::kCap))
      out.push_back(e);
  }
  return out;
}

std::string TreeEditorModel::current_node_summary() const {
  const auto* n = find_node(current_path_);
  if (!n) return format_template_path(current_path_);
  const NumberFormat fmt{Units::kChips, bb_};
  const std::string pot = fmt.amount(double(n->pot), double(n->pot));
  std::string out = street_title(n->street) + " · ";
  switch (n->kind) {
    case gs::api::NodeKind::kDecision:
      out += seat_full_label(seats_, n->actor) + " to act";
      break;
    case gs::api::NodeKind::kChance:
      out += chance_title(n->street) + " card (D*)";
      break;
    case gs::api::NodeKind::kTerminalFold:
      out += "Fold";
      break;
    case gs::api::NodeKind::kTerminalShowdown:
      out += "Showdown";
      break;
  }
  out += " · Pot " + pot;
  if (!n->stacks.empty()) {
    out += " · Stacks ";
    for (size_t i = 0; i < n->stacks.size(); ++i) {
      if (i > 0) out += " / ";
      out += seat_name(seats_, int(i)) + " " + fmt.amount(double(n->stacks[i]), double(n->pot));
    }
  }
  return out;
}

std::string TreeEditorModel::stats_summary_text() const {
  if (!stats_.valid) return busy_ ? "Computing tree..." : "Tree unavailable";
  std::string out;
  if (base_stats_.valid && base_stats_.decision_nodes != stats_.decision_nodes) {
    out += "Decisions: " + NumberFormat::thousands(base_stats_.decision_nodes) + " → " +
           NumberFormat::thousands(stats_.decision_nodes) +
           format_signed_delta(base_stats_.decision_nodes, stats_.decision_nodes);
  } else {
    out += "Decisions: " + NumberFormat::thousands(stats_.decision_nodes);
  }
  out += " · ";
  if (base_stats_.valid && base_stats_.total_nodes != stats_.total_nodes) {
    out += "Nodes: " + NumberFormat::thousands(base_stats_.total_nodes) + " → " +
           NumberFormat::thousands(stats_.total_nodes) +
           format_signed_delta(base_stats_.total_nodes, stats_.total_nodes);
  } else {
    out += "Nodes: " + NumberFormat::thousands(stats_.total_nodes);
  }
  if (!stats_.streets.empty()) {
    out += " (";
    for (size_t i = 0; i < stats_.streets.size(); ++i) {
      if (i > 0) out += ", ";
      out += street_title(stats_.streets[i].street) + " " + NumberFormat::thousands(stats_.streets[i].decisions);
    }
    out += ")";
  }
  if (stats_.est_bytes > 0) {
    out += " · Est. ";
    if (base_stats_.valid && base_stats_.est_bytes > 0 && base_stats_.est_bytes != stats_.est_bytes)
      out += NumberFormat::bytes(base_stats_.est_bytes) + " → " + NumberFormat::bytes(stats_.est_bytes);
    else
      out += NumberFormat::bytes(stats_.est_bytes);
  }
  return out;
}

std::string TreeEditorModel::extra_lines_summary() const {
  int added = 0, removed = 0, other = 0;
  for (const auto& e : edit_entries_) {
    if (e.kind == TreeEditKind::kAdd) ++added;
    else if (e.kind == TreeEditKind::kRemove) ++removed;
    else ++other;
  }
  if (added == 0 && removed == 0 && other == 0) return "No extra lines";
  std::string s = std::to_string(added) + " added, " + std::to_string(removed) + " removed";
  if (other) s += ", " + std::to_string(other) + (other == 1 ? " other edit" : " other edits");
  return s;
}

std::string TreeEditorModel::spot_json() const { return build_spot_with_edits(base_spot_json_, edits_); }

}  // namespace gs::app
