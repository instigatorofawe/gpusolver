// MC11: the heads-up projection of a blueprint's flop root; MC12a: LBR (preflop_backend_impl.hpp).
#include "mccfr_engine/preflop_backend_impl.hpp"

namespace gs::mccfr_engine {

namespace preflop_impl {

namespace {

// ---------------------------------------------------------------------------------------------------------
// MC12a: the LBR evaluator's copy of a solution

// Every postflop decision's rows (each bucket, f32), copied from a policy so that an LBR evaluation runs off the
// backend's thread while a live job trains on.
class RowsPolicy final : public nlhe::PostflopPolicy {
 public:
  RowsPolicy(const nlhe::PreflopGame& g, const nlhe::PostflopPolicy& src) : n_pre_(g.preflop_nodes()) {
    const mccfr::PublicTree& pt = g.tree();
    first_.assign(pt.size() - n_pre_, 0);
    k_.assign(pt.size() - n_pre_, 0);
    size_t total = 0;
    for (uint32_t i = n_pre_; i < pt.size(); ++i)
      if (pt.node(i).kind == mccfr::NodeKind::kDecision) total += size_t(pt.node(i).num_classes) * pt.node(i).num_children;
    rows_.reserve(total);
    std::vector<double> row(mccfr::kMaxActions);
    for (uint32_t i = n_pre_; i < pt.size(); ++i) {
      const mccfr::PublicNode& n = pt.node(i);
      if (n.kind != mccfr::NodeKind::kDecision) continue;
      first_[i - n_pre_] = rows_.size();
      k_[i - n_pre_] = uint8_t(n.num_children);
      for (uint32_t b = 0; b < n.num_classes; ++b) {
        src.row(i, b, row.data());
        for (uint32_t a = 0; a < n.num_children; ++a) rows_.push_back(float(row[a]));
      }
    }
  }
  void row(uint32_t node, uint32_t bucket, double* out) const override {
    const size_t i = node - n_pre_;
    const float* p = rows_.data() + first_[i] + size_t(bucket) * k_[i];
    for (int a = 0; a < k_[i]; ++a) out[a] = double(p[a]);
  }

