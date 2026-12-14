#include "api_json.hpp"

#include "gpusolver/api/poker.hpp"

#include <cmath>
#include <cstdio>
#include <sstream>

namespace gs::api::json {

namespace {

const char* name(Code c) {
  static const char* n[] = {"ok",    "invalid_argument", "parse_error", "out_of_memory", "metal_unavailable",
                            "not_found", "busy",       "stale",       "cancelled",     "unsupported",
                            "io",    "format",           "internal"};
  return n[int(c)];
}
const char* name(Street s) {
  static const char* n[] = {"preflop", "flop", "turn", "river"};
  return n[int(s)];
}
const char* name(NodeKind k) {
  static const char* n[] = {"decision", "chance", "terminal_fold", "terminal_showdown"};
  return n[int(k)];
}
const char* name(ActionKind k) {
  static const char* n[] = {"fold", "check", "call", "bet", "raise", "all_in"};
  return n[int(k)];
}
const char* name(SizeBucket b) {
  static const char* n[] = {"none", "small", "medium", "large", "overbet", "all_in"};
  return n[int(b)];
}
const char* name(JobState s) {
  static const char* n[] = {"empty", "building", "ready", "running", "stopping",
                            "stopped", "finished", "failed", "closed"};
  return n[int(s)];
}
const char* name(Performance p) {
  static const char* n[] = {"background", "balanced", "max"};
  return n[int(p)];
}
const char* name(CardState s) {
  static const char* n[] = {"dealt", "isomorphic", "dead"};
  return n[int(s)];
}
const char* name(CategoryKind k) {
  static const char* n[] = {"made", "draw_flag", "draw_class"};
  return n[int(k)];
}
const char* name(PostflopState s) {  // UA1
  static const char* n[] = {"none", "available", "multiway", "no_postflop", "abstraction_missing"};
  return n[int(s)];
}

class W {
 public:
  W& open() { return sep(), os << '{', first = true, *this; }
  W& close() { return os << '}', first = false, *this; }
  W& key(const char* k) {
    sep();
    str(k);
    os << ':';
    first = true;  // the value follows without a comma
    return *this;
  }
  W& str(const std::string& s) {
    os << '"';
    for (char c : s) {
      switch (c) {
        case '"': os << "\\\""; break;
        case '\\': os << "\\\\"; break;
        case '\n': os << "\\n"; break;
        case '\t': os << "\\t"; break;
        default:
          if (static_cast<unsigned char>(c) < 0x20) {
            char b[8];
            std::snprintf(b, sizeof b, "\\u%04x", c);
            os << b;
          } else {
            os << c;
          }
      }
    }
    os << '"';
    first = false;
    return *this;
  }
  W& num(double v) {
    if (!std::isfinite(v)) v = 0;
    char b[32];
    if (v == std::floor(v) && std::fabs(v) < 1e15) std::snprintf(b, sizeof b, "%.0f", v);
    else std::snprintf(b, sizeof b, "%.7g", v);
    os << b;
    first = false;
    return *this;
  }
  W& boolean(bool v) { return os << (v ? "true" : "false"), first = false, *this; }
  W& raw(const std::string& s) { return os << s, first = false, *this; }
  template <class V>
  W& arr(const V& v) {
    os << '[';
    for (size_t i = 0; i < v.size(); ++i) {
      if (i) os << ',';
      num(double(v[i]));
    }
    os << ']';
    first = false;
    return *this;
  }
  W& strs(const StringVec& v) {
    os << '[';
    for (size_t i = 0; i < v.size(); ++i) {
      if (i) os << ',';
      str(v[i]);
    }
    os << ']';
    first = false;
    return *this;
  }
  void sep() {
    if (!first) os << ',';
    first = false;
  }
  std::ostringstream os;
  bool first = true;
};

void put(W& w, const Status& s) {
  w.open().key("code").str(name(s.code)).key("message").str(s.message).key("location").str(s.location).close();
}
void put(W& w, const Action& a) {
  w.open()
      .key("kind").str(name(a.kind))
      .key("seat").num(a.seat)
      .key("street_to").num(double(a.street_to))
      .key("total_commit").num(double(a.total_commit))
      .key("pot_fraction").num(a.pot_fraction)
      .key("bucket").str(name(a.bucket))
      .key("token").str(a.token)
      .key("pio_token").str(a.pio_token)
      .key("label").str(a.label)
      .close();
}
void put(W& w, const NodeHeader& h) {
  w.open().key("path").str(h.path).key("pio_id").str(h.pio_id).key("kind").str(name(h.kind));
  w.key("street").str(name(h.street)).key("actor").num(h.actor).key("board").arr(h.board);
  w.key("pot").num(double(h.pot)).key("stacks").arr(h.stacks).key("committed").arr(h.committed);
  w.key("actions").raw("[");
  for (size_t i = 0; i < h.actions.size(); ++i) {
    if (i) w.raw(",");
    w.first = true;
    put(w, h.actions[i]);
  }
  w.raw("]");
  w.key("action_freq").arr(h.action_freq).key("taken").num(h.taken).key("line_freq").num(h.line_freq).close();
}
void put_actions(W& w, const ActionVec& v) {
  w.raw("[");
  for (size_t i = 0; i < v.size(); ++i) {
    if (i) w.raw(",");
    w.first = true;
    put(w, v[i]);
  }
  w.raw("]");
}
void put_seats(W& w, const SeatVec& v) {
  w.raw("[");
  for (size_t i = 0; i < v.size(); ++i) {
    if (i) w.raw(",");
    w.first = true;
    w.open().key("index").num(v[i].index).key("id").str(v[i].id).key("role").str(v[i].role).close();
  }
  w.raw("]");
}
void put(W& w, const RunoutRow& r) {
  w.open().key("card").num(r.card).key("available").boolean(r.available).key("action_freq").arr(r.action_freq);
  w.key("seat_ev").arr(r.seat_ev).key("seat_equity").arr(r.seat_equity).key("state").str(name(r.state));
  w.key("representative").num(r.representative).key("path").str(r.path).key("weight").num(r.weight);
  w.key("target_freq").num(r.target_freq).key("seat_combos").arr(r.seat_combos);
  w.key("action_ev_avg").arr(r.action_ev_avg).close();
}
void put(W& w, const CategoryDefVec& v) {
  w.raw("[");
  for (size_t i = 0; i < v.size(); ++i) {
    if (i) w.raw(",");
    w.first = true;
    w.open().key("id").num(v[i].id).key("kind").str(name(v[i].kind)).key("key").str(v[i].key);
    w.key("label").str(v[i].label).key("group").str(v[i].group).key("order").num(v[i].order);
    w.key("pio_name").boolean(v[i].pio_name).close();
  }
  w.raw("]");
}
void put_line(W& w, const NodeHeaderVec& v) {
  w.raw("[");
  for (size_t i = 0; i < v.size(); ++i) {
    if (i) w.raw(",");
    w.first = true;
    put(w, v[i]);
  }
  w.raw("]");
}
void put(W& w, const NodeView& v) {
  w.open().key("status");
  w.first = true;
  put(w, v.status);
  w.key("header");
  w.first = true;
  put(w, v.header);
  w.key("seats").raw("[");
  for (size_t i = 0; i < v.seats.size(); ++i) {
    if (i) w.raw(",");
    w.first = true;
    w.open().key("index").num(v.seats[i].index).key("id").str(v.seats[i].id).key("role").str(v.seats[i].role).close();
  }
  w.raw("]");
  w.key("resolved_path").str(v.resolved_path).key("iteration").num(v.iteration);
  w.key("values_iteration").num(v.values_iteration).key("values_stale").boolean(v.values_stale);
  w.key("values_estimated").boolean(v.values_estimated);
  w.key("present").arr(v.present).key("reach").arr(v.reach).key("strategy").arr(v.strategy);
  w.key("ev").arr(v.ev).key("equity").arr(v.equity).key("eqr").arr(v.eqr).key("action_ev").arr(v.action_ev);
  w.key("matchups").arr(v.matchups).key("seat_combos").arr(v.seat_combos).key("seat_ev").arr(v.seat_ev);
  w.key("seat_equity").arr(v.seat_equity).key("seat_eqr").arr(v.seat_eqr);
  w.key("action_freq").arr(v.action_freq).key("action_freq_real").arr(v.action_freq_real);
  w.key("action_combos").arr(v.action_combos).key("action_ev_avg").arr(v.action_ev_avg);
  w.key("made_category").arr(v.made_category).key("draw_flags").arr(v.draw_flags);
  if (!v.bucket.empty()) w.key("bucket").arr(v.bucket);  // MC10: blueprint postflop decisions only
  // UA1 (gui_contracts.md §4.15)
  const NodeFlags& f = v.flags;
  w.key("flags").open().key("abstracted").boolean(f.abstracted).key("runouts").boolean(f.runouts);
  w.key("locks").boolean(f.locks).key("tree_edit").boolean(f.tree_edit);
  w.key("postflop_available").boolean(f.postflop_available).key("postflop").str(name(f.postflop));
  w.key("postflop_reason").str(f.postflop_reason).close();
  w.key("live_seats").arr(v.live_seats);
  w.close();
}

}  // namespace

std::string to_json(const Status& s) {
  W w;
  put(w, s);
  return w.os.str();
}
std::string to_json(const NodeHeader& h) {
  W w;
  put(w, h);
  return w.os.str();
}
std::string to_json(const NodeView& v) {
  W w;
  put(w, v);
  return w.os.str();
}
std::string to_json(const NavResult& r) {
  W w;
  w.open().key("status");
  w.first = true;
  put(w, r.status);
  w.key("line");
  put_line(w, r.line);
  w.key("node");
  w.first = true;
  put(w, r.node);
  w.close();
  return w.os.str();
}
std::string to_json(const LineResult& r) {
  W w;
  w.open().key("status");
  w.first = true;
  put(w, r.status);
  w.key("nodes");
  put_line(w, r.nodes);
  w.close();
  return w.os.str();
}
std::string to_json(const ChanceView& c) {
  W w;
  w.open().key("status");
  w.first = true;
  put(w, c.status);
  w.key("path").str(c.path).key("street").str(name(c.street)).key("cards").raw("[");
  for (size_t i = 0; i < c.cards.size(); ++i) {
    if (i) w.raw(",");
    w.first = true;
    w.open().key("card").num(c.cards[i].card).key("state").str(name(c.cards[i].state));
    w.key("representative").num(c.cards[i].representative).close();
  }
  w.raw("]").key("cards_per_deal").num(c.cards_per_deal);
  w.key("postflop").str(name(c.postflop)).key("postflop_reason").str(c.postflop_reason).close();  // UA1
  return w.os.str();
}
std::string to_json(const Progress& p) {
  W w;
  w.open().key("seq").num(double(p.seq)).key("state").str(name(p.state)).key("iteration").num(p.iteration);
  w.key("phase").str(p.phase).key("elapsed_s").num(p.elapsed_s).key("ms_per_iteration").num(p.ms_per_iteration);
  w.key("eta_s").num(p.eta_s).key("metrics").raw("[");
  for (size_t i = 0; i < p.metrics.size(); ++i) {
    if (i) w.raw(",");
    w.first = true;
    w.open().key("id").str(p.metrics[i].id).key("value").num(p.metrics[i].value);
    w.key("at_iteration").num(p.metrics[i].at_iteration).close();
  }
  w.raw("]");
  w.key("trace_iteration").arr(p.trace_iteration).key("trace_seconds").arr(p.trace_seconds);
  w.key("trace_value").arr(p.trace_value).key("values_iteration").num(p.values_iteration);
  w.key("memory_bytes").num(double(p.memory_bytes)).key("backend").str(p.backend).key("threads").num(p.threads);
  w.key("perf").str(name(p.perf)).key("stop_reason").str(p.stop_reason).key("error");
  w.first = true;
  put(w, p.error);
  w.key("log").strs(p.log).key("log_cursor").num(double(p.log_cursor)).close();
  return w.os.str();
}
std::string to_json(const RunoutReport& r) {
  W w;
  w.open().key("status");
  w.first = true;
  put(w, r.status);
  w.key("template_path").str(r.template_path).key("actions");
  put_actions(w, r.actions);
  w.key("rows").raw("[");
  for (size_t i = 0; i < r.rows.size(); ++i) {
    if (i) w.raw(",");
    w.first = true;
    put(w, r.rows[i]);
  }
  w.raw("]").key("average");
  w.first = true;
  put(w, r.average);
  w.key("chance_path").str(r.chance_path).key("street").str(name(r.street));
  w.key("target_kind").str(name(r.target_kind)).key("actor").num(r.actor).key("seats");
  put_seats(w, r.seats);
  w.key("iteration").num(r.iteration).key("values_iteration").num(r.values_iteration);
  w.key("values_stale").boolean(r.values_stale).key("values_estimated").boolean(r.values_estimated).close();
  return w.os.str();
}
std::string to_json(const TreeOutline& t) {
  W w;
  w.open().key("status");
  w.first = true;
  put(w, t.status);
  w.key("nodes").raw("[");
  for (size_t i = 0; i < t.nodes.size(); ++i) {
    const OutlineNode& o = t.nodes[i];
    if (i) w.raw(",");
    w.first = true;
    w.open().key("path").str(o.path).key("kind").str(name(o.kind)).key("actor").num(o.actor);
    w.key("pot").num(double(o.pot)).key("actions");
    put_actions(w, o.actions);
    w.key("depth").num(o.depth).key("street").str(name(o.street)).key("parent").num(o.parent);
    w.key("index_in_parent").num(o.index_in_parent).key("child_count").num(o.child_count);
    w.key("stacks").arr(o.stacks).key("committed").arr(o.committed).close();
  }
  w.raw("]").key("from_path").str(t.from_path).key("total_nodes").num(double(t.total_nodes));
  w.key("truncated").boolean(t.truncated).close();
  return w.os.str();
}
std::string to_json(const CategoryDefs& d) {
  W w;
  w.open().key("status");
  w.first = true;
  put(w, d.status);
  w.key("scheme").str(d.scheme).key("made");
  put(w, d.made);
  w.key("draw_flags");
  put(w, d.draw_flags);
  w.key("draw_classes");
  put(w, d.draw_classes);
  w.close();
  return w.os.str();
}
std::string to_json(const EngineInfo& e) {
  W w;
  w.open().key("id").str(e.id).key("name").str(e.name).key("version").str(e.version).key("caps");
  w.first = true;
  const Capabilities& c = e.caps;
  w.open().key("exact_values").boolean(c.exact_values).key("exploitability").boolean(c.exploitability);
  w.key("node_locking").boolean(c.node_locking).key("tree_editing").boolean(c.tree_editing);
  w.key("resumable").boolean(c.resumable).key("isomorphism").boolean(c.isomorphism);
  w.key("runouts").boolean(c.runouts).key("multiway").boolean(c.multiway).key("preflop").boolean(c.preflop);
  w.key("max_seats").num(c.max_seats).key("save_modes").num(c.save_modes);
  w.key("card_abstraction").boolean(c.card_abstraction).key("sampled").boolean(c.sampled).close();
  w.key("metrics").raw("[");
  for (size_t i = 0; i < e.metrics.size(); ++i) {
    if (i) w.raw(",");
    w.first = true;
    w.open().key("id").str(e.metrics[i].id).key("label").str(e.metrics[i].label).key("unit").str(e.metrics[i].unit);
    w.key("lower_is_better").boolean(e.metrics[i].lower_is_better).close();
  }
  w.raw("]").key("primary_metric").str(e.primary_metric).key("options_schema_json").str(e.options_schema_json);
  w.close();
  return w.os.str();
}

// PL6w (pl6.md §10): hand tables (HandTablePage, its rows and HandSpace), field by field.
namespace {
void put(W& w, const HandTableRow& r) {
  w.open().key("key").str(r.key).key("label").str(r.label).key("hands").num(r.hands);
  w.key("combos").num(r.combos);
  w.key("reach").num(r.reach).key("freq").arr(r.freq).key("action_ev").arr(r.action_ev).key("ev").num(r.ev);
  w.key("equity").num(r.equity).key("eqr").num(r.eqr).key("bucket").num(r.bucket).key("leaf").boolean(r.leaf);
  w.key("order").num(double(r.order));
  if (r.order2 != 0) w.key("order2").num(double(r.order2));
  if (r.made_category != 0xFF)
    w.key("made_category").num(r.made_category).key("draw_class").num(r.draw_class).key("draw_flags").num(r.draw_flags);
  if (r.nut_rank >= 0) w.key("nut_rank").num(r.nut_rank);
  if (r.straight_outs >= 0) w.key("straight_outs").num(r.straight_outs);
  if (r.blocks >= 0.0) w.key("blocks").num(r.blocks);
  w.close();
}
}  // namespace
std::string to_json(const Capabilities& c) {
  W w;
  w.open().key("exact_values").boolean(c.exact_values).key("exploitability").boolean(c.exploitability);
  w.key("node_locking").boolean(c.node_locking).key("tree_editing").boolean(c.tree_editing);
  w.key("resumable").boolean(c.resumable).key("isomorphism").boolean(c.isomorphism);
  w.key("runouts").boolean(c.runouts).key("multiway").boolean(c.multiway).key("preflop").boolean(c.preflop);
  w.key("max_seats").num(c.max_seats).key("save_modes").num(c.save_modes);
  w.key("card_abstraction").boolean(c.card_abstraction).key("sampled").boolean(c.sampled);
  w.key("variants").strs(c.variants).key("limits").strs(c.limits).key("hand_tables").boolean(c.hand_tables).close();
  return w.os.str();
}
std::string to_json(const HandTablePage& p) {
  W w;
  w.open().key("status");
  w.first = true;
  put(w, p.status);
  w.key("total_rows").num(double(p.total_rows)).key("rows").raw("[");
  for (size_t i = 0; i < p.rows.size(); ++i) {
    if (i) w.raw(",");
    w.first = true;
    put(w, p.rows[i]);
  }
  w.raw("]").key("actions").strs(p.actions).key("space");
  w.first = true;
  w.open().key("variant").str(p.space.variant).key("cards").num(p.space.cards);
  w.key("count").num(p.space.count).key("order").str(p.space.order).close();
  w.key("totals");
  w.first = true;
  put(w, p.totals);
  w.key("available").num(p.available).key("values_iteration").num(p.values_iteration);
  if (p.overlapping) w.key("overlapping").boolean(true);
  w.close();
  return w.os.str();
}

}  // namespace gs::api::json
