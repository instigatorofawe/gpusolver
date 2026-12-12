#include "app/tree_editor_model.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <nlohmann/json.hpp>
#include <unordered_set>

#include "app/format.hpp"
#include "app/spot_estimate.hpp"
#include "app/spot_setup.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"

namespace gs::app {

using Json = nlohmann::json;

namespace {

constexpr int32_t kLazySubtreeDepth = 6;

std::string trim(std::string_view s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return std::string(s.substr(a, b - a));
}

bool iequals_none(std::string_view s) {
  return s.size() == 4 &&
         std::tolower(static_cast<unsigned char>(s[0])) == 'n' &&
         std::tolower(static_cast<unsigned char>(s[1])) == 'o' &&
         std::tolower(static_cast<unsigned char>(s[2])) == 'n' &&
         std::tolower(static_cast<unsigned char>(s[3])) == 'e';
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

std::string_view last_step_of_path(std::string_view path) {
  if (path.empty() || path == "-") return {};
  const size_t slash = path.rfind('/');
  return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

std::vector<std::string> ancestor_chain_paths(std::string_view path) {
  std::vector<std::string> chain;
  if (path.empty() || path == "-") {
    chain.emplace_back("-");
    return chain;
  }
  std::string cur(path);
  while (!cur.empty()) {
    chain.push_back(cur);
    if (cur == "-") break;
    cur = parent_of_template_path(cur);
  }
  std::reverse(chain.begin(), chain.end());
  return chain;
}

int find_action_index_for_child(const gs::api::OutlineNode& parent, std::string_view child_path) {
  const std::string_view step = last_step_of_path(child_path);
  if (parent.kind == gs::api::NodeKind::kChance) return step == "D*" ? 0 : -1;
  if (parent.kind == gs::api::NodeKind::kDecision) {
    for (size_t i = 0; i < parent.actions.size(); ++i)
      if (parent.actions[i].token == step) return int(i);
  }
  return -1;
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

TreeEditorStats stats_from_desc_and_est(const gs::api::TreeDescription& desc, const gs::api::Estimate& est,
                                        bool has_est) {
  TreeEditorStats st;
  st.valid = desc.status.ok();
  if (!st.valid) return st;
  st.total_nodes = desc.total_nodes;
  st.decision_nodes = desc.decision_nodes;
  st.chance_nodes = desc.chance_nodes;
  st.fold_nodes = desc.fold_nodes;
  st.showdown_nodes = desc.showdown_nodes;
  st.max_depth = desc.max_depth;
  st.streets = desc.streets;
  if (has_est) {
    st.est_bytes = estimate_host_bytes(est);
    st.est_fits_ram = est.fits_ram;
  } else {
    st.est_bytes = 0;
    st.est_fits_ram = true;
  }
  return st;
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

// Worker-thread helper: fetches any uncached ancestors along `target_path` plus a bounded subtree below the
// deepest existing node on that path. Checks `epoch` between calls so superseded work exits quickly.
gs::api::Status fetch_missing_chain_on_worker(const std::string& spot_json, const std::string& target_path,
                                              std::unordered_set<std::string>& seen_paths,
                                              const std::atomic<uint64_t>& live_epoch, uint64_t req_epoch,
                                              std::vector<gs::api::OutlineNode>& out_nodes) {
  const auto chain = ancestor_chain_paths(target_path);
  std::string deepest_valid = "-";
  for (size_t i = 0; i < chain.size(); ++i) {
    if (live_epoch.load() != req_epoch) return {};
    const std::string& p = chain[i];
    const bool is_target = (i + 1 == chain.size());
    if (!is_target && seen_paths.count(p) != 0) {
      deepest_valid = p;
      continue;
    }
    const int32_t d = is_target ? kLazySubtreeDepth : 1;
    gs::api::TreeOutline sub = gs::api::spot_outline(spot_json, p, d);
    if (!sub.status.ok()) {
      if (sub.status.code == gs::api::Code::kNotFound) break;
      return sub.status;
    }
    deepest_valid = p;
    for (auto& n : sub.nodes) {
      seen_paths.insert(n.path);
      out_nodes.push_back(std::move(n));
    }
  }
  // If target itself did not exist (e.g. removed by an edit), ensure we have children of deepest_valid.
  if (deepest_valid != target_path && live_epoch.load() == req_epoch) {
    gs::api::TreeOutline sub = gs::api::spot_outline(spot_json, deepest_valid, kLazySubtreeDepth);
    if (sub.status.ok()) {
      for (auto& n : sub.nodes) {
        seen_paths.insert(n.path);
        out_nodes.push_back(std::move(n));
      }
    }
  }
  return {};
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
    // MC21a: preflop sources. The HU tree editor never sees them; MC21b's Preflop Tree Editor writes its own words
    // (preflop_tree_editor.cpp: the rule in words, "this spot", the pattern's terms); these are the short forms
    // in the same vocabulary for any other reader.
    case K::kPreflopRule: return s.rule_index >= 0 ? "Rule " + std::to_string(s.rule_index + 1) : "Default rule";
    case K::kPreflopCap: return "Players cap";
    case K::kEditSetMenu: return "Edit #" + std::to_string(s.edit_index + 1) + " · this spot (menu)";
    case K::kEditPattern: return "Edit #" + std::to_string(s.edit_index + 1) + " · every similar spot";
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
  shared_->alive.store(false);
  shared_->epoch.fetch_add(1);
  worker_.reset();  // join worker before any member is destroyed
}

void TreeEditorModel::set_settings(const Settings& s) {
  if (s == settings_) return;
  settings_ = s;
  rebuild_line_view();
  ++revision_;
  if (on_changed) on_changed();
}

bool TreeEditorModel::same_base_spot(const std::string& a, const std::string& b) {
  if (a == b) return true;
  Json ja = Json::parse(a, nullptr, false);
  Json jb = Json::parse(b, nullptr, false);
  if (!ja.is_object() || !jb.is_object()) return a == b;
  if (auto it = ja.find("tree"); it != ja.end() && it->is_object()) it->erase("edits");
  if (auto it = jb.find("tree"); it != jb.end() && it->is_object()) it->erase("edits");
  return ja == jb;
}

bool TreeEditorModel::base_spot_matches(const std::string& spot_json) const {
  return same_base_spot(base_spot_json_, spot_json);
}

void TreeEditorModel::parse_spot_meta(const std::string& spot_json) {
  seats_.clear();
  bb_ = spot_big_blind(spot_json, 10.0);
  const Json j = Json::parse(spot_json, nullptr, false);
  if (!j.is_object()) return;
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
  node_index_.clear();
  cached_nodes_.clear();
  outline_truncated_ = false;
  stats_ = {};
  base_stats_ = {};
  spot_key_.clear();
  line_boxes_.clear();
  selected_action_ = {};
  error_text_.clear();
  status_text_ = "Loading tree preview...";

  PendingRequest req;
  req.epoch = ++shared_->epoch;
  req.candidate_base_spot = spot_json;
  req.candidate_engine_opts = engine_opts;
  req.candidate_spot = build_spot_with_edits(spot_json, edits_);
  req.candidate_edits = edits_;
  req.desired_path = "-";
  req.success_status.clear();
  req.commit_on_success = false;
  req.update_base_spot = false;
  req.set_as_base = true;
  submit_describe(std::move(req));
}

void TreeEditorModel::refresh_base(const std::string& latest_spot_json, const gs::api::EngineOptions& engine_opts,
                                   std::function<void(bool)> on_done) {
  const bool keep_draft = dirty();
  const Json j = Json::parse(latest_spot_json, nullptr, false);
  const auto doc_edits = extract_edits_raw(j);
  const auto& target_edits = keep_draft ? edits_ : doc_edits;

  error_text_.clear();
  status_text_ = "Refreshing tree preview...";
  PendingRequest req;
  req.epoch = ++shared_->epoch;
  req.candidate_base_spot = latest_spot_json;
  req.candidate_engine_opts = engine_opts;
  req.candidate_original_edits = doc_edits;
  req.candidate_edits = target_edits;
  req.candidate_spot = build_spot_with_edits(latest_spot_json, target_edits);
  req.desired_path = current_path_;
  req.success_status = "Preview refreshed";
  req.update_base_spot = true;
  req.update_original_edits = !keep_draft;
  req.commit_on_success = !keep_draft;
  req.set_as_base = !keep_draft;
  req.refresh_base_stats = keep_draft && !same_base_spot(base_spot_json_, latest_spot_json);
  req.on_done = std::move(on_done);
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

  const auto shared = shared_;
  const auto post = post_;
  gs::api::EngineOptions est_opts = req.update_base_spot ? req.candidate_engine_opts : engine_opts_;
  est_opts.engine_id = estimate_engine_id(est_opts.engine_id);
  const int32_t outline_depth = initial_outline_depth_;
  TreeEditorModel* const self = this;

  worker_->submit([self, shared, post, est_opts, outline_depth, req = std::move(req)]() mutable {
    if (!shared->alive.load() || shared->epoch.load() != req.epoch) return;
    gs::api::TreeDescription desc = gs::api::describe_tree(req.candidate_spot, "-", outline_depth);
    gs::api::Estimate est;
    bool has_est = false;
    std::vector<gs::api::OutlineNode> extra_nodes;
    TreeEditorStats new_base_stats;
    bool has_new_base_stats = false;

    if (desc.status.ok() && shared->alive.load() && shared->epoch.load() == req.epoch) {
      est = gs::api::estimate(req.candidate_spot, est_opts);
      has_est = est.status.ok();

      const bool truncated = desc.outline.truncated ||
                             (outline_depth >= 0 && desc.total_nodes > int64_t(desc.outline.nodes.size()));
      if (truncated && !req.desired_path.empty() && req.desired_path != "-" &&
          shared->alive.load() && shared->epoch.load() == req.epoch) {
        std::unordered_set<std::string> seen;
        seen.reserve(desc.outline.nodes.size());
        for (const auto& n : desc.outline.nodes) seen.insert(n.path);
        if (seen.count(req.desired_path) == 0) {
          fetch_missing_chain_on_worker(req.candidate_spot, req.desired_path, seen, shared->epoch, req.epoch,
                                        extra_nodes);
        }
      }

      if (req.refresh_base_stats && shared->alive.load() && shared->epoch.load() == req.epoch) {
        gs::api::TreeDescription base_desc = gs::api::describe_tree(req.candidate_base_spot, "-", 0);
        if (base_desc.status.ok() && shared->alive.load() && shared->epoch.load() == req.epoch) {
          gs::api::Estimate base_est = gs::api::estimate(req.candidate_base_spot, est_opts);
          new_base_stats = stats_from_desc_and_est(base_desc, base_est, base_est.status.ok());
          has_new_base_stats = new_base_stats.valid;
        }
      }
    }

    if (!shared->alive.load() || shared->epoch.load() != req.epoch) return;
    auto shared_req = std::make_shared<PendingRequest>(std::move(req));
    auto shared_desc = std::make_shared<gs::api::TreeDescription>(std::move(desc));
    auto shared_est = std::make_shared<gs::api::Estimate>(std::move(est));
    auto shared_extra = std::make_shared<std::vector<gs::api::OutlineNode>>(std::move(extra_nodes));
    if (post) {
      post([self, shared, shared_req, shared_desc, shared_est, has_est, shared_extra,
            new_base_stats = std::move(new_base_stats), has_new_base_stats]() mutable {
        if (!shared->alive.load()) return;
        self->apply_describe_result(*shared_req, std::move(*shared_desc), std::move(*shared_est), has_est,
                                    std::move(*shared_extra), std::move(new_base_stats), has_new_base_stats);
      });
    }
  });
}

void TreeEditorModel::apply_describe_result(const PendingRequest& req, gs::api::TreeDescription desc,
                                            gs::api::Estimate est, bool has_est,
                                            std::vector<gs::api::OutlineNode> extra_nodes,
                                            TreeEditorStats new_base_stats, bool has_new_base_stats) {
  if (req.epoch != shared_->epoch.load()) return;
  busy_ = false;
  auto on_done = req.on_done;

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
    if (on_done) on_done(false);
    return;
  }

  if (req.update_base_spot) {
    base_spot_json_ = req.candidate_base_spot;
    engine_opts_ = req.candidate_engine_opts;
    parse_spot_meta(base_spot_json_);
  }
  if (req.update_original_edits) original_edits_ = req.candidate_original_edits;
  if (req.commit_on_success) {
    edits_ = req.candidate_edits;
    rebuild_edit_entries();
  }

  reset_node_cache(std::move(desc.outline), std::move(extra_nodes));
  spot_key_ = std::move(desc.spot_key);
  stats_ = stats_from_desc_and_est(desc, est, has_est);
  if (req.set_as_base)
    base_stats_ = stats_;
  else if (has_new_base_stats)
    base_stats_ = std::move(new_base_stats);

  current_path_ = deepest_existing_ancestor(req.desired_path);
  error_text_.clear();
  status_text_ = req.success_status;
  rebuild_line_view();
  ++revision_;
  if (on_changed) on_changed();
  if (on_done) on_done(true);
}

bool TreeEditorModel::submit_subtree_fetch(const std::string& target_path, bool auto_step_chance) {
  if (busy_) return false;
  busy_ = true;
  error_text_.clear();
  status_text_ = "Loading subtree " + format_template_path(target_path) + "...";
  ++revision_;
  if (on_changed) on_changed();

  const uint64_t req_epoch = ++shared_->epoch;
  const auto shared = shared_;
  const auto post = post_;
  const std::string spot = spot_json();
  std::unordered_set<std::string> already_seen;
  for (const auto& p : ancestor_chain_paths(target_path)) {
    if (find_node(p) != nullptr) already_seen.insert(p);
  }
  TreeEditorModel* const self = this;

  worker_->submit([self, shared, post, req_epoch, spot, target_path, auto_step_chance,
                   already_seen = std::move(already_seen)]() mutable {
    if (!shared->alive.load() || shared->epoch.load() != req_epoch) return;
    std::vector<gs::api::OutlineNode> nodes;
    const gs::api::Status status =
        fetch_missing_chain_on_worker(spot, target_path, already_seen, shared->epoch, req_epoch, nodes);
    if (!shared->alive.load() || shared->epoch.load() != req_epoch) return;
    auto shared_nodes = std::make_shared<std::vector<gs::api::OutlineNode>>(std::move(nodes));
    if (post) {
      post([self, shared, req_epoch, target_path, auto_step_chance, status, shared_nodes] {
        if (!shared->alive.load()) return;
        self->apply_subtree_result(req_epoch, target_path, auto_step_chance, status, std::move(*shared_nodes));
      });
    }
  });
  return true;
}

void TreeEditorModel::apply_subtree_result(uint64_t epoch, const std::string& target_path, bool auto_step_chance,
                                           gs::api::Status status, std::vector<gs::api::OutlineNode> nodes) {
  if (epoch != shared_->epoch.load()) return;
  busy_ = false;
  if (!status.ok()) {
    error_text_ = status.message;
    status_text_.clear();
    ++revision_;
    if (on_changed) on_changed();
    return;
  }
  merge_nodes(std::move(nodes));
  std::string next = deepest_existing_ancestor(target_path);
  if (auto_step_chance) {
    if (const auto* n = find_node(next); n && n->kind == gs::api::NodeKind::kChance) {
      const std::string after_deal = join_template_path(n->path, "D*");
      if (find_node(after_deal) != nullptr) next = after_deal;
    }
  }
  current_path_ = std::move(next);
  error_text_.clear();
  status_text_.clear();
  rebuild_line_view();
  ++revision_;
  if (on_changed) on_changed();
}

void TreeEditorModel::reset_node_cache(gs::api::TreeOutline outline, std::vector<gs::api::OutlineNode> extra_nodes) {
  node_index_.clear();
  cached_nodes_.clear();
  outline_truncated_ = outline.truncated ||
                       (initial_outline_depth_ >= 0 && outline.total_nodes > int64_t(outline.nodes.size()));
  node_index_.reserve(outline.nodes.size() + extra_nodes.size());
  merge_nodes(std::move(outline.nodes));
  merge_nodes(std::move(extra_nodes));
}

void TreeEditorModel::merge_nodes(std::vector<gs::api::OutlineNode> nodes) {
  for (auto& n : nodes) {
    const auto it = node_index_.find(n.path);
    if (it != node_index_.end()) {
      const size_t idx = it->second;
      node_index_.erase(it);
      cached_nodes_[idx] = std::move(n);
      node_index_.emplace(cached_nodes_[idx].path, idx);
    } else {
      const size_t idx = cached_nodes_.size();
      cached_nodes_.push_back(std::move(n));
      node_index_.emplace(cached_nodes_.back().path, idx);
    }
  }
}

const gs::api::OutlineNode* TreeEditorModel::find_node(std::string_view path) const {
  const std::string_view target = path.empty() ? std::string_view("-") : path;
  const auto it = node_index_.find(target);
  return it == node_index_.end() ? nullptr : &cached_nodes_[it->second];
}

std::string TreeEditorModel::deepest_existing_ancestor(std::string_view path) const {
  if (cached_nodes_.empty()) return "-";
  std::string p = path.empty() ? std::string("-") : std::string(path);
  while (!p.empty()) {
    if (find_node(p) != nullptr) return p;
    if (p == "-") break;
    p = parent_of_template_path(p);
  }
  return cached_nodes_.front().path;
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

  if (cached_nodes_.empty()) return;

  const auto* cur_ptr = find_node(current_path_);
  if (!cur_ptr) {
    current_path_ = cached_nodes_.front().path;
    cur_ptr = &cached_nodes_.front();
  }

  // Walk parent template paths in O(depth) via O(1) hash lookups.
  std::vector<const gs::api::OutlineNode*> chain;
  std::string p = cur_ptr->path;
  while (!p.empty()) {
    const auto* node = find_node(p);
    if (!node) break;
    chain.push_back(node);
    if (p == "-") break;
    p = parent_of_template_path(p);
  }
  std::reverse(chain.begin(), chain.end());
  if (chain.empty()) return;

  const auto& cur_node = *chain.back();
  current_is_decision_ = cur_node.kind == gs::api::NodeKind::kDecision;
  current_is_chance_ = cur_node.kind == gs::api::NodeKind::kChance;
  current_is_facing_ = current_is_decision_ && spot_node_is_facing(cur_node);

  // Use chip units in the tree editor so every bet/raise chip displays both engine-chip size and % of pot.
  const NumberFormat fmt{Units::kChips, bb_};
  const ActionPalette palette = settings_.action_palette();
  const BandOrder band_order = settings_.appearance.band_order;

  line_boxes_.reserve(chain.size());
  for (size_t ci = 0; ci < chain.size(); ++ci) {
    const auto& n = *chain[ci];
    const bool is_last = (ci + 1 == chain.size());
    const int taken_idx = (!is_last) ? find_action_index_for_child(n, chain[ci + 1]->path) : -1;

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
    const auto& child = *chain[ci];
    const auto& parent = *chain[ci - 1];
    if (parent.kind != gs::api::NodeKind::kDecision) continue;
    const int act_idx = find_action_index_for_child(parent, child.path);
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
      // OutlineNode amounts are already in engine-chip units (chip_unit = 1.0).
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
    if (outline_truncated_) return submit_subtree_fetch(next, true);
    return false;
  }
  // Auto-step through a single-child template chance node (D*) so the next street's actions appear immediately.
  if (child->kind == gs::api::NodeKind::kChance) {
    const std::string after_deal = join_template_path(child->path, "D*");
    if (find_node(after_deal) != nullptr) {
      next = after_deal;
    } else if (outline_truncated_) {
      return submit_subtree_fetch(after_deal, false);
    }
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
    if (find_node(next) == nullptr) {
      if (outline_truncated_) return submit_subtree_fetch(next, false);
      return false;
    }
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
  const std::string normalized = template_path.empty() ? std::string("-") : template_path;
  if (find_node(normalized) == nullptr && outline_truncated_) {
    return submit_subtree_fetch(normalized, false);
  }
  const std::string target = deepest_existing_ancestor(normalized);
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
  req.epoch = ++shared_->epoch;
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
  req.epoch = ++shared_->epoch;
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
  if (!bet.empty()) e["bet"] = (iequals_none(bet) ? std::string("") : bet);
  if (!raise.empty()) e["raise"] = (iequals_none(raise) ? std::string("") : raise);
  const std::string sid = trim(seat_id);
  if (!sid.empty()) e["seat"] = sid;
  if (!streets.empty()) e["streets"] = streets;
  const std::string n = trim(note);
  if (!n.empty()) e["note"] = n;

  auto next_edits = edits_;
  next_edits.push_back(e.dump());

  PendingRequest req;
  req.epoch = ++shared_->epoch;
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
  req.epoch = ++shared_->epoch;
  req.candidate_spot = build_spot_with_edits(base_spot_json_, next_edits);
  req.candidate_edits = std::move(next_edits);
  req.desired_path = current_path_;
  req.success_status = "Set raise cap " + std::to_string(cap) + " below " + format_template_path(current_path_);
  req.commit_on_success = true;
  submit_describe(std::move(req));
  return true;
}

bool TreeEditorModel::set_raise_cap_text(const std::string& cap_text, const std::string& note) {
  if (read_only_ || busy_) return false;
  const std::string s = trim(cap_text);
  int cap = -1;
  const auto r = std::from_chars(s.data(), s.data() + s.size(), cap);
  if (s.empty() || r.ec != std::errc() || r.ptr != s.data() + s.size()) {
    error_text_ = "Raise cap must be a non-negative integer (0..1000)";
    ++revision_;
    if (on_changed) on_changed();
    return false;
  }
  return set_raise_cap(cap, note);
}

bool TreeEditorModel::delete_edit(size_t edit_index) {
  if (read_only_ || busy_ || edit_index >= edits_.size()) return false;
  auto next_edits = edits_;
  next_edits.erase(next_edits.begin() + std::ptrdiff_t(edit_index));

  PendingRequest req;
  req.epoch = ++shared_->epoch;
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
  req.epoch = ++shared_->epoch;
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
  req.epoch = ++shared_->epoch;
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
  if (!stats_.streets.empty()) {
    out += " (";
    for (size_t i = 0; i < stats_.streets.size(); ++i) {
      if (i > 0) out += ", ";
      out += street_title(stats_.streets[i].street) + " " + NumberFormat::thousands(stats_.streets[i].decisions);
    }
    out += ")";
  }
  out += " · ";
  if (base_stats_.valid && base_stats_.total_nodes != stats_.total_nodes) {
    out += "Nodes: " + NumberFormat::thousands(base_stats_.total_nodes) + " → " +
           NumberFormat::thousands(stats_.total_nodes) +
           format_signed_delta(base_stats_.total_nodes, stats_.total_nodes);
  } else {
    out += "Nodes: " + NumberFormat::thousands(stats_.total_nodes);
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
