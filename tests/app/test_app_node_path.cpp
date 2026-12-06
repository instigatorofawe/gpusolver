// C3' node paths and Pio node ids (C4): the engine's vectors (tests/fixtures/path) round-trip both ways;
// the node field accepts either form; malformed input is rejected.
#include <cstdio>
#include <string>
#include <vector>

#include "app/node_path.hpp"
#include "fixtures.hpp"
#include "test_framework.hpp"

using namespace gs::app;

namespace {
// The "vectors" array of a gs.pathvectors/1 file: {display, pio} pairs. A tiny scanner keeps the test free
// of a JSON dependency (the fixture is machine-written: flat objects, each starting with "kind").
std::vector<std::pair<std::string, std::string>> load_vectors(const std::string& name) {
  const std::string text = test::read_text(test::source_path("tests/fixtures/path/" + name));
  std::vector<std::pair<std::string, std::string>> out;
  auto field = [&](size_t from, const std::string& key, size_t limit) -> std::string {
    const std::string k = "\"" + key + "\": \"";
    const size_t p = text.find(k, from);
    if (p == std::string::npos || p > limit) return {};
    const size_t b = p + k.size();
    return text.substr(b, text.find('"', b) - b);
  };
  for (size_t p = text.find("\"kind\":"); p != std::string::npos; p = text.find("\"kind\":", p + 1)) {
    const size_t end = text.find('}', p);
    out.emplace_back(field(p, "display", end), field(p, "pio", end));
  }
  return out;
}
}  // namespace

TEST(app_node_path_vectors_round_trip) {
  const std::vector<int64_t> stacks = {975, 975};  // S3: 97.5 bb behind after the 27.5 preflop commit
  for (const char* f : {"S3_QsJh2h.json", "S3_QsJh2d.json"}) {
    const auto v = load_vectors(f);
    CHECK(v.size() > 1000);
    size_t bad = 0;
    for (const auto& [display, pio] : v) {
      const bool ok_pio = pio_node_id(display) == pio;
      const auto back = path_from_pio(pio, &stacks);
      const bool ok_back = back && *back == display;
      if ((!ok_pio || !ok_back) && bad++ < 5)
        gs::test::report(__FILE__, __LINE__,
                         std::string(f) + ": " + display + " <-> " + pio + " gave " + pio_node_id(display) + " / " +
                             (back ? *back : "nullopt"));
      CHECK(is_valid_path(display));
    }
    CHECK_EQ(bad, size_t(0));
  }
}

TEST(app_node_path_grammar) {
  const auto steps = parse_path("X/B18/C/D8d");
  CHECK(steps.has_value());
  if (steps) {
    CHECK_EQ(steps->size(), size_t(4));
    CHECK(format_path(*steps) == "X/B18/C/D8d");
  }
  CHECK(parse_path("-").has_value() && parse_path("-")->empty());
  CHECK_EQ(path_depth("-"), 0);
  CHECK_EQ(path_depth("X/B18"), 2);
  CHECK_EQ(path_depth("X/Q"), -1);
  CHECK(!is_valid_path(""));
  CHECK(!is_valid_path("X//C"));
  CHECK(!is_valid_path("X/D8x"));   // bad suit
  CHECK(!is_valid_path("X/D1c"));   // bad rank
  CHECK(!is_valid_path("X/B"));     // no amount
  CHECK(dealt_cards("X/X/D8d").size() == 1);
  CHECK(pio_node_id("-") == "r:0");
  CHECK(pio_node_id("X/Q") == "");
}

TEST(app_node_path_node_field_input) {
  const std::vector<int64_t> stacks = {975, 975};
  CHECK(parse_node_input("  X/B18 ", &stacks) == std::optional<std::string>("X/B18"));
  CHECK(parse_node_input("r:0:c:b18", &stacks) == std::optional<std::string>("X/B18"));
  CHECK(parse_node_input("c:b18", &stacks) == std::optional<std::string>("X/B18"));  // "r:0" optional
  CHECK(parse_node_input("r:0", &stacks) == std::optional<std::string>("-"));
  CHECK(parse_node_input("-", &stacks) == std::optional<std::string>("-"));
  CHECK(!parse_node_input("hello", &stacks));
  CHECK(!parse_node_input("r:0:c:b0", &stacks));  // a bet at or below the current bet
  CHECK(!parse_node_input("", &stacks));
  CHECK(display_node_id("X/B18", NodeIdForm::kPio) == "r:0:c:b18");
  CHECK(display_node_id("X/B18", NodeIdForm::kCanonical) == "X/B18");
}