 private:
  uint32_t n_pre_ = 0;
  std::vector<size_t> first_;
  std::vector<uint8_t> k_;
  std::vector<float> rows_;
};

}  // namespace

// Everything an LBR evaluation (MC12a) or a head-to-head match (MC12b) needs, owned (the backend may be rebuilt or
// closed while it runs).
struct LbrSnapshot {
  std::shared_ptr<const rules::PreflopTree> tree;
  nlhe::GameSettings settings;  // its raw pointers point into the holders below
  std::shared_ptr<const pushfold::ClassTables> tables;
  std::shared_ptr<const equity::HuComboTable> hu_combo;
  std::vector<double> profile;
  std::unique_ptr<nlhe::PostflopPolicy> post;
  int32_t root = -1;  // a subgame's flop root (preflop node id) and its flop
  std::array<Card, 3> flop{};
  json source;  // the report's "source"
};

namespace {

// MC12b: the multiway LBR of a solution of 3+ seats (mc12b.md §3.3), its gs.lbr/1 report.
api::LbrReport run_lbr_multiway(const LbrSnapshot& s, const api::LbrQuery& q) {
  api::LbrReport out;
  nlhe::MwLbrOptions o;
  o.deals = q.deals;
  o.seed = q.seed;
  o.max_seconds = q.max_seconds;
  o.samples = q.samples;
  o.boards = q.boards;
  if (q.preflop == "lbr") o.preflop = nlhe::LbrPreflop::kLbr;
  else if (q.preflop == "call") o.preflop = nlhe::LbrPreflop::kCall;
  else throw std::invalid_argument("lbr: preflop is \"call\" or \"lbr\"");
  if (q.equity != "range" && q.equity != "calling_range")
    throw std::invalid_argument("lbr: equity is \"range\" or \"calling_range\"");
  std::vector<std::string> warnings;
  if (q.equity == "range")
    warnings.push_back("equity \"range\" does not apply with 3+ seats: the multiway LBR values a called bet against "
                       "the sampled hands that continue (calling_range)");
  const nlhe::PreflopGame game(*s.tree, s.settings);
  ThreadPool pool(ThreadPoolOptions{q.threads > 0 ? q.threads : 0, 0, ThreadQos::kUserInitiated});
  const nlhe::MwLbrResult r =
      nlhe::multiway_local_best_response(game, nlhe::Policy{s.profile, s.post.get()}, o, &pool);
  const double mbb = 1000.0 / r.bb;
  json rep;
  rep["schema"] = "gs.lbr/1";
  rep["multiway"] = true;
  rep["source"] = s.source;
  rep["query"] = {{"deals", q.deals},     {"seed", q.seed},         {"threads", pool.num_threads()},
                  {"max_seconds", q.max_seconds}, {"extra_sizes", q.extra_sizes}, {"preflop", q.preflop},
                  {"equity", q.equity},   {"path", q.path},         {"samples", q.samples},
                  {"boards", q.boards}};
  rep["units"] = {{"mbb", "thousandths of a big blind per hand"},
                  {"values", "the responder's net winnings per hand in each seat, the blueprint in every other seat; "
                             "self: the blueprint's own winnings in that seat on the same deals; gain = value - self"}};
  const json& ids = s.source["seats"];
  json seats = json::array();
  for (int h = 0; h < int(r.responder_seats.size()); ++h) {
    const int seat = r.responder_seats[size_t(h)];
    seats.push_back({{"seat", ids.is_array() && size_t(seat) < ids.size() ? ids[size_t(seat)] : json(seat)},
                     {"value_mbb", r.value[size_t(h)] * mbb},
                     {"se_mbb", r.se[size_t(h)] * mbb},
                     {"self_mbb", r.self[size_t(h)] * mbb},
                     {"self_se_mbb", r.self_se[size_t(h)] * mbb},
                     {"gain_mbb", r.gain[size_t(h)] * mbb},
                     {"gain_se_mbb", r.gain_se[size_t(h)] * mbb}});
  }
  rep["seats"] = seats;
  rep["lbr_mbb"] = r.lbr * mbb;
  rep["se_mbb"] = r.lbr_se * mbb;
  rep["gain_sum_mbb"] = r.gain_sum * mbb;
  rep["gain_sum_se_mbb"] = r.gain_sum_se * mbb;
  rep["deals"] = r.deals;
  rep["seconds"] = r.seconds;
  rep["deals_per_s"] = r.seconds > 0 ? double(r.deals) / r.seconds : 0.0;
  rep["timed_out"] = r.timed_out;
  rep["raked"] = r.raked;
  rep["note"] = "gain_sum_mbb <= NashConv (the sum of the seats' best-response gains) up to its standard error, with "
                "or without rake; lbr_mbb is the mean of the seats' values";
  json acts = json::object();
  const char* streets[4] = {"preflop", "flop", "turn", "river"};
  for (int st = 0; st < 4; ++st)
    acts[streets[st]] = {{"fold", r.actions[size_t(st)][0]},
                         {"check_call", r.actions[size_t(st)][1]},
                         {"bet_raise", r.actions[size_t(st)][2]}};
  rep["responder_actions"] = acts;
  rep["tuples_dropped"] = r.tuples_dropped;
  rep["unmapped_decisions"] = 0;
  rep["unmapped_fallback"] = "check_call";
  rep["unmapped_actions"] = {{"fold", 0}, {"check_call", 0}, {"bet_raise", 0}};
  rep["unmapped_runs"] = 0;
  rep["unmapped_value_mbb"] = 0.0;
  rep["rich_nodes"] = {0, 0};
  rep["warnings"] = warnings;
  out.report_json = rep.dump();
  out.lbr_mbb = r.lbr * mbb;
  out.se_mbb = r.lbr_se * mbb;
  out.deals = r.deals;
  out.seconds = r.seconds;
  return out;
}

api::LbrReport run_lbr(const LbrSnapshot& s, const api::LbrQuery& q) {
  if (s.tree->seats() > 2) return run_lbr_multiway(s, q);
  api::LbrReport out;
  nlhe::LbrOptions o;
  o.deals = q.deals;
  o.seed = q.seed;
  o.max_seconds = q.max_seconds;
  o.extra_bets = q.extra_sizes;
  o.root = s.root;
  o.flop = s.flop;
  if (q.preflop == "lbr") o.preflop = nlhe::LbrPreflop::kLbr;
  else if (q.preflop != "call") throw std::invalid_argument("lbr: preflop is \"call\" or \"lbr\"");
  if (q.equity == "calling_range") o.equity = nlhe::LbrEquity::kCallingRange;
  else if (q.equity != "range") throw std::invalid_argument("lbr: equity is \"range\" or \"calling_range\"");
  std::unique_ptr<equity::HuClassTable> table;
  if (o.preflop == nlhe::LbrPreflop::kLbr && s.root < 0) {
    try {
      const std::filesystem::path f =
          q.tables_dir.empty() ? equity::ensure_table(equity::TableKind::kHuClass)
                               : std::filesystem::path(q.tables_dir) / equity::table_file_name(equity::TableKind::kHuClass);
      table = std::make_unique<equity::HuClassTable>(equity::read_hu_class(f));
    } catch (const std::exception& e) {
      out.status = {Code::kUnsupported, std::string("lbr: preflop \"lbr\" needs the heads-up class table: ") + e.what(), ""};
      return out;
    }
    o.preflop_table = table.get();
  }
  const nlhe::PreflopGame game(*s.tree, s.settings);
  ThreadPool pool(ThreadPoolOptions{q.threads > 0 ? q.threads : 0, 0, ThreadQos::kUserInitiated});
  const nlhe::LbrResult r = nlhe::local_best_response(game, nlhe::Policy{s.profile, s.post.get()}, o, &pool);
  const double mbb = 1000.0 / r.bb;
  json rep;
  rep["schema"] = "gs.lbr/1";
  rep["source"] = s.source;
  rep["query"] = {{"deals", q.deals},          {"seed", q.seed},     {"threads", pool.num_threads()},
                  {"max_seconds", q.max_seconds}, {"extra_sizes", q.extra_sizes}, {"preflop", q.preflop},
                  {"equity", q.equity},        {"path", q.path}};
  rep["units"] = {{"mbb", "thousandths of a big blind per hand"},
                  {"values", s.root >= 0 ? "the responder's winnings relative to half the root's pot (the exact "
                                           "engine's convention)"
                                         : "the responder's net winnings per hand"}};
  json seats = json::array();
  for (int p = 0; p < 2; ++p)
    seats.push_back({{"seat", s.source["seats"].is_array() && s.source["seats"].size() == 2 ? s.source["seats"][size_t(p)]
                                                                                          : json(p)},
                     {"value_mbb", r.value[size_t(p)] * mbb},
                     {"se_mbb", r.se[size_t(p)] * mbb}});
  rep["seats"] = seats;
  rep["lbr_mbb"] = r.lbr * mbb;
  rep["se_mbb"] = r.lbr_se * mbb;
  rep["deals"] = r.deals;
  rep["seconds"] = r.seconds;
  rep["deals_per_s"] = r.seconds > 0 ? double(r.deals) / r.seconds : 0.0;
  rep["timed_out"] = r.timed_out;
  const bool raked = s.settings.rake.raked();
  rep["raked"] = raked;
  rep["note"] = raked ? "with rake the game is not zero-sum: lbr_mbb is the responder's mean winnings, not a bound on "
                        "the exploitability"
                      : "lbr_mbb <= the exploitability (NashConv / 2) up to its standard error";
  json acts = json::object();
  const char* streets[4] = {"preflop", "flop", "turn", "river"};
  for (int st = 0; st < 4; ++st)
    acts[streets[st]] = {{"fold", r.actions[size_t(st)][0]},
                         {"check_call", r.actions[size_t(st)][1]},
                         {"bet_raise", r.actions[size_t(st)][2]}};
  rep["responder_actions"] = acts;
  rep["unmapped_decisions"] = r.unmapped;
  rep["unmapped_fallback"] = "check_call";
  rep["unmapped_actions"] = {{"fold", r.unmapped_actions[0]},
                             {"check_call", r.unmapped_actions[1]},
                             {"bet_raise", r.unmapped_actions[2]}};
  rep["unmapped_runs"] = r.unmapped_runs;
  rep["unmapped_value_mbb"] = r.unmapped_value * mbb;
  rep["rich_nodes"] = {r.rich_nodes[0], r.rich_nodes[1]};
  rep["warnings"] = r.warnings;
  out.report_json = rep.dump();
  out.lbr_mbb = r.lbr * mbb;
  out.se_mbb = r.lbr_se * mbb;
  out.deals = r.deals;
  out.seconds = r.seconds;
  return out;
}

// MC12b: hero seats of a head-to-head query, ids or indexes ("" = every seat).
std::vector<int> parse_hero_seats(const std::string& text, const json& ids, int n) {
  std::vector<int> out;
  std::stringstream ss(text);
  std::string x;
  while (std::getline(ss, x, ',')) {
    while (!x.empty() && x.front() == ' ') x.erase(x.begin());
    while (!x.empty() && x.back() == ' ') x.pop_back();
    if (x.empty()) continue;
    int seat = -1;
    for (int s = 0; s < n && ids.is_array() && size_t(s) < ids.size(); ++s)
      if (ids[size_t(s)].is_string() && ids[size_t(s)].get<std::string>() == x) seat = s;
    if (seat < 0 && std::all_of(x.begin(), x.end(), [](char c) { return c >= '0' && c <= '9'; }) && x.size() < 4)
      seat = std::stoi(x);
    if (seat < 0 || seat >= n) throw std::invalid_argument("head-to-head: no seat \"" + x + "\"");
    out.push_back(seat);
  }
  return out;
}

// MC12b: AIVAT head-to-head between two snapshots (mc12b.md §2.3), its gs.h2h/1 report.
api::H2hReport run_h2h(const LbrSnapshot& a, const LbrSnapshot& b, const api::H2hQuery& q) {
  api::H2hReport out;
  if (q.deals < 1) throw std::invalid_argument("head-to-head: deals must be at least 1");
  if (q.preflop_boards < 1) throw std::invalid_argument("head-to-head: preflop_boards must be at least 1");
  const nlhe::PreflopGame ga(*a.tree, a.settings), gb(*b.tree, b.settings);
  nlhe::H2hOptions o;
  o.deals = q.deals;
  o.seed = q.seed;
  o.max_seconds = q.max_seconds;
  o.preflop_boards = q.preflop_boards;
  o.hero_seats = parse_hero_seats(q.hero_seats, a.source["seats"], ga.num_players());
  ThreadPool pool(ThreadPoolOptions{q.threads > 0 ? q.threads : 0, 0, ThreadQos::kUserInitiated});
  nlhe::H2hResult r;
  try {
    r = nlhe::head_to_head({&ga, {a.profile, a.post.get()}}, {&gb, {b.profile, b.post.get()}}, o, &pool);
  } catch (const std::invalid_argument& e) {
    if (std::string(e.what()).rfind("head-to-head: the two solutions", 0) != 0) throw;
    out.status = {Code::kUnsupported, e.what(), ""};
    return out;
  }
  const double mbb = 1000.0 / r.bb;
  json rep;
  rep["schema"] = "gs.h2h/1";
  rep["a"] = a.source;
  rep["b"] = b.source;
  rep["query"] = {{"deals", q.deals},
                  {"seed", q.seed},
                  {"threads", pool.num_threads()},
                  {"max_seconds", q.max_seconds},
                  {"preflop_boards", q.preflop_boards},
                  {"hero_seats", q.hero_seats}};
  rep["units"] = {{"mbb", "thousandths of a big blind per hand"},
                  {"values", "A's net winnings per hand, A in the hero seat and B in every other seat"}};
  rep["value_mbb"] = r.mean * mbb;
  rep["se_mbb"] = r.mean_se * mbb;
  rep["plain_mbb"] = r.plain_mean * mbb;
  rep["plain_se_mbb"] = r.plain_mean_se * mbb;
  rep["diff_mbb"] = r.diff * mbb;
  rep["diff_se_mbb"] = r.diff_se * mbb;
  rep["diff_z"] = r.diff_se > 0 ? r.diff / r.diff_se : 0.0;
  rep["variance_factor"] = r.variance_factor;
  rep["plain_equivalent_deals"] = double(r.deals) * r.variance_factor;
  const json& ids = a.source["seats"];
  json seats = json::array();
  for (size_t h = 0; h < r.hero_seats.size(); ++h) {
    const int seat = r.hero_seats[h];
    seats.push_back({{"seat", ids.is_array() && size_t(seat) < ids.size() ? ids[size_t(seat)] : json(seat)},
                     {"value_mbb", r.value[h] * mbb},
                     {"se_mbb", r.se[h] * mbb},
                     {"plain_mbb", r.plain[h] * mbb},
                     {"plain_se_mbb", r.plain_se[h] * mbb},
                     {"variance_factor", r.variance_factor_seat[h]}});
  }
  rep["seats"] = seats;
  rep["deals"] = r.deals;
  rep["seconds"] = r.seconds;
  rep["deals_per_s"] = r.seconds > 0 ? double(r.deals) / r.seconds : 0.0;
  rep["timed_out"] = r.timed_out;
  rep["raked"] = r.raked;
  rep["note"] = std::string("AIVAT is unbiased: diff (plain - AIVAT) is 0 in expectation, diff_z its z-score") +
                (r.raked ? "; with rake both sides pay it, so A = B gives minus the rake per seat" : "");
  out.report_json = rep.dump();
  out.value_mbb = r.mean * mbb;
  out.se_mbb = r.mean_se * mbb;
  out.plain_mbb = r.plain_mean * mbb;
  out.plain_se_mbb = r.plain_mean_se * mbb;
  out.variance_factor = r.variance_factor;
  out.deals = r.deals;
  out.seconds = r.seconds;
  return out;
}

}  // namespace

// MC12b: the preflop backend's PolicySnapshot (both sides of a match must be one).
class H2hSnapshot final : public session::PolicySnapshot {
 public:
  explicit H2hSnapshot(std::shared_ptr<const LbrSnapshot> s) : s_(std::move(s)) {}
  api::H2hReport head_to_head(const session::PolicySnapshot& other, const api::H2hQuery& q) const override {
    const auto* o = dynamic_cast<const H2hSnapshot*>(&other);
    if (!o) {
      api::H2hReport r;
      r.status = {Code::kUnsupported, "head-to-head: the opponent is not an nlhe_mccfr or pushfold_exact solution", ""};
      return r;
    }
    return run_h2h(*s_, *o->s_, q);
  }

