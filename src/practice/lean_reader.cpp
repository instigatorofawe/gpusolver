// TR2 (docs/design/trainer.md §7.2, docs/design/tr2_tr5.md §1.2):
// Arena-free lean strategy-only reader for hu_postflop, mw3_postflop, and nlhe_postflop3 gs.sol/2 files.
// Reads container header, tree/tree-mw, hands, boards, summary/root, and chunk index tables only;
// decompresses individual strategy/values chunks on demand through a bounded LRU cache.
#include "practice/lean_reader.hpp"

#include <zstd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "gpusolver/action_tree.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/isomorphism.hpp"
#include "gpusolver/mw3/layout.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/showdown.hpp"
#include "gsol/gsol.hpp"
#include "gsol/json.hpp"
#include "mccfr_engine/buckets.hpp"
#include "mccfr_engine/mccfr_options.hpp"
#include "nav/navigator.hpp"
#include "spot/spot.hpp"
#include "spot/spot_key.hpp"

namespace gs::practice {

namespace {

using nlohmann::json;
namespace sjson = gs::solfile::json;

constexpr std::array<uint8_t, 4> kIdentitySuits{0, 1, 2, 3};
constexpr uint8_t kChunkKindF32Strategy = 5;
constexpr size_t kTreeMwRecordBytes = 28;
constexpr size_t kChunkHeadBytes = 16;
constexpr size_t kChunkEntryBytes = 32;
constexpr size_t kMaxNodeCacheEntries = 4096;

template <class T>
T get_le(const std::string& b, size_t off) {
  if (off > b.size() || sizeof(T) > b.size() - off) {
    throw solfile::FormatError("gs.sol: read past the end of a section");
  }
  T v;
  std::memcpy(&v, b.data() + off, sizeof(T));
  return v;
}

void read_file_at(std::ifstream& f, uint64_t off, char* dst, uint64_t n, const std::string& path) {
  f.clear();
  f.seekg(std::streamoff(off));
  f.read(dst, std::streamsize(n));
  if (!f || uint64_t(f.gcount()) != n) {
    throw solfile::FormatError("gs.sol: truncated file " + path);
  }
}

std::string normalize_path(const std::string& p) {
  return p.empty() ? std::string("-") : p;
}

std::string append_step(const std::string& prev, const std::string& step) {
  return (prev.empty() || prev == "-") ? step : (prev + "/" + step);
}

bool valid_seat_id(std::string_view s) {
  if (s.empty() || !std::isalpha(static_cast<unsigned char>(s[0]))) return false;
  for (char c : s) {
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '+') return false;
  }
  return true;
}

bool valid_act(std::string_view a) {
  if (a == "F" || a == "X" || a == "C") return true;
  if (a.size() < 2 || (a[0] != 'B' && a[0] != 'R' && a[0] != 'A')) return false;
  const std::string_view d = a.substr(1);
  if (d.size() > 15) return false;
  if (d.size() > 1 && d[0] == '0') return false;
  return std::all_of(d.begin(), d.end(), [](char c) { return c >= '0' && c <= '9'; });
}

std::pair<int, int32_t> mw_child_order_key(const Action& a) {
  switch (a.kind) {
    case ActionKind::kFold:
      return {0, 0};
    case ActionKind::kCheck:
      return {1, 0};
    case ActionKind::kCall:
      return {2, 0};
    case ActionKind::kBet:
    case ActionKind::kRaise:
    case ActionKind::kAllIn:
      return {3, a.amount};
    case ActionKind::kDeal:
    case ActionKind::kNone:
      return {4, 0};
  }
  return {5, 0};
}

constexpr std::array<uint8_t, 4> suit_swap_of_pair(int perm_id) {
  constexpr std::array<std::pair<int, int>, kNumSuitPairs> kPairs = {
      {{0, 1}, {0, 2}, {0, 3}, {1, 2}, {1, 3}, {2, 3}}};
  const auto [a, b] = kPairs[size_t(perm_id)];
  return suit_swap(a, b);
}

inline int solved_combo_idx(int combo, const std::array<uint8_t, 4>& perm) {
  if (perm == kIdentitySuits) return combo;
  return combo_index(permute_suit(combo_hole(combo), perm));
}

api::NodeKind to_api_kind(NodeKind k) {
  switch (k) {
    case NodeKind::kDecision:
      return api::NodeKind::kDecision;
    case NodeKind::kChance:
      return api::NodeKind::kChance;
    case NodeKind::kFold:
      return api::NodeKind::kTerminalFold;
    case NodeKind::kShowdown:
      return api::NodeKind::kTerminalShowdown;
  }
  return api::NodeKind::kDecision;
}

enum class LeanGame {
  kHuPostflop,
  kMw3Postflop,
  kNlhePostflop3,
};

struct LeanNode {
  int32_t parent = -1;
  NodeKind kind = NodeKind::kDecision;
  Street street = Street::kFlop;
  uint8_t player = 0;
  uint8_t num_children = 0;
  bool runout = false;
  uint16_t folded = 0;
  Action action{};
  std::array<int32_t, 3> commit{};
  int32_t pot = 0;
  uint32_t first_child = 0;
  int32_t decision_ordinal = -1;
  std::array<int32_t, 3> street_base{};
};

struct ChunkEntry {
  uint64_t off = 0;
  uint64_t stored_len = 0;
  uint64_t raw_len = 0;
  uint32_t first_record = 0;
  uint8_t codec = 0;
};

struct ChunkIndex {
  bool present = false;
  uint8_t section_id = 0;
  uint8_t kind = 0;
  uint64_t sec_offset = 0;
  uint64_t sec_length = 0;
  uint32_t record_count = 0;
  std::vector<ChunkEntry> chunks;
};

struct BoardTable {
  // Board counts per postflop street: [0]=flop, [1]=turn, [2]=river.
  std::array<int32_t, 3> num_boards{0, 0, 0};
  // For each turn board t (when flop-rooted): dealt turn card.
  std::vector<Card> turn_card;
  // For flop-rooted: map turn card -> turn board idx (or -1).
  std::array<int32_t, kNumCards> turn_by_card;
  // For each river board r (when flop/turn-rooted): parent turn board idx (0 for turn-rooted) and river card.
  std::vector<uint32_t> river_parent;
  std::vector<Card> river_card;
  // Lookup (turn_board_idx, river_card) -> river_board_idx (or -1). Size = max(1, num_turns_parent) * 52.
  std::vector<int32_t> river_by_parent_card;
  // Precomputed CardMask for every board instance on each street.
  std::array<std::vector<CardMask>, 3> board_masks;

  BoardTable() { turn_by_card.fill(-1); }
};

class LeanSource final : public Source {
 public:
  explicit LeanSource(size_t max_cached_chunks)
      : max_cached_chunks_(std::max<size_t>(1, max_cached_chunks)) {}

  bool init(const std::string& file, const LeanReaderOptions& opts, api::Status& out) {
    out = {};
    try {
      fi_ = solfile::read_container(file, [](const std::string&) { return true; });
      const sjson::Value& h = fi_.header;

      const std::string game_str = h["game"].as_string("game");
      if (game_str == solfile::kGameHuPostflop) {
        game_ = LeanGame::kHuPostflop;
        if (h["seats"].as_int("seats") != 2) {
          throw solfile::FormatError("gs.sol: a hu_postflop solution must have 2 seats");
        }
        kind_ = api::SourceKind::kExactHu;
        label_ = "exact";
      } else if (game_str == "mw3_postflop") {
        game_ = LeanGame::kMw3Postflop;
        if (h["seats"].as_int("seats") != 3) {
          throw solfile::FormatError("gs.sol: an mw3_postflop solution must have 3 seats");
        }
        kind_ = api::SourceKind::kExactMw3;
        label_ = "3-way, exact";
      } else if (game_str == "nlhe_postflop3") {
        game_ = LeanGame::kNlhePostflop3;
        if (h["seats"].as_int("seats") != 3) {
          throw solfile::FormatError("gs.sol: an nlhe_postflop3 solution must have 3 seats");
        }
        kind_ = api::SourceKind::kAbstractMw3;
        label_ = "3-way, abstracted";
      } else {
        out = {api::Code::kUnsupported, "lean reader does not support game \"" + game_str + "\"", file};
        return false;
      }

      // Check save_mode.
      std::string save_mode = "standard";
      if (const sjson::Value* sm = h.find("save_mode")) {
        if (!sm->is_string()) {
          throw solfile::FormatError("gs.sol: header save_mode must be a string");
        }
        save_mode = sm->as_string();
      }
      if (save_mode != "standard" && save_mode != "full" && save_mode != "lean") {
        out = {api::Code::kUnsupported, "lean reader does not support save_mode \"" + save_mode + "\"", file};
        return false;
      }

      // Validate known required sections for this game.
      auto known_req = [&](const std::string& n) -> bool {
        if (game_ == LeanGame::kHuPostflop) {
          return n == "tree" || n == "hands" || n == "boards" || n == "strategy/flop" || n == "strategy/turn" ||
                 n == "strategy/river" || n == "summary/root";
        }
        if (game_ == LeanGame::kMw3Postflop) {
          return n == "tree/mw" || n == "hands" || n == "boards" || n == "strategy/flop" || n == "strategy/turn" ||
                 n == "strategy/river" || n == "summary/root";
        }
        return n == "tree/mw" || n == "strategy/flop/buckets" || n == "strategy/turn/buckets" ||
               n == "strategy/river/buckets" || n == "summary/root";
      };
      for (const solfile::SectionRef& s : fi_.sections) {
        if (s.required && !known_req(s.name)) {
          throw solfile::FormatError("gs.sol: unknown required section " + s.name);
        }
      }

      // Extract spot, spot_key, provenance, summary/root.
      const sjson::Value* sp_val = h.find("spot");
      if (!sp_val || !sp_val->is_object()) {
        throw solfile::FormatError("gs.sol: header missing spot");
      }
      spot_json_ = sjson::canonical(*sp_val);
      if (const sjson::Value* sk = h.find("spot_key"); sk && sk->is_string() && !sk->as_string().empty()) {
        spot_key_ = sk->as_string();
      } else {
        const spot::SpotKeyResult skr = spot::spot_key(spot_json_);
        spot_key_ = (skr.status.ok() && !skr.spot_key.empty())
                        ? skr.spot_key
                        : ("3:" + spot::sha256_hex(spot_json_).substr(0, 32));
      }
      if (const sjson::Value* pv = h.find("provenance"); pv && pv->is_object()) {
        provenance_json_ = sjson::canonical(*pv);
      } else {
        provenance_json_ = "{}";
      }

      const solfile::SectionRef* sum_sec = fi_.find("summary/root");
      if (!sum_sec) {
        throw solfile::FormatError("gs.sol: missing required section summary/root");
      }
      summary_root_json_ = solfile::read_section(fi_, *sum_sec);

      // Parse spot metadata (matching BackendSource in src/practice/source.cpp).
      if (!parse_spot_meta(out)) return false;

      // Layout options.
      const sjson::Value& lay = h["layout"];
      if (!lay.is_object()) throw solfile::FormatError("gs.sol: header missing layout");
      if (game_ == LeanGame::kHuPostflop || game_ == LeanGame::kMw3Postflop) {
        iso_ = lay["isomorphism"].as_bool("layout.isomorphism");
        const std::string qstr = lay["quant"].as_string("layout.quant");
        if (qstr != "u16" && qstr != "u8") {
          throw solfile::FormatError("gs.sol: unknown layout.quant " + qstr);
        }
        expected_strat_kind_ = (qstr == "u8") ? 2 : 1;
      } else {
        iso_ = false;
        if (lay["quant"].as_string("layout.quant") != "f32") {
          throw solfile::FormatError("gs.sol: nlhe_postflop3 layout.quant must be f32");
        }
        expected_strat_kind_ = kChunkKindF32Strategy;
        const char* snames[3] = {"flop", "turn", "river"};
        for (int slot = 0; slot < 3; ++slot) {
          const int64_t B = lay["buckets"][snames[slot]].as_int("layout.buckets");
          if (B < 1 || B > 65535) throw solfile::FormatError("gs.sol: layout.buckets out of range");
          abs_buckets_[size_t(slot)] = uint32_t(B);
        }
        const sjson::Value& ab = h["abstraction"];
        const std::string fp = ab["fingerprint"].as_string("abstraction.fingerprint");
        std::string hint;
        if (!opts.abstraction_file.empty()) {
          hint = opts.abstraction_file;
        } else if (const sjson::Value* fh = ab.find("file_hint"); fh && fh->is_string()) {
          hint = mccfr_engine::detail::hint_near(fh->as_string(), file);
        }
        try {
          bk_ = std::make_shared<const mccfr::nlhe::Bucketing>(mccfr::nlhe::Bucketing::load(fp, hint));
        } catch (const std::exception& e) {
          out = {api::Code::kUnsupported, std::string("abstraction missing: ") + e.what(), file};
          return false;
        }
        if (bk_->counts() != abs_buckets_) {
          throw solfile::FormatError("gs.sol: layout.buckets differ from the abstraction's");
        }
      }

      // Parse tree.
      if (game_ == LeanGame::kHuPostflop) {
        load_hu_tree();
      } else {
        load_mw_tree();
      }

      // Compute decision ordinals and street_base.
      init_tree_derived();

      // Parse hands & boards.
      if (game_ == LeanGame::kHuPostflop) {
        load_hu_hands();
        load_hu_boards();
      } else if (game_ == LeanGame::kMw3Postflop) {
        load_mw3_hands();
        load_mw3_boards();
      } else {
        init_nlhe_postflop3_ranges();
        boards_.num_boards = {1, 1, 1};
      }

      // Parse ONLY chunk headers & index tables (zero chunk decompression!), then close the local stream
      // so LeanSource holds zero persistent file descriptors across its lifetime.
      {
        std::ifstream f(fi_.path, std::ios::binary);
        if (!f) {
          out = {api::Code::kIo, "cannot open " + fi_.path, fi_.path};
          return false;
        }
        load_chunk_indices(f);
      }

      return true;
    } catch (const solfile::FormatError& e) {
      out = {api::Code::kFormat, e.what(), file};
    } catch (const sjson::ParseError& e) {
      out = {api::Code::kFormat, std::string("gs.sol: ") + e.what(), file};
    } catch (const json::exception& e) {
      out = {api::Code::kFormat, std::string("gs.sol: ") + e.what(), file};
    } catch (const std::invalid_argument& e) {
      out = {api::Code::kFormat, std::string("gs.sol: ") + e.what(), file};
    } catch (const std::bad_alloc&) {
      out = {api::Code::kOutOfMemory, "out of memory opening " + file, file};
    } catch (const std::exception& e) {
      out = {api::Code::kIo, e.what(), file};
    }
    return false;
  }

