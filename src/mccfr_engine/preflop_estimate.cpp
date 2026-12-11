// estimate() of the preflop engines (preflop_backend.hpp; preflop_backend_impl.hpp).
#include "mccfr_engine/preflop_backend_impl.hpp"

#include <optional>

#include "gpusolver/abs/omaha_abstraction.hpp"
#include "mccfr_engine/omaha_table_buckets.hpp"

namespace gs::mccfr_engine {

using namespace preflop_impl;

namespace {
// MC14 (mc14.md §6): a standalone three-way postflop spot: the N-seat tree's decisions per street and the
// (node, bucket) store of FlopGame training (B buckets per street, as a blueprint; flop_backend.hpp builds it).
api::Estimate estimate_multiway(const spot::CheckResult& r, const api::EngineOptions& o) {
  api::Estimate est;
  if (o.engine_id != kNlheMccfrId) {
    est.status = {Code::kUnsupported, "three-way postflop spots are solved by nlhe_mccfr only", "/seats"};
    return est;
  }
  Options opts;
  try {
    opts = parse_options(o.engine_json, false, true);
  } catch (const std::exception& e) {
    est.status = {Code::kInvalidArgument, e.what(), "/engine/options"};
    return est;
  }
  const spot::MultiwayTree t(r.mw->tree);
  std::array<int64_t, 3> dec{};
  uint64_t bytes = 0;
  for (uint32_t i = 0; i < t.size(); ++i) {
    const spot::MwNode& n = t.node(i);
    if (n.kind != gs::NodeKind::kDecision) continue;
    const int slot = street_index(n.street);
    ++dec[size_t(slot)];
    bytes += uint64_t(opts.buckets[size_t(slot)]) * mccfr::infoset_stride(n.num_children);
  }
  const api::Street streets[3] = {api::Street::kFlop, api::Street::kTurn, api::Street::kRiver};
  for (int slot = street_index(r.mw->street); slot < 3; ++slot)
    est.streets.push_back({streets[slot], dec[size_t(slot)], 0});
  est.bytes = bytes;
  est.bytes_available = platform::available_memory_bytes();
  est.fits_ram = est.bytes < uint64_t(0.7 * double(est.bytes_available));
  if (!abstraction_chosen(opts))
    est.warnings.push_back("three-way postflop spots solve over card buckets: the build needs an abstraction "
                           "(engine option abstraction.fingerprint)");
  est.details_json = json{{"seats", 3}, {"nodes", t.size()}, {"decisions", {dec[0], dec[1], dec[2]}},
                          {"buckets", {opts.buckets[0], opts.buckets[1], opts.buckets[2]}}, {"store_bytes", bytes}}
                         .dump();
  return est;
}
}  // namespace

api::Estimate estimate(const std::string& spot_json, const api::EngineOptions& o) {
  if (spot::CheckResult m = spot::check(spot_json); m.multiway && !m.legacy && !m.preflop_rooted) {
    m = spot::check_multiway(spot_json);
    if (const api::Diagnostic* e = m.first_error()) {
      api::Estimate est;
      est.status = {Code::kInvalidArgument, e->message, e->pointer};
      return est;
    }
    return estimate_multiway(m, o);
  }
  api::Estimate est;
  const spot::CheckResult r = spot::check_preflop(spot_json);
  if (const api::Diagnostic* e = r.first_error()) {
    est.status = {r.legacy ? Code::kFormat : Code::kInvalidArgument, e->message, e->pointer};
    return est;
  }
  const rules::CompileResult cr = rules::compile_json(r.normalized_json);
  const rules::TreeCounts& c = cr.tree.counts();
  // PL8 second slice: an Omaha spot's preflop classes (16,432 for PLO4); pushfold_exact's tables are hold'em's.
  const std::optional<Variant> var = parse_variant(cr.tree.spot().variant);
  const bool omaha = var && *var != Variant::kNlhe;
  const uint64_t classes = omaha ? mccfr::variant::preflop_class_count(*var) : uint64_t(K);
  if (omaha && o.engine_id == kPushfoldExactId) {
    est.status = {Code::kInvalidArgument, "pushfold_exact solves hold'em (\"nlhe\") only; Omaha preflop spots solve on nlhe_mccfr",
                  "/game/variant"};
    return est;
  }
  // The engine options as the build parses them (a spot document's engine.options included), so `isolver
  // check` reports what `isolver solve` would refuse.
  Options opts;
  try {
    opts = parse_options(o.engine_json, o.engine_id == kPushfoldExactId, c.flop_roots > 0);
  } catch (const std::exception& e) {
    est.status = {Code::kInvalidArgument, e.what(), "/engine/options"};
    return est;
  }
  int64_t post_roots = 0;
  for (int32_t id = 0; id < int32_t(cr.tree.size()); ++id)
    if (cr.tree.node(id).kind == rules::NodeKind::kFlopRoot && cr.tree.node(id).postflop >= 0) ++post_roots;
  est.streets.push_back({api::Street::kPreflop, c.decisions, 0});
  json post = nullptr;
  if (o.engine_id == kPushfoldExactId) {
    est.bytes = uint64_t(K) * uint64_t(c.actions) * 8 * 3;
    if ((c.flop_roots > 0 && cr.tree.seats() > 2) || cr.tree.seats() > pushfold::kMaxExactSeats)
      est.warnings.push_back("pushfold_exact solves 2-3 seat trees without flop roots (heads-up: flop roots as leaves) only");
    else if (post_roots > 0)
      est.warnings.push_back(std::to_string(post_roots) +
                             " flop roots have a tree.postflop tree: pushfold_exact values flop roots as leaves only "
                             "(the build refuses this spot; use nlhe_mccfr with a card abstraction)");
    if (cr.tree.seats() == 3) est.bytes += uint64_t(3) * 169 * 169 * 169 * 8;  // the three-way tensors
  } else {
    uint64_t bytes = 0;
    for (int32_t id : cr.tree.decision_nodes())
      bytes += classes * mccfr::infoset_stride(cr.tree.node(id).num_edges);
    std::optional<mccfr::variant::TableHeaderInfo> table;  // a gs.abs/1 Omaha table, read from its header
    if (omaha) {
      // PL8: a K-card placeholder fingerprint gives the bucket counts (synthetic:merged:K:F,T,R); a gs.abs/1 table
      // gives its dense counts (the flop's board-local ids: 112,320 at PLO4 / 64) and its memory, from the header
      // alone, found as the build finds it (pl8.md §10.10).
      int kk = 0;
      std::array<uint32_t, 3> syn{};
      if (parse_kcard_synthetic(opts.abs_fingerprint, kk, syn)) {
        if (!opts.buckets_given) opts.buckets = syn;
      } else if (post_roots > 0 && abstraction_chosen(opts) && opts.abs_fingerprint.rfind("synthetic:", 0) != 0) {
        try {
          const std::string want = cardabs::normalize_fingerprint(opts.abs_fingerprint);
          const std::filesystem::path file = mccfr::variant::table_file(want, opts.abs_file_hint);
          if (!std::filesystem::exists(file)) throw std::runtime_error("not found: " + file.string());
          table = mccfr::variant::table_header_info(cardabs::OmahaAbstraction::read_header_json(file));
          if (table->fingerprint != want) throw std::runtime_error(file.string() + " holds " + table->fingerprint);
          opts.buckets = table->dense;
        } catch (const std::exception& e) {
          table.reset();
          est.warnings.push_back(std::string("the Omaha abstraction could not be read (") + e.what() +
                                 "): the build refuses the spot without it, and the postflop figures below count " +
                                 std::to_string(opts.buckets[0]) + " / " + std::to_string(opts.buckets[1]) + " / " +
                                 std::to_string(opts.buckets[2]) + " buckets instead of the table's");
        }
      }
    }
    if (post_roots > 0 && abstraction_chosen(opts)) {
      // MC10: node x bucket infosets of the postflop subtrees (preflop_scope.md §2.4), plus the bucket tables.
      try {
        const nlhe::Blueprint bp(cr.tree, r.normalized_json);
        std::array<int64_t, 3> dec{}, entries{};
        uint64_t post_bytes = 0;
        for (int ri = 0; ri < int(bp.roots().size()); ++ri) {
          const spot::MultiwayTree& at = bp.mw_tree_of(ri);
          for (uint32_t i = 0; i < at.size(); ++i) {
            const spot::MwNode& tn = at.node(i);
            if (tn.kind != gs::NodeKind::kDecision) continue;
            const int slot = street_index(tn.street);
            ++dec[size_t(slot)];
            entries[size_t(slot)] += int64_t(opts.buckets[size_t(slot)]) * tn.num_children;
            post_bytes += uint64_t(opts.buckets[size_t(slot)]) * mccfr::infoset_stride(tn.num_children);
          }
        }
        const api::Street streets[3] = {api::Street::kFlop, api::Street::kTurn, api::Street::kRiver};
        for (int slot = 0; slot < 3; ++slot) est.streets.push_back({streets[slot], dec[size_t(slot)], 0});
        bytes += post_bytes;
        // MC14, coarse by default: three-way roots matched by an entry without `players` (check_spot warns too).
        int64_t coarse3 = 0;
        for (const nlhe::PostflopRoot& root : bp.roots())
          if (root.players == 3 && cr.tree.spot().postflop[size_t(root.entry)].players == 0) ++coarse3;
        if (coarse3 > 0)
          est.warnings.push_back(std::to_string(coarse3) +
                                 " three-way flop roots match a tree.postflop entry without when.players: they play "
                                 "the coarse three-way menu (one bet of 50% pot per street, raises all-in)");
        std::array<uint32_t, 3> syn{};
        if (omaha) {
          // PL8: a gs.abs/1 Omaha table's memory (u16 per merged class: about 2.6 GB at PLO4) and what the build
          // refuses of it.
          if (table) {
            bytes += table->table_bytes;
            if (!table->covers_all)
              est.warnings.push_back("the Omaha abstraction covers only some boards (a reduced build): a blueprint "
                                     "deals every board, so the build refuses it");
            if (table->hole_cards != hole_cards(*var))
              est.warnings.push_back("the Omaha abstraction is for " + std::to_string(table->hole_cards) +
                                     "-card hands, the spot deals " + std::to_string(hole_cards(*var)) +
                                     ": the build refuses it");
          }
        } else if (!nlhe::Bucketing::parse_synthetic(opts.abs_fingerprint, syn)) {  // the gs.abs/1 tables: u16 per class
          for (int n = 3; n <= 5; ++n) bytes += 2 * hand_indexer(n).total_classes();
        }
        post = {{"roots", bp.counts().roots},
                {"templates", bp.counts().templates},
                {"nodes", bp.counts().nodes},
                {"decisions", {dec[0], dec[1], dec[2]}},
                {"actions", {bp.counts().actions[0], bp.counts().actions[1], bp.counts().actions[2]}},
                {"buckets", {opts.buckets[0], opts.buckets[1], opts.buckets[2]}},
                {"infoset_actions", {entries[0], entries[1], entries[2]}},
                {"store_bytes", post_bytes},
                {"multiway_roots", bp.counts().multiway_roots},  // MC14: three-way roots and their nodes
                {"multiway_nodes", bp.counts().multiway_nodes}};
        if (table) post["table_bytes"] = table->table_bytes;  // PL8: the Omaha table (hold'em details keep their bytes)
      } catch (const std::exception& e) {
        est.status = {Code::kInvalidArgument, e.what(), "/tree/postflop"};
        return est;
      }
    }
    est.bytes = bytes;
    const bool eqr = cr.tree.spot().leaf.kind == rules::LeafKind::kEqr;
    if (c.flop_roots > post_roots || (post_roots > 0 && !abstraction_chosen(opts)))
      est.warnings.push_back(std::to_string(abstraction_chosen(opts) ? c.flop_roots - post_roots : c.flop_roots) +
                             (eqr ? " flop roots are EQR leaves (each pot split by realization factor x class equity)"
                                  : " flop roots are equity leaves (the pot is shown down on the dealt board)") +
                             (post_roots > 0 && !abstraction_chosen(opts)
                                  ? std::string(": no card abstraction chosen (engine option abstraction.fingerprint)")
                                  : std::string(": no tree.postflop entry matches them")));
  }
  est.bytes_available = platform::available_memory_bytes();
  est.fits_ram = est.bytes < uint64_t(0.7 * double(est.bytes_available));
  json d = {{"seats", cr.tree.seats()}, {"decisions", c.decisions}, {"actions", c.actions},
            {"flop_roots", c.flop_roots}, {"allin_terminals", c.allin_terminals}, {"fold_terminals", c.fold_terminals}};
  if (omaha) {  // PL8: the variant and its class count (hold'em details keep their bytes)
    d["variant"] = cr.tree.spot().variant;
    d["preflop_classes"] = classes;
  }
  if (!post.is_null()) d["postflop"] = post;
  est.details_json = d.dump();
  return est;
}

}  // namespace gs::mccfr_engine
