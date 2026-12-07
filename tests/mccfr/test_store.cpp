// Dense store layout and the public-tree checks (mccfr.md §5).
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "gpusolver/mccfr/store.hpp"
#include "gpusolver/mccfr/test_games.hpp"
#include "gpusolver/mccfr/trainer.hpp"
#include "test_framework.hpp"

using namespace gs::mccfr;

namespace {
// root (player 0, 2 actions, 5 classes) -> chance (2 outcomes) -> two decisions of player 1 (3 actions, 7
// classes) -> terminals.
PublicTree small_tree() {
  PublicTree t;
  PublicNode root{NodeKind::kDecision, AverageKind::kSwa, 0, 0, 2, 0, 5, 0, 0};
  const uint32_t r = t.add(root);
  PublicNode ch{NodeKind::kChance, AverageKind::kSwa, 0, 0, 2, 0, 0, 0, 0};
  const uint32_t c = t.add(ch);
  t.set_child(r, 0, c);
  t.set_child(r, 1, t.add(PublicNode{}));
  for (uint32_t o = 0; o < 2; ++o) {
    PublicNode d{NodeKind::kDecision, AverageKind::kSwa, 1, 0, 3, 0, 7, 0, 0};
    const uint32_t id = t.add(d);
    t.set_child(c, o, id);
    for (uint32_t a = 0; a < 3; ++a) t.set_child(id, a, t.add(PublicNode{}));
  }
  return t;
}

bool throws_with(const std::function<void()>& f, const std::string& needle) {
  try {
    f();
  } catch (const std::invalid_argument& e) {
    return std::string(e.what()).find(needle) != std::string::npos;
  }
  return false;
}
}  // namespace

TEST(mccfr_store_layout) {
  const PublicTree t = small_tree();
  t.validate(2);
  const StoreLayout l = StoreLayout::of(t);
  CHECK_EQ(l.infosets, uint64_t(5 + 7 + 7));
  CHECK_EQ(l.infoset_actions, uint64_t(5 * 2 + 7 * 3 * 2));
  // k = 2: 8 B regrets + 16 B averages = 12 B per infoset-action; k = 3: 12 + 4 padding + 24 = 40 B.
  CHECK_EQ(infoset_stride(2), 24u);
  CHECK_EQ(infoset_stride(3), 40u);
  CHECK_EQ(l.bytes, uint64_t(5 * 24 + 14 * 40));
  CHECK_EQ(l.slots[0].base, uint64_t(0));
  CHECK_EQ(l.slots[3].base, uint64_t(5 * 24));  // first player-1 node (ids: 0 root, 1 chance, 2 term, 3 decision)
  Store s(t);
  CHECK(s.bytes() == l.bytes);
  CHECK(reinterpret_cast<uintptr_t>(s.averages(3, 6)) % 8 == 0);
  CHECK(reinterpret_cast<std::byte*>(s.averages(3, 6)) - s.data() == std::ptrdiff_t(5 * 24 + 6 * 40 + 16));
}

TEST(mccfr_store_export_import) {
  const PublicTree t = small_tree();
  Store s(t);
  const size_t n = s.layout().infoset_actions;
  std::vector<float> r(n);
  std::vector<double> a(n);
  for (size_t i = 0; i < n; ++i) {
    r[i] = float(i) - 3.5f;
    a[i] = 0.25 * double(i);
  }
  s.import_regrets(r);
  s.import_averages(a);
  CHECK_EQ(s.regrets(3, 1)[2], r[5 * 2 + 1 * 3 + 2]);
  CHECK_EQ(s.averages(0, 4)[1], a[4 * 2 + 1]);
  std::vector<float> r2(n);
  std::vector<double> a2(n);
  s.export_regrets(r2);
  s.export_averages(a2);
  CHECK(r2 == r);
  CHECK(a2 == a);
  Store s2(t);
  s2.import_regrets(r2);
  s2.import_averages(a2);
  CHECK_EQ(s2.hash(), s.hash());
  CHECK(throws_with([&] { s.export_regrets(std::span<float>(r2.data(), n - 1)); }, "wrong size"));
}

TEST(mccfr_tree_validation) {
  CHECK(throws_with([] { small_tree().validate(1); }, "actor out of range"));
  {
    PublicTree t = small_tree();
    t.nodes[3].exited = 2;  // the actor (player 1) marked as exited (and its terminals, so it stays out)
    for (uint32_t a = 0; a < 3; ++a) t.nodes[t.child(3, a)].exited = 2;
    CHECK(throws_with([&] { t.validate(2); }, "the actor has exited"));
  }
  {
    PublicTree t = small_tree();
    t.children[t.nodes[0].first_child + 1] = 3;  // node 3 gets two parents
    CHECK(throws_with([&] { t.validate(2); }, "two parents"));
  }
  {
    PublicTree t = small_tree();
    t.nodes[0].num_classes = 0;
    CHECK(throws_with([&] { t.validate(2); }, "without classes"));
  }
  {
    PublicTree t = small_tree();
    t.nodes.push_back(PublicNode{});  // unreachable terminal
    CHECK(throws_with([&] { t.validate(2); }, "unreachable"));
  }
  {
    PublicTree t = small_tree();
    t.children[t.nodes[1].first_child] = UINT32_MAX;
    CHECK(throws_with([&] { t.validate(2); }, "unset or invalid"));
  }
  {
    PublicTree t = small_tree();
    t.nodes[1].exited = 1;  // player 0 exits at the chance node, but its children (nodes 3, 7) clear the bit
    CHECK(throws_with([&] { t.validate(2); }, "brings back a player who exited"));
    t.nodes[3].exited = t.nodes[7].exited = 1;
    for (uint32_t a = 0; a < 3; ++a) t.nodes[t.child(3, a)].exited = t.nodes[t.child(7, a)].exited = 1;
    t.validate(2);
  }
}

TEST(mccfr_options_alignment) {
  TrainerOptions o;
  o.iterations_per_round = 1000;
  o.epoch_iterations = 1500;
  o.pass_every = 1000;
  CHECK(throws_with([&] { o.validate(); }, "discount.epoch_iterations"));
  o.epoch_iterations = 3000;
  o.pass_every = 7;  // passes run inside iterations: no alignment needed (mc4.md §4)
  o.validate();
  o.mode = Mode::kDeterministic;
  o.batch = 300;
  CHECK(throws_with([&] { o.validate(); }, "not a multiple of batch"));
  o.batch = 250;
  o.validate();
  o.iterations_per_round = 0;
  CHECK(throws_with([&] { o.validate(); }, "traversals_per_iteration"));
}
