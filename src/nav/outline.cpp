// Navigator::outline (E9, gui_contracts.md §4.4): the template tree in pre-order for the tree editor. It reads
// only the ActionTree (one child per chance node, amounts independent of cards), so a tree-only navigator
// built from a spot answers it before any Build (spot_outline) and a solve's navigator answers it without
// touching the solver.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <functional>
#include <string_view>

#include "nav/navigator.hpp"

namespace gs::nav {

namespace {

api::Street outline_street(Street s) { return api::Street(int(s) + 1); }

api::SizeSourceKind api_source_kind(SizeSourceKind k) {
  switch (k) {
    case SizeSourceKind::kConfigBet: return api::SizeSourceKind::kConfigBet;
    case SizeSourceKind::kConfigRaise: return api::SizeSourceKind::kConfigRaise;
    case SizeSourceKind::kConfigDonk: return api::SizeSourceKind::kConfigDonk;
    case SizeSourceKind::kAfterRaiseBet: return api::SizeSourceKind::kAfterRaiseBet;
    case SizeSourceKind::kAfterRaiseRaise: return api::SizeSourceKind::kAfterRaiseRaise;
    case SizeSourceKind::kAddAllIn: return api::SizeSourceKind::kAddAllIn;
    case SizeSourceKind::kAddAllInSpr: return api::SizeSourceKind::kAddAllInSpr;
    case SizeSourceKind::kAllInThreshold: return api::SizeSourceKind::kAllInThreshold;
    case SizeSourceKind::kForceAllInSpr: return api::SizeSourceKind::kForceAllInSpr;
    case SizeSourceKind::kRaiseCapAllIn: return api::SizeSourceKind::kRaiseCapAllIn;
    case SizeSourceKind::kEditAddSize: return api::SizeSourceKind::kEditAddSize;
    case SizeSourceKind::kEditReplaceSizes: return api::SizeSourceKind::kEditReplaceSizes;
  }
  return api::SizeSourceKind::kConfigBet;
}

api::ActionProvenance api_provenance(const ActionProvenance* p) {
  api::ActionProvenance out;
  if (!p) return out;
  out.merging_threshold = p->merging_threshold;
  out.sources.reserve(p->sources.size());
  for (const SizeSource& s : p->sources) {
    api::SizeSource a;
    a.kind = api_source_kind(s.kind);
    a.street = outline_street(s.street);
    a.seat = int32_t(s.seat);
    a.expr = s.expr;
    a.merged = s.merged;
    a.original_amount = int64_t(s.original_amount);
    a.edit_index = s.edit_index;
    a.clamped_min = s.clamped_min;
    out.sources.push_back(std::move(a));
  }
  return out;
}

api::NodeKind outline_kind(NodeKind k) {
  switch (k) {
    case NodeKind::kDecision: return api::NodeKind::kDecision;
    case NodeKind::kChance: return api::NodeKind::kChance;
    case NodeKind::kFold: return api::NodeKind::kTerminalFold;
    case NodeKind::kShowdown: return api::NodeKind::kTerminalShowdown;
  }
  return api::NodeKind::kDecision;
}

// The canonical grammar's action and seat tokens (node_paths.md §1), as Navigator::walk_canonical checks them.
bool seat_token(std::string_view s) {
  if (s.empty() || !std::isalpha(static_cast<unsigned char>(s[0]))) return false;
  return std::all_of(s.begin(), s.end(),
                     [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '+'; });
}
bool act_token(std::string_view a) {
  if (a == "F" || a == "X" || a == "C") return true;
  if (a.size() < 2 || (a[0] != 'B' && a[0] != 'R' && a[0] != 'A')) return false;
  const std::string_view d = a.substr(1);
  if (d.size() > 15 || (d.size() > 1 && d[0] == '0')) return false;
  return std::all_of(d.begin(), d.end(), [](char c) { return c >= '0' && c <= '9'; });
}

std::string join(const std::string& path, const std::string& step) { return path == "-" ? step : path + "/" + step; }

}  // namespace

api::TreeOutline Navigator::outline(const std::string& from_path, int32_t depth) const {
  api::TreeOutline out;
  out.from_path = from_path;
  // ---- The start: a template or concrete path; every deal step becomes D*.
  uint32_t start = 0;
  std::string templ = "-";
  std::vector<Card> dealt = root_board_;
  if (!from_path.empty() && from_path != "-") {
    size_t b = 0;
    for (;;) {
      const size_t e = from_path.find('/', b);
      const std::string tok = from_path.substr(b, e == std::string::npos ? std::string::npos : e - b);
      const TreeNode& n = tree_->node(start);
      if (tok.empty()) {
        out.status = {api::Code::kInvalidArgument, "empty path step", std::to_string(b)};
        return out;
      }
      if (tok[0] == 'D' && tok.find(':') == std::string::npos) {
        if (tok != "D*") {
          const auto cards = parse_cards(std::string_view(tok).substr(1));
          bool canonical = tok.size() == 3 && !std::islower(static_cast<unsigned char>(tok[1])) &&
                           std::islower(static_cast<unsigned char>(tok[2]));
          if (!cards || cards->size() != 1 || !canonical) {
            out.status = {api::Code::kInvalidArgument, "malformed card step", tok};
            return out;
          }
          if (std::find(dealt.begin(), dealt.end(), (*cards)[0]) != dealt.end()) {
            out.status = {api::Code::kNotFound, "card " + card_string((*cards)[0]) + " is already dealt", tok};
            return out;
          }
          dealt.push_back((*cards)[0]);
        }
        if (n.kind != NodeKind::kChance) {
          out.status = {api::Code::kNotFound, "no chance node here", tok};
          return out;
        }
        start = tree_->children(start)[0];
        templ = join(templ, "D*");
      } else {
        std::string_view act = tok;
        if (const size_t colon = tok.find(':'); colon != std::string::npos) {
          const std::string_view seat = std::string_view(tok).substr(0, colon);
          act = std::string_view(tok).substr(colon + 1);
          if (!seat_token(seat)) {
            out.status = {api::Code::kInvalidArgument, "malformed seat id", tok};
            return out;
          }
          if (n.kind == NodeKind::kDecision && seat != meta_.seats[n.player].id) {
            out.status = {api::Code::kInvalidArgument, "seat " + std::string(seat) + " is not the actor", tok};
            return out;
          }
        }
        if (!act_token(act)) {
          out.status = {api::Code::kInvalidArgument, "malformed action", tok};
          return out;
        }
        if (n.kind != NodeKind::kDecision) {
          out.status = {api::Code::kNotFound,
                        n.kind == NodeKind::kChance ? "expected a dealt card" : "path continues past a terminal node",
                        tok};
          return out;
        }
        int found = -1;
        for (int a = 0; a < n.num_children && found < 0; ++a)
          if (to_string(tree_->action(start, a)) == act) found = a;
        if (found < 0) {
          out.status = {api::Code::kNotFound, "no such action here", tok};
          return out;
        }
        start = tree_->children(start)[size_t(found)];
        templ = join(templ, std::string(act));
      }
      if (e == std::string::npos) break;
      b = e + 1;
    }
  }
  out.from_path = templ;
  out.total_nodes = int64_t(tree_->size());  // every template node is reachable from the root

  // ---- Pre-order, children in action order; the depth limit first, then the node cap.
  std::function<void(uint32_t, const std::string&, int32_t, int32_t, int32_t)> visit =
      [&](uint32_t node, const std::string& path, int32_t d, int32_t parent, int32_t index) {
        if (depth >= 0 && d > depth) return;
        if (int32_t(out.nodes.size()) >= api::kOutlineMaxNodes) {
          out.truncated = true;
          return;
        }
        const TreeNode& n = tree_->node(node);
        api::OutlineNode o;
        o.path = path;
        o.kind = outline_kind(n.kind);
        o.actor = n.kind == NodeKind::kDecision ? int32_t(n.player) : -1;
        o.pot = tree_->pot(node);
        if (n.kind == NodeKind::kDecision) {
          for (int a = 0; a < n.num_children; ++a) o.actions.push_back(make_action(node, a));
          if (tree_->has_provenance()) {
            o.action_provenance.reserve(size_t(n.num_children));
            const auto ch = tree_->children(node);
            for (int a = 0; a < n.num_children; ++a)
              o.action_provenance.push_back(api_provenance(tree_->action_provenance(ch[size_t(a)])));
          }
        }
        o.depth = d;
        o.street = outline_street(n.street);
        o.parent = parent;
        o.index_in_parent = index;
        o.child_count = n.kind == NodeKind::kDecision ? int32_t(n.num_children) : n.kind == NodeKind::kChance ? 1 : 0;
        for (int s = 0; s < 2; ++s) {
          o.stacks.push_back(meta_.seats[s].stack - n.commit[s]);
          o.committed.push_back(int64_t(std::llround(meta_.seats[s].start_committed)) + n.commit[s]);
        }
        const int32_t self = int32_t(out.nodes.size());
        out.nodes.push_back(std::move(o));
        if (n.kind == NodeKind::kDecision) {
          for (int a = 0; a < n.num_children; ++a)
            visit(tree_->children(node)[size_t(a)], join(path, to_string(tree_->action(node, a))), d + 1, self, a);
        } else if (n.kind == NodeKind::kChance) {
          visit(tree_->children(node)[0], join(path, "D*"), d + 1, self, 0);
        }
      };
  visit(start, templ, 0, -1, -1);
  return out;
}

}  // namespace gs::nav