  api::SourceKind kind() const override { return kind_; }
  std::string label() const override { return label_; }
  int num_seats() const override { return num_seats_; }
  std::vector<std::string> seat_ids() const override { return seat_ids_; }
  std::array<int64_t, 10> starting_stacks() const override { return starting_stacks_; }
  std::array<int64_t, 10> blinds_and_antes() const override { return blinds_and_antes_; }
  std::array<int64_t, 10> dead_antes() const override { return dead_antes_; }
  int64_t bb() const override { return bb_; }
  int64_t odd_chip_unit() const override { return std::max<int64_t>(1, int64_t(std::llround(chip_unit_))); }
  int64_t starting_pot() const override { return starting_pot_; }
  int initial_street() const override { return initial_street_; }
  std::vector<Card> initial_board() const override { return initial_board_; }
  RakeRule rake() const override { return rake_; }
  std::string spot_key() const override { return spot_key_; }
  std::string spot_json() const override { return spot_json_; }

  std::string chance_child_path(const std::string& chance_path, std::span<const Card> dealt_cards) const override {
    std::vector<Card> sorted(dealt_cards.begin(), dealt_cards.end());
    std::sort(sorted.begin(), sorted.end(), std::greater<Card>());
    std::string step = "D";
    step.reserve(1 + sorted.size() * 2);
    for (Card c : sorted) step += card_string(c);
    if (chance_path.empty() || chance_path == "-") return step;
    return chance_path + "/" + step;
  }

  SourceNode inspect(const std::string& path) const override {
    const std::string key = normalize_path(path);
    {
      std::lock_guard<std::mutex> lk(node_mu_);
      if (auto it = node_cache_.find(key); it != node_cache_.end()) {
        return it->second;
      }
    }

    api::Status err;
    const Walk w = walk(key, err);
    SourceNode sn;
    if (w.empty()) {
      sn.status = err;
      return sn;
    }

    const size_t last = w.size() - 1;
    const uint32_t nid = w.nodes[last];
    const LeanNode& n = nodes_[nid];

    sn.status = {};
    sn.path = w.paths[last];
    sn.kind = to_api_kind(n.kind);
    sn.is_flop_root = false;
    sn.has_postflop_child = false;
    sn.street = street_index(n.street) + 1;
    sn.actor = (n.kind == NodeKind::kDecision) ? int(n.player) : -1;
    sn.folded_mask = uint32_t(n.folded);
    sn.dead = dead_antes_;

    if (game_ == LeanGame::kHuPostflop) {
      sn.pot = disp(double(n.pot));
    } else {
      sn.pot = disp(double(mw_pot(nid) - mw_uncalled(nid)));
    }

    sn.allin_mask = 0;
    for (int s = 0; s < num_seats_; ++s) {
      const int64_t post_c = disp(double(n.commit[size_t(s)]));
      sn.committed[size_t(s)] = std::max<int64_t>(0, post_c);
      sn.street_committed[size_t(s)] = std::max<int64_t>(0, disp(double(n.commit[size_t(s)] - n.street_base[size_t(s)])));
      sn.stacks[size_t(s)] = std::max<int64_t>(0, starting_stacks_[size_t(s)] - post_c);
      if ((sn.folded_mask & (1u << s)) == 0 && sn.stacks[size_t(s)] <= 0) {
        sn.allin_mask |= (1u << s);
      }
    }

    sn.pot_type = (num_seats_ >= 3) ? "multiway" : "srp";

    if (n.kind == NodeKind::kDecision) {
      sn.actions.reserve(n.num_children);
      sn.child_paths.reserve(n.num_children);
      for (int a = 0; a < int(n.num_children); ++a) {
        api::Action act = make_action(nid, a);
        sn.child_paths.push_back(append_step(sn.path, act.token));
        sn.actions.push_back(std::move(act));
      }
    }

    {
      std::lock_guard<std::mutex> lk(node_mu_);
      const size_t needed = (sn.path != key) ? 2u : 1u;
      if (node_cache_.size() + needed > kMaxNodeCacheEntries) {
        node_cache_.clear();
      }
      node_cache_[key] = sn;
      if (sn.path != key) node_cache_[sn.path] = sn;
    }
    return sn;
  }

  std::vector<float> seat_reach_at(const std::string& path, int seat) const override {
    if (seat < 0 || seat >= num_seats_) return {};
    const std::string key = normalize_path(path);
    api::Status err;
    const Walk w = walk(key, err);
    if (w.empty()) return {};

    std::vector<float> r(size_t(kNumCombos), 0.0f);
    if (game_ == LeanGame::kNlhePostflop3) {
      const auto& wt = spot_ranges_[size_t(seat)].weights();
      std::copy(wt.begin(), wt.end(), r.begin());
      const CardMask ibm = mask_of(initial_board_);
      for (int c = 0; c < kNumCombos; ++c) {
        if (overlaps(combo_mask(c), ibm)) r[size_t(c)] = 0.0f;
      }
    } else {
      const auto& hs = hands_[size_t(seat)];
      const auto& ws = weights_[size_t(seat)];
      for (size_t i = 0; i < hs.size(); ++i) {
        r[size_t(combo_index(hs[i]))] = ws[i];
      }
    }

    // Propagate along the walk.
    const size_t last = w.size() - 1;
    std::vector<float> probs;
    for (size_t i = 0; i < last; ++i) {
      if (w.step_is_deal[i]) {
        const CardMask cm = card_bit(w.step_deal_card[i]);
        for (int c = 0; c < kNumCombos; ++c) {
          if (overlaps(combo_mask(c), cm)) r[size_t(c)] = 0.0f;
        }
        continue;
      }
      const uint32_t nid = w.nodes[i];
      const LeanNode& n = nodes_[nid];
      if (n.kind != NodeKind::kDecision || int(n.player) != seat) continue;
      const int taken_a = w.step_action[i];
      const int board_idx = w.boards[i];
      const auto& perm = w.perms[i];
      const CardMask bm = mask_of(w.display_boards[i]);

      if (game_ == LeanGame::kNlhePostflop3) {
        std::array<uint16_t, kNumCombos> bks{};
        bks.fill(cardabs::kNoBucket);
        bk_->board_buckets(std::span<const Card>(w.display_boards[i].data(), w.display_boards[i].size()), bks);
        // Fetch chunk record once and decode per unique bucket as needed.
        const int sidx = street_index(n.street);
        const uint32_t B = abs_buckets_[size_t(sidx)];
        std::vector<float> bucket_prob(B, -1.0f);
        for (int c = 0; c < kNumCombos; ++c) {
          if (!(r[size_t(c)] > 0.0f)) continue;
          if (overlaps(combo_mask(c), bm)) {
            r[size_t(c)] = 0.0f;
            continue;
          }
          const uint16_t bk = bks[size_t(c)];
          if (bk == cardabs::kNoBucket || bk >= B) {
            r[size_t(c)] = 0.0f;
            continue;
          }
          if (bucket_prob[bk] < 0.0f) {
            api::Status dst;
            if (!decode_nlhe3_probs(nid, bk, probs, dst) || size_t(taken_a) >= probs.size()) {
              bucket_prob[bk] = 0.0f;
            } else {
              bucket_prob[bk] = probs[size_t(taken_a)];
            }
          }
          r[size_t(c)] *= bucket_prob[bk];
        }
      } else {
        // Fetch the record slice ONCE for all combos at (nid, board_idx).
        RecordSlice rec;
        api::Status dst;
        if (!locate_strategy_record(nid, board_idx, rec, dst)) {
          std::fill(r.begin(), r.end(), 0.0f);
          return r;
        }
        const int k = int(n.num_children);
        if (game_ == LeanGame::kHuPostflop) {
          // Build hand_idx -> packed_idx map once for this canonical board.
          const CardMask cbm = boards_.board_masks[size_t(street_index(n.street))][size_t(board_idx)];
          const auto& hs = hands_[size_t(seat)];
          std::vector<int32_t> packed_pos(hs.size(), -1);
          int32_t pidx = 0;
          for (size_t hi = 0; hi < hs.size(); ++hi) {
            if (!overlaps(hs[hi].mask(), cbm)) packed_pos[hi] = pidx++;
          }
          for (int c = 0; c < kNumCombos; ++c) {
            if (!(r[size_t(c)] > 0.0f)) continue;
            if (overlaps(combo_mask(c), bm)) {
              r[size_t(c)] = 0.0f;
              continue;
            }
            const int hi = hidx_[size_t(seat)][size_t(solved_combo_idx(c, perm))];
            if (hi < 0 || packed_pos[size_t(hi)] < 0) {
              r[size_t(c)] = 0.0f;
              continue;
            }
            if (!decode_hu_hand_from_slice(rec, k, packed_pos[size_t(hi)], probs, dst)) {
              std::fill(r.begin(), r.end(), 0.0f);
              return r;
            }
            r[size_t(c)] *= probs[size_t(taken_a)];
          }
        } else {
          // mw3_postflop dense u16 or u8.
          for (int c = 0; c < kNumCombos; ++c) {
            if (!(r[size_t(c)] > 0.0f)) continue;
            if (overlaps(combo_mask(c), bm)) {
              r[size_t(c)] = 0.0f;
              continue;
            }
            const int hi = hidx_[size_t(seat)][size_t(solved_combo_idx(c, perm))];
            if (hi < 0) {
              r[size_t(c)] = 0.0f;
              continue;
            }
            if (!decode_mw3_hand_from_slice(rec, k, hi, probs, dst)) {
              std::fill(r.begin(), r.end(), 0.0f);
              return r;
            }
            r[size_t(c)] *= probs[size_t(taken_a)];
          }
        }
      }
    }

    const CardMask bm_last = mask_of(w.display_boards[last]);
    for (int c = 0; c < kNumCombos; ++c) {
      if (overlaps(combo_mask(c), bm_last)) r[size_t(c)] = 0.0f;
    }
    return r;
  }