 private:
  std::shared_ptr<const LbrSnapshot> s_;
};

// ---- MC11: the heads-up projection; MC12a: LBR
std::string PreflopBackend::projected_node(const spot::HuSpot& hs, const std::string& suffix, Status& out) {
  const ActionTree tree(hs.tree);
  nav::SpotMeta meta;
  for (int s = 0; s < 2; ++s) {
    nav::SeatMeta& m = meta.seats[size_t(s)];
    m.id = hs.seat_id[size_t(s)];
    m.role = s == 0 ? "OOP" : "IP";
    m.stack = tree.config().effective_stack;
    m.start_committed = hs.start_committed[size_t(s)] / hs.chip_unit;
  }
  const nav::Navigator nv(tree, hs.board, std::array<std::vector<Hole>, 2>{}, std::array<std::vector<float>, 2>{},
                          false, std::move(meta));
  return nv.canonical_path(suffix, out);
}

api::Projection PreflopBackend::project(const api::ProjectQuery& q) {
  api::Projection r;
  std::vector<std::string> steps;
  if (!(q.path.empty() || q.path == "-")) {
    size_t pos = 0;
    for (;;) {
      const size_t end = q.path.find('/', pos);
      steps.push_back(q.path.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
      if (end == std::string::npos) break;
      pos = end + 1;
    }
  }
  size_t d = steps.size();
  for (size_t i = 0; i < steps.size(); ++i)
    if (!steps[i].empty() && steps[i][0] == 'D') {
      d = i;
      break;
    }
  std::string prefix = "-";
  if (d > 0) {
    prefix.clear();
    for (size_t i = 0; i < d; ++i) prefix += (i ? "/" : "") + steps[i];
  }
  const Walk pw = walk(prefix, r.status);
  if (pw.empty()) return r;
  const int32_t id = pw.pre.back();
  const McNode& fr = spot_.view->node(id);
  if (fr.kind != McKind::kFlop) {
    r.status = {Code::kInvalidArgument, "not a flop root: a projection starts at a heads-up flop root", q.path};
    return r;
  }
  if (fr.live() != 2) {
    r.status = {Code::kUnsupported, "multiway flop root: the exact engine is heads-up", fr.path};
    return r;
  }
  if (d == steps.size()) {
    r.status = {Code::kInvalidArgument, "a projection needs the flop: " + fr.path + "/D<three cards>", q.path};
    return r;
  }
  const auto flop = parse_cards(std::string_view(steps[d]).substr(1));
  if (!flop || flop->size() != 3) {
    r.status = {Code::kInvalidArgument, "the flop step deals three cards", steps[d]};
    return r;
  }
  std::vector<Card> f = *flop;
  std::sort(f.begin(), f.end(), std::greater<Card>());
  if (f[0] == f[1] || f[1] == f[2]) {
    r.status = {Code::kInvalidArgument, "a card is dealt twice", steps[d]};
    return r;
  }
  const std::string board = card_string(f[0]) + card_string(f[1]) + card_string(f[2]);
  r.root_path = fr.path + "/D" + board;
  r.projected_path = "-";
  r.blueprint_tree = q.tree_json.empty();
  const rules::Node& rn = spot_.tree->node(id);
  if (r.blueprint_tree && rn.postflop < 0) {
    r.status = {Code::kUnsupported,
                "no postflop tree at this flop root: give one (a gs.spot/2 sizes tree) to project it", fr.path};
    return r;
  }
  // A node below the flop decision on the blueprint's tree: validated by the blueprint's own walk, named by its
  // suffix. On a chosen tree it is checked against that tree, once the spot is built (below).
  if (d + 1 < steps.size() && r.blueprint_tree) {
    Status st;
    const Walk fw = walk(q.path, st);
    if (fw.empty()) {
      r.status = st;
      return r;
    }
    r.projected_path = fw.paths.back().substr(r.root_path.size() + 1);
  }
  // The two live seats in seat order (OOP first) and their reach at the root: the spot's ranges times their own
  // average strategy along the line, the board's combos removed.
  LineEval ev(pw);
  std::array<int, 2> live{-1, -1};
  for (int s = 0, n = 0; s < spot_.tree->seats() && n < 2; ++s)
    if (spot_.tree->is_live(id, s)) live[size_t(n++)] = s;
  const CardMask bm = mask_of(f);
  std::array<std::string, 2> ranges;
  for (int k = 0; k < 2; ++k) {
    const std::vector<float> rc = reach(ev, pw.pre.size() - 1, live[size_t(k)]);
    Range range;
    double combos = 0;
    for (int c = 0; c < kNumCombos; ++c)
      if (!(combo_mask(c) & bm) && rc[size_t(c)] > 0) {
        range.set_weight(c, rc[size_t(c)]);
        combos += rc[size_t(c)];
      }
    const std::string& sid = spot_.view->spot().ids[size_t(live[size_t(k)])];
    if (range.empty()) {
      r.status = {Code::kInvalidArgument, sid + " never reaches this flop with any hand", r.root_path};
      return r;
    }
    ranges[size_t(k)] = range.to_string();
    r.seats.push_back(live[size_t(k)]);
    r.seat_ids.push_back(sid);
    r.combos.push_back(combos);
  }
  std::string text;
  try {
    text = spot::postflop_root_spot(spot_.normalized, *spot_.tree, id, board, &ranges,
                                    r.blueprint_tree ? nullptr : &q.tree_json);
  } catch (const std::exception& e) {
    r.status = {Code::kInvalidArgument, e.what(), "/tree"};
    return r;
  }
  const spot::CheckResult cr = spot::check(text);
  if (const api::Diagnostic* e = cr.first_error()) {
    r.status = {Code::kInvalidArgument, e->message, e->pointer};
    return r;
  }
  r.spot_json = cr.normalized_json;
  r.spot_key = cr.spot_key;
  if (d + 1 < steps.size() && !r.blueprint_tree) {
    std::string suffix;
    for (size_t i = d + 1; i < steps.size(); ++i) suffix += (suffix.empty() ? "" : "/") + steps[i];
    Status st;
    r.projected_path = projected_node(*cr.hu, suffix, st);
    if (!st.ok()) {
      r.status = st;
      return r;
    }
  }
  r.pot = spot_.tree->pot(id);
  r.stack = std::min(spot_.tree->behind(id, live[0]), spot_.tree->behind(id, live[1]));
  json df;
  df["kind"] = "hu_flop_projection";
  df["solution_id"] = kind_ == Kind::kLoaded ? loaded_id_ : std::string();
  df["source_spot_key"] = spot_.key;
  df["engine"] = engine_id();
  df["iteration"] = iteration();
  df["path"] = r.root_path;
  df["root"] = fr.path;
  df["board"] = board;
  df["seats"] = r.seats;
  df["seat_ids"] = r.seat_ids;
  df["tree"] = r.blueprint_tree ? "blueprint" : "chosen";
  // UA5: a tiered rake is projected as the one cap of this pot (spot::postflop_root_spot): keep the structure it
  // came from, so the link says which tier applied.
  if (const json n = json::parse(spot_.normalized); n["game"]["rake"].contains("cap_tiers"))
    df["rake"] = n["game"]["rake"];
  if (bk_ && bp_ && bp_->root_of_pre(id) >= 0) df["abstraction"] = bk_->fingerprint();
  df["translation"] = {{"prefix", r.root_path}, {"suit_map", {0, 1, 2, 3}}};
  r.derived_from_json = df.dump();
  return r;
}

std::shared_ptr<const session::AbstractRootPolicy> PreflopBackend::abstract_policy(const std::string& path,
                                                                                 Status& out) {
  const Walk w = walk(path, out);
  if (w.empty()) return nullptr;
  if (w.root < 0) {
    out = {Code::kInvalidArgument, "not a postflop path: give the flop decision <flop root>/D<flop>", path};
    return nullptr;
  }
  if (!post_ready()) {
    out = {Code::kUnsupported, "this solution has no abstract postflop strategy", path};
    return nullptr;
  }
  // MC14: a three-way root has no heads-up ActionTree (Blueprint::tree_of would throw).
  if (!bp_->heads_up_template(bp_->root(w.root).tmpl)) {
    out = {Code::kUnsupported, "multiway flop root: the exact engine is heads-up", path};
    return nullptr;
  }
  auto p = std::make_shared<session::AbstractRootPolicy>();
  const int r = w.root;
  p->tree = std::shared_ptr<const ActionTree>(bp_, &bp_->tree_of(r));  // aliasing: keeps the blueprint alive
  p->buckets = bk_->counts();
  p->fingerprint = bk_->fingerprint();
  p->board_buckets = [bk = bk_](std::span<const Card> board, std::span<uint16_t> o) { bk->board_buckets(board, o); };
  const ActionTree& at = *p->tree;
  const nlhe::PostflopPolicy* pol = post_policy();
  p->first.assign(at.size(), ~uint64_t(0));
  size_t total = 0;
  for (uint32_t n = 0; n < at.size(); ++n)
    if (at.node(n).kind == gs::NodeKind::kDecision)
      total += size_t(bk_->buckets(street_index(at.node(n).street))) * at.node(n).num_children;
  p->rows.reserve(total);
  std::vector<double> row(kMaxActions);
  for (uint32_t n = 0; n < at.size(); ++n) {
    const TreeNode& tn = at.node(n);
    if (tn.kind != gs::NodeKind::kDecision) continue;
    p->first[n] = p->rows.size();
    const uint32_t B = bk_->buckets(street_index(tn.street));
    for (uint32_t b = 0; b < B; ++b) {
      pol->row(bp_->public_id(r, n), b, row.data());
      for (int a = 0; a < tn.num_children; ++a) p->rows.push_back(float(row[size_t(a)]));
    }
  }
  return p;
}

PreflopBackend::LbrRunner PreflopBackend::lbr_runner(const api::LbrQuery& q, Status& out) {
  const rules::PreflopTree& t = *spot_.tree;
  if (!missing_abs_.empty() || !no_values_.empty()) {
    out = {Code::kUnsupported, "lbr: " + (!missing_abs_.empty() ? missing_abs_ : no_values_), ""};
    return {};
  }
  if (q.deals < 1) {
    out = {Code::kInvalidArgument, "lbr: deals must be at least 1", ""};
    return {};
  }
  const bool subgame = !q.path.empty() && q.path != "-";
  if (t.seats() > 2) {  // MC12b: the multiway LBR, whole game, the blueprint's sizes
    if (subgame || !q.extra_sizes.empty()) {
      out = {Code::kUnsupported, std::string("lbr: with ") + std::to_string(t.seats()) + " seats the multiway LBR " +
                                     "measures the whole game with the solution's sizes (no " +
                                     (subgame ? "subgame path" : "extra sizes") + ")", q.path};
      return {};
    }
    if (q.samples < 1 || q.boards < 1 || q.boards > 4096) {
      out = {Code::kInvalidArgument, "lbr: samples must be at least 1 and boards 1 to 4096", ""};
      return {};
    }
  }
  int32_t root = -1;
  std::array<Card, 3> flop{};
  if (subgame) {
    const Walk w = walk(q.path, out);
    if (w.empty()) return {};
    if (w.root < 0 || w.post.size() != 1) {
      out = {Code::kInvalidArgument, "lbr: a subgame is a flop decision, <flop root>/D<flop>", q.path};
      return {};
    }
    root = bp_->root(w.root).pre;
    for (int i = 0; i < 3; ++i) flop[size_t(i)] = w.board[size_t(i)];
  }
  std::shared_ptr<LbrSnapshot> snap = make_snapshot(out);
  if (!snap) return {};
  snap->root = root;
  snap->flop = flop;
  return [snap](const api::LbrQuery& query) { return run_lbr(*snap, query); };
}

std::shared_ptr<LbrSnapshot> PreflopBackend::make_snapshot(Status& out) {
  const rules::PreflopTree& t = *spot_.tree;
  const nlhe::PreflopGame* g = engine_ ? &engine_->game() : value_game_.get();
  if (!g) {
    out = {Code::kUnsupported, "lbr: no strategy to measure yet", ""};
    return nullptr;
  }
  auto snap = std::make_shared<LbrSnapshot>();
  snap->tree = std::make_shared<rules::PreflopTree>(t);
  snap->tables = tables_;
  snap->hu_combo = hu_combo_;
  snap->settings = game_settings();
  snap->settings.tables = snap->tables.get();
  snap->settings.hu_combo = snap->hu_combo.get();
  snap->profile = profile();
  if (g->has_postflop()) snap->post = std::make_unique<RowsPolicy>(*g, *post_policy());
  json src = {{"engine", engine_id()}, {"iteration", iteration()}, {"spot_key", spot_.key}};
  src["solution_id"] = kind_ == Kind::kLoaded ? loaded_id_ : std::string();
  if (bk_) src["abstraction"] = bk_->fingerprint();
  json seats = json::array();
  const json sp = json::parse(spot_.normalized, nullptr, false);
  if (sp.is_object() && sp.contains("seats"))
    for (const json& s : sp["seats"]) seats.push_back(s.value("id", std::string()));
  src["seats"] = seats;
  src["bb"] = t.spot().bb;
  snap->source = std::move(src);
  return snap;
}

std::shared_ptr<const session::PolicySnapshot> PreflopBackend::policy_snapshot(Status& out) {
  if (!missing_abs_.empty() || !no_values_.empty()) {
    out = {Code::kUnsupported, "head-to-head: " + (!missing_abs_.empty() ? missing_abs_ : no_values_), ""};
    return nullptr;
  }
  std::shared_ptr<LbrSnapshot> snap = make_snapshot(out);
  if (!snap) {
    out.message = "head-to-head: no strategy to play yet";
    return nullptr;
  }
  return std::make_shared<H2hSnapshot>(std::move(snap));
}

}  // namespace preflop_impl

}  // namespace gs::mccfr_engine
