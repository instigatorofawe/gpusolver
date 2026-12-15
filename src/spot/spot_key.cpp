// spot_key version 3 (spot_v2.md §7; the canonicalization is E14's).
#include "spot/spot_key.hpp"

#include <algorithm>

#include "canon/canonicalizer.hpp"
#include "gpusolver/combos.hpp"
#include "spot/json.hpp"
#include "spot/spot.hpp"

namespace gs::spot {

namespace {

std::array<uint8_t, 4> compose_perm(const std::array<uint8_t, 4>& outer,
                                    const std::array<uint8_t, 4>& inner) {
  return {outer[inner[0]], outer[inner[1]], outer[inner[2]], outer[inner[3]]};
}

bool range_pair_less(const Range& a0, const Range& a1, const Range& b0, const Range& b1) {
  const auto& wa0 = a0.weights();
  const auto& wb0 = b0.weights();
  if (wa0 != wb0) return std::lexicographical_compare(wa0.begin(), wa0.end(), wb0.begin(), wb0.end());
  const auto& wa1 = a1.weights();
  const auto& wb1 = b1.weights();
  return std::lexicographical_compare(wa1.begin(), wa1.end(), wb1.begin(), wb1.end());
}

bool range_vec_less(const std::vector<Range>& a, const std::vector<Range>& b) {
  for (size_t i = 0; i < a.size() && i < b.size(); ++i) {
    const auto& wa = a[i].weights();
    const auto& wb = b[i].weights();
    if (wa != wb) return std::lexicographical_compare(wa.begin(), wa.end(), wb.begin(), wb.end());
  }
  return a.size() < b.size();
}

Range strip_dead_combos(const Range& range, CardMask board_mask) {
  Range dst;
  for (int i = 0; i < kNumCombos; ++i) {
    const float w = range.weight(i);
    if (w != 0.f && !overlaps(combo_mask(i), board_mask)) {
      dst.set_weight(i, w);
    }
  }
  return dst;
}

}  // namespace

Range permute_range(const Range& range, const std::array<uint8_t, 4>& perm) {
  Range dst;
  for (int i = 0; i < kNumCombos; ++i) {
    const float w = range.weight(i);
    if (w != 0.f) {
      const Hole h = permute_suit(combo_hole(i), perm);
      dst.set_weight(combo_index(h), w);
    }
  }
  return dst;
}

SpotKeyResult spot_key_of(const HuSpot& hu, const std::string& normalized_json) {
  SpotKeyResult out;
  if (hu.variant != Variant::kNlhe) {
    // PL4b (pl4.md §11.3): a PLO spot's key is its normalized text hashed as is (the preflop / three-way
    // rule); the suit canonicalization of K-card ranges is PL5's.
    out.canonical_json = normalized_json;
    out.spot_key = std::to_string(kSpotKeyVersion) + ":" + sha256_hex(normalized_json).substr(0, 32);
    out.canonical_board = hu.board;
    return out;
  }
  // Drop combos blocked by the board before canonicalization & stabilizer tie-breaking so that
  // dead combos never affect the canonical range or the key.
  const CardMask board_mask = mask_of(hu.board);
  const Range live_r0 = strip_dead_combos(hu.ranges[0], board_mask);
  const Range live_r1 = strip_dead_combos(hu.ranges[1], board_mask);

  // Canonicalize the root board as an unordered set ([3], [4], or [5]): a spot starts at
  // start.street with all board cards dealt at the root (matches isomorphism.cpp root_board_size).
  const canon::CanonicalResult cb = canon::canonicalize_board(hu.board, /*ordered_streets=*/false);
  const auto stab = canon::board_stabilizer(cb.canonical, /*ordered_streets=*/false);

  // Minimize (seat 0 live range, seat 1 live range) lexicographically over the canonical board's suit
  // stabilizer so that suit-specific range tokens on symmetric boards get a unique canonical form.
  std::array<uint8_t, 4> best_perm = cb.suit_perm;
  Range best_r0 = permute_range(live_r0, best_perm);
  Range best_r1 = permute_range(live_r1, best_perm);

  for (size_t i = 1; i < stab.size(); ++i) {
    const auto cand_perm = compose_perm(stab[i], cb.suit_perm);
    Range cand_r0 = permute_range(live_r0, cand_perm);
    Range cand_r1 = permute_range(live_r1, cand_perm);
    if (range_pair_less(cand_r0, cand_r1, best_r0, best_r1)) {
      best_perm = cand_perm;
      best_r0 = std::move(cand_r0);
      best_r1 = std::move(cand_r1);
    }
  }

  json j = json::parse(normalized_json);
  std::string bstr;
  bstr.reserve(cb.canonical.size() * 2);
  for (Card c : cb.canonical) bstr += card_string(c);
  j["start"]["board"] = bstr;
  j["seats"][0]["range"] = best_r0.to_string();
  j["seats"][1]["range"] = best_r1.to_string();

  out.canonical_json = canonical(j);
  out.spot_key = std::to_string(kSpotKeyVersion) + ":" + sha256_hex(out.canonical_json).substr(0, 32);
  out.canonical_board = cb.canonical;
  out.suit_perm = best_perm;
  out.board_index = cb.index;
  return out;
}

SpotKeyResult spot_key_of(const MultiwaySpot& mw, const std::string& normalized_json) {
  SpotKeyResult out;
  const CardMask board_mask = mask_of(mw.board);
  const size_t n = mw.ranges.size();
  std::vector<Range> live(n);
  for (size_t p = 0; p < n; ++p) live[p] = strip_dead_combos(mw.ranges[p], board_mask);

  const canon::CanonicalResult cb = canon::canonicalize_board(mw.board, /*ordered_streets=*/false);
  const auto stab = canon::board_stabilizer(cb.canonical, /*ordered_streets=*/false);

  std::array<uint8_t, 4> best_perm = cb.suit_perm;
  std::vector<Range> best(n);
  for (size_t p = 0; p < n; ++p) best[p] = permute_range(live[p], best_perm);

  for (size_t i = 1; i < stab.size(); ++i) {
    const auto cand_perm = compose_perm(stab[i], cb.suit_perm);
    std::vector<Range> cand(n);
    for (size_t p = 0; p < n; ++p) cand[p] = permute_range(live[p], cand_perm);
    if (range_vec_less(cand, best)) {
      best_perm = cand_perm;
      best = std::move(cand);
    }
  }

  json j = json::parse(normalized_json);
  std::string bstr;
  bstr.reserve(cb.canonical.size() * 2);
  for (Card c : cb.canonical) bstr += card_string(c);
  j["start"]["board"] = bstr;
  for (size_t p = 0; p < n; ++p) j["seats"][p]["range"] = best[p].to_string();

  out.canonical_json = canonical(j);
  out.spot_key = std::to_string(kSpotKeyVersion) + ":" + sha256_hex(out.canonical_json).substr(0, 32);
  out.canonical_board = cb.canonical;
  out.suit_perm = best_perm;
  out.board_index = cb.index;
  return out;
}

SpotKeyResult spot_key(const std::string& spot_json) {
  CheckResult chk = check(spot_json);
  // MC6: the normalized preflop spot hashed as is (spot.hpp check_preflop).
  if (chk.preflop_rooted) {
    chk = check_preflop(spot_json);
    SpotKeyResult out;
    if (const api::Diagnostic* err = chk.first_error())
      out.status = {chk.legacy ? api::Code::kFormat : api::Code::kInvalidArgument, err->message, err->pointer};
    out.spot_key = chk.spot_key;
    out.canonical_json = chk.normalized_json;
    return out;
  }
  // Three-seat postflop spot: suit-canonical key over (board, 3 live ranges).
  if (chk.multiway && !chk.legacy) {
    chk = check_multiway(spot_json);
    if (const api::Diagnostic* err = chk.first_error()) {
      SpotKeyResult out;
      out.status = {chk.legacy ? api::Code::kFormat : api::Code::kInvalidArgument, err->message, err->pointer};
      return out;
    }
    if (!chk.mw) {
      SpotKeyResult out;
      out.status = {api::Code::kInternal, "spot check succeeded without compiled multiway spot", ""};
      return out;
    }
    return spot_key_of(*chk.mw, chk.normalized_json);
  }
  if (const api::Diagnostic* err = chk.first_error()) {
    SpotKeyResult out;
    out.status = {chk.legacy ? api::Code::kFormat : api::Code::kInvalidArgument, err->message, err->pointer};
    return out;
  }
  if (!chk.hu) {
    SpotKeyResult out;
    out.status = {api::Code::kInternal, "spot check succeeded without compiled HU spot", ""};
    return out;
  }
  return spot_key_of(*chk.hu, chk.normalized_json);
}

std::string spot_family_key(const std::string& spot_json, api::Status& out) {
  out = {};
  CheckResult chk = check(spot_json);
  if (chk.preflop_rooted) {
    chk = check_preflop(spot_json);
  } else if (chk.multiway && !chk.legacy) {
    chk = check_multiway(spot_json);
  }
  if (const api::Diagnostic* err = chk.first_error()) {
    out = {chk.legacy ? api::Code::kFormat : api::Code::kInvalidArgument, err->message, err->pointer};
    return {};
  }
  if (chk.normalized_json.empty()) {
    out = {api::Code::kInternal, "spot check succeeded without normalized JSON", ""};
    return {};
  }

  // Use the pre-board-strip normalized JSON (never dead-combo-stripped).
  json j = json::parse(chk.normalized_json);
  if (j.contains("start") && j["start"].is_object()) {
    j["start"]["board"] = "";
  }

  const std::string variant =
      (j.contains("game") && j["game"].is_object() && j["game"].contains("variant") && j["game"]["variant"].is_string())
          ? j["game"]["variant"].get<std::string>()
          : std::string("nlhe");
  const std::string street =
      (j.contains("start") && j["start"].is_object() && j["start"].contains("street") && j["start"]["street"].is_string())
          ? j["start"]["street"].get<std::string>()
          : std::string();

  // For postflop NLHE spots with seat range strings, canonicalize seat ranges across all 24 permutations of S_4.
  if (variant == "nlhe" && street != "preflop" && j.contains("seats") && j["seats"].is_array() && !j["seats"].empty()) {
    std::vector<size_t> range_indices;
    std::vector<Range> orig;
    bool all_valid = true;
    for (size_t p = 0; p < j["seats"].size(); ++p) {
      const auto& seat = j["seats"][p];
      if (seat.is_object() && seat.contains("range") && seat["range"].is_string()) {
        const std::string rtext = seat["range"].get<std::string>();
        if (!rtext.empty()) {
          try {
            orig.push_back(Range::parse(rtext));
            range_indices.push_back(p);
          } catch (const RangeParseError&) {
            all_valid = false;
            break;
          }
        }
      }
    }
    if (all_valid && !orig.empty()) {
      std::array<uint8_t, 4> perm{0, 1, 2, 3};
      std::vector<Range> best = orig;
      while (std::next_permutation(perm.begin(), perm.end())) {
        std::vector<Range> cand;
        cand.reserve(orig.size());
        for (const Range& r : orig) cand.push_back(permute_range(r, perm));
        if (range_vec_less(cand, best)) {
          best = std::move(cand);
        }
      }
      for (size_t i = 0; i < range_indices.size(); ++i) {
        j["seats"][range_indices[i]]["range"] = best[i].to_string();
      }
    }
  }

  const std::string canon = canonical(j);
  return "3f:" + sha256_hex(canon).substr(0, 32);
}

}  // namespace gs::spot