  SourceRow query_row(const std::string& path, uint16_t combo, bool want_values) const override {
    SourceRow row;
    if (combo >= kNumCombos) {
      row.status = {api::Code::kInvalidArgument, "combo out of range (expected 0..1325)", path};
      return row;
    }

    const std::string key = normalize_path(path);
    const Walk w = walk(key, row.status);
    if (w.empty()) return row;

    const size_t last = w.size() - 1;
    const uint32_t nid = w.nodes[last];
    const LeanNode& n = nodes_[nid];
    if (n.kind != NodeKind::kDecision) {
      row.status = {api::Code::kInvalidArgument, "not a decision node", w.paths[last]};
      return row;
    }

    const int actor = int(n.player);
    const int A = int(n.num_children);
    const CardMask cm = combo_mask(int(combo));
    const CardMask bm_last = mask_of(w.display_boards[last]);
    const bool blocked = overlaps(cm, bm_last);

    row.values_estimated = (game_ == LeanGame::kNlhePostflop3);

    // Compute actor's reach along the path for this single combo.
    float reach = 0.0f;
    if (!blocked) {
      if (game_ == LeanGame::kNlhePostflop3) {
        reach = spot_ranges_[size_t(actor)].weights()[size_t(combo)];
      } else {
        const int hi0 = hidx_[size_t(actor)][size_t(solved_combo_idx(int(combo), w.perms[0]))];
        reach = (hi0 >= 0) ? weights_[size_t(actor)][size_t(hi0)] : 0.0f;
      }
    }

    std::vector<float> tmp_probs;
    if (reach > 0.0f) {
      for (size_t i = 0; i < last; ++i) {
        if (w.step_is_deal[i]) continue;
        const uint32_t pi = w.nodes[i];
        const LeanNode& pn = nodes_[pi];
        if (pn.kind != NodeKind::kDecision || int(pn.player) != actor) continue;
        api::Status dst;
        if (!decode_combo_probs_at(pi, w.boards[i], w.perms[i], w.display_boards[i], combo, tmp_probs, dst)) {
          reach = 0.0f;
          break;
        }
        const int ta = w.step_action[i];
        if (ta < 0 || size_t(ta) >= tmp_probs.size()) {
          reach = 0.0f;
          break;
        }
        reach *= tmp_probs[size_t(ta)];
        if (!(reach > 0.0f)) {
          reach = 0.0f;
          break;
        }
      }
    }

    row.present = (reach > 0.0f);
    row.probs.assign(size_t(A), 0.0f);

    if (game_ == LeanGame::kHuPostflop) {
      // Matches hu_hand_row: fill probabilities whenever unblocked and in initial hand list.
      if (!blocked) {
        const int hi = hidx_[size_t(actor)][size_t(solved_combo_idx(int(combo), w.perms[last]))];
        if (hi >= 0) {
          api::Status dst;
          if (!decode_combo_probs_at(nid, w.boards[last], w.perms[last], w.display_boards[last], combo, row.probs, dst)) {
            row.status = dst;
            return row;
          }
          if (want_values) {
            fill_hu_values(nid, w.boards[last], actor, hi, row);
          }
        }
      }
    } else {
      // Matches Mw3Backend::hand_row and Flop3Backend::hand_row: fill probs when present.
      if (row.present) {
        api::Status dst;
        if (!decode_combo_probs_at(nid, w.boards[last], w.perms[last], w.display_boards[last], combo, row.probs, dst)) {
          row.status = dst;
          return row;
        }
      }
    }

    return row;
  }

  bool has_exact_root_ev() const override {
    if (game_ != LeanGame::kHuPostflop) return false;
    if (initial_street_ != 1 && initial_street_ != 2) return false;
    return values_sec_[size_t(initial_street_ - 1)].present;
  }

  std::vector<double> root_ev_by_combo(const std::string& start_path, int seat) const override {
    if (!has_exact_root_ev() || seat < 0 || seat >= num_seats_) return {};
    const std::string key = normalize_path(start_path);
    api::Status err;
    const Walk w = walk(key, err);
    if (w.empty()) return {};

    const size_t last = w.size() - 1;
    const uint32_t nid = w.nodes[last];
    const LeanNode& n = nodes_[nid];
    if (n.kind != NodeKind::kDecision || n.street == Street::kRiver) return {};
    const int sidx = street_index(n.street);
    if (!values_sec_[size_t(sidx)].present) return {};

    RecordSlice rec;
    if (!locate_values_record(nid, w.boards[last], rec, err)) return {};

    const size_t nh0 = hands_[0].size();
    const size_t nh = hands_[size_t(seat)].size();
    const size_t seat_off = (seat == 0) ? 0 : (4 + nh0 * 4);
    if (rec.len < seat_off + 4 + nh * 4) return {};

    float scale = 0.0f;
    std::memcpy(&scale, rec.ptr + seat_off, 4);
    if (!std::isfinite(scale)) return {};
    const char* ev_ptr = rec.ptr + seat_off + 4;

    const auto& perm = w.perms[last];
    const CardMask bm = mask_of(w.display_boards[last]);
    std::vector<double> out(size_t(kNumCombos), 0.0);
    for (int c = 0; c < kNumCombos; ++c) {
      if (overlaps(combo_mask(c), bm)) continue;
      const int hi = hidx_[size_t(seat)][size_t(solved_combo_idx(c, perm))];
      if (hi < 0) continue;
      int16_t q = 0;
      std::memcpy(&q, ev_ptr + size_t(hi) * 2, 2);
      if (q != solfile::kNoValueI16) {
        out[size_t(c)] = double(q) * double(scale) * chip_unit_;
      }
    }
    return out;
  }

 private:
  struct RecordSlice {
    std::shared_ptr<const std::string> chunk;
    const char* ptr = nullptr;
    size_t len = 0;
    uint8_t kind = 0;
  };

  struct Walk {
    std::vector<uint32_t> nodes;
    std::vector<int> boards;
    std::vector<std::array<uint8_t, 4>> perms;
    std::vector<std::vector<Card>> display_boards;
    std::vector<std::vector<Card>> solved_boards;
    std::vector<std::string> paths;
    std::vector<bool> step_is_deal;
    std::vector<int> step_action;
    std::vector<Card> step_deal_card;
    bool empty() const { return nodes.empty(); }
    size_t size() const { return nodes.size(); }
  };

  static Walk fail_walk(Walk& w) {
    w.nodes.clear();
    return std::move(w);
  }

  int64_t disp(double engine_chips) const {
    return (chip_unit_ == 1.0) ? int64_t(std::llround(engine_chips))
                               : int64_t(std::llround(engine_chips * chip_unit_));
  }

  int64_t mw_pot(uint32_t nid) const {
    int64_t p = engine_starting_pot_;
    for (int s = 0; s < num_seats_; ++s) p += nodes_[nid].commit[size_t(s)];
    return p;
  }

  int64_t mw_uncalled(uint32_t nid) const {
    const LeanNode& n = nodes_[nid];
    if (n.kind == NodeKind::kFold) return 0;
    int top = 0;
    for (int s = 1; s < num_seats_; ++s) {
      if (n.commit[size_t(s)] > n.commit[size_t(top)]) top = s;
    }
    int64_t reach = 0;
    for (int s = 0; s < num_seats_; ++s) {
      if (s == top) continue;
      const bool folded = ((n.folded >> s) & 1u) != 0;
      reach = std::max<int64_t>(reach, folded ? int64_t(n.commit[size_t(s)]) : engine_stacks_[size_t(s)]);
    }
    return std::max<int64_t>(0, int64_t(n.commit[size_t(top)]) - reach);
  }

