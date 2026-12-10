// gs::api PLO poker services (poker.hpp; PL2, docs/design/pl2.md §7): PLO range parsing and counting, exact and
// Monte Carlo equity, over gs_poker's plo_range / plo_equity.
#include <algorithm>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>

#include "gpusolver/api/poker.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_space.hpp"
#include "gpusolver/plo_equity.hpp"
#include "gpusolver/plo_range.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/variant.hpp"

namespace gs::api {

namespace {

HandRangeDiagnostic to_api(const PloRangeDiagnostic& d) {
  return {int32_t(d.severity), int32_t(d.offset), int32_t(d.length), d.message};
}

// The PLO variant of a name, or an error status.
bool plo_variant(const std::string& name, gs::Variant& v, Status& st, bool allow_nlhe) {
  const auto p = gs::parse_variant(name);
  if (!p || (*p == gs::Variant::kNlhe && !allow_nlhe)) {
    st = {Code::kInvalidArgument,
          p ? "hold'em ranges use parse_range" : "unknown variant \"" + name + "\" (plo4, plo5 or plo6)", "variant"};
    return false;
  }
  v = *p;
  return true;
}

int threads_or_all(int32_t t) {
  if (t > 0) return t;
  const unsigned hc = std::thread::hardware_concurrency();
  return hc ? int(hc) : 1;
}

// Board card indices -> cards (0 to 5 distinct, each 0..51).
bool board_cards(const I32Vec& board, std::vector<Card>& out, Status& st) {
  CardMask m = 0;
  for (int32_t c : board) {
    if (c < 0 || c >= kNumCards || has_card(m, Card(c))) {
      st = {Code::kInvalidArgument, "the board must be 0 to 5 distinct cards 0..51", "board"};
      return false;
    }
    m |= card_bit(Card(c));
    out.push_back(Card(c));
  }
  if (out.size() > 5) {
    st = {Code::kInvalidArgument, "the board must be 0 to 5 distinct cards 0..51", "board"};
    return false;
  }
  return true;
}

template <class R>
R oom_or_internal(const char* what) {
  R r;
  r.status = {Code::kInternal, std::string(what) + " failed", ""};
  return r;
}

}  // namespace

HandRangeParse parse_hand_range(const std::string& variant, const std::string& text) noexcept {
  HandRangeParse r;
  try {
    gs::Variant v{};
    if (!plo_variant(variant, v, r.status, false)) return r;
    const gs::HandSpace sp = gs::HandSpace::of(v);
    r.space = {std::string(gs::variant_name(v)), sp.cards(), sp.size(), "colex"};
    const gs::PloRangeExpr e = gs::PloRangeExpr::parse(text, sp.cards());
    r.normalized = e.normalized();
    gs::PloRangeStats st;
    if (v == gs::Variant::kPlo4) {
      r.weights.assign(sp.size(), 0.f);
      st = e.evaluate(r.weights);
    } else {
      st = e.for_each([&](gs::HandIndex i, const gs::HoleCards&, float w) {
        r.hands.push_back(i);
        r.weights.push_back(w);
      });
    }
    r.hands_matched = st.hands;
    r.hands_weighted = st.weighted;
    for (const auto& d : st.warnings) r.diagnostics.push_back(to_api(d));
    if (st.hands == 0) {
      const gs::PloRangeDiagnostic d = e.empty_range_error();
      r.diagnostics.push_back(to_api(d));
      r.status = {Code::kParseError, d.message, std::to_string(d.offset)};
      r.weights.clear();
      r.hands.clear();
    }
  } catch (const gs::PloRangeError& e) {
    r = HandRangeParse{};
    r.status = {Code::kParseError, e.what(), std::to_string(e.offset())};
    r.diagnostics.push_back(to_api(e.diagnostic()));
  } catch (const std::bad_alloc&) {
    r = HandRangeParse{};
    r.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (...) {
    return oom_or_internal<HandRangeParse>("parse_hand_range");
  }
  return r;
}

HandCount count_hands(const std::string& variant, const std::string& expr) noexcept {
  HandCount r;
  try {
    gs::Variant v{};
    if (!plo_variant(variant, v, r.status, false)) return r;
    const gs::PloRangeExpr e = gs::PloRangeExpr::parse(expr, gs::hole_cards(v));
    r.normalized = e.normalized();
    const gs::PloRangeStats st = e.for_each([](gs::HandIndex, const gs::HoleCards&, float) {});
    r.hands = st.hands;
    r.weighted = st.weighted;
    for (const auto& d : st.warnings) r.diagnostics.push_back(to_api(d));
    if (st.hands == 0) r.diagnostics.push_back(to_api(e.empty_range_error()));
  } catch (const gs::PloRangeError& e) {
    r = HandCount{};
    r.status = {Code::kParseError, e.what(), std::to_string(e.offset())};
    r.diagnostics.push_back(to_api(e.diagnostic()));
  } catch (const std::bad_alloc&) {
    r = HandCount{};
    r.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (...) {
    return oom_or_internal<HandCount>("count_hands");
  }
  return r;
}

HandText hand_text(const std::string& variant, uint32_t index) noexcept {
  HandText r;
  try {
    gs::Variant v{};
    if (!plo_variant(variant, v, r.status, true)) return r;
    const gs::HandSpace sp = gs::HandSpace::of(v);
    if (index >= sp.size()) {
      r.status = {Code::kInvalidArgument,
                  "index " + std::to_string(index) + " is outside 0 to " + std::to_string(sp.size() - 1), "index"};
      return r;
    }
    r.index = index;
    r.text = gs::hole_cards_string(sp.hand(index));
  } catch (const std::bad_alloc&) {
    r = HandText{};
    r.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (...) {
    return oom_or_internal<HandText>("hand_text");
  }
  return r;
}

HandText hand_index(const std::string& variant, const std::string& text) noexcept {
  HandText r;
  try {
    gs::Variant v{};
    if (!plo_variant(variant, v, r.status, true)) return r;
    const gs::HandSpace sp = gs::HandSpace::of(v);
    const auto h = gs::parse_hole_cards(text);
    if (!h || h->k != sp.cards()) {
      r.status = {Code::kInvalidArgument,
                  "\"" + text + "\" is not a hand of " + std::to_string(sp.cards()) + " distinct cards", "text"};
      return r;
    }
    r.index = sp.index(*h);
    r.text = gs::hole_cards_string(*h);
  } catch (const std::bad_alloc&) {
    r = HandText{};
    r.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (...) {
    return oom_or_internal<HandText>("hand_index");
  }
  return r;
}

HandEquity equity(const std::string& variant, const StringVec& hands, const I32Vec& board) noexcept {
  HandEquity r;
  try {
    gs::Variant v{};
    if (!plo_variant(variant, v, r.status, true)) return r;
    const int k = gs::hole_cards(v);
    std::vector<gs::HoleCards> hs;
    CardMask used = 0;
    std::vector<Card> b;
    if (!board_cards(board, b, r.status)) return r;
    used = gs::mask_of(b);
    if (hands.size() < 2 || hands.size() > 10) {
      r.status = {Code::kInvalidArgument, "equity needs 2 to 10 hands", "hands"};
      return r;
    }
    for (size_t i = 0; i < hands.size(); ++i) {
      const auto h = gs::parse_hole_cards(hands[i]);
      const std::string at = "hands/" + std::to_string(i);
      if (!h || h->k != k) {
        r.status = {Code::kInvalidArgument,
                    "\"" + hands[i] + "\" is not a " + gs::plo_hand_kind_name(k) + " hand of " + std::to_string(k) +
                        " cards",
                    at};
        return r;
      }
      if (h->mask() & used) {
        r.status = {Code::kInvalidArgument, gs::hole_cards_string(*h) + " shares a card with the board or a hand", at};
        return r;
      }
      used |= h->mask();
      hs.push_back(*h);
    }
    const gs::ExactEquity e = gs::exact_equity(v, hs, b, threads_or_all(0));
    r.exact = true;
    r.boards = e.boards;
    r.denominator = e.denominator;
    r.share.assign(e.share.begin(), e.share.end());
    r.wins.assign(e.wins.begin(), e.wins.end());
    r.ties.assign(e.ties.begin(), e.ties.end());
    for (size_t i = 0; i < hs.size(); ++i) {
      r.equity.push_back(e.equity(i));
      r.se.push_back(0);
    }
  } catch (const std::invalid_argument& e) {
    r = HandEquity{};
    r.status = {Code::kInvalidArgument, e.what(), ""};
  } catch (const std::bad_alloc&) {
    r = HandEquity{};
    r.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (...) {
    return oom_or_internal<HandEquity>("equity");
  }
  return r;
}

HandEquity equity_mc(const std::string& variant, const StringVec& ranges, const I32Vec& board, uint64_t samples,
                     uint64_t seed, int32_t threads) noexcept {
  HandEquity r;
  try {
    gs::Variant v{};
    if (!plo_variant(variant, v, r.status, true)) return r;
    const int k = gs::hole_cards(v);
    std::vector<Card> b;
    if (!board_cards(board, b, r.status)) return r;
    if (ranges.size() < 2 || ranges.size() > 10) {
      r.status = {Code::kInvalidArgument, "equity needs 2 to 10 ranges", "ranges"};
      return r;
    }
    if (samples == 0) {
      r.status = {Code::kInvalidArgument, "samples must be positive", "samples"};
      return r;
    }
    std::vector<gs::WeightedHands> players(ranges.size());
    for (size_t i = 0; i < ranges.size(); ++i) {
      const std::string at = "ranges/" + std::to_string(i);
      gs::WeightedHands& w = players[i];
      if (v == gs::Variant::kNlhe) {
        if (ranges[i] == "*") continue;  // a random hand (range.hpp has no "every hand" token)
        gs::Range rg;
        try {
          rg = gs::Range::parse(ranges[i]);
        } catch (const gs::RangeParseError& e) {
          r.status = {Code::kParseError, e.what(), at};
          return r;
        }
        for (int c = 0; c < kNumCombos; ++c)
          if (rg.weight(c) > 0) {
            const gs::Hole hl = gs::combo_hole(c);
            const Card cs[2] = {hl.c1, hl.c2};
            w.hands.push_back(*gs::make_hole_cards(cs));
            w.weights.push_back(rg.weight(c));
          }
        if (w.hands.empty()) {
          r.status = {Code::kParseError, "the range matches no hands", at};
          return r;
        }
        continue;
      }
      // A single hand, as the exact path takes it: no scan of the hand space (PLO6: 20.4 M hands).
      if (const auto h = gs::parse_hole_cards(ranges[i]); h && h->k == k) {
        w.hands.push_back(*h);
        w.weights.push_back(1.0);
        continue;
      }
      try {
        const gs::PloRangeExpr e = gs::PloRangeExpr::parse(ranges[i], k);
        // "*" (any spelling that normalizes to K wildcards) is a random hand: no hand list.
        if (e.normalized() == std::string(size_t(k), '*')) continue;
        bool all = true;
        const gs::PloRangeStats st = e.for_each([&](gs::HandIndex, const gs::HoleCards& h, float x) {
          all = all && x == 1.f;
          w.hands.push_back(h);
          w.weights.push_back(x);
        });
        if (st.hands == 0) {
          r.status = {Code::kParseError, "the range matches no hands", at};
          return r;
        }
        if (all && st.hands == gs::HandSpace(k).size()) w = gs::WeightedHands{};  // every hand: a random hand
      } catch (const gs::PloRangeError& e) {
        r.status = {Code::kParseError, e.what() + std::string(" (at byte ") + std::to_string(e.offset()) + ")", at};
        return r;
      }
    }
    gs::McEquity m;
    try {
      m = gs::mc_equity(v, players, b, samples, seed, threads_or_all(threads));
    } catch (const gs::PloDealError& e) {  // ranges that cannot be dealt together; other errors are internal
      r.status = {Code::kInvalidArgument, e.what(), "ranges"};
      return r;
    }
    r.exact = false;
    r.boards = m.samples;
    r.attempts = m.attempts;
    r.equity.assign(m.equity.begin(), m.equity.end());
    r.se.assign(m.se.begin(), m.se.end());
  } catch (const std::invalid_argument& e) {
    r = HandEquity{};
    r.status = {Code::kInvalidArgument, e.what(), "ranges"};
  } catch (const std::bad_alloc&) {
    r = HandEquity{};
    r.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (const std::exception& e) {  // e.g. std::system_error: a thread could not be started
    r = HandEquity{};
    r.status = {Code::kInternal, std::string("equity_mc: ") + e.what(), ""};
  } catch (...) {
    return oom_or_internal<HandEquity>("equity_mc");
  }
  return r;
}

}  // namespace gs::api
