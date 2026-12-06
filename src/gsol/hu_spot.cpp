#include "gsol/hu_spot.hpp"

#include <cmath>
#include <stdexcept>

#include "spot/spot.hpp"

namespace gs::solfile {

HuSpot compile_hu_spot(const std::string& text) {
  json::Value v = json::parse(text);
  if (v["schema"].is_string() && v["schema"].as_string() == "gs.spotdoc/1") v = v["spot"];
  return compile_hu_spot(v);
}

// The gs.sol/1 load path uses the real spot adapter (E4, src/spot): check_spot's rules, the full Pio size
// grammar and global options, rake and the chip unit. Only the canonical text stays this file's
// (json::canonical of the stored spot), because the stored files and their fingerprints are built on it.
HuSpot compile_hu_spot(const json::Value& spot) {
  if (!spot.is_object() || !spot["schema"].is_string() || spot["schema"].as_string() != "gs.spot/1")
    throw std::invalid_argument("spot: not a gs.spot/1 object");
  HuSpot h;
  h.canonical_json = json::canonical(spot);
  const spot::HuSpot s = spot::compile(h.canonical_json);  // throws spot::SpotError (std::invalid_argument)
  h.config = s.tree;
  h.board = s.board;
  h.ranges = s.ranges;
  for (int p = 0; p < 2; ++p) {
    nav::SeatMeta& m = h.meta.seats[size_t(p)];
    m.id = s.seat_id[size_t(p)];
    m.role = p == 0 ? "OOP" : "IP";
    m.stack = int64_t(std::llround(s.effective_stack / s.chip_unit));                   // engine chips
    m.start_committed = s.start_committed[size_t(p)] / s.chip_unit;                     // engine chips
  }
  return h;
}

HuSpotCompiler& hu_spot_compiler() {
  static HuSpotCompiler f = static_cast<HuSpot (*)(const std::string&)>(&compile_hu_spot);
  return f;
}

}  // namespace gs::solfile
