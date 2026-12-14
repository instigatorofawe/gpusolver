#include "app/preflop_tab_model.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <nlohmann/json.hpp>

#include "app/format.hpp"
#include "app/live_fields.hpp"  // UA7: the build's ETA
#include "app/preflop_tree_editor.hpp"  // MC21b: tree.edits helpers
#include "gpusolver/api/engine.hpp"

namespace gs::app {

using nlohmann::json;

namespace {

struct FieldSpec {
  const char* id;
  const char* label;
  const char* placeholder;
  const char* tip;
};
constexpr FieldSpec kFields[] = {
    {"pf.stack", "Stack", "100", "Every seat's stack in big blinds (equal stacks); blinds 0.5 / 1"},
    {"pf.open", "Open", "2.5bb",
     "First raise of the seats after the blinds, in bb (2.5bb) or as a multiple (3x); several sizes: 2.2bb, 3bb"},
    {"pf.sb_open", "SB open", "3bb", "The small blind's raise when folded to (heads-up: the button's open)"},
    {"pf.bb_vs_limp", "BB vs limp", "4x", "The big blind's raise over the small blind's limp"},
    {"pf.3bet_ip", "3-bet IP", "3x",
     "Re-raise of a seat after the blinds facing an open (a multiple of the open; several: 3x, 4x)"},
    {"pf.3bet_sb", "SB 3-bet", "4x",
     "The small blind's re-raise facing an open (also over the big blind's raise of its limp)"},
    {"pf.4bet_ip", "4-bet IP", "2.2x",
     "Re-raise facing a 3-bet by a seat that acts after the 3-bettor postflop; facing a 4-bet only fold, call or "
     "all-in"},
    {"pf.max_seconds", "Stop after", "none", "Stop the solve after this many seconds (empty: no time limit)"},
    {"pf.max_iter", "Max iterations", "none",
     "Stop after this many iterations (rounds of sampled traversals per seat; empty: no limit)"},
    {"pf.target", "Stop at", "none",
     "Stop when the engine's primary metric reaches this value (empty: stop by time or iterations, the usual "
     "case for sampled engines)"},
    {"pf.threads", "Threads", "auto", "Solver threads (empty: the profile's default)"},
    // UA3: the Postflop section (the HU tree tab's sizes grammar: % of the pot, "3x" raises, "a" all-in).
    {"pf.post.flop.bet", "Flop bets", "33,75", "Flop bet sizes in % of the pot, both players (e.g. 33,75)"},
    {"pf.post.flop.raise", "Flop raises", "3x", "Flop raise sizes, both players (3x: three times the bet)"},
    {"pf.post.turn.bet", "Turn bets", "50,100", "Turn bet sizes in % of the pot, both players"},
    {"pf.post.turn.raise", "Turn raises", "3x", "Turn raise sizes, both players"},
    {"pf.post.river.bet", "River bets", "50,100", "River bet sizes in % of the pot, both players"},
    {"pf.post.river.raise", "River raises", "3x", "River raise sizes, both players"},
    // tree.raise_cap with cap_mode "nl", shown as the HU tree tab's betting cap: N bets = raise_cap N - 1.
    {"pf.post.raise_cap", "Betting cap", "none",
     "Bets a street, the opening bet included; the last one allowed is all-in only (3: a bet, a raise, then an "
     "all-in; 1: every bet is all-in). One number for every street, or flop / turn / river; empty: no cap"},
    // MC20b.
    {"pf.3bet_bb", "BB 3-bet", "5x", "The big blind's re-raise facing an open (often bigger than the small blind's)"},
    {"pf.squeeze", "Squeeze", "as 3-bet",
     "Re-raise facing an open and one or more callers, every seat; +1bb/caller adds a big blind per caller "
     "(4.5x+2.5bb/caller). Empty: the seat's 3-bet sizes"},
    {"pf.4bet_oop", "4-bet OOP", "2.5x", "Re-raise facing a 3-bet by a seat that acts before the 3-bettor postflop"},
    {"pf.cold_4bet", "Cold 4-bet", "as 4-bet",
     "Re-raise facing a 3-bet with a third player in: a seat not yet in the pot (a cold 4-bet), or the opener or "
     "caller facing a squeeze. Empty: the 4-bet sizes in or out of position"},
    {"pf.open.0", "Open 1", "", "This position's open; empty: the Open sizes"},
    {"pf.open.1", "Open 2", "", "This position's open; empty: the Open sizes"},
    {"pf.open.2", "Open 3", "", "This position's open; empty: the Open sizes"},
    {"pf.open.3", "Open 4", "", "This position's open; empty: the Open sizes"},
    {"pf.open.4", "Open 5", "", "This position's open; empty: the Open sizes"},
    {"pf.open.5", "Open 6", "", "This position's open; empty: the Open sizes"},
    {"pf.open.6", "Open 7", "", "This position's open; empty: the Open sizes"},
    {"pf.open.7", "Open 8", "", "This position's open; empty: the Open sizes"},
};
static_assert(std::size(kFields) == PreflopTabModel::kFieldCount);

std::string trim(std::string s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
  size_t i = 0;
  while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
  return s.substr(i);
}

std::optional<double> number(const std::string& t) {
  if (t.empty()) return std::nullopt;
  char* end = nullptr;
  const double v = std::strtod(t.c_str(), &end);
  if (!end || *end || !std::isfinite(v)) return std::nullopt;
  return v;
}

std::string num_text(double v) {
  std::string s = NumberFormat::fixed(v, 2);
  while (s.find('.') != std::string::npos && (s.back() == '0' || s.back() == '.')) {
    const bool dot = s.back() == '.';
    s.pop_back();
    if (dot) break;
  }
  return s;
}

// The size field `i` of the sizes (not the per-position opens).
std::string& size_of(PreflopSizes& z, int i) {
  switch (i) {
    case PreflopTabModel::kOpen:
      return z.open;
    case PreflopTabModel::kSbOpen:
      return z.sb_open;
    case PreflopTabModel::kBbVsLimp:
      return z.bb_vs_limp;
    case PreflopTabModel::kThreebetIp:
      return z.threebet_ip;
    case PreflopTabModel::kThreebetSb:
      return z.threebet_sb;
    case PreflopTabModel::kThreebetBb:
      return z.threebet_bb;
    case PreflopTabModel::kSqueeze:
      return z.squeeze;
    case PreflopTabModel::kFourbetOop:
      return z.fourbet_oop;
    case PreflopTabModel::kColdFourbet:
      return z.cold_fourbet;
    default:
      return z.fourbet_ip;
  }
}

std::string engine_mode(const SpotDocument& d) {
  if (!d.engine) return "";
  const json o = json::parse(d.engine->options_json, nullptr, false);
  const auto m = o.is_object() ? o.find("mode") : o.end();
  return o.is_object() && m != o.end() && m->is_string() ? m->get<std::string>() : std::string();
}

std::string rule_text(const json& r, bool pot_limit = false) { return preflop_rule_text(r.dump(), pot_limit); }

}  // namespace

PreflopTabModel::PreflopTabModel(Workspace& ws) : ws_(ws) {
  fields_.resize(kFieldCount);
  drafts_.resize(kFieldCount);
  for (int i = 0; i < kFieldCount; ++i) {
    fields_[size_t(i)].id = kFields[i].id;
    fields_[size_t(i)].label = kFields[i].label;
    fields_[size_t(i)].placeholder = kFields[i].placeholder;
    fields_[size_t(i)].tip = kFields[i].tip;
  }
  sync();
}

// ---- Document -> view ----------------------------------------------------------------------------------------

std::string PreflopTabModel::field_text_from_doc(int i) const {
  const SpotDocument& d = ws_.document().doc();
  const gs::api::Targets t = ws_.go_targets();
  switch (i) {
    case kStack:
      return setup_.equal_stacks ? num_text(setup_.stack_bb) : std::string();
    case kOpen:
    case kSbOpen:
    case kBbVsLimp:
    case kThreebetIp:
    case kThreebetSb:
    case kFourbetIp:
    case kThreebetBb:
    case kSqueeze:
    case kFourbetOop:
    case kColdFourbet: {
      PreflopSizes z = setup_.sizes;
      return setup_.profile == PreflopProfile::kStandard ? size_of(z, i) : std::string();
    }
    case kMaxSeconds:
      return t.max_seconds > 0 ? num_text(t.max_seconds) : std::string();
    case kMaxIterations:
      return t.max_iterations > 0 ? std::to_string(t.max_iterations) : std::string();
    case kTarget:
      return t.target_metric > 0 ? num_text(t.target_metric) : std::string();
    case kThreads:
      return d.engine && d.engine->threads > 0 ? std::to_string(d.engine->threads) : std::string();
    case kPostflopFlopBet:
    case kPostflopTurnBet:
    case kPostflopRiverBet:
      return menu_ ? menu_->bet[size_t((i - kPostflopFlopBet) / 2)] : std::string();
    case kPostflopFlopRaise:
    case kPostflopTurnRaise:
    case kPostflopRiverRaise:
      return menu_ ? menu_->raise[size_t((i - kPostflopFlopRaise) / 2)] : std::string();
    case kPostflopRaiseCap:
      return menu_ ? betting_cap_text(menu_->raise_cap) : std::string();
    default:
      if (i >= kOpenAt0 && i <= kOpenAtLast && setup_.profile == PreflopProfile::kStandard) {
        const std::vector<std::string> pos = gs::app::open_positions(setup_.seats);
        if (size_t(i - kOpenAt0) >= pos.size()) return {};
        const auto it = setup_.sizes.open_at.find(pos[size_t(i - kOpenAt0)]);
        return it != setup_.sizes.open_at.end() ? it->second : std::string();
      }
      return {};
  }
}

std::vector<std::string> PreflopTabModel::open_positions() const {
  return readable_ ? gs::app::open_positions(setup_.seats) : std::vector<std::string>{};
}

void PreflopTabModel::sync() {
  const SpotDocument& d = ws_.document().doc();
  // A spot the setup cannot read (a HU postflop spot pasted into a preflop window, deviation 3): the game's
  // controls are disabled and a note says why; nothing rewrites it (a preset replaces it, one undo step).
  const std::optional<PreflopSetup> read = preflop_setup_from_spot(d.spot_json);
  readable_ = read.has_value();
  setup_ = read.value_or(PreflopSetup{});
  menu_ = readable_ && setup_.postflop ? gs::app::postflop_menu(d.spot_json) : std::nullopt;
  const bool standard = setup_.profile == PreflopProfile::kStandard;
  // MC20b: the per-position opens are labelled by the seat count's positions; a draft of a slot whose position
  // changes with the seat count is dropped (it was typed for another seat).
  const std::vector<std::string> positions = open_positions();
  const bool seats_changed = open_seats_ != (readable_ ? setup_.seats : -1);
  open_seats_ = readable_ ? setup_.seats : -1;
  for (int k = 0; k <= kOpenAtLast - kOpenAt0; ++k) {
    Field& f = fields_[size_t(kOpenAt0 + k)];
    f.label = size_t(k) < positions.size() ? positions[size_t(k)] + " open" : kFields[kOpenAt0 + k].label;
    if (seats_changed) drafts_[size_t(kOpenAt0 + k)].reset();
  }
  for (int i = 0; i < kFieldCount; ++i) {
    Field& f = fields_[size_t(i)];
    const bool game = size_field(i);
    const bool slot = i < kOpenAt0 || size_t(i - kOpenAt0) < positions.size();  // a position at this seat count
    f.enabled = !ws_.browse_mode() && (i == kStack         ? readable_ && setup_.equal_stacks
                                       : game              ? readable_ && standard && slot
                                       : postflop_field(i) ? postflop_editable()
                                                           : true);
    // A postflop draft goes with the section (postflop turned off, a push/fold preset): it would block Build unseen.
    // So does a size draft whose field the profile no longer shows (push / fold, custom) or a slot past the seats.
    if ((postflop_field(i) || game) && !f.enabled) drafts_[size_t(i)].reset();
    if (drafts_[size_t(i)]) continue;  // the user's text stays until committed or replaced
    const std::string t = field_text_from_doc(i);
    if (t != f.text) {
      f.text = t;
      ++f.rev;
    }
    f.error = false;
    f.message.clear();
  }
  // MC21b: the Tree edits row and the "edited at N spots" marks of the size fields.
  read_tree_edits();
  for (int i = 0; i < kFieldCount; ++i) {
    fields_[size_t(i)].mark.clear();
    fields_[size_t(i)].mark_path.clear();
  }
  for (size_t k = 0; k < edits_.marks.size(); ++k) {
    const std::string& key = edits_.marks[k].first;
    int f = key == "open"           ? kOpen
            : key == "sb_open"      ? kSbOpen
            : key == "bb_vs_limp"   ? kBbVsLimp
            : key == "threebet_ip"  ? kThreebetIp
            : key == "threebet_sb"  ? kThreebetSb
            : key == "threebet_bb"  ? kThreebetBb
            : key == "squeeze"      ? kSqueeze
            : key == "fourbet_ip"   ? kFourbetIp
            : key == "fourbet_oop"  ? kFourbetOop
            : key == "cold_fourbet" ? kColdFourbet
                                    : -1;
    if (key.starts_with("open_at:")) {
      const std::vector<std::string> pos = open_positions();
      const auto it = std::find(pos.begin(), pos.end(), key.substr(8));
      if (it != pos.end()) f = kOpenAt0 + int(it - pos.begin());
    }
    if (f < 0) continue;
    const int n = edits_.mark_count[k];
    fields_[size_t(f)].mark = "edited at " + std::to_string(n) + (n == 1 ? " spot" : " spots");
    fields_[size_t(f)].mark_path = edits_.marks[k].second;
  }
  diag_.clear();
  for (const auto& dg : preflop_diagnostics(d.spot_json))
    if (dg.severity >= 1) {
      diag_ = std::string(dg.severity >= 2 ? "Error" : "Warning") + " at " + dg.pointer + ": " + dg.message;
      if (dg.severity >= 2) break;
    }
  ++revision_;
}

std::string PreflopTabModel::validate(int i, const std::string& raw) const {
  const std::string t = trim(raw);
  if (i == kStack) {
    const auto v = number(t);
    if (!v) return "a stack in big blinds, e.g. 100";
    if (*v < 1 || *v > 1000) return "between 1 and 1,000 bb";
    const double chips = *v * setup_.bb;  // integer chips (spot_v2.md §4) at the spot's scale
    if (std::abs(chips - std::round(chips)) > 1e-6)
      return "a whole number of chips (" + num_text(setup_.bb) + " chips per bb)";
    return {};
  }
  if (size_field(i)) return check_sizes(t, optional_size_field(i));
  if (postflop_field(i)) {
    if (i == kPostflopRaiseCap) {
      std::string err;
      return parse_betting_cap(t, &err) ? std::string() : err;
    }
    const bool raise = (i - kPostflopFlopBet) % 2 == 1;
    const gs::api::SizeParse r = gs::api::parse_sizes(t, raise, !menu_ || menu_->pio_syntax);
    return r.status.ok() ? std::string() : r.status.message;
  }
  if (t.empty()) return {};  // the calculation fields: empty = none / auto
  const auto v = number(t);
  if (!v || *v < 0) return "a number of at least 0";
  if ((i == kMaxIterations || i == kThreads) && std::abs(*v - std::round(*v)) > 1e-9) return "a whole number";
  if (i == kMaxIterations && *v > 4294967295.0) return "at most 4,294,967,295";
  if (i == kThreads && *v > 1024) return "at most 1,024";
  return {};
}

void PreflopTabModel::set_field_text(int i, const std::string& text) {
  Field& f = fields_[size_t(i)];
  f.text = text;
  const std::string msg = validate(i, text);
  f.error = !msg.empty();
  f.message = msg;
}

void PreflopTabModel::edit_field(int i, const std::string& text) {
  if (i < 0 || i >= kFieldCount) return;
  drafts_[size_t(i)] = text;
  set_field_text(i, text);
  ++revision_;
}

void PreflopTabModel::commit_field(int i) {
  if (i < 0 || i >= kFieldCount || !drafts_[size_t(i)]) return;
  const std::string text = trim(*drafts_[size_t(i)]);
  if (!validate(i, text).empty()) {
    ++revision_;
    return;  // stays a draft with its message; Build is blocked
  }
  drafts_[size_t(i)].reset();
  if (postflop_field(i)) {
    commit_postflop(i, text);
  } else if (i == kStack || size_field(i)) {
    if (!readable_ || !fields_[size_t(i)].enabled) {
      sync();
      ++fields_[size_t(i)].rev;
      return;
    }
    PreflopSetup s = setup_;
    if (i == kStack) {
      s.stack_bb = *number(text);
    } else if (i >= kOpenAt0) {
      // A position's open: "" removes its rule (the default open applies).
      const std::vector<std::string> pos = open_positions();
      if (size_t(i - kOpenAt0) < pos.size()) {
        if (const std::string z = sizes_text(text); z.empty())
          s.sizes.open_at.erase(pos[size_t(i - kOpenAt0)]);
        else
          s.sizes.open_at[pos[size_t(i - kOpenAt0)]] = z;
      }
    } else {
      size_of(s.sizes, i) = sizes_text(text);  // canonical: "4x, 5.5x"
    }
    if (!(s == setup_)) apply("Edit " + fields_[size_t(i)].label, s);
  } else {
    std::string msg;
    commit_targets(i, text, msg);
  }
  sync();
  // The view shows what was committed (the document's text, trimmed), whatever its editor last displayed.
  ++fields_[size_t(i)].rev;
}

bool PreflopTabModel::commit_postflop(int i, const std::string& text) {
  if (!postflop_editable() || !menu_) return false;
  PostflopMenu m = *menu_;
  if (i == kPostflopRaiseCap) {
    const auto cap = parse_betting_cap(text);
    if (!cap) return false;
    m.raise_cap = *cap;
  } else if ((i - kPostflopFlopBet) % 2 == 0) {
    m.bet[size_t((i - kPostflopFlopBet) / 2)] = text;
  } else {
    m.raise[size_t((i - kPostflopFlopRaise) / 2)] = text;
  }
  if (m == *menu_) return false;
  const std::optional<std::string> spot = patch_postflop_menu(ws_.document().doc().spot_json, m);
  if (!spot) return false;
  // The document's name names the game ("…, with postflop, …"), not the menu: it stays.
  return ws_.document().update(std::string("Edit Postflop ") + kFields[i].label,
                               [&](SpotDocument& d) { d.spot_json = *spot; });
}

bool PreflopTabModel::commit_targets(int i, const std::string& text, std::string&) {
  const std::optional<double> v = text.empty() ? std::optional<double>(0.0) : number(text);
  if (!v) return false;
  const gs::api::Targets cur = ws_.go_targets();
  return ws_.document().update(std::string("Edit ") + kFields[i].label, [&](SpotDocument& d) {
    if (i == kThreads) {
      SpotDocument::Engine e = d.engine.value_or(SpotDocument::Engine{});
      if (!d.engine) e.engine_id = preferred_preflop_engine(setup_), e.options_json = "{}";
      e.threads = int32_t(*v);
      d.engine = e;
      return;
    }
    gs::api::Targets t = d.targets.value_or(cur);
    if (i == kMaxSeconds) t.max_seconds = *v;
    if (i == kMaxIterations) t.max_iterations = uint32_t(*v);
    if (i == kTarget) t.target_metric = *v;
    d.targets = t;
  });
}

void PreflopTabModel::set_blueprint_engine(SpotDocument& d, const PreflopSetup& s) {
  SpotDocument::Engine e = d.engine.value_or(SpotDocument::Engine{});
  if (!d.engine) e.engine_id = preferred_preflop_engine(s), e.options_json = "{}";
  if (!is_omaha_variant(s.variant))
    e.options_json = with_blueprint_options(e.options_json, s.postflop && s.profile != PreflopProfile::kPushFold);
  d.engine = e;
}

void PreflopTabModel::read_tree_edits() {
  const std::string& spot = ws_.document().doc().spot_json;
  if (spot == edits_.key) return;
  edits_ = EditsRead{};
  edits_.key = spot;
  const std::vector<std::string> list = spot_tree_edits(spot);
  edits_.total = int(list.size());
  if (list.empty() || !readable_) return;
  // One compile: the edit statuses and the decisions edits apply at (whatever the tree's size: depth 0).
  const gs::api::TreeDescription d = gs::api::describe_tree(spot, "-", 0);
  const TreeEditsSummary sum = summarize_tree_edits(list, d);
  edits_.text = sum.text;
  edits_.error = sum.error;
  // A field's rule overridden at a decision (its actions differ from the rules alone).
  const std::vector<std::vector<std::string>> keys = standard_rule_keys(setup_);
  for (const auto& n : d.edited) {
    if (!n.changed || n.rule < 0 || size_t(n.rule) >= keys.size()) continue;
    for (const std::string& k : keys[size_t(n.rule)]) {
      size_t at = 0;
      while (at < edits_.marks.size() && edits_.marks[at].first != k) ++at;
      if (at == edits_.marks.size()) {
        edits_.marks.push_back({k, n.path});
        edits_.mark_count.push_back(0);
      }
      ++edits_.mark_count[at];
    }
  }
}

bool PreflopTabModel::apply(const std::string& label, const PreflopSetup& s) {
  if (!readable_ || prompt_) return false;  // an open prompt holds the setup (its answer writes a snapshot)
  // MC21b (mc21.md §8.4): a change that leaves node edits without their spot asks first; so does a seat count with
  // node edits (they go, patterns stay: decision 7).
  const std::string& cur = ws_.document().doc().spot_json;
  const std::vector<std::string> edits = spot_tree_edits(cur);
  if (!edits.empty()) {
    if (s.seats != setup_.seats) {
      std::vector<std::string> patterns;
      // Patterns without an anchor stay; an anchored pattern names seats in its `at`, as a node edit does.
      for (const std::string& e : edits) {
        const json j = json::parse(e, nullptr, false);
        if (j.contains("when") && !j.contains("at")) patterns.push_back(e);
      }
      const size_t nodes = edits.size() - patterns.size();
      if (nodes > 0) {
        pending_ = PendingChange{label, s, patterns, {}, 0, cur};
        Prompt p;
        p.kind = Prompt::Kind::kSeats;
        p.title = "Change the Seat Count";
        p.message = "Changing to " + std::to_string(s.seats) + " seats removes the " + std::to_string(nodes) +
                    (nodes == 1 ? " tree edit made at one spot." : " tree edits made at single spots.");
        p.detail = patterns.empty() ? "Their spots name seats that move with the seat count. Undo takes the change back."
                                    : "Their spots name seats that move with the seat count. The " +
                                          std::to_string(patterns.size()) +
                                          (patterns.size() == 1 ? " pattern edit is" : " pattern edits are") +
                                          " kept. Undo takes the change back.";
        p.accept = "Change Seats";
        p.destructive = "";
        prompt_ = p;
        ++revision_;
        return false;
      }
    } else if (const std::optional<std::string> cand = patch_preflop_spot(cur, s)) {
      const gs::api::TreeDescription before = gs::api::describe_tree(cur, "-", 0);
      const gs::api::TreeDescription after = gs::api::describe_tree(*cand, "-", 0);
      std::vector<size_t> fresh;  // edits this change leaves stale
      std::vector<std::string> old_paths(edits.size());
      for (size_t i = 0; i < edits.size() && i < after.edits.size() && i < before.edits.size(); ++i) {
        old_paths[i] = before.edits[i].path;
        if (after.edits[i].status == "stale" && before.edits[i].status != "stale") fresh.push_back(i);
      }
      if (!fresh.empty()) {
        // A few outline queries at most on the UI thread (10-max: ~23 ms each); the rest stay for the editor.
        const std::vector<StaleEditInfo> info = stale_edits(*cand, edits, after, old_paths, 3);
        std::vector<std::string> keep = edits, reanchor = edits;
        std::string list;
        bool any = false;
        std::vector<size_t> drop;
        for (const size_t i : fresh) {
          const StaleEditInfo* x = nullptr;
          for (const auto& y : info)
            if (y.index == int(i)) x = &y;
          std::string line = "#" + std::to_string(i + 1) + " at " + (old_paths[i].empty() ? "its spot" : old_paths[i]);
          if (x && x->preselect >= 0) {
            reanchor = reanchored(reanchor, i, x->candidates[size_t(x->preselect)]);
            line += ": " + x->candidates[size_t(x->preselect)].label;
            any = true;
          } else if (x && x->unresolved) {
            line += ": kept as it is (re-anchor it in the Preflop Tree Editor)";
            any = true;
          } else {
            drop.push_back(i);
            line += ": no spot to move it to (removed)";
          }
          list += (list.empty() ? "" : "\n") + line;
        }
        for (auto it = drop.rbegin(); it != drop.rend(); ++it) reanchor.erase(reanchor.begin() + long(*it));
        for (auto it = fresh.rbegin(); it != fresh.rend(); ++it) keep.erase(keep.begin() + long(*it));
        pending_ = PendingChange{label, s, normal_edit_order(reanchor), keep, 0, cur};
        Prompt p;
        p.kind = Prompt::Kind::kStale;
        p.title = "Tree Edits Lose Their Spot";
        p.message = label + " leaves " + std::to_string(fresh.size()) +
                    (fresh.size() == 1 ? " tree edit without its spot." : " tree edits without their spot.");
        p.detail = list + "\n\nRe-anchor moves them as listed; Remove Them deletes them. Either way it is one undo step.";
        p.accept = any ? "Re-anchor" : "";
        p.destructive = "Remove Them";
        prompt_ = p;
        ++revision_;
        return false;
      }
    }
  }
  return write(label, s, nullptr);
}

void PreflopTabModel::answer_prompt(int choice) {
  if (!prompt_) return;
  const Prompt p = *prompt_;
  prompt_.reset();
  const PendingChange c = std::move(pending_);
  pending_ = PendingChange{};
  if (ws_.document().doc().spot_json != c.spot) {  // the document changed under the prompt: the answer is stale
    sync();
    return;
  }
  switch (p.kind) {
    case Prompt::Kind::kStale:
      if (choice == 0) write(c.label, c.setup, &c.accept_edits);
      if (choice == 2) write(c.label, c.setup, &c.destructive_edits);
      break;
    case Prompt::Kind::kSeats:
      if (choice == 0) write(c.label, c.setup, &c.accept_edits);
      break;
    case Prompt::Kind::kPreset:
      if (choice == 0) load_preset_now(c.preset);
      break;
  }
  sync();
}

bool PreflopTabModel::write(const std::string& label, const PreflopSetup& s, const std::vector<std::string>* edits) {
  if (!readable_) return false;
  // Patch the document's spot: only the keys the change touches (ids, ranges, antes, leaf_model, postflop,
  // the chip scale and unknown keys stay as the file has them).
  std::optional<std::string> spot = patch_preflop_spot(ws_.document().doc().spot_json, s);
  if (spot && edits) spot = with_tree_edits(*spot, *edits);
  if (!spot) return false;
  const std::string old_title = setup_.title();
  const PreflopSetup now = preflop_setup_from_spot(*spot).value_or(s);
  const bool postflop_changed = now.postflop != setup_.postflop;
  return ws_.document().update(label, [&](SpotDocument& d) {
    d.spot_json = *spot;
    if (d.name.empty() || d.name == old_title) d.name = now.title();  // an automatic name follows the setup
    // MC7b: a blueprint names its card abstraction in the engine options; they follow tree.postflop.
    if (postflop_changed) set_blueprint_engine(d, now);
  });
}

// ---- Choices and flags -------------------------------------------------------------------------------------
//
// One table entry per choice id: its items, the chosen item, whether the control takes edits (nullptr: always,
// outside browse mode) and the edit. A new choice is one new entry. `set` gets an index that passed set_choice's
// checks (not the chosen one, the control enabled) and returns whether the tab re-reads the document (sync());
// false when it wrote nothing on purpose (an item that only shows what the document says).

struct PreflopTabModel::ChoiceSpec {
  std::string_view id;
  std::vector<std::string> (*items)(const PreflopTabModel& m);
  int (*get)(const PreflopTabModel& m);
  bool (*enabled)(const PreflopTabModel& m);
  bool (*set)(PreflopTabModel& m, int index);
};

const PreflopTabModel::ChoiceSpec* PreflopTabModel::find_choice(std::string_view id) {
  static const ChoiceSpec kChoices[] = {
      {"pf.profile",
       [](const PreflopTabModel& m) -> std::vector<std::string> {
         return {m.is_pot_limit() ? "Open, 3-bet, 4-bet, pot (max)" : "Open, 3-bet, 4-bet, all-in", "Push / fold",
                 "Custom (rules from the file)"};
       },
       [](const PreflopTabModel& m) { return m.readable_ ? int(m.setup_.profile) : int(PreflopProfile::kCustom); },
       [](const PreflopTabModel& m) { return m.readable_; },
       [](PreflopTabModel& m, int index) {
         if (index > 1) return false;  // custom comes only from a file
         PreflopSetup s = m.setup_;
         s.profile = PreflopProfile(index);
         s.custom_rules_json.clear();
         // MC20b: a standard profile comes with sized third-player raises, as a new document; push / fold has none.
         s.capped_rules = s.profile == PreflopProfile::kStandard;
         m.apply("Change Betting Rules", s);
         return true;
       }},
      {"pf.seats",
       [](const PreflopTabModel&) {
         std::vector<std::string> v;
         for (int n = 2; n <= 10; ++n)
           v.push_back(n == 2 ? "2 (heads-up)" : n == 6 ? "6 (6-max)" : n == 9 ? "9 (full ring)" : std::to_string(n));
         return v;
       },
       [](const PreflopTabModel& m) { return std::clamp(m.setup_.seats, 2, 10) - 2; },
       // The seat count rewrites the seats: only plain seats (canonical ids, equal stacks, no ranges) and a
       // profile.
       [](const PreflopTabModel& m) {
         return m.readable_ && m.setup_.plain_seats && m.setup_.profile != PreflopProfile::kCustom;
       },
       [](PreflopTabModel& m, int index) {
         PreflopSetup s = m.setup_;
         s.seats = index + 2;
         if (s.seats < 3 && s.max_postflop_players > 2) s.max_postflop_players = 2;
         m.apply("Change Seats", s);
         return true;
       }},
      {"pf.max_postflop",
       [](const PreflopTabModel& m) -> std::vector<std::string> {
         std::vector<std::string> v = {"2 (heads-up only)", "3 (allow 3-way pots)"};
         if (m.readable_ && m.setup_.max_postflop_players > 3)
           v.push_back(std::to_string(m.setup_.max_postflop_players) + " (from the file)");
         return v;
       },
       [](const PreflopTabModel& m) {
         if (!m.readable_ || m.setup_.max_postflop_players <= 2) return 0;
         return m.setup_.max_postflop_players == 3 ? 1 : 2;
       },
       [](const PreflopTabModel& m) { return m.readable_ && m.setup_.seats >= 3; },
       [](PreflopTabModel& m, int index) {
         if (index > 1) return false;
         PreflopSetup s = m.setup_;
         s.max_postflop_players = index == 1 ? 3 : 2;
         m.apply(index == 1 ? "Allow 3-Way Postflop" : "Heads-Up Postflop Only", s);
         return true;
       }},
      {"pf.rake",
       [](const PreflopTabModel& m) {  // UA5: the presets, the library's other structures, the file's rake, Custom...
         std::vector<std::string> v;
         for (const RakeItem& r : m.rake_items()) v.push_back(r.title);
         return v;
       },
       [](const PreflopTabModel& m) {
         if (m.setup_.rake != RakePreset::kCustom) return int(m.setup_.rake);
         // A custom rake: the structure that has it, else the file's item (the one before Custom...).
         const std::vector<RakeItem> items = m.rake_items();
         const std::optional<RakeStructure> cur = rake_from_json(m.setup_.custom_rake_json, m.setup_.bb);
         for (size_t i = 0; cur && i < items.size(); ++i)
           if (items[i].structure && same_rake(*items[i].structure, *cur)) return int(i);
         return std::max(0, int(items.size()) - 2);
       },
       [](const PreflopTabModel& m) { return m.readable_; },
       [](PreflopTabModel& m, int index) {
         if (index <= 2) {
           PreflopSetup s = m.setup_;
           s.rake = RakePreset(index);
           s.custom_rake_json.clear();
           m.apply("Change Rake", s);
         } else if (const std::optional<RakeStructure> r = m.rake_item(index)) {
           m.apply_rake(*r);  // UA5: a structure of the library; the file's item and Custom... write nothing
         }
         return true;
       }},
      {"pf.capped_raises",  // MC20b: tree.capped_raises (MC20a); push / fold has no sized raises
       [](const PreflopTabModel&) -> std::vector<std::string> {
         return {"All-in only", "With sizes (squeeze, cold 4-bet)"};
       },
       [](const PreflopTabModel& m) { return m.readable_ && m.setup_.capped_rules ? 1 : 0; },
       [](const PreflopTabModel& m) { return m.readable_ && m.setup_.profile != PreflopProfile::kPushFold; },
       [](PreflopTabModel& m, int index) {
         if (index > 1) return false;
         PreflopSetup s = m.setup_;
         s.capped_rules = index == 1;
         m.apply(index == 1 ? "Size Third-Player Raises" : "Third-Player Raises All-In Only", s);
         return true;
       }},
      {"pf.mode",
       [](const PreflopTabModel&) -> std::vector<std::string> {
         return {"Engine default", "Hogwild (fast)", "Deterministic (bitwise)"};
       },
       [](const PreflopTabModel& m) {
         const std::string mode = engine_mode(m.ws_.document().doc());
         return mode == "hogwild" ? 1 : mode == "deterministic" ? 2 : 0;
       },
       nullptr,
       [](PreflopTabModel& m, int index) {
         m.ws_.document().update("Change Engine Mode", [&](SpotDocument& d) {
           SpotDocument::Engine e = d.engine.value_or(SpotDocument::Engine{});
           if (!d.engine) e.engine_id = preferred_preflop_engine(m.setup_), e.options_json = "{}";
           json o = json::parse(e.options_json, nullptr, false);
           if (!o.is_object()) o = json::object();
           if (index == 0)
             o.erase("mode");
           else
             o["mode"] = index == 1 ? "hogwild" : "deterministic";
           e.options_json = o.dump();
           d.engine = e;
         });
         return true;
       }},
      {"pf.abstraction",  // UA3; UA7: the library's other entries and Custom...
       // The presets of gsabs build, the library's other abstractions, what the document names when it is none of
       // them, then Custom... (the abstraction sheet; writes nothing here).
       [](const PreflopTabModel& m) {
         std::vector<std::string> v;
         for (const AbstractionItem& a : m.abstraction_items()) v.push_back(a.title);
         return v;
       },
       [](const PreflopTabModel& m) {
         const std::vector<AbstractionItem> items = m.abstraction_items();
         const SpotDocument& d = m.ws_.document().doc();
         const BlueprintAbstraction b = blueprint_abstraction(d.engine ? d.engine->options_json : std::string());
         if (!b.fingerprint.empty())
           for (size_t i = 0; i < items.size(); ++i)
             if (items[i].kind != AbstractionItem::kEditor && items[i].fingerprint == b.fingerprint) return int(i);
         // Another abstraction, or none named while postflop is on, is the extra item ("From the document",
         // "None"); with postflop off (the control disabled) the default is shown.
         for (size_t i = 0; i < items.size(); ++i)
           if (items[i].kind == AbstractionItem::kDocument) return int(i);
         const auto presets = gs::api::abstraction_presets();
         for (size_t i = 0; i < presets.size(); ++i)
           if (presets[i].id == "default") return int(i);
         return 0;
       },
       [](const PreflopTabModel& m) { return m.abstraction_active(); },
       [](PreflopTabModel& m, int index) {
         const std::vector<AbstractionItem> items = m.abstraction_items();
         if (size_t(index) >= items.size()) return false;
         const AbstractionItem& a = items[size_t(index)];
         // The document's own item is what the options already say; Custom... opens the sheet: nothing to write.
         if (a.kind == AbstractionItem::kDocument || a.kind == AbstractionItem::kEditor || a.fingerprint.empty())
           return false;
         return m.apply_abstraction(a.fingerprint, a.buckets);
       }},
      {"pf.perf",
       [](const PreflopTabModel&) -> std::vector<std::string> { return {"Balanced", "Background", "Max"}; },
       [](const PreflopTabModel& m) {
         return m.ws_.is_on("solver.perf.background") ? 1 : m.ws_.is_on("solver.perf.max") ? 2 : 0;
       },
       nullptr,
       [](PreflopTabModel& m, int index) {
         static const char* kPerf[] = {"solver.perf.balanced", "solver.perf.background", "solver.perf.max"};
         if (index < 3) m.ws_.perform(kPerf[index]);
         return true;
       }},
      {"pf.stop_on",  // MC18
       [](const PreflopTabModel& m) {
         const MetricDisplay md = m.metric();
         std::vector<std::string> v = {md.label + (md.unit.empty() ? "" : " (" + md.unit + ")")};
         for (int seat : m.stop_on_seats())
           v.push_back(m.seat_name(seat) + " gain " + (m.gain_reported(seat) ? "(% pot)" : "(not reported)"));
         return v;
       },
       [](const PreflopTabModel& m) {
         const int32_t seat = m.ws_.go_targets().target_seat;
         const std::vector<int> seats = m.stop_on_seats();
         const auto it = std::find(seats.begin(), seats.end(), int(seat));
         return seat >= 0 && it != seats.end() ? int(it - seats.begin()) + 1 : 0;
       },
       nullptr,
       [](PreflopTabModel& m, int index) {
         // Targets::target_seat (one undo step). The target's value keeps its number: its unit changes with the
         // metric (the field's unit says which).
         const std::vector<int> seats = m.stop_on_seats();
         if (size_t(index) > seats.size()) return false;
         const int32_t seat = index == 0 ? -1 : int32_t(seats[size_t(index - 1)]);
         const gs::api::Targets cur = m.ws_.go_targets();
         m.ws_.document().update("Change Stop Metric", [&](SpotDocument& d) {
           gs::api::Targets t = d.targets.value_or(cur);
           t.target_seat = seat;
           d.targets = t;
         });
         return true;
       }},
  };
  for (const ChoiceSpec& c : kChoices)
    if (c.id == id) return &c;
  return nullptr;
}

// One entry per flag: its value, whether its control takes edits (nullptr: always, outside browse mode) and the
// edit (always one undo step, then sync()).
struct PreflopTabModel::FlagSpec {
  std::string_view id;
  bool (*get)(const PreflopTabModel& m);
  bool (*enabled)(const PreflopTabModel& m);
  void (*set)(PreflopTabModel& m, bool on);
};

const PreflopTabModel::FlagSpec* PreflopTabModel::find_flag(std::string_view id) {
  static const FlagSpec kFlags[] = {
      {"pf.open_limps", [](const PreflopTabModel& m) { return m.setup_.open_limps; },
       [](const PreflopTabModel& m) { return m.readable_; },
       [](PreflopTabModel& m, bool on) {
         PreflopSetup s = m.setup_;
         s.open_limps = on;
         m.apply(on ? "Allow Open Limps" : "Disallow Open Limps", s);
       }},
      {"pf.postflop", [](const PreflopTabModel& m) { return m.setup_.postflop; },  // MC7b
       [](const PreflopTabModel& m) { return m.readable_ && m.setup_.profile != PreflopProfile::kPushFold; },
       [](PreflopTabModel& m, bool on) {
         PreflopSetup s = m.setup_;
         s.postflop = on;
         if (!on) s.custom_postflop_json.clear();
         m.apply(on ? "Play Postflop" : "Pay Flops at Equity", s);
       }},
  };
  for (const FlagSpec& f : kFlags)
    if (f.id == id) return &f;
  return nullptr;
}

std::vector<std::string> PreflopTabModel::choice_items(std::string_view id) const {
  const ChoiceSpec* c = find_choice(id);
  return c ? c->items(*this) : std::vector<std::string>{};
}

int PreflopTabModel::choice(std::string_view id) const {
  const ChoiceSpec* c = find_choice(id);
  return c ? c->get(*this) : 0;
}

bool PreflopTabModel::choice_enabled(std::string_view id) const {
  if (ws_.browse_mode()) return false;
  if (const ChoiceSpec* c = find_choice(id)) return !c->enabled || c->enabled(*this);
  if (const FlagSpec* f = find_flag(id)) return !f->enabled || f->enabled(*this);
  return true;
}

void PreflopTabModel::set_choice(std::string_view id, int index) {
  if (ws_.browse_mode() || index < 0 || index == choice(id) || !choice_enabled(id)) return;
  const ChoiceSpec* c = find_choice(id);
  if (c && !c->set(*this, index)) return;
  sync();
}

bool PreflopTabModel::flag(std::string_view id) const {
  const FlagSpec* f = find_flag(id);
  return f ? f->get(*this) : false;
}

void PreflopTabModel::set_flag(std::string_view id, bool on) {
  if (ws_.browse_mode() || on == flag(id) || !choice_enabled(id)) return;
  const FlagSpec* f = find_flag(id);
  if (!f) return;
  f->set(*this, on);
  sync();
}

// ---- Presets -----------------------------------------------------------------------------------------------

const std::vector<PreflopPreset>& PreflopTabModel::presets() const {
  return is_omaha() ? plo_preflop_presets() : preflop_presets();
}

std::string PreflopTabModel::game_label() const {
  if (!readable_) return {};
  if (!is_omaha() && !is_pot_limit()) return {};
  return variant_display_name(setup_.variant) + " · " + (is_pot_limit() ? "pot-limit" : "no-limit");
}

int PreflopTabModel::preset_selected() const {
  if (!readable_) return -1;
  const auto& p = presets();
  for (size_t i = 0; i < p.size(); ++i)
    if (preflop_setup_from_spot(preflop_spot_json(p[i].setup)) == setup_) return int(i);
  return -1;
}

void PreflopTabModel::load_preset(size_t i) {
  const auto& p = presets();
  if (ws_.browse_mode() || i >= p.size()) return;
  // MC21b: a preset sets the rules and has no tree edits: the document's edits go, after asking (mc21.md §8.4).
  if (prompt_) return;
  if (const size_t n = spot_tree_edits(ws_.document().doc().spot_json).size(); n > 0) {
    pending_ = PendingChange{};
    pending_.preset = i;
    pending_.spot = ws_.document().doc().spot_json;
    Prompt q;
    q.kind = Prompt::Kind::kPreset;
    q.title = "Load Preset";
    q.message = n == 1 ? "Discard the tree edit?" : "Discard the " + std::to_string(n) + " tree edits?";
    q.detail = "The preset “" + p[i].title + "” sets the rules and has no tree edits. Undo takes the preset back.";
    q.accept = "Discard and Load";
    q.destructive = "";
    prompt_ = q;
    ++revision_;
    return;
  }
  load_preset_now(i);
}

void PreflopTabModel::load_preset_now(size_t i) {
  const auto& p = presets();
  if (ws_.browse_mode() || i >= p.size()) return;
  for (auto& d : drafts_) d.reset();
  const PreflopSetup& s = p[i].setup;
  const SpotDocument fresh = preflop_document(s);
  const std::string old_title = setup_.title();
  ws_.document().update("Load Preset " + p[i].title, [&](SpotDocument& d) {
    d.spot_json = fresh.spot_json;
    if (s.postflop != setup_.postflop || s.postflop) set_blueprint_engine(d, s);
    if (d.name.empty() || d.name == old_title) d.name = fresh.name;
    gs::api::Targets t = d.targets.value_or(*fresh.targets);
    t.max_seconds = fresh.targets->max_seconds;
    d.targets = t;
  });
  sync();
}

// ---- Read-only lines ---------------------------------------------------------------------------------------

std::string PreflopTabModel::seats_line() const {
  const json s = json::parse(ws_.browse_mode() ? ws_.loader().spot_json() : ws_.document().doc().spot_json, nullptr, false);
  const json* spot = &s;
  if (s.is_object() && s.contains("spot") && s["spot"].is_object()) spot = &s["spot"];
  if (!spot->is_object() || !spot->contains("seats") || !(*spot)["seats"].is_array()) return {};
  const json& seats = (*spot)["seats"];
  double bb = 100;
  if (spot->contains("game") && (*spot)["game"].is_object() && (*spot)["game"].contains("bb") &&
      (*spot)["game"]["bb"].is_number() && (*spot)["game"]["bb"].get<double>() > 0)
    bb = (*spot)["game"]["bb"].get<double>();
  const auto names = position_names(int(seats.size()));
  std::string out;
  for (const int i : preflop_order(int(seats.size()))) {
    const json& x = seats[size_t(i)];
    const double st = x.is_object() && x.contains("stack") && x["stack"].is_number() ? x["stack"].get<double>() : 0.0;
    std::string id =
        x.is_object() && x.contains("id") && x["id"].is_string() ? x["id"].get<std::string>() : std::string();
    std::string name = names[size_t(i)];
    if (!id.empty() && id != name) name += " (" + id + ")";
    out += (out.empty() ? "" : " · ") + name + " " + num_text(st / bb) + "bb";
  }
  return out;
}

std::vector<std::string> PreflopTabModel::rule_lines() const {
  std::vector<std::string> out;
  if (!readable_) return out;
  const json s = json::parse(preflop_spot_json(setup_), nullptr, false);
  if (!s.is_object()) return out;
  const json* rules =
      s.contains("tree") && s["tree"].is_object() && s["tree"].contains("preflop") ? &s["tree"]["preflop"] : nullptr;
  if (rules && rules->is_array())
    for (const auto& r : *rules) out.push_back(rule_text(r, is_pot_limit()));
  return out;
}

std::string PreflopTabModel::cap_line() const {
  if (!readable_) return {};
  std::string t = setup_.max_postflop_players == 2
                      ? "Heads-up pots only: once two players are in, a third may not call, only fold or raise "
                        "(max players postflop 2)."
                      : "Up to " + std::to_string(setup_.max_postflop_players) +
                            " players postflop (max players postflop " + std::to_string(setup_.max_postflop_players) + ").";
  if (setup_.profile != PreflopProfile::kPushFold)
    t += setup_.capped_rules
             ? " Third-player raises: with sizes (a squeeze or a cold 4-bet takes its rule's sizes; calls stay "
               "blocked)."
             : (is_pot_limit()
                    ? " Third-player raises: pot-limit maximum only (the squeeze and cold 4-bet sizes are not used)."
                    : " Third-player raises: all-in only (the squeeze and cold 4-bet sizes are not used).");
  t += setup_.open_limps
           ? " Open limps: on (every seat may limp where the rules allow a call; facing a limp, a "
             "seat may iso-raise to 3x plus 1bb per limper)."
           : " Open limps: off (only the small blind completes when folded to).";
  t += " These are settings of the spot's rules, not of the tree's shape.";
  t += setup_.postflop
           ? (setup_.max_postflop_players >= 3
                  ? " Postflop: played in heads-up and 3-way pots over card buckets (an abstracted blueprint; "
                    "heads-up sizes and card abstraction are in the Postflop section; 3-way pots use the coarse "
                    "50% / all-in menu unless customized)."
                  : " Postflop: played in heads-up pots over card buckets (an abstracted blueprint; its sizes and card "
                    "abstraction are in the Postflop section).")
           : " Postflop: not played; a pot that reaches the flop is paid at its equity.";
  return t;
}

std::string PreflopTabModel::custom_note() const {
  if (!readable_)
    return "This window's spot is not a preflop spot this tab can read, so its settings are not shown and "
           "cannot be edited here. A preset replaces it (Undo takes it back); opening the spot in a new "
           "window shows the matching tab.";
  std::string t;
  if (setup_.profile == PreflopProfile::kCustom)
    t += "The spot's rules are not one of the profiles: they are kept as they are (the list below). ";
  if (setup_.rake == RakePreset::kCustom && !rake_item(choice("pf.rake")))
    t += "Its rake is not one of the rake structures and is kept (Custom... edits it). ";
  if (!setup_.equal_stacks)
    t += "Its stacks differ by seat and are kept (the stack and the seat count cannot be edited here). ";
  else if (!setup_.plain_seats)
    t += "Its seats carry their own names or ranges, which are kept (the seat count cannot be edited here). ";
  if (setup_.bb != 100) t += "It counts " + num_text(setup_.bb) + " chips per big blind, which is kept. ";
  if (!setup_.ante_json.empty()) t += "It has antes, which are kept. ";
  return trim(t);
}

std::string PreflopTabModel::diagnostics_text() const { return diag_; }

// ---- UA5: the Rake choice ---------------------------------------------------------------------------------------

void PreflopTabModel::set_rake_library(const RakeLibrary* library) {
  rake_lib_ = library;
  ++revision_;
}

std::vector<PreflopTabModel::RakeItem> PreflopTabModel::rake_items() const {
  static const RakeLibrary kBuiltinsOnly;
  const RakeLibrary& lib = rake_lib_ ? *rake_lib_ : kBuiltinsOnly;
  std::vector<RakeItem> v;
  const std::vector<RakeStructure> all = lib.all();
  // Items 0..2: the presets (their titles as before); the built-in list starts with the same three.
  for (RakePreset r : {RakePreset::kNone, RakePreset::kLow, RakePreset::kHigh})
    v.push_back({std::string(rake_preset_title(r)), all[size_t(r)], false});
  for (size_t i = 3; i < all.size(); ++i) v.push_back({all[i].name, all[i], false});
  if (setup_.rake == RakePreset::kCustom) {
    const std::optional<RakeStructure> cur = rake_from_json(setup_.custom_rake_json, setup_.bb);
    const bool listed = cur && std::any_of(v.begin(), v.end(), [&](const RakeItem& x) {
                          return x.structure && same_rake(*x.structure, *cur);
                        });
    if (!listed) v.push_back({"As in the spot file" + (cur ? ": " + rake_summary(*cur) : std::string()), {}, false});
  }
  v.push_back({"Custom...", {}, true});
  return v;
}

int PreflopTabModel::rake_editor_item() const { return int(rake_items().size()) - 1; }

std::optional<RakeStructure> PreflopTabModel::rake_item(int index) const {
  const std::vector<RakeItem> items = rake_items();
  if (index < 0 || index >= int(items.size())) return std::nullopt;
  return items[size_t(index)].structure;
}

RakeStructure PreflopTabModel::current_rake() const {
  RakeStructure r = spot_rake(ws_.document().doc().spot_json).value_or(RakeStructure{});
  r.name.clear();
  static const RakeLibrary kBuiltinsOnly;
  if (const RakeStructure* m = (rake_lib_ ? *rake_lib_ : kBuiltinsOnly).match(r)) r.name = m->name;
  return r;
}

bool PreflopTabModel::apply_rake(const RakeStructure& r) {
  if (ws_.browse_mode() || !readable_ || !validate_rake(r).empty()) return false;
  PreflopSetup s = setup_;
  // A preset's rake is written as the preset (its JSON as before); anything else as the structure's game.rake.
  const std::vector<RakeStructure>& builtin = builtin_rake_structures();
  s.rake = RakePreset::kCustom;
  s.custom_rake_json = rake_json(r, setup_.bb);
  for (RakePreset p : {RakePreset::kNone, RakePreset::kLow, RakePreset::kHigh})
    if (same_rake(builtin[size_t(p)], r) || (p == RakePreset::kNone && !(r.pct > 0) && r.tiers.empty())) {
      s.rake = p;
      s.custom_rake_json.clear();
      break;
    }
  if (s.rake == setup_.rake && s.custom_rake_json == setup_.custom_rake_json) return false;
  const bool changed = apply("Change Rake", s);
  sync();
  return changed;
}

// ---- UA3: the Postflop section -----------------------------------------------------------------------------

bool PreflopTabModel::abstraction_active() const {
  if (is_omaha()) return false;
  return readable_ && setup_.postflop && setup_.profile != PreflopProfile::kPushFold;
}

bool PreflopTabModel::postflop_editable() const {
  return !ws_.browse_mode() && readable_ && setup_.postflop && setup_.profile != PreflopProfile::kPushFold && menu_ &&
         menu_->editable;
}

std::string PreflopTabModel::postflop_note() const {
  if (!readable_) return {};
  if (setup_.profile == PreflopProfile::kPushFold) return "Push / fold trees end before the flop.";
  if (!setup_.postflop)
    return "Off: a pot that reaches the flop is paid at its equity.";
  if (!menu_) return "Postflop rules not readable here: kept as the file has them.";
  if (!menu_->editable) return menu_->note;
  const bool pl = is_pot_limit();
  if (setup_.max_postflop_players >= 3) {
    if (!menu_->pio_syntax)
      return "Heads-up pots, both players (3-way pots use the coarse 50% / " +
             std::string(pl ? "pot" : "all-in") + " menu). Sizes in the engine's syntax.";
    return pl ? "Heads-up pots, both players (3-way pots use the coarse pot-only menu). Bets and raises in % of the pot (pot = 100%, max = pot-limit maximum)."
              : "Heads-up pots, both players (3-way pots use the coarse 50% / all-in menu). Bets in % of the pot, raises as 3x.";
  }
  if (!menu_->pio_syntax) return "Heads-up pots, both players. Sizes in the engine's syntax.";
  return pl ? "Heads-up pots, both players. Bets and raises in % of the pot (pot = 100%, max = pot-limit maximum)."
            : "Heads-up pots, both players. Bets in % of the pot, raises as 3x.";
}

PreflopTabModel::AbstractionState PreflopTabModel::abstraction_state() const {
  AbstractionState a;
  if (!abstraction_active()) return a;
  const SpotDocument& d = ws_.document().doc();
  const BlueprintAbstraction b = blueprint_abstraction(d.engine ? d.engine->options_json : std::string());
  // UA7: the app's own build this document waits on (a custom build: its fingerprint is known only at the end).
  if (abs_builds_ && pending_build_ != 0) {
    const AbstractionTaskSnapshot s = abs_builds_->snapshot();
    if (s.id == pending_build_ && s.running()) {
      a.state = gs::api::AbstractionFileState::kBuilding;
      a.label = "Building";
      a.app_build = true;
      a.detail = s.name + ": " + std::to_string(int(s.fraction * 100)) + "%" +
                 (s.phase_name.empty() ? std::string() : " · " + s.phase_name) +
                 (s.eta_s >= 0 ? " · " + live::elapsed(s.eta_s) + " left" : std::string());
      return a;
    }
  }
  if (b.fingerprint.starts_with("synthetic:")) {
    a.state = gs::api::AbstractionFileState::kCached;
    a.label = "Synthetic";
    a.detail = "Buckets from the hand index (tests): nothing to build.";
    return a;
  }
  if (b.fingerprint.empty()) {
    a.label = "None";
    a.detail = "No card abstraction in the engine options: choose one above.";
    return a;
  }
  const auto presets = gs::api::abstraction_presets();
  const std::string preset = b.preset >= 0 ? presets[size_t(b.preset)].id : std::string();
  const gs::api::AbstractionCacheEntry e = gs::api::abstraction_cache_entry(b.fingerprint, preset);
  a.state = e.state;
  // The settings that build it: a preset's, or the library's entry (UA7).
  if (b.preset >= 0) {
    gs::api::AbstractionBuildSpec s;
    if (gs::api::abstraction_spec_of_preset(preset, s)) a.spec = s;
  } else if (abs_lib_) {
    if (const AbstractionEntry* le = abs_lib_->find(b.fingerprint); le && le->spec) a.spec = le->spec;
  }
  // The app's own build of this fingerprint (a preset's is known before it is built).
  if (abs_builds_ && e.state != gs::api::AbstractionFileState::kCached) {
    const AbstractionTaskSnapshot s = abs_builds_->snapshot();
    if (s.running() && s.kind == AbstractionTaskKind::kBuild && a.spec && s.spec.buckets == a.spec->buckets &&
        s.spec.lloyd_updates == a.spec->lloyd_updates && s.spec.seed == a.spec->seed) {
      a.state = gs::api::AbstractionFileState::kBuilding;
      a.label = "Building";
      a.app_build = true;
      a.detail = std::to_string(int(s.fraction * 100)) + "%" +
                 (s.phase_name.empty() ? std::string() : " · " + s.phase_name) +
                 (s.eta_s >= 0 ? " · " + live::elapsed(s.eta_s) + " left" : std::string());
      return a;
    }
  }
  switch (e.state) {
    case gs::api::AbstractionFileState::kCached:
      a.label = "Cached";
      a.detail = e.path;
      break;
    case gs::api::AbstractionFileState::kBuilding:
      a.label = "Building";
      a.detail = "gsabs build --preset " + preset + " is running.";
      break;
    case gs::api::AbstractionFileState::kMissing: {
      a.label = "Missing";
      std::string est;
      if (a.spec) {
        gs::api::AbstractionBuildSpec s = *a.spec;
        s.threads = std::max(1, gs::api::abstraction_build_threads(0) - 1);
        const gs::api::AbstractionBuildEstimate x = gs::api::estimate_abstraction_build(s);
        if (x.status.ok())
          est = " (about " + live::elapsed(x.seconds) + ", " + NumberFormat::bytes(x.peak_bytes) + ")";
      }
      if (!preset.empty()) {
        a.detail = "Build it here" + est + ", or run gsabs build --preset " + preset;
        // A fingerprint not yet confirmed by a preset build: the build may write another file (open in ua3.md).
        if (!presets[size_t(b.preset)].verified) a.detail += " (its fingerprint is unverified)";
      } else if (a.spec) {
        a.detail = "Not in the cache: Build makes it from its settings" + est + ".";
      } else {
        a.detail = e.path.empty() ? "Not a valid fingerprint: " + b.fingerprint : "Not in the cache: " + e.path;
      }
      a.can_build = a.spec.has_value() && !(abs_builds_ && abs_builds_->busy());
      break;
    }
  }
  return a;
}

// ---- UA7: the library's entries in the picker -----------------------------------------------------------------

void PreflopTabModel::set_abstraction_sources(const AbstractionLibrary* library, const AbstractionBuilds* builds) {
  abs_lib_ = library;
  abs_builds_ = builds;
}

std::vector<PreflopTabModel::AbstractionItem> PreflopTabModel::abstraction_items() const {
  std::vector<AbstractionItem> v;
  const SpotDocument& d = ws_.document().doc();
  const BlueprintAbstraction b = blueprint_abstraction(d.engine ? d.engine->options_json : std::string());
  // NLHE 2-card card abstractions are rejected by VariantBackend for 4+ hole cards: never list them on Omaha.
  if (is_omaha()) {
    if (!b.fingerprint.empty()) {
      const bool synthetic = b.fingerprint.starts_with("synthetic:");
      v.push_back({(synthetic ? "Synthetic (testing): " : "From the document: ") +
                       (b.buckets[0] ? NumberFormat::thousands(int64_t(b.buckets[0])) + " buckets a street"
                                     : std::string("bucket counts not given")),
                   b.fingerprint, b.buckets, AbstractionItem::kDocument});
    } else {
      v.push_back({"None (card abstractions are not available for this variant)", std::string(), {0, 0, 0},
                   AbstractionItem::kDocument});
    }
    return v;
  }
  const auto presets = gs::api::abstraction_presets();
  for (const auto& p : presets)
    v.push_back({abstraction_preset_title(p), p.fingerprint, {p.buckets, p.buckets, p.buckets}, AbstractionItem::kPreset});
  // Test tables are listed only when the app builds nothing else (the GUI gate): an engine cannot load them.
  const bool test_ok = abs_builds_ && abs_builds_->test_tables();
  if (abs_lib_)
    for (const AbstractionEntry& e : abs_lib_->entries())
      if (e.preset < 0 && e.usable() && e.state != AbstractionEntryState::kDamaged && (test_ok || !e.test_tables()))
        v.push_back({e.name + ": " + abstraction_buckets_text(e.buckets()), e.fingerprint, e.buckets(),
                     AbstractionItem::kLibrary});
  bool listed = false;
  for (const AbstractionItem& a : v) listed = listed || (!b.fingerprint.empty() && a.fingerprint == b.fingerprint);
  if (!listed && !b.fingerprint.empty()) {
    const bool synthetic = b.fingerprint.starts_with("synthetic:");
    v.push_back({(synthetic ? "Synthetic (testing): " : "From the document: ") +
                     (b.buckets[0] ? NumberFormat::thousands(int64_t(b.buckets[0])) + " buckets a street"
                                   : std::string("bucket counts not given")),
                 b.fingerprint, b.buckets, AbstractionItem::kDocument});
  } else if (b.fingerprint.empty() && abstraction_active()) {
    // What the options say; any preset (Default too) then writes itself.
    v.push_back({"None: choose one", std::string(), {0, 0, 0}, AbstractionItem::kDocument});
  }
  v.push_back({"Custom...", std::string(), {0, 0, 0}, AbstractionItem::kEditor});
  return v;
}

int PreflopTabModel::abstraction_editor_item() const {
  const auto items = abstraction_items();
  for (size_t i = 0; i < items.size(); ++i)
    if (items[i].kind == AbstractionItem::kEditor) return int(i);
  return -1;
}

bool PreflopTabModel::apply_abstraction(const std::string& fingerprint, const std::array<uint32_t, 3>& buckets) {
  if (ws_.browse_mode() || !readable_) return false;
  const SpotDocument& cur = ws_.document().doc();
  const std::string before = cur.engine ? cur.engine->options_json : std::string();
  const std::string after = with_abstraction(before.empty() ? std::string("{}") : before, fingerprint, buckets);
  if (after == before || blueprint_abstraction(after).fingerprint.empty()) return false;
  ws_.document().update("Change Card Abstraction", [&](SpotDocument& d) {
    SpotDocument::Engine e = d.engine.value_or(SpotDocument::Engine{});
    if (!d.engine) e.engine_id = preferred_preflop_engine(setup_), e.options_json = "{}";
    e.options_json = with_abstraction(e.options_json, fingerprint, buckets);
    d.engine = e;
  });
  // A choice made here while a build was pending supersedes it: the build's end leaves the document as it is.
  pending_build_ = 0;
  sync();
  return true;
}

// ---- Calculation column ------------------------------------------------------------------------------------

std::string PreflopTabModel::engine_line() const {
  const std::string id = ws_.engine_id();
  if (is_stub_engine(id))
    return id + ": synthetic preflop engine for testing. Its strategies and values are made up.";
  return id;
}

bool PreflopTabModel::gain_reported(int seat) const {
  return seat >= 0 && size_t(seat) < JobModel::kMaxGainSeats &&
         ws_.job().metric("gain_pct_seat" + std::to_string(seat)).has_value();
}

bool PreflopTabModel::exact_values() const { return ws_.job().metric("nashconv_mbb").has_value(); }

std::vector<int> PreflopTabModel::stop_on_seats() const {
  std::vector<int> seats;
  const int32_t chosen = ws_.go_targets().target_seat;
  for (int seat = 0; seat < ws_.seat_count(); ++seat)
    if (seat == chosen || gain_reported(seat)) seats.push_back(seat);
  return seats;
}

MetricDisplay PreflopTabModel::stop_metric() const {
  const int32_t seat = ws_.go_targets().target_seat;
  if (!gain_reported(seat)) return metric();  // JobCore stops on the primary metric where the gain is not reported
  MetricDisplay m;
  m.id = "gain_pct_seat" + std::to_string(seat);
  m.label = seat_name(seat) + "'s best-response gain";
  m.unit = "% pot";
  m.lower_is_better = true;
  return m;
}

std::string PreflopTabModel::target_label() const {
  // Short: the field's line is narrow. Where the chosen seat's gain is not reported (no locks yet, or not an exact
  // game) the job stops on the primary metric; the Node locks section's Gain row says why.
  const MetricDisplay m = stop_metric();
  return m.label + (m.unit.empty() ? "" : " (" + m.unit + ")");
}

std::string PreflopTabModel::target_unit() const { return stop_metric().unit; }

std::string PreflopTabModel::seat_name(int seat) const {
  const auto names = position_names(ws_.seat_count());
  return seat >= 0 && size_t(seat) < names.size() ? names[size_t(seat)] : "Seat " + std::to_string(seat);
}

bool PreflopTabModel::locks_shown() const {
  int32_t seat = ws_.go_targets().target_seat;
  return !ws_.locks_doc().empty() || seat >= 0;
}

std::vector<PreflopTabModel::InfoRow> PreflopTabModel::lock_rows() const {
  std::vector<InfoRow> rows;
  const LockDoc& doc = ws_.locks_doc();
  int nodes = 0;
  std::string paths;
  for (const auto& e : doc.locks) {
    if (!e.lock) continue;
    ++nodes;
    if (nodes <= 3) paths += (paths.empty() ? "" : ", ") + (e.path == "-" ? std::string("the root") : e.path);
  }
  if (nodes == 0) {
    rows.push_back({"Locked", "no node", false});
  } else {
    std::string v = std::to_string(nodes) + (nodes == 1 ? " node: " : " nodes: ") + paths + (nodes > 3 ? ", …" : "");
    if (ws_.browse_mode()) v += " (read-only: an opened file)";
    rows.push_back({"Locked", v, false});
  }
  const JobModel& j = ws_.job();
  std::vector<std::string> labels;
  for (int s = 0; s < ws_.seat_count(); ++s) labels.push_back(seat_name(s));
  if (!ws_.browse_mode()) {
    std::string g = j.gains_text(labels, "  ·  ", "% pot");
    if (g.empty()) {
      if (!exact_values())
        g = j.metric_iteration("ev_seat0")
                ? "not reported here: best-response gains need an exact game (2-3 seat push / fold, full ranges, "
                  "no rake)"
                : "not measured yet";
      else if (nodes == 0)
        g = ws_.can_lock_nodes() ? "reported once a lock is applied (this game is exact)"
                                 : "not reported here: locking needs the nlhe_mccfr engine";
      else
        g = "waiting for the next measure after Apply";
    }
    rows.push_back({"Gain", g, false});
  }
  if (nodes == 0 || ws_.browse_mode()) return rows;
  // The exploit's value: what each seat wins (or loses) against the locked strategy, measured against the
  // values the same job reported before the first lock.
  const auto& before = ws_.unlocked_values();
  if (!before) {
    rows.push_back({"Exploit value", "unknown: the values from before the locks are not kept (a continued file, or "
                                     "locks applied before any value was measured)",
                    false});
    return rows;
  }
  // Outside exact games ev_seat<s> are sampled estimates (Progress carries no standard error for them), so the
  // difference is marked "≈" and called an estimate.
  const bool exact = exact_values();
  const std::string approx = exact ? "" : "≈ ";
  for (int s = 0; s < ws_.seat_count(); ++s) {
    const auto now = j.metric("ev_seat" + std::to_string(s));
    if (!now || size_t(s) >= before->ev.size() || !before->ev[size_t(s)]) continue;
    const MetricDisplay md = metric_display(ws_.engine_id(), "ev_seat" + std::to_string(s));
    const double was = *before->ev[size_t(s)];
    const double d = *now - was;
    rows.push_back({seat_name(s) + " exploit",
                    approx + std::string(d > 0 ? "+" : "") + format_metric(md, d) + " (locked " + approx +
                        format_metric(md, *now) + ", before the locks " + approx + format_metric(md, was) +
                        " at iteration " + std::to_string(before->iteration) +
                        (exact ? std::string(")") : std::string("; sampled estimates)")),
                    false});
  }
  return rows;
}

std::vector<PreflopTabModel::InfoRow> PreflopTabModel::tree_rows() const {
  std::vector<InfoRow> rows;
  const JobModel& j = ws_.job();
  rows.push_back({"Engine", ws_.engine_id() + (is_stub_engine(ws_.engine_id()) ? " (synthetic)" : ""), false});
  // The tree's size: the engine's log line after Build (MC6 adds estimate() for preflop spots).
  std::string tree;
  for (auto it = j.log().rbegin(); it != j.log().rend(); ++it) {
    const size_t p = it->find("decision nodes");
    if (p == std::string::npos) continue;
    const size_t start = it->find("... ");
    tree = start != std::string::npos ? it->substr(start + 4) : *it;
    break;
  }
  if (tree.empty() && engine_listed(ws_.engine_id())) {
    // Once per spot and engine (the view asks every tick): the rule compiler's count is cheap but not free.
    const std::string key = ws_.engine_id() + "\n" + ws_.document().doc().spot_json;
    if (key != est_key_) {
      est_key_ = key;
      est_text_.clear();
      const gs::api::Estimate e = gs::api::estimate(ws_.document().doc().spot_json, ws_.build_options());
      if (e.status.ok()) {
        int64_t dec = 0;
        for (const auto& s : e.streets) dec += s.decisions;
        est_text_ = NumberFormat::thousands(dec) + " decision nodes, " + NumberFormat::bytes(e.bytes) + " estimated";
      }
    }
    tree = est_text_;
  }
  rows.push_back({"Tree", tree.empty() ? "after Build (in the log)" : tree, false});
  if (j.progress().memory_bytes) rows.push_back({"Memory", NumberFormat::bytes(j.progress().memory_bytes), false});
  const JobModel::Stats st = j.stats();
  // UA6: from the Build on for an engine that counts traversals ("–" until counted), so the row does not appear
  // in the middle of a solve and move the rows below it.
  const bool counts = metric_display(ws_.engine_id(), "samples").label != "samples";
  if (!st.samples.empty() || (counts && j.state() != gs::api::JobState::kEmpty))
    rows.push_back({"Traversals", st.samples.empty() ? std::string("–") : st.samples, false});
  return rows;
}

std::vector<std::string> PreflopTabModel::capability_notes() const {
  std::vector<std::string> out;
  const auto caps = ws_.capabilities();
  if (!caps) {
    out.push_back("The engine's capabilities show after Build.");
    return out;
  }
  if (caps->sampled) out.push_back("Sampled: values and metrics are estimates (≈).");
  if (!caps->exploitability) out.push_back("No exact exploitability: the solve stops by time or iterations.");
  if (caps->card_abstraction) out.push_back("Abstracted postflop: hands in a bucket share a strategy (≈).");
  if (!caps->node_locking)
    out.push_back(ws_.engine_id() == "nlhe_mccfr" ? "No node locking."
                                                  : "No node locking: locking needs the nlhe_mccfr engine.");
  if (!caps->runouts) out.push_back("No runout reports.");
  if (caps->save_modes == 0) out.push_back("This engine cannot save solutions.");
  return out;
}

bool PreflopTabModel::can_build() const { return blocked_text().empty(); }

std::string PreflopTabModel::blocked_text() const {
  for (const Field& f : fields_)
    if (f.error) return f.label + ": " + f.message;
  if (diag_.starts_with("Error")) return diag_;
  return {};
}

}  // namespace gs::app