  bool parse_spot_meta(api::Status& out) {
    json spot = json::parse(spot_json_);
    if (!spot.is_object()) {
      out = {api::Code::kFormat, "spot_json must be a JSON object", ""};
      return false;
    }
    if (spot.value("schema", "") == "gs.spotdoc/2" && spot.contains("spot") && spot["spot"].is_object()) {
      spot = spot["spot"];
    }
    if (!spot.contains("seats") || !spot["seats"].is_array()) {
      out = {api::Code::kFormat, "spot_json missing seats array", "/seats"};
      return false;
    }
    const auto& seats = spot["seats"];
    num_seats_ = int(seats.size());
    const int expected_seats = (game_ == LeanGame::kHuPostflop) ? 2 : 3;
    if (num_seats_ != expected_seats) {
      out = {api::Code::kFormat, "spot_json seat count mismatch", "/seats"};
      return false;
    }

    seat_ids_.resize(size_t(num_seats_));
    starting_stacks_.fill(0);
    blinds_and_antes_.fill(0);
    dead_antes_.fill(0);
    start_committed_.fill(0);
    engine_stacks_.fill(0);

    for (int s = 0; s < num_seats_; ++s) {
      const auto& se = seats[size_t(s)];
      seat_ids_[size_t(s)] = se.value("id", "S" + std::to_string(s));
      starting_stacks_[size_t(s)] = int64_t(std::llround(se.value("stack", 0.0)));
    }

    double chip_unit = 1.0;
    double game_bb = 1.0;
    if (spot.contains("game") && spot["game"].is_object()) {
      const auto& g = spot["game"];
      if (g.contains("chip_unit") && g["chip_unit"].is_number()) {
        chip_unit = g["chip_unit"].get<double>();
        if (!std::isfinite(chip_unit) || !(chip_unit > 0.0)) {
          out = {api::Code::kInvalidArgument, "game.chip_unit must be positive", "/game/chip_unit"};
          return false;
        }
        if (chip_unit < 1.0 - 1e-9) {
          out = {api::Code::kUnsupported, "fractional game.chip_unit < 1 is not supported in practice mode",
                 "/game/chip_unit"};
          return false;
        }
      }
      game_bb = g.value("bb", 1.0);
      if (g.contains("rake") && g["rake"].is_object()) {
        rake_ = spot::rake_rule(g["rake"].dump(), 1.0);
      }
    } else if (spot.contains("rake") && spot["rake"].is_object()) {
      rake_ = spot::rake_rule(spot["rake"].dump(), 1.0);
    }

    chip_unit_ = chip_unit;
    bb_ = std::max<int64_t>(1, int64_t(std::llround(game_bb)));

    std::string street_str = "flop";
    double start_pot_d = 0.0;
    if (spot.contains("start") && spot["start"].is_object()) {
      const auto& st = spot["start"];
      street_str = st.value("street", "flop");
      if (st.contains("pot") && st["pot"].is_number()) start_pot_d = st["pot"].get<double>();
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

    if (street_str == "flop") initial_street_ = 1;
    else if (street_str == "turn") initial_street_ = 2;
    else if (street_str == "river") initial_street_ = 3;
    else {
      out = {api::Code::kFormat, "postflop solution has non-postflop start.street: " + street_str, "/start/street"};
      return false;
    }

    const size_t expected_board_cards = size_t(initial_street_ + 2);
    if (initial_board_.size() != expected_board_cards) {
      out = {api::Code::kFormat, "start.board card count does not match start.street", "/start/board"};
      return false;
    }

    starting_pot_ = std::max<int64_t>(0, int64_t(std::llround(start_pot_d)));
    engine_starting_pot_ = std::max<int64_t>(0, int64_t(std::llround(start_pot_d / chip_unit_)));
    for (int s = 0; s < num_seats_; ++s) {
      engine_stacks_[size_t(s)] = std::max<int64_t>(0, int64_t(std::llround(double(starting_stacks_[size_t(s)]) / chip_unit_)));
    }

    // Place entire starting_pot_ in dead_antes_ (matches BackendSource Finding #1 in source.cpp).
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
    return true;
  }

  void load_hu_tree() {
    const solfile::SectionRef* ts = fi_.find("tree");
    if (!ts) throw solfile::FormatError("gs.sol: missing required section tree");
    const std::string bytes = solfile::read_section(fi_, *ts);
    if (const sjson::Value* tr = fi_.header.find("tree"); tr && tr->is_object()) {
      if (const sjson::Value* fp = tr->find("fingerprint"); fp && fp->is_string() &&
          fp->as_string() != solfile::fingerprint(bytes)) {
        throw solfile::FormatError("gs.sol: tree section does not match its fingerprint");
      }
    }
    const std::vector<solfile::TreeRecord> recs = solfile::parse_tree(bytes);
    if (recs.empty()) throw solfile::FormatError("gs.sol: empty tree section");
    if (const sjson::Value* tr = fi_.header.find("tree"); tr && tr->is_object()) {
      if (const sjson::Value* nc = tr->find("nodes"); nc && nc->is_number() && nc->as_int("tree.nodes") != int64_t(recs.size())) {
        throw solfile::FormatError("gs.sol: tree section node count does not match header");
      }
    }

    nodes_.resize(recs.size());
    size_t total_children = 0;
    for (size_t i = 0; i < recs.size(); ++i) {
      const solfile::TreeRecord& r = recs[i];
      if (r.kind > 3 || r.street < 1 || r.street > 3 || r.action > 7 || (r.flags & ~1u) != 0) {
        throw solfile::FormatError("gs.sol: bad tree record " + std::to_string(i));
      }
      LeanNode& n = nodes_[i];
      n.parent = (r.parent == 0xFFFFFFFFu) ? -1 : int32_t(r.parent);
      n.kind = NodeKind(r.kind);
      n.street = Street(r.street - 1);
      if (n.kind == NodeKind::kDecision || n.kind == NodeKind::kFold) {
        if (r.actor > 1) throw solfile::FormatError("gs.sol: bad tree actor " + std::to_string(i));
        n.player = r.actor;
      } else {
        n.player = 0;
      }
      if (n.kind == NodeKind::kChance && r.children != 1) {
        throw solfile::FormatError("gs.sol: chance node must have 1 child at " + std::to_string(i));
      }
      n.action = {ActionKind(r.action), r.amount};
      n.num_children = r.children;
      n.runout = (r.flags & 1u) != 0;
      n.folded = (n.kind == NodeKind::kFold) ? uint16_t(1u << n.player) : uint16_t(0);
      n.commit = {r.commit0, r.commit1, 0};
      n.pot = r.pot;
      n.first_child = uint32_t(total_children);
      total_children += r.children;
    }

    child_ids_.assign(total_children, 0xFFFFFFFFu);
    for (uint32_t i = 1; i < recs.size(); ++i) {
      const solfile::TreeRecord& r = recs[i];
      const uint32_t p = r.parent;
      if (p >= i) throw solfile::FormatError("gs.sol: tree parent out of order");
      const LeanNode& pn = nodes_[p];
      if (r.child_index >= pn.num_children) {
        throw solfile::FormatError("gs.sol: tree child_index out of range");
      }
      child_ids_[pn.first_child + r.child_index] = i;
    }
    for (uint32_t id : child_ids_) {
      if (id == 0xFFFFFFFFu) throw solfile::FormatError("gs.sol: incomplete tree children");
    }
    engine_starting_pot_ = nodes_[0].pot;
  }

  void load_mw_tree() {
    const solfile::SectionRef* ts = fi_.find("tree/mw");
    if (!ts) throw solfile::FormatError("gs.sol: missing required section tree/mw");
    const std::string bytes = solfile::read_section(fi_, *ts);
    if (const sjson::Value* tr = fi_.header.find("tree"); tr && tr->is_object()) {
      if (const sjson::Value* fp = tr->find("fingerprint"); fp && fp->is_string() &&
          fp->as_string() != solfile::fingerprint(bytes)) {
        throw solfile::FormatError("gs.sol: tree/mw section does not match its fingerprint");
      }
    }
    if (bytes.empty() || bytes.size() % kTreeMwRecordBytes != 0) {
      throw solfile::FormatError("gs.sol: bad tree/mw section size");
    }
    const size_t n_nodes = bytes.size() / kTreeMwRecordBytes;
    if (const sjson::Value* tr = fi_.header.find("tree"); tr && tr->is_object()) {
      if (const sjson::Value* nc = tr->find("nodes"); nc && nc->is_number() && nc->as_int("tree.nodes") != int64_t(n_nodes)) {
        throw solfile::FormatError("gs.sol: tree/mw node count does not match header");
      }
    }

    nodes_.resize(n_nodes);
    std::vector<std::vector<uint32_t>> temp_children(n_nodes);
    for (size_t i = 0; i < n_nodes; ++i) {
      const size_t o = i * kTreeMwRecordBytes;
      const uint32_t parent_u = get_le<uint32_t>(bytes, o);
      const uint8_t kind_u = get_le<uint8_t>(bytes, o + 4);
      const uint8_t street_u = get_le<uint8_t>(bytes, o + 5);
      const uint8_t player_u = get_le<uint8_t>(bytes, o + 6);
      const uint8_t act_u = get_le<uint8_t>(bytes, o + 7);
      const uint8_t nch = get_le<uint8_t>(bytes, o + 8);
      const uint8_t runout_u = get_le<uint8_t>(bytes, o + 9);
      const uint16_t folded_u = get_le<uint16_t>(bytes, o + 10);
      const int32_t amount = int32_t(get_le<uint32_t>(bytes, o + 12));
      const int32_t c0 = int32_t(get_le<uint32_t>(bytes, o + 16));
      const int32_t c1 = int32_t(get_le<uint32_t>(bytes, o + 20));
      const int32_t c2 = int32_t(get_le<uint32_t>(bytes, o + 24));

      if (kind_u > 3 || street_u < 1 || street_u > 3 || act_u > 7 ||
          (i == 0 && parent_u != 0xFFFFFFFFu) || (i > 0 && parent_u >= i)) {
        throw solfile::FormatError("gs.sol: bad tree/mw record " + std::to_string(i));
      }
      LeanNode& n = nodes_[i];
      n.parent = (parent_u == 0xFFFFFFFFu) ? -1 : int32_t(parent_u);
      n.kind = NodeKind(kind_u);
      n.street = Street(street_u - 1);
      if (n.kind == NodeKind::kDecision && player_u >= 3) {
        throw solfile::FormatError("gs.sol: bad tree/mw actor at " + std::to_string(i));
      }
      if (n.kind == NodeKind::kChance && nch != 1) {
        throw solfile::FormatError("gs.sol: tree/mw chance node must have 1 child at " + std::to_string(i));
      }
      n.player = player_u;
      n.action = {ActionKind(act_u), amount};
      n.num_children = nch;
      n.runout = (runout_u != 0);
      n.folded = folded_u;
      n.commit = {c0, c1, c2};
      n.pot = int32_t(engine_starting_pot_ + c0 + c1 + c2);
      if (n.parent >= 0) {
        temp_children[size_t(n.parent)].push_back(uint32_t(i));
      }
    }

    // Reconstruct canonical action order per parent (Fold < Check < Call < Bet/Raise/AllIn ascending amount).
    child_ids_.clear();
    child_ids_.reserve(n_nodes);
    for (size_t i = 0; i < n_nodes; ++i) {
      auto& ch = temp_children[i];
      if (ch.size() != size_t(nodes_[i].num_children)) {
        throw solfile::FormatError("gs.sol: tree/mw child count mismatch at node " + std::to_string(i));
      }
      std::sort(ch.begin(), ch.end(), [&](uint32_t a, uint32_t b) {
        const auto ka = mw_child_order_key(nodes_[a].action);
        const auto kb = mw_child_order_key(nodes_[b].action);
        return ka != kb ? ka < kb : a < b;
      });
      nodes_[i].first_child = uint32_t(child_ids_.size());
      for (uint32_t c : ch) child_ids_.push_back(c);
    }
  }

  void init_tree_derived() {
    for (int s = 0; s < 3; ++s) street_decisions_[size_t(s)].clear();
    for (uint32_t i = 0; i < nodes_.size(); ++i) {
      LeanNode& n = nodes_[i];
      if (n.parent < 0 || nodes_[size_t(n.parent)].kind == NodeKind::kChance) {
        n.street_base = n.commit;
      } else {
        n.street_base = nodes_[size_t(n.parent)].street_base;
      }
      if (n.kind == NodeKind::kDecision) {
        const int s = street_index(n.street);
        n.decision_ordinal = int32_t(street_decisions_[size_t(s)].size());
        street_decisions_[size_t(s)].push_back(i);
      }
    }
  }

  void load_hu_hands() {
    const solfile::SectionRef* hs = fi_.find("hands");
    if (!hs) throw solfile::FormatError("gs.sol: missing required section hands");
    const solfile::HandsData hd = solfile::parse_hands(solfile::read_section(fi_, *hs));
    const CardMask root_mask = mask_of(initial_board_);
    for (int p = 0; p < 2; ++p) {
      hands_[size_t(p)].resize(hd.combos[size_t(p)].size());
      weights_[size_t(p)] = hd.weights[size_t(p)];
      card_counts_[size_t(p)].fill(0);
      std::array<uint8_t, kNumCombos> seen{};
      for (size_t i = 0; i < hd.combos[size_t(p)].size(); ++i) {
        const uint16_t ci = hd.combos[size_t(p)][i];
        if (ci >= kNumCombos) throw solfile::FormatError("gs.sol: bad combo index in hands");
        if (seen[ci]++) throw solfile::FormatError("gs.sol: duplicate combo in hands");
        const Hole h = combo_hole(int(ci));
        if (overlaps(h.mask(), root_mask)) {
          throw solfile::FormatError("gs.sol: hand combo collides with initial board");
        }
        hands_[size_t(p)][i] = h;
        ++card_counts_[size_t(p)][h.c1];
        ++card_counts_[size_t(p)][h.c2];
      }
      hidx_[size_t(p)] = hand_index_map(hands_[size_t(p)]);
    }
  }

  void load_mw3_hands() {
    const solfile::SectionRef* hs = fi_.find("hands");
    if (!hs) throw solfile::FormatError("gs.sol: missing required section hands");
    const std::string b = solfile::read_section(fi_, *hs);
    const CardMask root_mask = mask_of(initial_board_);
    size_t off = 0;
    for (int p = 0; p < 3; ++p) {
      const uint32_t n = get_le<uint32_t>(b, off);
      off += 4;
      if (n == 0 || n > uint32_t(kNumCombos)) throw solfile::FormatError("gs.sol: bad mw3 hand count");
      hands_[size_t(p)].resize(n);
      weights_[size_t(p)].resize(n);
      card_counts_[size_t(p)].fill(0);
      std::array<uint8_t, kNumCombos> seen{};
      for (uint32_t i = 0; i < n; ++i, off += 2) {
        const uint16_t ci = get_le<uint16_t>(b, off);
        if (ci >= kNumCombos) throw solfile::FormatError("gs.sol: bad combo index in hands");
        if (seen[ci]++) throw solfile::FormatError("gs.sol: duplicate combo in mw3 hands");
        const Hole h = combo_hole(int(ci));
        if (overlaps(h.mask(), root_mask)) {
          throw solfile::FormatError("gs.sol: mw3 hand combo collides with initial board");
        }
        hands_[size_t(p)][i] = h;
        ++card_counts_[size_t(p)][h.c1];
        ++card_counts_[size_t(p)][h.c2];
      }
      for (uint32_t i = 0; i < n; ++i, off += 4) {
        weights_[size_t(p)][i] = get_le<float>(b, off);
      }
      hidx_[size_t(p)] = hand_index_map(hands_[size_t(p)]);
    }
    if (off != b.size()) throw solfile::FormatError("gs.sol: mw3 hands section size");
  }

  void init_nlhe_postflop3_ranges() {
    const json spot = json::parse(spot_json_);
    const auto& seats = spot["seats"];
    for (int p = 0; p < 3; ++p) {
      const auto& se = seats[size_t(p)];
      if (se.contains("range") && se["range"].is_string() && !se["range"].get<std::string>().empty()) {
        spot_ranges_[size_t(p)] = Range::parse(se["range"].get<std::string>());
      } else {
        spot_ranges_[size_t(p)] = Range::full();
      }
    }
  }

  void load_hu_boards() {
    const CardMask root_mask = mask_of(initial_board_);
    if (initial_street_ == 3) {
      boards_.num_boards = {0, 0, 1};
      boards_.board_masks[2] = {root_mask};
      return;
    }
    const solfile::SectionRef* bs = fi_.find("boards");
    if (!bs) throw solfile::FormatError("gs.sol: missing required section boards");
    const std::string b = solfile::read_section(fi_, *bs);
    if (const sjson::Value* bf = fi_.header["layout"].find("boards_fingerprint");
        bf && bf->is_string() && bf->as_string() != solfile::fingerprint(b)) {
      throw solfile::FormatError("gs.sol: boards section does not match its fingerprint");
    }

    size_t off = 0;
    const uint32_t nt = get_le<uint32_t>(b, off);
    off += 4;
    if (initial_street_ == 1) {
      constexpr uint64_t kHuTurnStride = 1;
      if (nt > uint32_t(kNumCards) || uint64_t(nt) * kHuTurnStride > b.size() - off) {
        throw solfile::FormatError("gs.sol: invalid turn board count in boards");
      }
      boards_.num_boards[0] = 1;
      boards_.board_masks[0] = {root_mask};
      boards_.num_boards[1] = int32_t(nt);
      boards_.turn_card.resize(nt);
      boards_.board_masks[1].resize(nt);
      for (uint32_t t = 0; t < nt; ++t, ++off) {
        const Card c = get_le<uint8_t>(b, off);
        if (c >= kNumCards || overlaps(root_mask, card_bit(c)) || boards_.turn_by_card[c] >= 0) {
          throw solfile::FormatError("gs.sol: invalid or colliding turn card in boards");
        }
        boards_.turn_card[t] = c;
        boards_.turn_by_card[c] = int32_t(t);
        boards_.board_masks[1][t] = root_mask | card_bit(c);
      }
    } else {
      if (nt != 0) throw solfile::FormatError("gs.sol: unexpected turn boards for turn-rooted HU solution");
      boards_.num_boards[0] = 0;
      boards_.num_boards[1] = 1;
      boards_.board_masks[1] = {root_mask};
    }

    const uint32_t nr = get_le<uint32_t>(b, off);
    off += 4;
    constexpr uint64_t kHuRiverStride = 5;
    if (nr > uint32_t(kNumCards * kNumCards) || uint64_t(nr) * kHuRiverStride > b.size() - off) {
      throw solfile::FormatError("gs.sol: invalid river board count in boards");
    }
    boards_.num_boards[2] = int32_t(nr);
    boards_.river_parent.resize(nr);
    boards_.river_card.resize(nr);
    boards_.board_masks[2].resize(nr);
    const size_t parent_slots = boards_.board_masks[1].size();
    boards_.river_by_parent_card.assign(parent_slots * size_t(kNumCards), -1);
    for (uint32_t r = 0; r < nr; ++r) {
      const uint32_t parent = get_le<uint32_t>(b, off);
      const Card c = get_le<uint8_t>(b, off + 4);
      off += 5;
      if (c >= kNumCards || parent >= parent_slots || overlaps(boards_.board_masks[1][parent], card_bit(c)) ||
          boards_.river_by_parent_card[size_t(parent) * size_t(kNumCards) + size_t(c)] >= 0) {
        throw solfile::FormatError("gs.sol: invalid or colliding river entry in boards");
      }
      boards_.river_parent[r] = parent;
      boards_.river_card[r] = c;
      boards_.river_by_parent_card[size_t(parent) * size_t(kNumCards) + size_t(c)] = int32_t(r);
      boards_.board_masks[2][r] = boards_.board_masks[1][parent] | card_bit(c);
    }
    if (off != b.size()) throw solfile::FormatError("gs.sol: boards section size");
  }

  void load_mw3_boards() {
    const CardMask root_mask = mask_of(initial_board_);
    if (initial_street_ == 3) {
      boards_.num_boards = {0, 0, 1};
      boards_.board_masks[2] = {root_mask};
      return;
    }
    const solfile::SectionRef* bs = fi_.find("boards");
    if (!bs) throw solfile::FormatError("gs.sol: missing required section boards");
    const std::string b = solfile::read_section(fi_, *bs);

    size_t off = 0;
    const uint32_t nt = get_le<uint32_t>(b, off);
    off += 4;
    constexpr uint64_t kMw3TurnStride = 4;
    if (initial_street_ == 1) {
      if (nt > uint32_t(kNumCards) || uint64_t(nt) * kMw3TurnStride > b.size() - off) {
        throw solfile::FormatError("gs.sol: invalid turn board count in mw3 boards");
      }
      boards_.num_boards[0] = 1;
      boards_.board_masks[0] = {root_mask};
      boards_.num_boards[1] = int32_t(nt);
      boards_.turn_card.resize(nt);
      boards_.board_masks[1].resize(nt);
      for (uint32_t t = 0; t < nt; ++t, off += 4) {
        CardMask m = 0;
        for (int k = 0; k < 4; ++k) {
          const Card c = get_le<uint8_t>(b, off + size_t(k));
          if (c >= kNumCards || overlaps(m, card_bit(c))) {
            throw solfile::FormatError("gs.sol: invalid or duplicate turn card in mw3 boards");
          }
          m |= card_bit(c);
        }
        const Card tc = get_le<uint8_t>(b, off + 3);
        if (overlaps(root_mask, card_bit(tc)) || boards_.turn_by_card[tc] >= 0) {
          throw solfile::FormatError("gs.sol: turn card collides with initial board in mw3 boards");
        }
        boards_.turn_card[t] = tc;
        boards_.turn_by_card[tc] = int32_t(t);
        boards_.board_masks[1][t] = m;
      }
    } else {
      // Turn root: nt == 1 (the root turn board).
      if (nt != 1 || kMw3TurnStride > b.size() - off) {
        throw solfile::FormatError("gs.sol: expected 1 turn board for turn-rooted mw3 solution");
      }
      CardMask m = 0;
      for (int k = 0; k < 4; ++k) {
        const Card c = get_le<uint8_t>(b, off + size_t(k));
        if (c >= kNumCards || overlaps(m, card_bit(c))) {
          throw solfile::FormatError("gs.sol: invalid root turn board in mw3 boards");
        }
        m |= card_bit(c);
      }
      off += 4;
      boards_.num_boards[0] = 0;
      boards_.num_boards[1] = 1;
      boards_.board_masks[1] = {root_mask};
    }

    const uint32_t nr = get_le<uint32_t>(b, off);
    off += 4;
    constexpr uint64_t kMw3RiverStride = 5;
    if (nr > uint32_t(kNumCards * kNumCards) || uint64_t(nr) * kMw3RiverStride > b.size() - off) {
      throw solfile::FormatError("gs.sol: invalid river board count in mw3 boards");
    }
    boards_.num_boards[2] = int32_t(nr);
    boards_.river_parent.resize(nr);
    boards_.river_card.resize(nr);
    boards_.board_masks[2].resize(nr);
    const size_t parent_slots = boards_.board_masks[1].size();
    boards_.river_by_parent_card.assign(parent_slots * size_t(kNumCards), -1);
    for (uint32_t r = 0; r < nr; ++r, off += 5) {
      CardMask m = 0;
      for (int k = 0; k < 5; ++k) {
        const Card c = get_le<uint8_t>(b, off + size_t(k));
        if (c >= kNumCards || overlaps(m, card_bit(c))) {
          throw solfile::FormatError("gs.sol: invalid or duplicate river card in mw3 boards");
        }
        m |= card_bit(c);
      }
      const Card tc = get_le<uint8_t>(b, off + 3);
      const Card rc = get_le<uint8_t>(b, off + 4);
      uint32_t parent = 0;
      if (initial_street_ == 1) {
        const int32_t ti = boards_.turn_by_card[tc];
        if (ti < 0) throw solfile::FormatError("gs.sol: mw3 river board references unknown turn card");
        parent = uint32_t(ti);
      }
      if (parent >= parent_slots || overlaps(boards_.board_masks[1][parent], card_bit(rc)) ||
          boards_.river_by_parent_card[size_t(parent) * size_t(kNumCards) + size_t(rc)] >= 0) {
        throw solfile::FormatError("gs.sol: river card collides with parent board in mw3 boards");
      }
      boards_.river_parent[r] = parent;
      boards_.river_card[r] = rc;
      boards_.river_by_parent_card[size_t(parent) * size_t(kNumCards) + size_t(rc)] = int32_t(r);
      boards_.board_masks[2][r] = m;
    }
    if (off != b.size()) throw solfile::FormatError("gs.sol: mw3 boards section size");
  }

  ChunkIndex parse_chunk_index(std::ifstream& f, const solfile::SectionRef& s, uint8_t section_id,
                               uint64_t expected_records, bool allow_kind_1_or_2, uint8_t required_kind) {
    if (s.codec != "chunked") throw solfile::FormatError("gs.sol: " + s.name + " must be chunked");
    if (s.length < kChunkHeadBytes) throw solfile::FormatError("gs.sol: " + s.name + " too short");
    std::string head(kChunkHeadBytes, '\0');
    read_file_at(f, fi_.data_start + s.offset, head.data(), kChunkHeadBytes, fi_.path);

    const uint8_t kind = get_le<uint8_t>(head, 0);
    const uint8_t flags = get_le<uint8_t>(head, 1);
    if ((flags & ~solfile::kChunkFlagCrc32) != 0) {
      throw solfile::FormatError("gs.sol: unknown chunk flags in " + s.name);
    }
    if (allow_kind_1_or_2) {
      if (kind != 1 && kind != 2) throw solfile::FormatError("gs.sol: bad strategy kind in " + s.name);
    } else {
      if (kind != required_kind) throw solfile::FormatError("gs.sol: unexpected record kind in " + s.name);
    }
    const uint32_t records = get_le<uint32_t>(head, 4);
    const uint32_t nchunks = get_le<uint32_t>(head, 8);
    if (records != expected_records) {
      throw solfile::FormatError("gs.sol: " + s.name + " record count mismatch");
    }
    if (uint64_t(nchunks) * kChunkEntryBytes > s.length - kChunkHeadBytes) {
      throw solfile::FormatError("gs.sol: chunk table outside " + s.name);
    }

    ChunkIndex idx;
    idx.present = true;
    idx.section_id = section_id;
    idx.kind = kind;
    idx.sec_offset = s.offset;
    idx.sec_length = s.length;
    idx.record_count = records;
    idx.chunks.resize(nchunks);

    if (nchunks > 0) {
      const uint64_t min_chunk_off = kChunkHeadBytes + uint64_t(nchunks) * kChunkEntryBytes;
      std::string table(size_t(nchunks) * kChunkEntryBytes, '\0');
      read_file_at(f, fi_.data_start + s.offset + kChunkHeadBytes, table.data(), table.size(), fi_.path);
      uint32_t prev_first = 0;
      for (uint32_t c = 0; c < nchunks; ++c) {
        const size_t e = size_t(c) * kChunkEntryBytes;
        ChunkEntry& ce = idx.chunks[c];
        ce.off = get_le<uint64_t>(table, e);
        ce.stored_len = get_le<uint64_t>(table, e + 8);
        ce.raw_len = get_le<uint64_t>(table, e + 16);
        ce.first_record = get_le<uint32_t>(table, e + 24);
        ce.codec = get_le<uint8_t>(table, e + 28);
        if (ce.off < min_chunk_off || ce.off > s.length || ce.stored_len > s.length - ce.off ||
            ce.raw_len > solfile::kMaxChunkRaw || ce.codec > 1 || (ce.codec == 0 && ce.stored_len != ce.raw_len)) {
          throw solfile::FormatError("gs.sol: bad chunk entry in " + s.name);
        }
        if ((c == 0 && ce.first_record != 0) || (c > 0 && ce.first_record <= prev_first) ||
            (records > 0 && ce.first_record >= records)) {
          throw solfile::FormatError("gs.sol: bad chunk first_record in " + s.name);
        }
        prev_first = ce.first_record;
      }
    }
    return idx;
  }

  void load_chunk_indices(std::ifstream& f) {
    static constexpr const char* kStreets[3] = {"flop", "turn", "river"};
    for (int s = 0; s < 3; ++s) {
      const std::string sname = (game_ == LeanGame::kNlhePostflop3)
                                    ? (std::string("strategy/") + kStreets[s] + "/buckets")
                                    : (std::string("strategy/") + kStreets[s]);
      const solfile::SectionRef* sec = fi_.find(sname);
      const size_t n_dec = street_decisions_[size_t(s)].size();
      if (n_dec == 0) {
        if (game_ == LeanGame::kNlhePostflop3 && sec) {
          strat_sec_[size_t(s)] = parse_chunk_index(f, *sec, uint8_t(s), 0, false, kChunkKindF32Strategy);
        }
        continue;
      }
      if (!sec) throw solfile::FormatError("gs.sol: missing required section " + sname);
      const uint64_t nb = uint64_t(boards_.num_boards[size_t(s)]);
      const uint64_t expected = uint64_t(n_dec) * nb;
      if (game_ == LeanGame::kHuPostflop || game_ == LeanGame::kMw3Postflop) {
        strat_sec_[size_t(s)] = parse_chunk_index(f, *sec, uint8_t(s), expected, false, expected_strat_kind_);
      } else {
        strat_sec_[size_t(s)] = parse_chunk_index(f, *sec, uint8_t(s), expected, false, kChunkKindF32Strategy);
      }
    }

    if (game_ == LeanGame::kHuPostflop) {
      for (int s = 0; s < 2; ++s) {
        const std::string vname = std::string("values/") + kStreets[s];
        const solfile::SectionRef* vsec = fi_.find(vname);
        if (!vsec) continue;
        const size_t n_dec = street_decisions_[size_t(s)].size();
        const uint64_t expected = uint64_t(n_dec) * uint64_t(boards_.num_boards[size_t(s)]);
        values_sec_[size_t(s)] = parse_chunk_index(f, *vsec, uint8_t(3 + s), expected, false, solfile::kChunkKindValues);
      }
    }
  }

  // ---- Chance outcomes (memoized per solved board) ----
  const ChanceOutcomes& outcomes_for(const std::vector<Card>& solved_board) const {
    std::lock_guard<std::mutex> lk(iso_mu_);
    auto& slot = iso_memo_[solved_board];
    if (!slot) {
      if (game_ == LeanGame::kHuPostflop) {
        const std::array<std::vector<Hole>, 2> h2{hands_[0], hands_[1]};
        const std::array<std::vector<float>, 2> w2{weights_[0], weights_[1]};
        slot = std::make_unique<ChanceOutcomes>(
            next_card_outcomes(solved_board, h2, w2, iso_, int(initial_board_.size())));
      } else {
        slot = std::make_unique<ChanceOutcomes>(
            mw3::next_card_outcomes_3p(solved_board, hands_, weights_, iso_, int(initial_board_.size())));
      }
    }
    return *slot;
  }

  // ---- Lightweight tree walk with suit isomorphism ----
  Walk walk(const std::string& path, api::Status& err) const {
    Walk w;
    err = {};
    w.nodes.push_back(0);
    w.boards.push_back(0);
    w.perms.push_back(kIdentitySuits);
    w.display_boards.push_back(initial_board_);
    w.solved_boards.push_back(initial_board_);
    w.paths.push_back("-");
    if (path.empty() || path == "-") return w;

    std::vector<std::string> steps;
    for (size_t pos = 0;;) {
      const size_t end = path.find('/', pos);
      steps.push_back(path.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
      if (end == std::string::npos) break;
      pos = end + 1;
    }

    for (const std::string& tok : steps) {
      if (tok.empty()) {
        err = {api::Code::kInvalidArgument, "empty path step", tok};
        return fail_walk(w);
      }
      const uint32_t cur = w.nodes.back();
      const LeanNode& n = nodes_[cur];

      if (tok[0] == 'D' && tok.find(':') == std::string::npos) {
        const auto cards = parse_cards(std::string_view(tok).substr(1));
        if (!cards || cards->empty()) {
          err = {api::Code::kInvalidArgument, "malformed card step", tok};
          return fail_walk(w);
        }
        if (n.kind != NodeKind::kChance) {
          err = {api::Code::kNotFound, "no chance node here", tok};
          return fail_walk(w);
        }
        if (cards->size() != 1) {
          err = {api::Code::kNotFound, "one card per chance node", tok};
          return fail_walk(w);
        }
        const Card disp_card = (*cards)[0];
        const auto& db = w.display_boards.back();
        if (std::find(db.begin(), db.end(), disp_card) != db.end()) {
          err = {api::Code::kNotFound, "card " + card_string(disp_card) + " is already dealt", tok};
          return fail_walk(w);
        }
        const uint32_t child_node = child_ids_[n.first_child];
        int next_b = 0;
        std::array<uint8_t, 4> next_perm = w.perms.back();
        Card rep_card = disp_card;

        if (game_ != LeanGame::kNlhePostflop3) {
          const auto& perm = w.perms.back();
          const Card mc = permute_suit(disp_card, perm);
          const ChanceOutcomes& co = outcomes_for(w.solved_boards.back());
          rep_card = kNoCard;
          for (Card x : co.dealt) {
            if (x == mc) {
              rep_card = mc;
              break;
            }
          }
          if (rep_card == kNoCard) {
            for (const IsoChild& ic : co.iso) {
              if (ic.card == mc) {
                rep_card = co.dealt[ic.rep];
                const auto sw = suit_swap_of_pair(ic.perm_id);
                for (int s = 0; s < 4; ++s) next_perm[size_t(s)] = sw[perm[size_t(s)]];
                break;
              }
            }
          }
          if (rep_card == kNoCard) {
            err = {api::Code::kNotFound, "card cannot be dealt here", tok};
            return fail_walk(w);
          }

          if (n.street == Street::kFlop) {
            next_b = boards_.turn_by_card[rep_card];
          } else if (n.street == Street::kTurn) {
            const int cur_b = w.boards.back();
            next_b = boards_.river_by_parent_card[size_t(cur_b) * size_t(kNumCards) + size_t(rep_card)];
          } else {
            next_b = -1;
          }
          if (next_b < 0) {
            err = {api::Code::kNotFound, "board instance not found for dealt card", tok};
            return fail_walk(w);
          }
        }

        auto d2 = db;
        d2.push_back(disp_card);
        auto s2 = w.solved_boards.back();
        s2.push_back(rep_card);
        w.nodes.push_back(child_node);
        w.boards.push_back(next_b);
        w.perms.push_back(next_perm);
        w.display_boards.push_back(std::move(d2));
        w.solved_boards.push_back(std::move(s2));
        w.paths.push_back(append_step(w.paths.back(), "D" + card_string(disp_card)));
        w.step_is_deal.push_back(true);
        w.step_action.push_back(-1);
        w.step_deal_card.push_back(disp_card);
        continue;
      }

      std::string_view act = tok;
      std::string_view seat;
      if (const size_t colon = tok.find(':'); colon != std::string::npos) {
        seat = std::string_view(tok).substr(0, colon);
        act = std::string_view(tok).substr(colon + 1);
        if (!valid_seat_id(seat)) {
          err = {api::Code::kInvalidArgument, "malformed seat id", tok};
          return fail_walk(w);
        }
      }
      if (!valid_act(act)) {
        err = {api::Code::kInvalidArgument, "malformed action", tok};
        return fail_walk(w);
      }
      if (n.kind != NodeKind::kDecision) {
        err = {api::Code::kNotFound,
               n.kind == NodeKind::kChance ? "expected a dealt card" : "path continues past a terminal node", tok};
        return fail_walk(w);
      }
      if (!seat.empty() && seat != seat_ids_[size_t(n.player)]) {
        err = {api::Code::kInvalidArgument, "seat does not match actor", tok};
        return fail_walk(w);
      }

      int found = -1;
      for (int a = 0; a < int(n.num_children); ++a) {
        const uint32_t ch = child_ids_[n.first_child + uint32_t(a)];
        if (to_string(nodes_[ch].action) == act) {
          found = a;
          break;
        }
      }
      if (found < 0) {
        err = {api::Code::kNotFound, "no such action here", tok};
        return fail_walk(w);
      }

      const uint32_t ch = child_ids_[n.first_child + uint32_t(found)];
      w.nodes.push_back(ch);
      w.boards.push_back(w.boards.back());
      w.perms.push_back(w.perms.back());
      w.display_boards.push_back(w.display_boards.back());
      w.solved_boards.push_back(w.solved_boards.back());
      w.paths.push_back(append_step(w.paths.back(), std::string(act)));
      w.step_is_deal.push_back(false);
      w.step_action.push_back(found);
      w.step_deal_card.push_back(kNoCard);
    }

    return w;
  }

  api::Action make_action(uint32_t nid, int a) const {
    const LeanNode& n = nodes_[nid];
    const uint32_t ch = child_ids_[n.first_child + uint32_t(a)];
    const LeanNode& c = nodes_[ch];
    const int actor = int(n.player);
    const int64_t sc_actor = int64_t(n.commit[size_t(actor)]) - int64_t(n.street_base[size_t(actor)]);
    int64_t sc_opp = 0;
    for (int s = 0; s < num_seats_; ++s) {
      if (s != actor) {
        sc_opp = std::max<int64_t>(sc_opp, int64_t(n.commit[size_t(s)]) - int64_t(n.street_base[size_t(s)]));
      }
    }
    const int64_t pot = (game_ == LeanGame::kHuPostflop) ? int64_t(n.pot) : mw_pot(nid);
    const int64_t to_call = sc_opp - sc_actor;

    api::Action x;
    x.seat = actor;
    x.total_commit = disp(double(c.commit[size_t(actor)]));
    x.token = to_string(c.action);
    switch (c.action.kind) {
      case ActionKind::kFold:
        x.kind = api::ActionKind::kFold;
        x.street_to = disp(double(sc_actor));
        if (game_ == LeanGame::kHuPostflop) x.pio_token = "f";
        x.label = "Fold";
        break;
      case ActionKind::kCheck:
        x.kind = api::ActionKind::kCheck;
        x.street_to = disp(double(sc_actor));
        if (game_ == LeanGame::kHuPostflop) x.pio_token = "c";
        x.label = "Check";
        break;
      case ActionKind::kCall:
        x.kind = api::ActionKind::kCall;
        x.street_to = (game_ == LeanGame::kHuPostflop)
                          ? disp(double(sc_opp))
                          : disp(double(c.commit[size_t(actor)] - n.street_base[size_t(actor)]));
        if (game_ == LeanGame::kHuPostflop) x.pio_token = "c";
        x.label = "Call";
        break;
      default: {
        x.kind = (c.action.kind == ActionKind::kBet)     ? api::ActionKind::kBet
                 : (c.action.kind == ActionKind::kRaise) ? api::ActionKind::kRaise
                                                         : api::ActionKind::kAllIn;
        x.street_to = disp(double(c.action.amount));
        if (game_ == LeanGame::kHuPostflop) x.pio_token = "b" + std::to_string(c.commit[size_t(actor)]);
        if (to_call > 0) x.pot_fraction = double(c.action.amount) / double(pot + to_call);
        else x.pot_fraction = (pot > 0) ? (double(c.action.amount - sc_actor) / double(pot)) : 0.0;
        x.label = (x.kind == api::ActionKind::kBet     ? "Bet "
                   : x.kind == api::ActionKind::kRaise ? "Raise to "
                                                       : "All-in ") +
                  std::to_string(x.street_to);
        break;
      }
    }
    x.bucket = nav::size_bucket(x.kind, x.pot_fraction);
    return x;
  }

  // ---- Bounded LRU Chunk Cache ----
  std::shared_ptr<const std::string> fetch_chunk(const ChunkIndex& idx, uint32_t chunk_idx, api::Status& err) const {
    const uint64_t key = (uint64_t(idx.section_id) << 32) | uint64_t(chunk_idx);
    {
      std::lock_guard<std::mutex> lk(cache_mu_);
      if (auto it = lru_map_.find(key); it != lru_map_.end()) {
        lru_list_.splice(lru_list_.begin(), lru_list_, it->second);
        return it->second->second;
      }
    }

    const ChunkEntry& ce = idx.chunks[size_t(chunk_idx)];
    std::string stored(size_t(ce.stored_len), '\0');
    try {
      if (ce.stored_len > 0) {
        std::ifstream f(fi_.path, std::ios::binary);
        if (!f) {
          err = {api::Code::kIo, "cannot open " + fi_.path, fi_.path};
          return nullptr;
        }
        read_file_at(f, fi_.data_start + idx.sec_offset + ce.off, stored.data(), ce.stored_len, fi_.path);
      }
    } catch (const solfile::FormatError& e) {
      err = {api::Code::kFormat, e.what(), fi_.path};
      return nullptr;
    } catch (const std::exception& e) {
      err = {api::Code::kIo, e.what(), fi_.path};
      return nullptr;
    }

    auto raw = std::make_shared<std::string>();
    if (ce.codec == 1) {
      const unsigned long long fcs = ZSTD_getFrameContentSize(stored.data(), stored.size());
      if (fcs == ZSTD_CONTENTSIZE_ERROR || (fcs != ZSTD_CONTENTSIZE_UNKNOWN && fcs != ce.raw_len)) {
        err = {api::Code::kFormat, "gs.sol: bad zstd frame in chunk", fi_.path};
        return nullptr;
      }
      raw->resize(size_t(ce.raw_len));
      const size_t n = ZSTD_decompress(raw->data(), raw->size(), stored.data(), stored.size());
      if (ZSTD_isError(n) || n != ce.raw_len) {
        err = {api::Code::kFormat, "gs.sol: zstd chunk decompression failed", fi_.path};
        return nullptr;
      }
    } else {
      *raw = std::move(stored);
    }

    {
      std::lock_guard<std::mutex> lk(cache_mu_);
      if (auto it = lru_map_.find(key); it != lru_map_.end()) {
        lru_list_.splice(lru_list_.begin(), lru_list_, it->second);
        return it->second->second;
      }
      while (lru_list_.size() >= max_cached_chunks_) {
        const uint64_t evict_key = lru_list_.back().first;
        lru_map_.erase(evict_key);
        lru_list_.pop_back();
      }
      lru_list_.emplace_front(key, raw);
      lru_map_[key] = lru_list_.begin();
    }
    return raw;
  }

  // O(1) present hand count for hu_postflop on (seat, street, board_idx).
  size_t hu_present_count(int seat, int sidx, int board_idx) const {
    const size_t nh = hands_[size_t(seat)].size();
    if (sidx + 1 == initial_street_) return nh;
    if (initial_street_ == 1 && sidx == 1) {
      const Card t = boards_.turn_card[size_t(board_idx)];
      return nh - size_t(card_counts_[size_t(seat)][t]);
    }
    if (initial_street_ == 2 && sidx == 2) {
      const Card r = boards_.river_card[size_t(board_idx)];
      return nh - size_t(card_counts_[size_t(seat)][r]);
    }
    // Flop-rooted river: 2 extra cards (turn t, river r).
    const uint32_t parent_t = boards_.river_parent[size_t(board_idx)];
    const Card t = boards_.turn_card[parent_t];
    const Card r = boards_.river_card[size_t(board_idx)];
    const size_t both = (hidx_[size_t(seat)][size_t(combo_index(t, r))] >= 0) ? 1u : 0u;
    return nh - size_t(card_counts_[size_t(seat)][t]) - size_t(card_counts_[size_t(seat)][r]) + both;
  }

  size_t strategy_record_bytes(int sidx, uint64_t rec_idx) const {
    const uint64_t nb = uint64_t(boards_.num_boards[size_t(sidx)]);
    const uint32_t nid = street_decisions_[size_t(sidx)][size_t(rec_idx / nb)];
    const int b = int(rec_idx % nb);
    const LeanNode& n = nodes_[nid];
    const size_t k = size_t(n.num_children);
    if (k == 0) return 0;
    if (game_ == LeanGame::kHuPostflop) {
      const size_t qbytes = (strat_sec_[size_t(sidx)].kind == 1) ? 2u : 1u;
      return hu_present_count(int(n.player), sidx, b) * (k - 1) * qbytes;
    }
    if (game_ == LeanGame::kMw3Postflop) {
      const size_t qbytes = (strat_sec_[size_t(sidx)].kind == 1) ? sizeof(uint16_t) : sizeof(uint8_t);
      return hands_[size_t(n.player)].size() * k * qbytes;
    }
    return size_t(abs_buckets_[size_t(sidx)]) * (k - 1) * sizeof(float);
  }

  bool locate_strategy_record(uint32_t nid, int board_idx, RecordSlice& out, api::Status& err) const {
    const LeanNode& n = nodes_[nid];
    const int sidx = street_index(n.street);
    const ChunkIndex& idx = strat_sec_[size_t(sidx)];
    if (!idx.present || n.decision_ordinal < 0) {
      err = {api::Code::kFormat, "strategy section missing for decision node", ""};
      return false;
    }
    const uint64_t nb = uint64_t(boards_.num_boards[size_t(sidx)]);
    const uint64_t rec_idx = uint64_t(n.decision_ordinal) * nb + uint64_t(board_idx);
    if (rec_idx >= idx.record_count) {
      err = {api::Code::kFormat, "strategy record index out of range", ""};
      return false;
    }

    const size_t need = strategy_record_bytes(sidx, rec_idx);
    out.kind = idx.kind;
    out.len = need;
    if (need == 0) {
      out.chunk.reset();
      out.ptr = nullptr;
      return true;
    }
    if (idx.chunks.empty()) {
      err = {api::Code::kFormat, "strategy section has no chunks for non-empty record", ""};
      return false;
    }

    auto it = std::upper_bound(idx.chunks.begin(), idx.chunks.end(), rec_idx,
                               [](uint64_t r, const ChunkEntry& e) { return r < uint64_t(e.first_record); });
    if (it == idx.chunks.begin()) {
      err = {api::Code::kFormat, "strategy record precedes first chunk", ""};
      return false;
    }
    --it;
    const uint32_t cidx = uint32_t(it - idx.chunks.begin());
    out.chunk = fetch_chunk(idx, cidx, err);
    if (!out.chunk) return false;

    size_t pos = 0;
    for (uint64_t r = it->first_record; r < rec_idx; ++r) {
      pos += strategy_record_bytes(sidx, r);
    }
    if (pos > out.chunk->size() || need > out.chunk->size() - pos) {
      err = {api::Code::kFormat, "strategy record out of chunk bounds", ""};
      return false;
    }
    out.ptr = out.chunk->data() + pos;
    return true;
  }

  bool locate_values_record(uint32_t nid, int board_idx, RecordSlice& out, api::Status& err) const {
    const LeanNode& n = nodes_[nid];
    if (n.street == Street::kRiver || n.decision_ordinal < 0) return false;
    const int sidx = street_index(n.street);
    const ChunkIndex& idx = values_sec_[size_t(sidx)];
    if (!idx.present || idx.chunks.empty()) return false;

    const uint64_t nb = uint64_t(boards_.num_boards[size_t(sidx)]);
    const uint64_t rec_idx = uint64_t(n.decision_ordinal) * nb + uint64_t(board_idx);
    if (rec_idx >= idx.record_count) return false;

    const size_t rec_bytes = 8 + (hands_[0].size() + hands_[1].size()) * 4;
    auto it = std::upper_bound(idx.chunks.begin(), idx.chunks.end(), rec_idx,
                               [](uint64_t r, const ChunkEntry& e) { return r < uint64_t(e.first_record); });
    if (it == idx.chunks.begin()) return false;
    --it;
    const uint32_t cidx = uint32_t(it - idx.chunks.begin());
    out.chunk = fetch_chunk(idx, cidx, err);
    if (!out.chunk) return false;

    const size_t pos = size_t(rec_idx - uint64_t(it->first_record)) * rec_bytes;
    if (pos > out.chunk->size() || rec_bytes > out.chunk->size() - pos) return false;
    out.ptr = out.chunk->data() + pos;
    out.len = rec_bytes;
    out.kind = idx.kind;
    return true;
  }

  bool decode_hu_hand_from_slice(const RecordSlice& rec, int k, int32_t packed_idx, std::vector<float>& probs,
                                 api::Status& err) const {
    probs.assign(size_t(k), 0.0f);
    if (k <= 1) {
      if (k == 1) probs[0] = 1.0f;
      return true;
    }
    if (packed_idx < 0 || !rec.ptr) {
      err = {api::Code::kFormat, "HU strategy slice truncated or invalid hand index", ""};
      return false;
    }
    const size_t qbytes = (rec.kind == 1) ? 2u : 1u;
    const uint32_t units = (rec.kind == 1) ? 65535u : 255u;
    const size_t entry_bytes = size_t(k - 1) * qbytes;
    const size_t off = size_t(packed_idx) * entry_bytes;
    if (off > rec.len || entry_bytes > rec.len - off) {
      err = {api::Code::kFormat, "HU strategy entry outside record bounds", ""};
      return false;
    }
    const char* p = rec.ptr + off;
    uint32_t sum = 0;
    for (int a = 0; a + 1 < k; ++a) {
      uint32_t v = 0;
      if (qbytes == 2) {
        uint16_t x = 0;
        std::memcpy(&x, p, 2);
        v = x;
      } else {
        v = uint8_t(*p);
      }
      p += qbytes;
      sum += v;
      probs[size_t(a)] = float(double(v) / double(units));
    }
    if (sum > units) {
      err = {api::Code::kFormat, "HU strategy record sums above 1", ""};
      return false;
    }
    probs[size_t(k - 1)] = float(double(units - sum) / double(units));
    return true;
  }

  bool decode_mw3_hand_from_slice(const RecordSlice& rec, int k, int hi, std::vector<float>& probs,
                                  api::Status& err) const {
    probs.assign(size_t(k), 0.0f);
    if (k <= 0) return true;
    if (hi < 0 || !rec.ptr) {
      err = {api::Code::kFormat, "MW3 strategy slice truncated or invalid hand index", ""};
      return false;
    }
    const bool is_u8 = (rec.kind == 2);
    const size_t qbytes = is_u8 ? sizeof(uint8_t) : sizeof(uint16_t);
    const uint32_t units = is_u8 ? 255u : 65535u;
    const size_t entry_bytes = size_t(k) * qbytes;
    const size_t off = size_t(hi) * entry_bytes;
    if (off > rec.len || entry_bytes > rec.len - off) {
      err = {api::Code::kFormat, "MW3 strategy entry outside record bounds", ""};
      return false;
    }
    const char* p = rec.ptr + off;
    uint32_t sum = 0;
    if (is_u8) {
      for (int a = 0; a < k; ++a, ++p) {
        const uint8_t x = static_cast<uint8_t>(*p);
        sum += x;
        probs[size_t(a)] = float(double(x) / 255.0);
      }
    } else {
      for (int a = 0; a < k; ++a, p += 2) {
        uint16_t x = 0;
        std::memcpy(&x, p, 2);
        sum += x;
        probs[size_t(a)] = float(double(x) / 65535.0);
      }
    }
    if (sum != units) {
      err = {api::Code::kFormat, "MW3 strategy record sum mismatch", ""};
      return false;
    }
    return true;
  }

  bool decode_nlhe3_probs(uint32_t nid, uint16_t bucket, std::vector<float>& probs, api::Status& err) const {
    const LeanNode& n = nodes_[nid];
    const int k = int(n.num_children);
    probs.assign(size_t(k), 0.0f);
    if (k <= 1) {
      if (k == 1) probs[0] = 1.0f;
      return true;
    }
    RecordSlice rec;
    if (!locate_strategy_record(nid, 0, rec, err)) return false;
    const size_t entry_bytes = size_t(k - 1) * sizeof(float);
    const size_t off = size_t(bucket) * entry_bytes;
    if (off > rec.len || entry_bytes > rec.len - off) {
      err = {api::Code::kFormat, "bucket offset outside strategy record", ""};
      return false;
    }
    const char* p = rec.ptr + off;
    double sum = 0.0;
    std::vector<double> d(size_t(k), 0.0);
    for (int a = 0; a + 1 < k; ++a, p += 4) {
      float v = 0.0f;
      std::memcpy(&v, p, 4);
      if (!std::isfinite(v) || v < 0.0f || v > 1.0001f) {
        err = {api::Code::kFormat, "non-finite or out-of-range f32 probability in strategy record", ""};
        return false;
      }
      d[size_t(a)] = double(v);
      sum += d[size_t(a)];
    }
    d[size_t(k - 1)] = std::max(0.0, 1.0 - sum);
    const double t = sum + d[size_t(k - 1)];
    for (int a = 0; a < k; ++a) {
      probs[size_t(a)] = (t > 0.0) ? float(d[size_t(a)] / t) : (1.0f / float(k));
    }
    return true;
  }

  bool decode_combo_probs_at(uint32_t nid, int board_idx, const std::array<uint8_t, 4>& perm,
                             const std::vector<Card>& display_board, uint16_t combo,
                             std::vector<float>& probs, api::Status& err) const {
    const LeanNode& n = nodes_[nid];
    const int k = int(n.num_children);
    const int actor = int(n.player);
    if (game_ == LeanGame::kNlhePostflop3) {
      const int slot = street_index(n.street);
      const uint16_t bk = bk_->bucket(slot, combo_hole(int(combo)), display_board.data());
      return decode_nlhe3_probs(nid, bk, probs, err);
    }

    const int hi = hidx_[size_t(actor)][size_t(solved_combo_idx(int(combo), perm))];
    if (hi < 0) {
      probs.assign(size_t(k), 0.0f);
      return true;
    }

    RecordSlice rec;
    if (!locate_strategy_record(nid, board_idx, rec, err)) return false;

    if (game_ == LeanGame::kHuPostflop) {
      const CardMask cbm = boards_.board_masks[size_t(street_index(n.street))][size_t(board_idx)];
      const auto& hs = hands_[size_t(actor)];
      if (overlaps(hs[size_t(hi)].mask(), cbm)) {
        probs.assign(size_t(k), 0.0f);
        return true;
      }
      int32_t packed_idx = 0;
      for (int h = 0; h < hi; ++h) {
        if (!overlaps(hs[size_t(h)].mask(), cbm)) ++packed_idx;
      }
      return decode_hu_hand_from_slice(rec, k, packed_idx, probs, err);
    }
    return decode_mw3_hand_from_slice(rec, k, hi, probs, err);
  }

  bool read_hu_ev_at(uint32_t nid, int board_idx, int seat, int hi, double& out_ev) const {
    api::Status err;
    RecordSlice rec;
    if (!locate_values_record(nid, board_idx, rec, err)) return false;
    const size_t nh0 = hands_[0].size();
    const size_t nh = hands_[size_t(seat)].size();
    const size_t seat_off = (seat == 0) ? 0 : (4 + nh0 * 4);
    if (rec.len < seat_off + 4 + nh * 4) return false;
    float scale = 0.0f;
    std::memcpy(&scale, rec.ptr + seat_off, 4);
    if (!std::isfinite(scale)) return false;
    int16_t q = 0;
    std::memcpy(&q, rec.ptr + seat_off + 4 + size_t(hi) * 2, 2);
    if (q == solfile::kNoValueI16) return false;
    out_ev = double(q) * double(scale);
    return true;
  }

  void fill_hu_values(uint32_t nid, int board_idx, int actor, int hi, SourceRow& row) const {
    const LeanNode& n = nodes_[nid];
    if (n.street == Street::kRiver) return;
    const int sidx = street_index(n.street);
    if (!values_sec_[size_t(sidx)].present) return;

    double ev_engine = 0.0;
    if (!read_hu_ev_at(nid, board_idx, actor, hi, ev_engine)) return;
    row.ev = ev_engine * chip_unit_;
    row.has_ev = true;

    // If every child is either a same-street decision (present in values/<street>) or a fold terminal,
    // we can compute exact action EVs directly by rebasing each child's stored EV to this node.
    const int A = int(n.num_children);
    std::vector<double> aev(size_t(A), 0.0);
    bool all_ok = (A > 0);
    for (int a = 0; a < A && all_ok; ++a) {
      const uint32_t ch = child_ids_[n.first_child + uint32_t(a)];
      const LeanNode& cn = nodes_[ch];
      if (cn.kind == NodeKind::kFold) {
        aev[size_t(a)] = 0.0;
      } else if (cn.kind == NodeKind::kDecision && cn.street == n.street) {
        double child_ev = 0.0;
        if (!read_hu_ev_at(ch, board_idx, actor, hi, child_ev)) {
          all_ok = false;
        } else {
          const double rebase = double(n.commit[size_t(actor)]) - double(cn.commit[size_t(actor)]);
          aev[size_t(a)] = (child_ev + rebase) * chip_unit_;
        }
      } else {
        all_ok = false;
      }
    }
    if (all_ok) {
      row.action_ev = std::move(aev);
      row.has_action_ev = true;
    }
  }

  // ---- State ----
  solfile::FileInfo fi_;
  LeanGame game_ = LeanGame::kHuPostflop;
  api::SourceKind kind_ = api::SourceKind::kExactHu;
  std::string label_ = "exact";
  bool iso_ = false;
  uint8_t expected_strat_kind_ = 1;

  int num_seats_ = 2;
  std::vector<std::string> seat_ids_;
  std::array<int64_t, 10> starting_stacks_{};
  std::array<int64_t, 10> blinds_and_antes_{};
  std::array<int64_t, 10> dead_antes_{};
  std::array<int64_t, 10> start_committed_{};
  std::array<int64_t, 3> engine_stacks_{};
  int64_t bb_ = 1;
  int64_t starting_pot_ = 0;
  int64_t engine_starting_pot_ = 0;
  double chip_unit_ = 1.0;
  int initial_street_ = 1;
  std::vector<Card> initial_board_;
  RakeRule rake_;
  std::string spot_key_;
  std::string spot_json_;
  std::string provenance_json_;
  std::string summary_root_json_;

  // Lightweight tree.
  std::vector<LeanNode> nodes_;
  std::vector<uint32_t> child_ids_;
  std::array<std::vector<uint32_t>, 3> street_decisions_;

  // Hands (HU uses 0..1, MW3 uses 0..2) and ranges (nlhe_postflop3).
  std::array<std::vector<Hole>, 3> hands_;
  std::array<std::vector<float>, 3> weights_;
  std::array<HandIndexMap, 3> hidx_{};
  std::array<std::array<uint16_t, kNumCards>, 3> card_counts_{};
  std::array<Range, 3> spot_ranges_;

  // Card abstraction for nlhe_postflop3.
  std::array<uint32_t, 3> abs_buckets_{};
  std::shared_ptr<const mccfr::nlhe::Bucketing> bk_;

  // Boards & chunk indices.
  BoardTable boards_;
  std::array<ChunkIndex, 3> strat_sec_;
  std::array<ChunkIndex, 2> values_sec_;

  // Bounded LRU chunk cache + caches (no persistent file descriptor held across lifetime).
  size_t max_cached_chunks_ = 32;

  mutable std::mutex cache_mu_;
  mutable std::list<std::pair<uint64_t, std::shared_ptr<const std::string>>> lru_list_;
  mutable std::unordered_map<uint64_t, decltype(lru_list_)::iterator> lru_map_;

  mutable std::mutex iso_mu_;
  mutable std::map<std::vector<Card>, std::unique_ptr<ChanceOutcomes>> iso_memo_;

  mutable std::mutex node_mu_;
  mutable std::unordered_map<std::string, SourceNode> node_cache_;
};

}  // namespace

bool can_open_lean(const std::string& file) {
  if (file.empty()) return false;
  try {
    const solfile::FileInfo fi = solfile::read_container(file, [](const std::string&) { return true; });
    const sjson::Value* g = fi.header.find("game");
    if (!g || !g->is_string()) return false;
    const std::string& game = g->as_string();
    if (game != solfile::kGameHuPostflop && game != "mw3_postflop" && game != "nlhe_postflop3") {
      return false;
    }
    if (const sjson::Value* sm = fi.header.find("save_mode")) {
      if (!sm->is_string()) return false;
      const std::string& m = sm->as_string();
      if (m != "standard" && m != "full" && m != "lean") return false;
    }
    return true;
  } catch (...) {
    return false;
  }
}

std::shared_ptr<Source> open_lean_source(const std::string& file, api::Status& out, const LeanReaderOptions& opts) {
  auto src = std::make_shared<LeanSource>(opts.max_cached_chunks);
  if (!src->init(file, opts, out)) return nullptr;
  return src;
}

}  // namespace gs::practice
