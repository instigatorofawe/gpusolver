// Hand category table (contract C1 v0.2, W1): stable ids, keys and labels of the made categories, draw flags
// and draw classes (docs/design/gui_contracts.md §4.2). This is a fixed table, not the classifier: E6's
// classifier (include/gpusolver/hand_categories.hpp) fills classify_board() and the kCategories fields with
// these ids, and reproduces tests/fixtures/categories/vectors.json.
#include <new>

#include "gpusolver/api/poker.hpp"

namespace gs::api {

namespace {

struct Row {
  int32_t id;
  const char* key;
  const char* label;
  const char* group;
  bool pio;
};

// Keys marked pio = true appear in PioSOLVER's published category names (gui_presentation.md §7 item 13).
constexpr Row kMade[] = {
    {0, "nothing", "Nothing", "high_card", true},
    {1, "king_high", "King high", "high_card", true},
    {2, "ace_high", "Ace high", "high_card", true},
    {3, "low_pair", "Low pair", "pair", false},
    {4, "underpair", "Underpair", "pair", false},
    {5, "third_pair", "Third pair", "pair", false},
    {6, "second_pair", "Second pair", "pair", false},
    {7, "pp_below_top_pair", "Pocket pair below top pair", "pair", false},
    {8, "top_pair", "Top pair", "pair", false},
    {9, "top_pair_top_kicker", "Top pair, top kicker", "pair", false},
    {10, "overpair", "Overpair", "pair", false},
    {11, "two_pair", "Two pair", "two_pair", false},
    {12, "trips", "Trips", "three_of_a_kind", false},
    {13, "set", "Set", "three_of_a_kind", false},
    {14, "straight", "Straight", "straight", false},
    {15, "flush", "Flush", "flush", false},
    {16, "fullhouse", "Full house", "full_house", false},
    {17, "top_fullhouse", "Top full house", "full_house", true},
    {18, "quads", "Quads", "quads", true},
    {19, "straight_flush", "Straight flush", "straight_flush", true},
};
constexpr Row kDrawFlags[] = {
    {0, "flush_draw", "Flush draw", "flush", true},
    {1, "nut_flush_draw", "Nut flush draw", "flush", false},
    {2, "backdoor_flush_draw", "Backdoor flush draw", "flush", false},
    {3, "8out_straight_draw", "Open-ended (8 outs)", "straight", true},
    {4, "4out_straight_draw", "Gutshot (4 outs)", "straight", true},
    {5, "backdoor_straight_draw", "Backdoor straight draw", "straight", false},
    {6, "overcards", "Two overcards", "other", false},
};
constexpr Row kDrawClasses[] = {
    {0, "no_draw", "No draw", "other", true},
    {1, "overcards", "Overcards", "other", false},
    {2, "backdoor_draw", "Backdoor draw", "other", false},
    {3, "4out_straight_draw", "Gutshot (4 outs)", "straight", true},
    {4, "8out_straight_draw", "Open-ended (8 outs)", "straight", true},
    {5, "flush_draw", "Flush draw", "flush", true},
    {6, "nut_flush_draw", "Nut flush draw", "flush", false},
    {7, "combo_draw", "Combo draw", "other", true},
};
static_assert(sizeof kMade / sizeof kMade[0] == kNumMadeCategories);
static_assert(sizeof kDrawFlags / sizeof kDrawFlags[0] == kNumDrawFlags);
static_assert(sizeof kDrawClasses / sizeof kDrawClasses[0] == kNumDrawClasses);

template <size_t N>
CategoryDefVec table(const Row (&rows)[N], CategoryKind kind) {
  CategoryDefVec v;
  v.reserve(N);
  for (const Row& r : rows) {
    CategoryDef d;
    d.id = r.id;
    d.kind = kind;
    d.key = r.key;
    d.label = r.label;
    d.group = r.group;
    d.order = r.id;  // nlhe/1: display order == id; later schemes may insert entries in between
    d.pio_name = r.pio;
    v.push_back(std::move(d));
  }
  return v;
}

}  // namespace

CategoryDefs category_defs() noexcept {
  CategoryDefs d;
  try {
    d.scheme = "nlhe/1";
    d.made = table(kMade, CategoryKind::kMade);
    d.draw_flags = table(kDrawFlags, CategoryKind::kDrawFlag);
    d.draw_classes = table(kDrawClasses, CategoryKind::kDrawClass);
  } catch (...) {
    d = CategoryDefs{};
    d.status.code = Code::kOutOfMemory;
  }
  return d;
}

int32_t draw_class_of(uint16_t f) noexcept {
  const bool flush = f & kDrawFlush, straight = f & (kDraw8OutStraight | kDraw4OutStraight);
  if (flush && straight) return int32_t(DrawClass::kComboDraw);
  if (flush && (f & kDrawNutFlush)) return int32_t(DrawClass::kNutFlushDraw);
  if (flush) return int32_t(DrawClass::kFlushDraw);
  if (f & kDraw8OutStraight) return int32_t(DrawClass::k8OutStraight);
  if (f & kDraw4OutStraight) return int32_t(DrawClass::k4OutStraight);
  if (f & (kDrawBackdoorFlush | kDrawBackdoorStraight)) return int32_t(DrawClass::kBackdoor);
  if (f & kDrawOvercards) return int32_t(DrawClass::kOvercards);
  return int32_t(DrawClass::kNoDraw);
}

}  // namespace gs::api
