// Exact 3-way postflop NLHE engine behind gs::api (engine id "mw3_postflop", gs.sol/2 game "mw3_postflop").
#if defined(__clang__)
#pragma clang fp contract(off)
#endif

#include "mw3/mw3_backend.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "gpusolver/build_info.hpp"
#include "gpusolver/cards.hpp"
#include "gpusolver/combos.hpp"
#include "gpusolver/hand_categories.hpp"
#include "gpusolver/isomorphism.hpp"
#include "gpusolver/mw3/layout.hpp"
#include "gpusolver/mw3/solver.hpp"
#include "gpusolver/platform.hpp"
#include "gpusolver/range.hpp"
#include "gpusolver/showdown.hpp"
#include "gpusolver/thread_pool.hpp"
#include "gsol/gsol.hpp"
#include "spot/multiway_tree.hpp"
#include "spot/spot.hpp"

namespace gs::mw3 {

namespace {

using api::ActionKind;
using api::Code;
using api::NodeQuery;
using api::NodeView;
using api::SaveMode;
using api::SaveResult;
using api::Status;
using nlohmann::json;
namespace sjson = gs::solfile::json;

inline constexpr uint8_t kChunkKindC16State = 7;  // non-colliding with solfile kinds 1..6

bool same_file(const std::string& a, const std::string& b) {
  std::error_code ec;
  const bool eq = std::filesystem::equivalent(a, b, ec);
  return !ec && eq;
}

bool same_contents(const solfile::FileInfo& a, const solfile::FileInfo& b) {
  if (a.header_text != b.header_text || a.data_start != b.data_start || a.file_size != b.file_size ||
      a.sections.size() != b.sections.size()) {
    return false;
  }
  for (size_t i = 0; i < a.sections.size(); ++i) {
    const solfile::SectionRef& x = a.sections[i];
    const solfile::SectionRef& y = b.sections[i];
    if (x.name != y.name || x.codec != y.codec || x.street != y.street || x.offset != y.offset ||
        x.length != y.length) {
      return false;
    }
  }
  return true;
}

std::array<uint8_t, 4> inv_suit_map(const std::array<uint8_t, 4>& smap) {
  std::array<uint8_t, 4> inv{};
  for (int s = 0; s < 4; ++s) inv[smap[size_t(s)]] = uint8_t(s);
  return inv;
}

struct StateRec {
  uint32_t node = 0;
  int board = 0;
};

template <class F>
void resume_step(F&& f) {
  try {
    f();
  } catch (const session::BuildError&) {
    throw;
  } catch (const std::bad_alloc&) {
    throw;
  } catch (const solfile::FormatError& e) {
    throw session::BuildError(Code::kFormat, e.what());
  } catch (const sjson::ParseError& e) {
    throw session::BuildError(Code::kFormat, std::string("gs.sol: ") + e.what());
  } catch (const json::exception& e) {
    throw session::BuildError(Code::kFormat, std::string("gs.sol: ") + e.what());
  } catch (const std::invalid_argument& e) {
    throw session::BuildError(Code::kFormat, std::string("gs.sol: ") + e.what());
  } catch (const std::runtime_error& e) {
    throw session::BuildError(Code::kIo, e.what());
  }
}

struct FullStateMeta {
  bool compressed_16bit = false;
  uint32_t iteration = 0;
  DcfrParams dcfr{};
  std::string header_state_json;
};

// Validates header["state"] of a Full save. Throws solfile::FormatError on missing or malformed fields.
FullStateMeta validate_header_state(const sjson::Value& header) {
  const sjson::Value* st = header.find("state");
  if (!st || !st->is_object()) {
    throw solfile::FormatError("gs.sol: Full save header missing state object");
  }
  FullStateMeta out;
  try {
    out.compressed_16bit = (*st)["compressed_16bit"].as_bool("state.compressed_16bit");
    const std::string& dtype = (*st)["dtype"].as_string("state.dtype");
    const char* expected_dtype = out.compressed_16bit ? "c16" : "f32";
    if (dtype != expected_dtype) {
      throw solfile::FormatError("gs.sol: header state.dtype \"" + dtype + "\" does not match compressed_16bit");
    }
    const int64_t it = (*st)["iteration"].as_int("state.iteration");
    if (it < 0 || it > int64_t(UINT32_MAX)) {
      throw solfile::FormatError("gs.sol: header state.iteration out of range");
    }
    out.iteration = uint32_t(it);
    const sjson::Value* dj = st->find("dcfr");
    if (!dj || !dj->is_object()) {
      throw solfile::FormatError("gs.sol: header state missing dcfr object");
    }
    const double a = (*dj)["alpha"].as_number("state.dcfr.alpha");
    const double b = (*dj)["beta"].as_number("state.dcfr.beta");
    const double g = (*dj)["gamma"].as_number("state.dcfr.gamma");
    out.dcfr.alpha = float(a);
    out.dcfr.beta = float(b);
    out.dcfr.gamma = float(g);
    if (!std::isfinite(out.dcfr.alpha) || !std::isfinite(out.dcfr.beta) || !std::isfinite(out.dcfr.gamma)) {
      throw solfile::FormatError("gs.sol: header state.dcfr has non-finite parameter");
    }
    out.dcfr.reset_at_powers_of_4 = (*dj)["reset_at_powers_of_4"].as_bool("state.dcfr.reset_at_powers_of_4");
  } catch (const std::invalid_argument& e) {
    throw solfile::FormatError(std::string("gs.sol: bad header state: ") + e.what());
  }
  out.header_state_json = sjson::canonical(*st);
  return out;
}

// Validates that Full save state/* sections exist with expected codecs, parses state/meta,
// and cross-checks state/meta against header["state"]. Throws solfile::FormatError on mismatch/corruption.
FullStateMeta validate_full_state_sections(const solfile::FileInfo& fi) {
  FullStateMeta hdr = validate_header_state(fi.header);
  const solfile::SectionRef* meta_sec = fi.find("state/meta");
  const solfile::SectionRef* reg_sec = fi.find("state/regrets");
  const solfile::SectionRef* cum_sec = fi.find("state/cum_strategy");
  if (!meta_sec) throw solfile::FormatError("gs.sol: missing required Full save section state/meta");
  if (!reg_sec) throw solfile::FormatError("gs.sol: missing required Full save section state/regrets");
  if (!cum_sec) throw solfile::FormatError("gs.sol: missing required Full save section state/cum_strategy");
  if (meta_sec->codec != "json") {
    throw solfile::FormatError("gs.sol: state/meta must have codec json (got " + meta_sec->codec + ")");
  }
  if (reg_sec->codec != "chunked") {
    throw solfile::FormatError("gs.sol: state/regrets must have codec chunked (got " + reg_sec->codec + ")");
  }
  if (cum_sec->codec != "chunked") {
    throw solfile::FormatError("gs.sol: state/cum_strategy must have codec chunked (got " + cum_sec->codec + ")");
  }

  const std::string meta_bytes = solfile::read_section(fi, *meta_sec);
  json meta;
  try {
    meta = json::parse(meta_bytes);
  } catch (const json::exception& e) {
    throw solfile::FormatError(std::string("gs.sol: state/meta is not valid JSON: ") + e.what());
  }
  if (!meta.is_object()) throw solfile::FormatError("gs.sol: state/meta must be a JSON object");
  if (!meta.contains("compressed_16bit") || !meta["compressed_16bit"].is_boolean()) {
    throw solfile::FormatError("gs.sol: state/meta missing boolean compressed_16bit");
  }
  const bool meta_c16 = meta["compressed_16bit"].get<bool>();
  if (!meta.contains("iteration") || !meta["iteration"].is_number_unsigned()) {
    throw solfile::FormatError("gs.sol: state/meta missing unsigned iteration");
  }
  const uint64_t it64 = meta["iteration"].get<uint64_t>();
  if (it64 > UINT32_MAX) throw solfile::FormatError("gs.sol: state/meta iteration out of range");
  const uint32_t meta_it = uint32_t(it64);

  if (!meta.contains("dcfr") || !meta["dcfr"].is_object()) {
    throw solfile::FormatError("gs.sol: state/meta missing dcfr object");
  }
  const json& dj = meta["dcfr"];
  if (!dj.contains("alpha") || !dj["alpha"].is_number() || !dj.contains("beta") || !dj["beta"].is_number() ||
      !dj.contains("gamma") || !dj["gamma"].is_number() || !dj.contains("reset_at_powers_of_4") ||
      !dj["reset_at_powers_of_4"].is_boolean()) {
    throw solfile::FormatError("gs.sol: state/meta.dcfr is malformed");
  }
  DcfrParams meta_dcfr{};
  meta_dcfr.alpha = dj["alpha"].get<float>();
  meta_dcfr.beta = dj["beta"].get<float>();
  meta_dcfr.gamma = dj["gamma"].get<float>();
  if (!std::isfinite(meta_dcfr.alpha) || !std::isfinite(meta_dcfr.beta) || !std::isfinite(meta_dcfr.gamma)) {
    throw solfile::FormatError("gs.sol: state/meta.dcfr has non-finite parameter");
  }
  meta_dcfr.reset_at_powers_of_4 = dj["reset_at_powers_of_4"].get<bool>();

  if (meta_c16 != hdr.compressed_16bit) {
    throw solfile::FormatError("gs.sol: header state.compressed_16bit does not match state/meta");
  }
  if (meta_it != hdr.iteration) {
    throw solfile::FormatError("gs.sol: header state.iteration does not match state/meta");
  }
  if (meta_dcfr.alpha != hdr.dcfr.alpha || meta_dcfr.beta != hdr.dcfr.beta || meta_dcfr.gamma != hdr.dcfr.gamma ||
      meta_dcfr.reset_at_powers_of_4 != hdr.dcfr.reset_at_powers_of_4) {
    throw solfile::FormatError("gs.sol: header state.dcfr does not match state/meta");
  }
  return hdr;
}

ThreadQos qos_for(api::Performance p) {
  switch (p) {
    case api::Performance::kBackground:
      return ThreadQos::kUtility;
    case api::Performance::kMax:
      return ThreadQos::kUserInteractive;
    case api::Performance::kBalanced:
      break;
  }
  return ThreadQos::kUserInitiated;
}

std::string fmt_gb(uint64_t bytes) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.2f GB", double(bytes) / 1e9);
  return buf;
}

template <class T>
void put_le(std::string& b, T v) {
  char tmp[sizeof(T)];
  std::memcpy(tmp, &v, sizeof(T));
  b.append(tmp, sizeof(T));
}

constexpr std::array<uint8_t, 4> suit_swap_of_pair(int perm_id) {
  constexpr std::array<std::pair<int, int>, kNumSuitPairs> kPairs = {
      {{0, 1}, {0, 2}, {0, 3}, {1, 2}, {1, 3}, {2, 3}}};
  const auto [a, b] = kPairs[size_t(perm_id)];
  return suit_swap(a, b);
}

// 28 bytes per node: exact same encoding as Flop3Backend::tree_mw_bytes.
std::string tree_mw_bytes(const spot::MultiwayTree& t) {
  std::string b;
  b.reserve(t.size() * 28);
  for (uint32_t i = 0; i < t.size(); ++i) {
    const spot::MwNode& n = t.node(i);
    put_le<uint32_t>(b, n.parent < 0 ? 0xFFFFFFFFu : uint32_t(n.parent));
    put_le<uint8_t>(b, uint8_t(n.kind));
    put_le<uint8_t>(b, uint8_t(street_index(n.street) + 1));
    put_le<uint8_t>(b, n.player);
    put_le<uint8_t>(b, uint8_t(n.action.kind));
    put_le<uint8_t>(b, n.num_children);
    put_le<uint8_t>(b, uint8_t(n.runout ? 1u : 0u));
    put_le<uint16_t>(b, n.folded);
    put_le<uint32_t>(b, uint32_t(n.action.amount));
    for (int p = 0; p < kPlayers; ++p) put_le<uint32_t>(b, uint32_t(n.commit[size_t(p)]));
  }
  return b;
}

std::string mw3_hands_bytes(const std::array<PrivateHands, kPlayers>& hands) {
  std::string b;
  for (int p = 0; p < kPlayers; ++p) {
    const auto& hs = hands[size_t(p)].hands;
    const auto& ws = hands[size_t(p)].weights;
    put_le<uint32_t>(b, uint32_t(hs.size()));
    for (const Hole& h : hs) put_le<uint16_t>(b, uint16_t(combo_index(h)));
    for (float w : ws) put_le<float>(b, w);
  }
  return b;
}

std::string mw3_hands_bytes(const Mw3Solver& s) {
  std::string b;
  for (int p = 0; p < kPlayers; ++p) {
    const auto& hs = s.hands(p);
    const auto& ws = s.initial_weights(p);
    put_le<uint32_t>(b, uint32_t(hs.size()));
    for (const Hole& h : hs) put_le<uint16_t>(b, uint16_t(combo_index(h)));
    for (float w : ws) put_le<float>(b, w);
  }
  return b;
}

std::string mw3_boards_bytes(const Mw3Layout& L) {
  std::string b;
  const uint32_t nt = uint32_t(L.num_boards(Street::kTurn));
  const uint32_t nr = uint32_t(L.num_boards(Street::kRiver));
  b.reserve(8 + size_t(nt) * 4 + size_t(nr) * 5);
  put_le<uint32_t>(b, nt);
  for (uint32_t i = 0; i < nt; ++i) {
    const auto& bi = L.board(Street::kTurn, int(i));
    for (int c = 0; c < 4; ++c) put_le<uint8_t>(b, bi.cards[size_t(c)]);
  }
  put_le<uint32_t>(b, nr);
  for (uint32_t i = 0; i < nr; ++i) {
    const auto& bi = L.board(Street::kRiver, int(i));
    for (int c = 0; c < 5; ++c) put_le<uint8_t>(b, bi.cards[size_t(c)]);
  }
  return b;
}

std::vector<uint32_t> mw3_street_decisions(const spot::MultiwayTree& tree, Street street) {
  std::vector<uint32_t> out;
  for (uint32_t i = 0; i < tree.size(); ++i) {
    const spot::MwNode& n = tree.node(i);
    if (n.kind == NodeKind::kDecision && n.street == street) out.push_back(i);
  }
  return out;
}

std::vector<StateRec> build_state_records(const spot::MultiwayTree& tree, const Mw3Layout& L) {
  std::vector<StateRec> recs;
  recs.reserve(size_t(L.memory().decision_instances));
  for (Street st : {Street::kFlop, Street::kTurn, Street::kRiver}) {
    const std::vector<uint32_t> nodes = mw3_street_decisions(tree, st);
    const int nb = L.num_boards(st);
    for (uint32_t node : nodes) {
      for (int b = 0; b < nb; ++b) {
        recs.push_back({node, b});
      }
    }
  }
  return recs;
}

bool known_mw3_required(const std::string& n) {
  return n == "tree/mw" || n == "hands" || n == "boards" || n == "strategy/flop" || n == "strategy/turn" ||
         n == "strategy/river" || n == "summary/root";
}

RakeRule rake_of(const spot::MultiwaySpot& ms) {
  RakeRule rake;
  rake.rate = ms.rake_pct / 100.0;
  rake.cap = ms.rake_cap ? (*ms.rake_cap / ms.chip_unit) : std::numeric_limits<double>::infinity();
  rake.no_flop_no_drop = ms.no_flop_no_drop;
  return rake;
}

uint64_t estimate_rank_bytes(const Mw3MemoryEstimate& est, const std::array<std::vector<Hole>, kPlayers>& holes) {
  const uint64_t nh_sum = uint64_t(holes[0].size() + holes[1].size() + holes[2].size());
  constexpr uint64_t kBytesPerHand = sizeof(HandRank) + sizeof(uint16_t) + sizeof(Mw3SortedHand);
  return uint64_t(std::max<int64_t>(1, est.boards[2])) * nh_sum * kBytesPerHand;
}

struct CheckedSpot {
  std::string normalized;
  std::string key;
  spot::MultiwaySpot ms;
};

class Mw3Backend final : public session::SolveBackend {
 public:
  explicit Mw3Backend(bool loaded) : loaded_(loaded) {}

  // ---- Build ----
  void build(const session::BuildRequest& req, const PhaseFn& set_phase, const LogFn& log) override {
    if (loaded_) throw std::logic_error("a loaded solution cannot be rebuilt");
    memory_bytes_.store(0, std::memory_order_relaxed);
    solver_.reset();
    tree_.reset();
    node_val_cache_.clear();
    pot3_cache_.clear();
    pot3_it_ = UINT32_MAX;
    parent_solution_id_.clear();
    derived_from_.clear();
    set_phase("tree");

    eopt_ = parse_mw3_engine_json(req.options.engine_json);
    derived_from_ = eopt_.derived_from_json;

    std::optional<solfile::FileInfo> resume_fi;
    DcfrParams dcfr_params{};
    uint32_t resume_iteration = 0;
    std::string spot_source = req.spot_json;
    std::string resume_spot_key;
    std::string resume_tree_fp;

    if (!eopt_.resume_file.empty()) {
      resume_step([&] {
        resume_fi = solfile::read_container(eopt_.resume_file, known_mw3_required);
        const sjson::Value& h = resume_fi->header;
        const std::string game = h["game"].as_string("game");
        if (game != kGameMw3Postflop) {
          throw solfile::FormatError("gs.sol: not an mw3_postflop solution (game " + game + ")");
        }
        if (h["seats"].as_int("seats") != kPlayers) {
          throw solfile::FormatError("gs.sol: an mw3_postflop solution must have 3 seats");
        }
        const sjson::Value* mode_v = h.find("save_mode");
        const std::string mode = (mode_v && mode_v->is_string()) ? mode_v->as_string() : std::string("standard");
        if (mode != "full") {
          throw session::BuildError(Code::kUnsupported,
                                    "not a Full save (save_mode " + mode + "): only Full saves can continue solving");
        }
        for (const char* req_sec : {"tree/mw", "hands", "summary/root"}) {
          if (!resume_fi->find(req_sec)) {
            throw solfile::FormatError(std::string("gs.sol: missing required Full save section ") + req_sec);
          }
        }
        const sjson::Value& lay = h["layout"];
        if (!lay.is_object()) throw solfile::FormatError("gs.sol: header missing layout");
        const bool file_iso = lay["isomorphism"].as_bool("layout.isomorphism");
        if (lay["quant"].as_string("layout.quant") != "u16") {
          throw solfile::FormatError("gs.sol: mw3_postflop layout.quant must be u16");
        }

        const FullStateMeta fsm = validate_full_state_sections(*resume_fi);
        const bool file_c16 = fsm.compressed_16bit;
        resume_iteration = fsm.iteration;
        dcfr_params = fsm.dcfr;

        if (eopt_.isomorphism_given && eopt_.isomorphism != file_iso) {
          throw session::BuildError(Code::kUnsupported,
                                    "cannot change isomorphism when resuming a Full save");
        }
        if (eopt_.compressed_16bit_given && eopt_.compressed_16bit != file_c16) {
          throw session::BuildError(Code::kUnsupported,
                                    "cannot change compressed_16bit when resuming a Full save");
        }
        eopt_.isomorphism = file_iso;
        eopt_.compressed_16bit = file_c16;

        if (const sjson::Value* id = h.find("solution_id"); id && id->is_string()) {
          parent_solution_id_ = id->as_string();
        }
        if (derived_from_.empty()) {
          if (const sjson::Value* pv = h.find("provenance"); pv && pv->is_object()) {
            if (const sjson::Value* df = pv->find("derived_from"); df && df->is_object()) {
              derived_from_ = sjson::canonical(*df);
            }
          }
        }
        const sjson::Value* sp = h.find("spot");
        if (!sp || !sp->is_object()) throw solfile::FormatError("gs.sol: header missing spot");
        spot_source = sjson::canonical(*sp);
        if (const sjson::Value* sk = h.find("spot_key"); sk && sk->is_string()) {
          resume_spot_key = sk->as_string();
        }
        if (const sjson::Value* tr = h.find("tree"); tr && tr->is_object()) {
          if (const sjson::Value* fp = tr->find("fingerprint"); fp && fp->is_string()) {
            resume_tree_fp = fp->as_string();
          }
        }
      });
    }

    const spot::CheckResult cr = spot::check_multiway(spot_source);
    if (const api::Diagnostic* e = cr.first_error()) {
      if (resume_fi) {
        throw session::BuildError(Code::kFormat, "gs.sol: stored spot is invalid: " + e->pointer + ": " + e->message);
      }
      if (cr.legacy) throw session::BuildError(Code::kFormat, spot::kLegacySpotMessage);
      throw std::invalid_argument((e->pointer.empty() ? std::string("/") : e->pointer) + ": " + e->message);
    }
    if (!cr.mw) {
      if (resume_fi) {
        throw session::BuildError(Code::kFormat, "gs.sol: stored spot is not a three-seat postflop spot");
      }
      throw std::invalid_argument("/seats: not a three-seat postflop spot");
    }
    for (const api::Diagnostic& d : cr.diagnostics) {
      if (d.severity == 1) log("Warning: " + d.pointer + ": " + d.message);
    }

    spot_ = {cr.normalized_json, resume_spot_key.empty() ? cr.spot_key : resume_spot_key, *cr.mw};
    tree_ = std::make_unique<spot::MultiwayTree>(spot_.ms.tree);

    const CardMask bm = mask_of(spot_.ms.board);
    std::array<PrivateHands, kPlayers> hands;
    std::array<std::vector<Hole>, kPlayers> holes;
    std::array<std::vector<float>, kPlayers> weights;
    for (int p = 0; p < kPlayers; ++p) {
      hands[size_t(p)] = private_hands(spot_.ms.ranges[size_t(p)], bm);
      if (hands[size_t(p)].hands.empty()) {
        if (resume_fi) {
          throw session::BuildError(Code::kFormat,
                                    "gs.sol: stored spot has empty range for seat " + std::to_string(p));
        }
        const std::string ptr = "/seats/" + std::to_string(p) + "/range";
        throw spot::SpotError(ptr, ptr + ": no hand of the range is left on this board");
      }
      holes[size_t(p)] = hands[size_t(p)].hands;
      weights[size_t(p)] = hands[size_t(p)].weights;
    }

    if (resume_fi) {
      resume_step([&] {
        const std::string stored_tree = solfile::read_section(*resume_fi, *resume_fi->find("tree/mw"));
        if (!resume_tree_fp.empty() && solfile::fingerprint(stored_tree) != resume_tree_fp) {
          throw solfile::FormatError("gs.sol: tree/mw fingerprint mismatch");
        }
        if (stored_tree != tree_mw_bytes(*tree_)) {
          throw solfile::FormatError("gs.sol: tree/mw does not match the stored spot's tree");
        }
        if (solfile::read_section(*resume_fi, *resume_fi->find("hands")) != mw3_hands_bytes(hands)) {
          throw solfile::FormatError("gs.sol: hands section does not match the stored spot's ranges");
        }
      });
    }

    const Mw3MemoryEstimate est =
        estimate_mw3_memory(*tree_, spot_.ms.board, holes, weights, {eopt_.isomorphism, eopt_.compressed_16bit});
    const uint64_t rank_bytes = estimate_rank_bytes(est, holes);
    const uint64_t arena_bytes = eopt_.compressed_16bit ? uint64_t(est.total_bytes_c16) : uint64_t(est.total_bytes_f32);
    const uint64_t needed = arena_bytes + rank_bytes;
    const uint64_t avail =
        eopt_.test_available_bytes > 0 ? eopt_.test_available_bytes : platform::available_memory_bytes();

    {
      char buf[300];
      std::snprintf(buf, sizeof buf,
                    "Building tree... 3-way %s spot: %zu nodes, decisions %lld / %lld / %lld, boards %lld / %lld / "
                    "%lld; hands %zu / %zu / %zu; %s",
                    street_name(spot_.ms.street), tree_->size(), (long long)est.decisions[0],
                    (long long)est.decisions[1], (long long)est.decisions[2], (long long)est.boards[0],
                    (long long)est.boards[1], (long long)est.boards[2], holes[0].size(), holes[1].size(),
                    holes[2].size(), fmt_gb(needed).c_str());
      log(buf);
    }

    if (needed > avail) {
      const std::string m =
          "this spot needs " + fmt_gb(needed) + " of memory, " + fmt_gb(avail) + " is available";
      if (eopt_.memory_check) {
        throw session::BuildError(Code::kOutOfMemory,
                                  m + " (narrow the ranges or the tree, enable compressed_16bit, or set "
                                      "memory_check: false)");
      }
      log("Warning: " + m + "; memory_check is off");
    }

    set_phase("allocating");
    const ThreadQos qos = qos_for(req.options.perf);
    set_current_thread_qos(qos);

    Mw3SolverOptions solver_opts;
    solver_opts.use_isomorphism = eopt_.isomorphism;
    solver_opts.compressed_16bit = eopt_.compressed_16bit;
    solver_opts.browse_only = false;
    solver_opts.dcfr = dcfr_params;
    solver_opts.rake = rake_of(spot_.ms);
    solver_opts.num_threads = req.options.threads;
    solver_opts.qos = qos;

    try {
      solver_ = std::make_unique<Mw3Solver>(*tree_, spot_.ms.board, std::move(hands), solver_opts);
    } catch (const std::invalid_argument& e) {
      if (resume_fi) {
        throw session::BuildError(Code::kFormat, std::string("gs.sol: ") + e.what());
      }
      throw;
    }
    memory_bytes_.store(uint64_t(solver_->memory_bytes()), std::memory_order_relaxed);

    if (resume_fi) {
      resume_step([&] {
        if (tree_->config().initial_street != Street::kRiver) {
          const solfile::SectionRef* bs = resume_fi->find("boards");
          if (!bs) throw solfile::FormatError("gs.sol: missing required section boards");
          if (solfile::read_section(*resume_fi, *bs) != mw3_boards_bytes(solver_->layout())) {
            throw solfile::FormatError("gs.sol: boards section does not match solver layout");
          }
        } else if (resume_fi->find("boards")) {
          throw solfile::FormatError("gs.sol: unexpected boards section for river root");
        }

        const Mw3Layout& L = solver_->layout();
        Arena& arena = solver_->state_arena();
        const bool c16 = solver_->compressed_16bit();
        const uint8_t kind = c16 ? kChunkKindC16State : solfile::kChunkKindState;
        const std::vector<StateRec> recs = build_state_records(*tree_, L);

        auto rec_size = [&](uint64_t rec_idx) -> size_t {
          const auto [node, b] = recs[size_t(rec_idx)];
          (void)b;
          const spot::MwNode& n = tree_->node(node);
          const size_t k = size_t(n.num_children);
          const size_t nh = size_t(solver_->num_hands(int(n.player)));
          return c16 ? (sizeof(float) + k * nh * sizeof(int16_t)) : (k * nh * sizeof(float));
        };

        auto restore_region = [&](const solfile::SectionRef& sec, bool is_regret) {
          solfile::read_chunked(
              *resume_fi, sec, kind, uint64_t(recs.size()), rec_size,
              [&](uint64_t rec_idx, const char* bytes) {
                const auto [node, b] = recs[size_t(rec_idx)];
                const spot::MwNode& n = tree_->node(node);
                const int k = int(n.num_children);
                const size_t nh = size_t(solver_->num_hands(int(n.player)));
                const size_t st = size_t(L.strategy_stride(int(n.player)));
                const size_t off = is_regret ? L.regret_offset(node, b) : L.cum_offset(node, b);
                if (!c16) {
                  float* dst = arena.at<float>(off);
                  for (int a = 0; a < k; ++a) {
                    float* row = dst + size_t(a) * st;
                    std::memcpy(row, bytes, nh * sizeof(float));
                    bytes += nh * sizeof(float);
                    for (size_t h_idx = 0; h_idx < nh; ++h_idx) {
                      if (!std::isfinite(row[h_idx]) || (!is_regret && row[h_idx] < 0.f)) {
                        throw solfile::FormatError(std::string("gs.sol: ") + sec.name + " holds an invalid " +
                                                   (is_regret ? "regret" : "cumulative strategy") + " value");
                      }
                    }
                    if (st > nh) std::fill(row + nh, row + st, 0.f);
                  }
                } else {
                  uint8_t* blk = arena.at<uint8_t>(off);
                  float scale = 0.f;
                  std::memcpy(&scale, bytes, sizeof(float));
                  if (!std::isfinite(scale) || scale < 0.f) {
                    throw solfile::FormatError(std::string("gs.sol: ") + sec.name + " holds an invalid c16 scale");
                  }
                  if (scale == 0.f) scale = 0.f;
                  std::memcpy(blk, &scale, sizeof(float));
                  bytes += sizeof(float);
                  if (kC16HeaderBytes > sizeof(float)) {
                    std::memset(blk + sizeof(float), 0, kC16HeaderBytes - sizeof(float));
                  }
                  uint16_t* q = reinterpret_cast<uint16_t*>(blk + kC16HeaderBytes);
                  for (int a = 0; a < k; ++a) {
                    uint16_t* row = q + size_t(a) * st;
                    std::memcpy(row, bytes, nh * sizeof(uint16_t));
                    bytes += nh * sizeof(uint16_t);
                    if (st > nh) std::fill(row + nh, row + st, uint16_t(0));
                  }
                }
              },
              /*require_checksum=*/true);
        };

        restore_region(*resume_fi->find("state/regrets"), true);
        restore_region(*resume_fi->find("state/cum_strategy"), false);
        solver_->set_iterations(resume_iteration);

        char buf[160];
        std::snprintf(buf, sizeof buf, "Restored the solver state at iteration %u (%s)", resume_iteration,
                      c16 ? "c16" : "f32");
        log(buf);
      });
    }

    init_street_base();
    init_combo_maps();

    measured_it_ = UINT32_MAX;
    have_ev_ = false;
    ev_it_ = 0;
    ev_solver_it_ = UINT32_MAX;
    ev_.fill(0.0);
    metrics_.clear();

    {
      char buf[200];
      std::snprintf(buf, sizeof buf, "Allocated %s (arena %s, %s, iso %s), %d threads",
                    fmt_gb(solver_->memory_bytes()).c_str(), fmt_gb(solver_->arena_bytes()).c_str(),
                    solver_->compressed_16bit() ? "c16" : "f32", eopt_.isomorphism ? "on" : "off",
                    solver_->num_threads());
      log(buf);
    }
  }

  std::string backend_name() const override { return "cpu"; }
  uint64_t memory_bytes() const override { return memory_bytes_.load(std::memory_order_relaxed); }

  api::Capabilities capabilities() const override {
    api::Capabilities c = mw3_engine_info().caps;
    if (tree_) {
      c.limits = {spot_.ms.tree.limit == BetLimit::kPotLimit ? "pl" : "nl"};
    }
    c.isomorphism = eopt_.isomorphism;
    if (loaded_) {
      c.resumable = (loaded_mode_ == "full");
      c.save_modes = (1u << uint32_t(SaveMode::kStandard)) | (1u << uint32_t(SaveMode::kLean)) |
                     (loaded_mode_ == "full" ? (1u << uint32_t(SaveMode::kFull)) : 0u);
    } else {
      c.resumable = true;
      c.save_modes = (1u << uint32_t(SaveMode::kStandard)) | (1u << uint32_t(SaveMode::kFull)) |
                     (1u << uint32_t(SaveMode::kLean));
    }
    return c;
  }

  std::string spot_json() const override { return spot_.normalized; }

  std::string provenance_json() const override {
    if (loaded_) return loaded_provenance_;
    json p = {
        {"engine", kMw3EngineId},
        {"version", build_info()},
        {"backend", "cpu"},
        {"game", kGameMw3Postflop},
        {"options",
         {{"isomorphism", eopt_.isomorphism},
          {"compressed_16bit", eopt_.compressed_16bit},
          {"memory_check", eopt_.memory_check}}},
        {"threads", threads()},
    };
    if (solver_) p["iterations"] = solver_->iterations();
    if (!parent_solution_id_.empty()) p["parent_solution_id"] = parent_solution_id_;
    if (!derived_from_.empty()) p["derived_from"] = json::parse(derived_from_);
    return p.dump();
  }

  // ---- Solve ----
  void set_performance(api::Performance perf, int32_t threads) override {
    set_current_thread_qos(qos_for(perf));
    if (solver_ && !loaded_) {
      solver_->set_num_threads(threads, qos_for(perf));
      memory_bytes_.store(uint64_t(solver_->memory_bytes()), std::memory_order_relaxed);
    }
  }

  int32_t threads() const override { return solver_ ? int32_t(solver_->num_threads()) : 0; }

  void iterate(uint32_t n) override {
    if (loaded_) throw std::logic_error("a loaded solution cannot iterate");
    solver_->iterate(int(n));
  }

  uint32_t iteration() const override {
    if (loaded_) return loaded_iteration_;
    return solver_ ? solver_->iterations() : 0;
  }

  api::MetricVec measure() override {
    if (loaded_ && !metrics_.empty()) return metrics_;
    const uint32_t it = iteration();
    if (!loaded_ && it == measured_it_ && !metrics_.empty()) return metrics_;

    const Mw3EvalResult e = solver_->evaluate();
    const double cu = spot_.ms.chip_unit;
    const double pot = std::max(1.0, double(tree_->config().starting_pot));

    for (int s = 0; s < kPlayers; ++s) ev_[size_t(s)] = e.current_values[size_t(s)] * cu;

    api::MetricVec m;
    m.push_back({"exploitability_pct", e.mean_gain_pct, it});
    m.push_back({"nash_conv_pct", e.nash_conv_pct, it});
    m.push_back({"exploitability_chips", (e.nash_conv / 3.0) * cu, it});
    for (int s = 0; s < kPlayers; ++s) {
      m.push_back({"gain_pct_seat" + std::to_string(s), 100.0 * e.gains[size_t(s)] / pot, it});
    }
    for (int s = 0; s < kPlayers; ++s) {
      m.push_back({"ev_seat" + std::to_string(s), ev_[size_t(s)], it});
    }

    measured_it_ = it;
    metrics_ = m;
    return m;
  }

  std::string primary_metric() const override { return "exploitability_pct"; }

  // ---- Values ----
  void value_pass() override {
    if (loaded_ || !solver_) return;
    const std::array<std::vector<float>, kPlayers> init_reach = {
        solver_->initial_weights(0), solver_->initial_weights(1), solver_->initial_weights(2)};
    Mw3NodeValues rv = solver_->node_values(0, 0, init_reach);
    const double cu = spot_.ms.chip_unit;
    for (int p = 0; p < kPlayers; ++p) {
      ev_[size_t(p)] = rv.seat_ev[size_t(p)] * cu;
    }
    const uint32_t cur_it = iteration();
    const uint32_t vit = std::max<uint32_t>(1, cur_it);
    node_val_cache_.clear();
    node_val_cache_.emplace("-", CachedNodeVal{std::move(rv), cur_it, vit});
    pot3_cache_.clear();
    pot3_it_ = UINT32_MAX;
    have_ev_ = true;
    ev_solver_it_ = cur_it;
    ev_it_ = vit;
  }

  uint32_t values_iteration() const override { return ev_it_; }

  // ---- Queries ----
  session::PathResolution resolve(const std::string& path) override {
    session::PathResolution r;
    const Walk w = walk(path, r.status);
    if (w.empty()) return r;
    r.display_path = w.paths.back();
    r.resolved_path = w.resolved_paths.back();
    r.suit_perm = w.suit_maps.back();
    return r;
  }

  api::LineResult line(const std::string& path) override {
    api::LineResult r;
    const Walk w = walk(path, r.status);
    if (w.empty()) return r;
    LineEval ev(w);
    for (size_t i = 0; i < w.size(); ++i) r.nodes.push_back(header(ev, i, false));
    return r;
  }

  NodeView node(const NodeQuery& q) override {
    refresh_values(q);
    NodeView v;
    const Walk w = walk(q.path, v.status);
    if (w.empty()) return v;
    LineEval ev(w);
    fill(ev, q, v);
    return v;
  }

  api::NavResult navigate(const NodeQuery& q) override {
    refresh_values(q);
    api::NavResult r;
    const Walk w = walk(q.path, r.status);
    if (w.empty()) return r;
    LineEval ev(w);
    if (q.with_line) {
      for (size_t i = 0; i < w.size(); ++i) r.line.push_back(header(ev, i, (q.fields & api::kLineFreq) != 0));
    }
    fill(ev, q, r.node);
    return r;
  }

  api::ChanceView chance(const std::string& path) override {
    api::ChanceView v;
    const Walk w = walk(path, v.status);
    if (w.empty()) return v;
    const size_t last = w.size() - 1;
    v.path = w.paths[last];
    const spot::MwNode& tn = tree_->node(w.nodes[last]);
    if (tn.kind != gs::NodeKind::kChance) {
      v.status = {Code::kInvalidArgument, "not a chance node", v.path};
      return v;
    }
    v.street = api::Street(street_index(tn.street) + 2);
    v.cards_per_deal = 1;
    const auto& smap = w.suit_maps[last];
    std::array<uint8_t, 4> inv{};
    for (int s = 0; s < 4; ++s) inv[smap[size_t(s)]] = uint8_t(s);
    const CardMask bm = board_mask(w, last);
    const ChanceOutcomes& oc = solver_->layout().outcomes(tn.street, w.boards[last]);
    for (int c = 0; c < kNumCards; ++c) {
      api::CardOutcome co;
      co.card = c;
      if ((bm >> c) & 1) {
        co.state = api::CardState::kDead;
        co.representative = -1;
        v.cards.push_back(co);
        continue;
      }
      const Card sc = permute_suit(Card(c), smap);
      Card rep = kNoCard;
      for (Card x : oc.dealt) {
        if (x == sc) {
          rep = sc;
          break;
        }
      }
      if (rep == kNoCard) {
        for (const IsoChild& ic : oc.iso) {
          if (ic.card == sc) {
            rep = oc.dealt[ic.rep];
            break;
          }
        }
      }
      if (rep == kNoCard) {
        co.state = api::CardState::kDead;
        co.representative = -1;
      } else {
        co.representative = int(permute_suit(rep, inv));
        co.state = co.representative == c ? api::CardState::kDealt : api::CardState::kIsomorphic;
      }
      v.cards.push_back(co);
    }
    return v;
  }

  std::string canonical_path(const std::string& any_form, Status& out) override {
    std::string p = any_form;
    const std::string scheme = "isolver://open?";
    if (p.rfind(scheme, 0) == 0) {
      const size_t k = p.find("path=");
      p = k == std::string::npos ? "-" : p.substr(k + 5, p.find('&', k) - (k + 5));
    }
    if (p.rfind("r:", 0) == 0) {
      out = {Code::kUnsupported, "legacy r: node ids are not supported for three-way spots", p};
      return {};
    }
    const Walk w = walk(p, out);
    return w.empty() ? std::string() : w.paths.back();
  }

  api::HandRow hand_row(const std::string& path, int32_t combo, bool want_values) override {
    if (want_values) return SolveBackend::hand_row(path, combo, true);
    api::HandRow out;
    out.path = path;
    out.combo = combo;
    if (combo < 0 || combo >= api::kNumCombos) {
      out.status = {Code::kInvalidArgument, "combo out of range (expected 0..1325)", path};
      return out;
    }
    const Walk w = walk(path, out.status);
    if (w.empty()) return out;
    const size_t last = w.size() - 1;
    out.path = w.paths[last];
    const uint32_t node = w.nodes[last];
    const spot::MwNode& tn = tree_->node(node);
    if (tn.kind != gs::NodeKind::kDecision) {
      out.status = {Code::kInvalidArgument, "not a decision node", out.path};
      return out;
    }

    const int actor = int(tn.player);
    const int A = int(tn.num_children);
    out.actor = actor;
    out.actions.reserve(size_t(A));
    for (int a = 0; a < A; ++a) out.actions.push_back(action_of(node, a));

    const CardMask bm = board_mask(w, last);
    const bool blocked = (combo_mask(combo) & bm) != 0;
    const Hole disp_hole = combo_hole(combo);
    const auto& cmap = combo_to_hand_[size_t(actor)];
    const size_t nh = size_t(solver_->num_hands(actor));

    float r = blocked ? 0.f : spot_.ms.ranges[size_t(actor)].weights()[size_t(combo)];
    std::vector<float> st_buf;
    if (r > 0.f) {
      for (size_t i = 0; i < last; ++i) {
        if (actor_of(w, i) != actor) continue;
        const uint32_t ni = w.nodes[i];
        const Hole mh = permute_suit(disp_hole, w.suit_maps[i]);
        const int ci = cmap[size_t(combo_index(mh))];
        if (ci < 0) {
          r = 0.f;
          break;
        }
        const size_t k = size_t(tree_->node(ni).num_children);
        st_buf.resize(k * nh);
        solver_->average_strategy(ni, w.boards[i], st_buf.data());
        r *= st_buf[size_t(taken(w, i)) * nh + size_t(ci)];
        if (!(r > 0.f)) {
          r = 0.f;
          break;
        }
      }
    }

    out.reach = r;
    out.present = r > 0.f;
    out.probs.assign(size_t(A), 0.f);
    if (out.present) {
      const Hole mh = permute_suit(disp_hole, w.suit_maps[last]);
      const int ci = cmap[size_t(combo_index(mh))];
      if (ci >= 0) {
        st_buf.resize(size_t(A) * nh);
        solver_->average_strategy(node, w.boards[last], st_buf.data());
        for (int a = 0; a < A; ++a) out.probs[size_t(a)] = st_buf[size_t(a) * nh + size_t(ci)];
      }
    }
    return out;
  }

  // ---- Save ----
  SaveResult save(const std::string& file, SaveMode mode, const session::SaveContext& ctx) override {
    SaveResult r;
    if (!solver_ || !tree_) {
      r.status = {Code::kInvalidArgument, "nothing to save: no solve", ""};
      return r;
    }
    if (mode != SaveMode::kStandard && mode != SaveMode::kFull && mode != SaveMode::kLean) {
      r.status = {Code::kUnsupported, "only Standard, Full, and Lean save modes are supported by mw3_postflop", ""};
      return r;
    }
    if (loaded_ && mode == SaveMode::kFull && loaded_mode_ != "full") {
      r.status = {Code::kUnsupported,
                  "only a Full file can be saved as Full (this file is " + loaded_mode_ + ": no solver state)",
                  ""};
      return r;
    }
    try {
      // If Save As Full on an opened file, verify the source file on disk is unchanged and read its state sections.
      std::vector<solfile::ContainerSection> copied_state;
      std::string copied_state_hdr;
      if (loaded_ && mode == SaveMode::kFull) {
        if (loaded_state_json_.empty()) {
          r.status = {Code::kUnsupported, "only a Full file can be saved as Full (no state in header)", ""};
          return r;
        }
        for (const char* req_s : {"state/meta", "state/regrets", "state/cum_strategy"}) {
          if (!loaded_fi_.find(req_s)) {
            r.status = {Code::kUnsupported,
                        std::string("only a Full file can be saved as Full (no ") + req_s + ")", ""};
            return r;
          }
        }
        const Status changed = {Code::kIo,
                                "the opened file " + loaded_fi_.path +
                                    " changed on disk since it was opened: open it again to save it as Full",
                                ""};
        auto unchanged = [&] {
          try {
            return same_contents(solfile::read_container(loaded_fi_.path, known_mw3_required), loaded_fi_);
          } catch (const std::exception&) {
            return false;
          }
        };
        if (!unchanged()) {
          r.status = changed;
          return r;
        }
        copied_state_hdr = loaded_state_json_;
        for (const char* sname : {"state/meta", "state/regrets", "state/cum_strategy"}) {
          const solfile::SectionRef& sref = *loaded_fi_.find(sname);
          copied_state.push_back(
              {sref.name, sref.codec, sref.street, solfile::read_section(loaded_fi_, sref), false});
        }
        if (!unchanged()) {
          r.status = changed;
          return r;
        }
      }

      std::vector<solfile::ContainerSection> secs;
      secs.push_back({"tree/mw", "raw", "", tree_mw_bytes(*tree_), true});
      const std::string tree_fp = solfile::fingerprint(secs.back().bytes);

      secs.push_back({"hands", "raw", "", mw3_hands_bytes(*solver_), true});

      if (tree_->config().initial_street != Street::kRiver) {
        secs.push_back({"boards", "raw", "", mw3_boards_bytes(solver_->layout()), true});
      }

      const bool lean = (mode == SaveMode::kLean);
      const uint8_t strat_kind = lean ? 2 : 1;
      std::vector<float> st_buf;
      std::vector<uint16_t> q16_buf(256);
      std::vector<uint8_t> q8_buf(256);
      for (Street st : {Street::kFlop, Street::kTurn, Street::kRiver}) {
        const std::vector<uint32_t> nodes = mw3_street_decisions(*tree_, st);
        if (nodes.empty()) continue;
        const uint64_t nb = uint64_t(solver_->layout().num_boards(st));
        const uint64_t records = uint64_t(nodes.size()) * nb;
        const char* sname = solfile::section_street(st);
        std::string sec_bytes = solfile::chunked_section(strat_kind, records, [&](uint64_t rec_idx, std::string& out) {
          const uint32_t node = nodes[size_t(rec_idx / nb)];
          const int b = int(rec_idx % nb);
          const spot::MwNode& n = tree_->node(node);
          const int k = int(n.num_children);
          const int nh = solver_->num_hands(int(n.player));
          st_buf.resize(size_t(k) * size_t(nh));
          solver_->average_strategy(node, b, st_buf.data());
          if (lean) {
            out.reserve(size_t(nh) * size_t(k) * sizeof(uint8_t));
            for (int h = 0; h < nh; ++h) {
              solfile::quantize_u8(st_buf.data() + size_t(h), size_t(nh), k, q8_buf.data());
              for (int a = 0; a < k; ++a) put_le<uint8_t>(out, q8_buf[size_t(a)]);
            }
          } else {
            out.reserve(size_t(nh) * size_t(k) * sizeof(uint16_t));
            for (int h = 0; h < nh; ++h) {
              solfile::quantize_u16(st_buf.data() + size_t(h), size_t(nh), k, q16_buf.data());
              for (int a = 0; a < k; ++a) put_le<uint16_t>(out, q16_buf[size_t(a)]);
            }
          }
        });
        secs.push_back({std::string("strategy/") + sname, "chunked", sname, std::move(sec_bytes), true});
      }

      json prov;
      std::string summary;
      if (loaded_) {
        prov = json::parse(loaded_provenance_);
        if (!loaded_id_.empty() && ctx.solution_id != loaded_id_) prov["parent_solution_id"] = loaded_id_;
        summary = loaded_summary_;
      } else {
        const uint32_t it = iteration();
        if (measured_it_ != it) (void)measure();
        const json opts_j = {
            {"isomorphism", eopt_.isomorphism},
            {"compressed_16bit", eopt_.compressed_16bit},
            {"memory_check", eopt_.memory_check},
        };
        prov = json::parse(solfile::make_provenance(ctx.progress, "cpu", opts_j.dump(), it));
        prov["engine"] = kMw3EngineId;
        prov["game"] = kGameMw3Postflop;
        prov["threads"] = threads();
        if (!parent_solution_id_.empty()) prov["parent_solution_id"] = parent_solution_id_;
        if (!derived_from_.empty()) prov["derived_from"] = json::parse(derived_from_);

        json metrics_obj = json::object();
        for (const api::Metric& x : metrics_) {
          if (std::isfinite(x.value)) metrics_obj[x.id] = x.value;
        }
        json root = {
            {"ev", json::array({ev_[0], ev_[1], ev_[2]})},
            {"iteration", it},
            {"metrics", metrics_obj},
        };
        summary = root.dump();
      }
      secs.push_back({"summary/root", "json", "", sjson::canonical(sjson::parse(summary)), true});

      json header_state;
      if (mode == SaveMode::kFull) {
        if (loaded_) {
          header_state = json::parse(copied_state_hdr);
          for (auto& cs : copied_state) secs.push_back(std::move(cs));
        } else {
          const bool c16 = solver_->compressed_16bit();
          const uint32_t it = solver_->iterations();
          const DcfrParams& dcfr = solver_->dcfr_params();
          const json dcfr_j = {
              {"alpha", dcfr.alpha},
              {"beta", dcfr.beta},
              {"gamma", dcfr.gamma},
              {"reset_at_powers_of_4", dcfr.reset_at_powers_of_4},
          };
          const json meta_j = {
              {"compressed_16bit", c16},
              {"dcfr", dcfr_j},
              {"iteration", it},
          };
          header_state = {
              {"compressed_16bit", c16},
              {"dcfr", dcfr_j},
              {"dtype", c16 ? "c16" : "f32"},
              {"iteration", it},
          };
          secs.push_back({"state/meta", "json", "", sjson::canonical(sjson::parse(meta_j.dump())), false});

          const Mw3Layout& L = solver_->layout();
          const Arena& arena = solver_->state_arena();
          const std::vector<StateRec> recs = build_state_records(*tree_, L);
          const uint8_t kind = c16 ? kChunkKindC16State : solfile::kChunkKindState;

          auto write_region = [&](bool is_regret) -> std::string {
            return solfile::chunked_section(
                kind, uint64_t(recs.size()),
                [&](uint64_t rec_idx, std::string& out) {
                  const auto [node, b] = recs[size_t(rec_idx)];
                  const spot::MwNode& n = tree_->node(node);
                  const int k = int(n.num_children);
                  const size_t nh = size_t(solver_->num_hands(int(n.player)));
                  const size_t st = size_t(L.strategy_stride(int(n.player)));
                  const size_t off = is_regret ? L.regret_offset(node, b) : L.cum_offset(node, b);
                  if (!c16) {
                    const float* src = arena.at<float>(off);
                    out.reserve(size_t(k) * nh * sizeof(float));
                    for (int a = 0; a < k; ++a) {
                      out.append(reinterpret_cast<const char*>(src + size_t(a) * st), nh * sizeof(float));
                    }
                  } else {
                    const uint8_t* blk = arena.at<uint8_t>(off);
                    const uint16_t* q = reinterpret_cast<const uint16_t*>(blk + kC16HeaderBytes);
                    out.reserve(sizeof(float) + size_t(k) * nh * sizeof(uint16_t));
                    out.append(reinterpret_cast<const char*>(blk), sizeof(float));
                    for (int a = 0; a < k; ++a) {
                      out.append(reinterpret_cast<const char*>(q + size_t(a) * st), nh * sizeof(uint16_t));
                    }
                  }
                },
                solfile::kZstdLevelState, /*checksum=*/true);
          };

          secs.push_back({"state/regrets", "chunked", "", write_region(true), false});
          secs.push_back({"state/cum_strategy", "chunked", "", write_region(false), false});
        }
      }

      const char* mode_str = (mode == SaveMode::kFull) ? "full" : (mode == SaveMode::kLean) ? "lean" : "standard";
      json h = json::object();
      h["schema"] = solfile::kSchema;
      h["game"] = kGameMw3Postflop;
      h["seats"] = kPlayers;
      h["solution_id"] = ctx.solution_id;
      h["save_mode"] = mode_str;
      if (mode == SaveMode::kFull) h["state"] = header_state;
      h["spot"] = json::parse(spot_.normalized);
      if (!spot_.key.empty()) h["spot_key"] = spot_.key;
      h["provenance"] = prov;
      h["layout"] = {{"isomorphism", eopt_.isomorphism}, {"quant", lean ? "u8" : "u16"}};
      h["tree"] = {{"fingerprint", tree_fp}, {"nodes", tree_->size()}, {"section", "tree/mw"}};

      r = solfile::save_container(file, ctx.solution_id, sjson::parse(h.dump()), secs);
      if (r.status.ok() && loaded_ && same_file(file, loaded_fi_.path)) {
        loaded_mode_ = mode_str;
        try {
          solfile::FileInfo fresh = solfile::read_container(loaded_fi_.path, known_mw3_required);
          std::string fresh_prov = "{}";
          if (const sjson::Value* pv = fresh.header.find("provenance"); pv && pv->is_object()) {
            fresh_prov = sjson::canonical(*pv);
          }
          std::string fresh_id;
          if (const sjson::Value* id = fresh.header.find("solution_id"); id && id->is_string()) {
            fresh_id = id->as_string();
          }
          std::string fresh_state;
          if (mode == SaveMode::kFull) {
            if (const sjson::Value* st = fresh.header.find("state"); st && st->is_object()) {
              fresh_state = sjson::canonical(*st);
            }
          }
          loaded_provenance_ = std::move(fresh_prov);
          loaded_id_ = std::move(fresh_id);
          loaded_state_json_ = std::move(fresh_state);
          loaded_fi_ = std::move(fresh);
        } catch (const std::exception&) {
          // Save succeeded; a later Full Save As will detect any file change cleanly.
        }
      }
    } catch (const std::bad_alloc&) {
      r = SaveResult{};
      r.status = {Code::kOutOfMemory, "out of memory while saving", ""};
    } catch (const std::exception& e) {
      r = SaveResult{};
      r.status = {Code::kInternal, e.what(), ""};
    }
    return r;
  }

  // ---- Open ----
  void load(const std::string& path, bool browse_only = false) {
    (void)browse_only;  // Opened mw3 solutions never iterate and always use cum-only c16 arena.
    const solfile::FileInfo fi = solfile::read_container(path, known_mw3_required);
    const sjson::Value& h = fi.header;

    bool iso = true;
    bool quant_u8 = false;
    std::string mode;
    std::string spot_json;
    std::string spot_key;
    std::string prov_json = "{}";
    std::string sol_id;
    std::string tree_fp_hdr;
    std::string state_json;
    try {
      const std::string game = h["game"].as_string("game");
      if (game != kGameMw3Postflop) {
        throw solfile::FormatError("gs.sol: not an mw3_postflop solution (game " + game + ")");
      }
      if (h["seats"].as_int("seats") != kPlayers) {
        throw solfile::FormatError("gs.sol: an mw3_postflop solution must have 3 seats");
      }
      mode = h["save_mode"].as_string("save_mode");
      if (mode != "standard" && mode != "full" && mode != "lean") {
        if (mode == "no_rivers" || mode == "no_turns" || mode == "preflop_only") {
          throw session::BuildError(Code::kUnsupported, "gs.sol: save_mode \"" + mode + "\" is not supported");
        }
        throw solfile::FormatError("gs.sol: unknown save_mode \"" + mode + "\"");
      }
      const sjson::Value& layout = h["layout"];
      if (!layout.is_object()) throw solfile::FormatError("gs.sol: header missing layout");
      iso = layout["isomorphism"].as_bool("layout.isomorphism");
      const std::string quant = layout["quant"].as_string("layout.quant");
      if (quant != "u16" && quant != "u8") {
        throw solfile::FormatError("gs.sol: mw3_postflop layout.quant must be u16 or u8");
      }
      if (mode == "full" && quant == "u8") {
        throw solfile::FormatError("gs.sol: mw3_postflop Full save layout.quant must be u16");
      }
      quant_u8 = (quant == "u8");
      const sjson::Value* sp = h.find("spot");
      if (!sp || !sp->is_object()) throw solfile::FormatError("gs.sol: header missing spot");
      spot_json = sjson::canonical(*sp);
      if (const sjson::Value* k = h.find("spot_key"); k && k->is_string()) spot_key = k->as_string();
      if (const sjson::Value* pv = h.find("provenance"); pv && pv->is_object()) prov_json = sjson::canonical(*pv);
      if (const sjson::Value* id = h.find("solution_id"); id && id->is_string()) sol_id = id->as_string();
      if (const sjson::Value* tr = h.find("tree"); tr && tr->is_object()) {
        if (const sjson::Value* fp = tr->find("fingerprint"); fp && fp->is_string()) tree_fp_hdr = fp->as_string();
      }
    } catch (const std::invalid_argument& e) {
      throw solfile::FormatError(std::string("gs.sol: bad header: ") + e.what());
    }

    for (const char* req : {"tree/mw", "hands", "summary/root"}) {
      if (!fi.find(req)) throw solfile::FormatError(std::string("gs.sol: missing required section ") + req);
    }
    if (mode == "full") {
      const FullStateMeta fsm = validate_full_state_sections(fi);
      state_json = fsm.header_state_json;
    }

    const spot::CheckResult cr = spot::check_multiway(spot_json);
    if (const api::Diagnostic* e = cr.first_error()) {
      throw solfile::FormatError("gs.sol: stored spot is invalid: " + e->pointer + ": " + e->message);
    }
    if (!cr.mw) throw solfile::FormatError("gs.sol: stored spot is not a three-seat postflop spot");

    spot_ = {cr.normalized_json, spot_key.empty() ? cr.spot_key : spot_key, *cr.mw};
    tree_ = std::make_unique<spot::MultiwayTree>(spot_.ms.tree);

    // Verify tree/mw.
    const std::string stored_tree = solfile::read_section(fi, *fi.find("tree/mw"));
    if (!tree_fp_hdr.empty() && solfile::fingerprint(stored_tree) != tree_fp_hdr) {
      throw solfile::FormatError("gs.sol: tree/mw fingerprint mismatch");
    }
    if (stored_tree != tree_mw_bytes(*tree_)) {
      throw solfile::FormatError("gs.sol: tree/mw does not match the stored spot's tree");
    }

    // Build PrivateHands and verify hands section.
    const CardMask bm = mask_of(spot_.ms.board);
    std::array<PrivateHands, kPlayers> hands;
    for (int p = 0; p < kPlayers; ++p) {
      hands[size_t(p)] = private_hands(spot_.ms.ranges[size_t(p)], bm);
      if (hands[size_t(p)].hands.empty()) {
        throw solfile::FormatError("gs.sol: stored spot has empty range for seat " + std::to_string(p));
      }
    }
    if (solfile::read_section(fi, *fi.find("hands")) != mw3_hands_bytes(hands)) {
      throw solfile::FormatError("gs.sol: hands section does not match the stored spot's ranges");
    }

    // Construct solver with compressed_16bit = true, browse_only = true (cum-only arena, 1/4 of f32 RAM).
    Mw3SolverOptions so;
    so.use_isomorphism = iso;
    so.compressed_16bit = true;
    so.browse_only = true;
    so.rake = rake_of(spot_.ms);
    so.num_threads = 1;
    solver_ = std::make_unique<Mw3Solver>(*tree_, spot_.ms.board, std::move(hands), so);
    memory_bytes_.store(uint64_t(solver_->memory_bytes()), std::memory_order_relaxed);

    // Verify boards section if present/required.
    if (tree_->config().initial_street != Street::kRiver) {
      const solfile::SectionRef* bs = fi.find("boards");
      if (!bs) throw solfile::FormatError("gs.sol: missing required section boards");
      if (solfile::read_section(fi, *bs) != mw3_boards_bytes(solver_->layout())) {
        throw solfile::FormatError("gs.sol: boards section does not match solver layout");
      }
    } else if (fi.find("boards")) {
      throw solfile::FormatError("gs.sol: unexpected boards section for river root");
    }

    // Load strategy/<street> sections.
    const uint8_t strat_kind = quant_u8 ? 2 : 1;
    const size_t qbytes = quant_u8 ? sizeof(uint8_t) : sizeof(uint16_t);
    const uint32_t units = quant_u8 ? 255u : 65535u;
    std::vector<float> st_buf;
    for (Street st : {Street::kFlop, Street::kTurn, Street::kRiver}) {
      const std::vector<uint32_t> nodes = mw3_street_decisions(*tree_, st);
      const std::string name = std::string("strategy/") + solfile::section_street(st);
      const solfile::SectionRef* sec = fi.find(name);
      if (nodes.empty()) {
        if (sec) throw solfile::FormatError("gs.sol: unexpected section " + name);
        continue;
      }
      if (!sec) throw solfile::FormatError("gs.sol: missing required section " + name);
      const uint64_t nb = uint64_t(solver_->layout().num_boards(st));
      const uint64_t total_records = uint64_t(nodes.size()) * nb;
      solfile::read_chunked(
          fi, *sec, strat_kind, total_records,
          [&](uint64_t rec_idx) -> size_t {
            const uint32_t node = nodes[size_t(rec_idx / nb)];
            const spot::MwNode& n = tree_->node(node);
            return size_t(solver_->num_hands(int(n.player))) * size_t(n.num_children) * qbytes;
          },
          [&](uint64_t rec_idx, const char* bytes) {
            const uint32_t node = nodes[size_t(rec_idx / nb)];
            const int b = int(rec_idx % nb);
            const spot::MwNode& n = tree_->node(node);
            const int k = int(n.num_children);
            const int nh = solver_->num_hands(int(n.player));
            st_buf.assign(size_t(k) * size_t(nh), 0.f);
            for (int h_idx = 0; h_idx < nh; ++h_idx) {
              uint32_t sum = 0;
              if (quant_u8) {
                for (int a = 0; a < k; ++a, ++bytes) {
                  const uint8_t x = static_cast<uint8_t>(*bytes);
                  sum += x;
                  st_buf[size_t(a) * size_t(nh) + size_t(h_idx)] = float(double(x) / 255.0);
                }
              } else {
                for (int a = 0; a < k; ++a, bytes += 2) {
                  uint16_t x = 0;
                  std::memcpy(&x, bytes, 2);
                  sum += x;
                  st_buf[size_t(a) * size_t(nh) + size_t(h_idx)] = float(double(x) / 65535.0);
                }
              }
              if (sum != units) {
                throw solfile::FormatError("gs.sol: invalid quantized strategy sum in " + name);
              }
            }
            solver_->set_average_strategy(node, b, st_buf.data());
          });
    }

    // Parse summary/root.
    loaded_summary_ = solfile::read_section(fi, *fi.find("summary/root"));
    json root;
    try {
      root = json::parse(loaded_summary_);
    } catch (const json::exception& e) {
      throw solfile::FormatError(std::string("gs.sol: summary/root is not JSON: ") + e.what());
    }
    if (!root.is_object()) throw solfile::FormatError("gs.sol: summary/root must be an object");
    if (!root.contains("iteration") || !root["iteration"].is_number_unsigned()) {
      throw solfile::FormatError("gs.sol: summary/root missing unsigned iteration");
    }
    const uint64_t it64 = root["iteration"].get<uint64_t>();
    if (it64 > UINT32_MAX) throw solfile::FormatError("gs.sol: summary/root iteration out of range");
    loaded_iteration_ = uint32_t(it64);

    if (!root.contains("ev") || !root["ev"].is_array() || root["ev"].size() != size_t(kPlayers)) {
      throw solfile::FormatError("gs.sol: summary/root.ev must have 3 values");
    }
    for (int s = 0; s < kPlayers; ++s) {
      if (!root["ev"][size_t(s)].is_number()) {
        throw solfile::FormatError("gs.sol: summary/root.ev entry is not a number");
      }
      ev_[size_t(s)] = root["ev"][size_t(s)].get<double>();
    }

    metrics_.clear();
    if (root.contains("metrics") && root["metrics"].is_object()) {
      const json& mobj = root["metrics"];
      const api::EngineInfo info = mw3_engine_info();
      for (const api::MetricDef& def : info.metrics) {
        if (const auto it = mobj.find(def.id); it != mobj.end() && it->is_number()) {
          metrics_.push_back({def.id, it->get<double>(), loaded_iteration_});
        }
      }
      for (auto it = mobj.begin(); it != mobj.end(); ++it) {
        if (!it->is_number()) continue;
        const bool seen = std::any_of(metrics_.begin(), metrics_.end(),
                                      [&](const api::Metric& x) { return x.id == it.key(); });
        if (!seen) metrics_.push_back({it.key(), it->get<double>(), loaded_iteration_});
      }
    }

    eopt_.isomorphism = iso;
    eopt_.compressed_16bit = true;
    loaded_fi_ = fi;
    loaded_mode_ = mode;
    loaded_state_json_ = std::move(state_json);
    loaded_provenance_ = prov_json;
    loaded_id_ = sol_id;
    loaded_ = true;
    loaded_threads_upgraded_ = false;
    node_val_cache_.clear();
    pot3_cache_.clear();
    pot3_it_ = UINT32_MAX;
    have_ev_ = true;
    ev_solver_it_ = loaded_iteration_;
    ev_it_ = std::max<uint32_t>(1, loaded_iteration_);
    init_street_base();
    init_combo_maps();
  }

 private:
  void init_street_base() {
    const spot::MultiwayTree& t = *tree_;
    street_base_.assign(t.size(), {});
    for (uint32_t i = 0; i < t.size(); ++i) {
      const spot::MwNode& n = t.node(i);
      if (n.parent < 0 || t.node(uint32_t(n.parent)).kind == gs::NodeKind::kChance) {
        street_base_[i] = n.commit;
      } else {
        street_base_[i] = street_base_[size_t(n.parent)];
      }
    }
  }

  void init_combo_maps() {
    for (int p = 0; p < kPlayers; ++p) {
      combo_to_hand_[size_t(p)] = hand_index_map(solver_->hands(p));
    }
  }

  void ensure_loaded_threads(Street st) {
    if (!loaded_ || loaded_threads_upgraded_ || !solver_ || st == Street::kRiver) return;
    loaded_threads_upgraded_ = true;
    const int target = std::max(1, std::min(8, default_thread_count()));
    if (target > solver_->num_threads()) {
      solver_->set_num_threads(target, ThreadQos::kUserInitiated);
      memory_bytes_.store(uint64_t(solver_->memory_bytes()), std::memory_order_relaxed);
    }
  }

  void refresh_values(const NodeQuery& q) {
    if (loaded_ || !solver_) return;
    if ((q.fields & (api::kValues | api::kActionValues)) != 0 && !q.allow_stale_values &&
        (!have_ev_ || ev_solver_it_ != iteration())) {
      value_pass();
    }
  }

  // ---- Walk + suit isomorphism ----
  struct Walk {
    std::vector<uint32_t> nodes;                    // template node ids from root
    std::vector<int> boards;                        // canonical solver board index on node's street
    std::vector<std::array<uint8_t, 4>> suit_maps;  // display suit -> canonical solved suit
    std::vector<uint8_t> nboard;                    // display board cards dealt at step i
    std::vector<std::string> paths;                 // canonical display path
    std::vector<std::string> resolved_paths;        // canonical solved path
    std::vector<Card> board;                        // root board + dealt display cards
    bool empty() const { return nodes.empty(); }
    size_t size() const { return nodes.size(); }
  };

  static Walk fail(Walk& w) {
    w.nodes.clear();
    return std::move(w);
  }

  static std::string next_path(const std::string& prev, const std::string& step) {
    return prev == "-" ? step : prev + "/" + step;
  }

  Walk walk(const std::string& path, Status& err) const {
    Walk w;
    err = {};
    if (!tree_ || !solver_) {
      err = {Code::kStale, "no solution", path};
      return w;
    }
    w.board = spot_.ms.board;
    w.nodes.push_back(0);
    w.boards.push_back(0);
    w.suit_maps.push_back({0, 1, 2, 3});
    w.nboard.push_back(uint8_t(w.board.size()));
    w.paths.push_back("-");
    w.resolved_paths.push_back("-");
    if (path.empty() || path == "-") return w;

    std::vector<std::string> steps;
    for (size_t pos = 0;;) {
      const size_t end = path.find('/', pos);
      steps.push_back(path.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
      if (end == std::string::npos) break;
      pos = end + 1;
    }

    const spot::MultiwayTree& t = *tree_;
    const Mw3Layout& L = solver_->layout();
    for (const std::string& step : steps) {
      std::string st = step;
      if (st.empty()) {
        err = {Code::kInvalidArgument, "empty path step", step};
        return fail(w);
      }
      const uint32_t cur = w.nodes.back();
      const spot::MwNode& tn = t.node(cur);
      const auto kids = t.children(cur);
      std::string seat;
      if (const size_t colon = st.find(':'); colon != std::string::npos) {
        seat = st.substr(0, colon);
        st = st.substr(colon + 1);
      }
      if (tn.kind == gs::NodeKind::kChance) {
        const auto c = st.size() > 1 && st[0] == 'D' ? parse_cards(std::string_view(st).substr(1)) : std::nullopt;
        if (!seat.empty() || !c || c->size() != 1) {
          err = {c && c->size() > 1 ? Code::kNotFound : Code::kInvalidArgument,
                 c && c->size() > 1 ? "the turn and the river deal one card" : "malformed step", step};
          return fail(w);
        }
        const Card disp_card = (*c)[0];
        if (std::find(w.board.begin(), w.board.end(), disp_card) != w.board.end()) {
          err = {Code::kNotFound, "the card is already on the board", step};
          return fail(w);
        }
        const auto& smap = w.suit_maps.back();
        const Card mc = make_card(rank_of(disp_card), smap[size_t(suit_of(disp_card))]);
        const int cur_b = w.boards.back();
        const ChanceOutcomes& oc = L.outcomes(tn.street, cur_b);
        const auto [b0, b1] = L.child_boards(tn.street, cur_b);
        (void)b1;

        int next_b = -1;
        Card rep_card = kNoCard;
        std::array<uint8_t, 4> next_smap = smap;
        for (size_t idx = 0; idx < oc.dealt.size(); ++idx) {
          if (oc.dealt[idx] == mc) {
            next_b = b0 + int(idx);
            rep_card = mc;
            break;
          }
        }
        if (next_b < 0) {
          for (const IsoChild& ic : oc.iso) {
            if (ic.card == mc) {
              next_b = b0 + int(ic.rep);
              rep_card = oc.dealt[ic.rep];
              const auto sw = suit_swap_of_pair(ic.perm_id);
              for (int k = 0; k < 4; ++k) next_smap[size_t(k)] = sw[smap[size_t(k)]];
              break;
            }
          }
        }
        if (next_b < 0) {
          err = {Code::kNotFound, "card cannot be dealt here", step};
          return fail(w);
        }
        w.board.push_back(disp_card);
        w.nodes.push_back(kids[0]);
        w.boards.push_back(next_b);
        w.suit_maps.push_back(next_smap);
        w.nboard.push_back(uint8_t(w.board.size()));
        w.paths.push_back(next_path(w.paths.back(), "D" + card_string(disp_card)));
        w.resolved_paths.push_back(next_path(w.resolved_paths.back(), "D" + card_string(rep_card)));
        continue;
      }
      if (!st.empty() && st[0] == 'D') {
        err = {Code::kNotFound, "not a chance node", step};
        return fail(w);
      }
      if (tn.kind != gs::NodeKind::kDecision) {
        err = {Code::kNotFound, "no action after a terminal", step};
        return fail(w);
      }
      if (!seat.empty() && seat != spot_.ms.seat_id[tn.player]) {
        err = {Code::kInvalidArgument, "seat prefix does not match the actor", step};
        return fail(w);
      }
      int32_t next = -1;
      for (size_t a = 0; a < kids.size(); ++a) {
        if (to_string(t.node(kids[a]).action) == st) next = int32_t(kids[a]);
      }
      if (next < 0) {
        const bool well_formed =
            st == "F" || st == "X" || st == "C" ||
            ((st[0] == 'R' || st[0] == 'A' || st[0] == 'B') && st.size() > 1 &&
             std::all_of(st.begin() + 1, st.end(), [](char ch) { return ch >= '0' && ch <= '9'; }));
        err = {well_formed ? Code::kNotFound : Code::kInvalidArgument,
               well_formed ? "no such action" : "malformed step", step};
        return fail(w);
      }
      w.nodes.push_back(uint32_t(next));
      w.boards.push_back(w.boards.back());
      w.suit_maps.push_back(w.suit_maps.back());
      w.nboard.push_back(w.nboard.back());
      w.paths.push_back(next_path(w.paths.back(), st));
      w.resolved_paths.push_back(next_path(w.resolved_paths.back(), st));
    }
    return w;
  }

  static CardMask board_mask(const Walk& w, size_t i) {
    CardMask m = 0;
    for (size_t b = 0; b < w.nboard[i]; ++b) m |= card_bit(w.board[b]);
    return m;
  }

  bool is_decision(const Walk& w, size_t i) const { return tree_->node(w.nodes[i]).kind == gs::NodeKind::kDecision; }
  int actor_of(const Walk& w, size_t i) const { return is_decision(w, i) ? int(tree_->node(w.nodes[i]).player) : -1; }
  int taken(const Walk& w, size_t i) const {
    const auto kids = tree_->children(w.nodes[i]);
    return int(std::find(kids.begin(), kids.end(), w.nodes[i + 1]) - kids.begin());
  }

  struct LineEval {
    explicit LineEval(const Walk& walk) : w(walk), strat(walk.size()) {}
    const Walk& w;
    std::vector<std::vector<float>> strat;
  };

  const std::vector<float>& strat_at(LineEval& ev, size_t i) const {
    std::vector<float>& out = ev.strat[i];
    if (!out.empty()) return out;
    const uint32_t node = ev.w.nodes[i];
    const spot::MwNode& tn = tree_->node(node);
    const int actor = int(tn.player);
    const size_t k = size_t(tn.num_children);
    const size_t nh = size_t(solver_->num_hands(actor));
    const std::vector<float> canon = solver_->average_strategy(node, ev.w.boards[i]);
    const auto& smap = ev.w.suit_maps[i];
    const CardMask bm = board_mask(ev.w, i);
    const auto& cmap = combo_to_hand_[size_t(actor)];
    out.assign(k * size_t(kNumCombos), 0.f);
    for (int c = 0; c < kNumCombos; ++c) {
      if (combo_mask(c) & bm) continue;
      const Hole mh = permute_suit(combo_hole(c), smap);
      const int ci = cmap[size_t(combo_index(mh))];
      if (ci < 0) continue;
      for (size_t a = 0; a < k; ++a) {
        out[a * size_t(kNumCombos) + size_t(c)] = canon[a * nh + size_t(ci)];
      }
    }
    return out;
  }

  std::vector<float> reach(LineEval& ev, size_t upto, int seat) const {
    const Walk& w = ev.w;
    const auto& wt = spot_.ms.ranges[size_t(seat)].weights();
    std::vector<float> r(wt.begin(), wt.end());
    for (size_t i = 0; i < upto; ++i) {
      if (actor_of(w, i) != seat) continue;
      const std::vector<float>& st = strat_at(ev, i);
      const size_t a = size_t(taken(w, i));
      for (int c = 0; c < kNumCombos; ++c) r[size_t(c)] *= st[a * size_t(kNumCombos) + size_t(c)];
    }
    const CardMask bm = board_mask(w, upto);
    for (int c = 0; c < kNumCombos; ++c) {
      if (combo_mask(c) & bm) r[size_t(c)] = 0.f;
    }
    return r;
  }

  std::vector<double> action_freq(LineEval& ev, size_t i, const std::vector<float>& r) const {
    const size_t k = size_t(tree_->node(ev.w.nodes[i]).num_children);
    std::vector<double> f(k, 0.0);
    double tot = 0.0;
    const std::vector<float>& st = strat_at(ev, i);
    for (int c = 0; c < kNumCombos; ++c) {
      if (!(r[size_t(c)] > 0.f)) continue;
      for (size_t a = 0; a < k; ++a) f[a] += double(r[size_t(c)]) * st[a * size_t(kNumCombos) + size_t(c)];
      tot += double(r[size_t(c)]);
    }
    for (double& x : f) x = tot > 0.0 ? x / tot : 0.0;
    return f;
  }

  int64_t disp(double engine_chips) const { return int64_t(std::llround(engine_chips * spot_.ms.chip_unit)); }

  api::Action action_of(uint32_t node, int a) const {
    const spot::MultiwayTree& t = *tree_;
    const auto& base = street_base_[node];
    const spot::MwNode& n = t.node(node);
    const spot::MwNode& c = t.node(t.children(node)[size_t(a)]);
    const int actor = int(n.player);
    const int64_t sc_actor = n.commit[size_t(actor)] - base[size_t(actor)];
    int64_t sc_opp = 0;
    for (int k = 0; k < kPlayers; ++k) {
      if (k != actor) sc_opp = std::max<int64_t>(sc_opp, n.commit[size_t(k)] - base[size_t(k)]);
    }
    const int64_t pot = t.pot(node), to_call = sc_opp - sc_actor;
    api::Action x;
    x.seat = actor;
    x.total_commit = disp(double(c.commit[size_t(actor)]));
    x.token = to_string(c.action);
    switch (c.action.kind) {
      case gs::ActionKind::kFold:
        x.kind = ActionKind::kFold;
        x.street_to = disp(double(sc_actor));
        x.label = "Fold";
        break;
      case gs::ActionKind::kCheck:
        x.kind = ActionKind::kCheck;
        x.street_to = disp(double(sc_actor));
        x.label = "Check";
        break;
      case gs::ActionKind::kCall:
        x.kind = ActionKind::kCall;
        x.street_to = disp(double(c.commit[size_t(actor)] - base[size_t(actor)]));
        x.label = "Call";
        break;
      default: {
        x.kind = c.action.kind == gs::ActionKind::kBet     ? ActionKind::kBet
                 : c.action.kind == gs::ActionKind::kRaise ? ActionKind::kRaise
                                                           : ActionKind::kAllIn;
        x.street_to = disp(double(c.action.amount));
        if (to_call > 0) x.pot_fraction = double(c.action.amount) / double(pot + to_call);
        else x.pot_fraction = pot > 0 ? double(c.action.amount - sc_actor) / double(pot) : 0.0;
        x.label = (x.kind == ActionKind::kBet     ? "Bet "
                   : x.kind == ActionKind::kRaise ? "Raise to "
                                                  : "All-in ") +
                  std::to_string(x.street_to);
        const double f = x.pot_fraction;
        x.bucket = x.kind == ActionKind::kAllIn ? api::SizeBucket::kAllIn
                   : f < 0.40                    ? api::SizeBucket::kSmall
                   : f <= 0.80                   ? api::SizeBucket::kMedium
                   : f <= 1.25                   ? api::SizeBucket::kLarge
                                                 : api::SizeBucket::kOverbet;
        break;
      }
    }
    return x;
  }

  api::NodeHeader header(LineEval& ev, size_t i, bool line_freq) const {
    const Walk& w = ev.w;
    const uint32_t node = w.nodes[i];
    const spot::MwNode& tn = tree_->node(node);
    api::NodeHeader h;
    h.path = w.paths[i];
    h.kind = tn.kind == gs::NodeKind::kDecision ? api::NodeKind::kDecision
             : tn.kind == gs::NodeKind::kChance ? api::NodeKind::kChance
             : tn.kind == gs::NodeKind::kFold   ? api::NodeKind::kTerminalFold
                                                : api::NodeKind::kTerminalShowdown;
    h.street = api::Street(street_index(tn.street) + 1);
    h.actor = actor_of(w, i);
    for (size_t b = 0; b < w.nboard[i]; ++b) h.board.push_back(w.board[b]);
    h.pot = disp(double(tree_->pot(node) - tree_->uncalled(node)));
    for (int s = 0; s < kPlayers; ++s) {
      h.stacks.push_back(int64_t(std::llround(spot_.ms.stack[size_t(s)])) - disp(double(tn.commit[size_t(s)])));
      h.committed.push_back(int64_t(std::llround(spot_.ms.committed[size_t(s)])) + disp(double(tn.commit[size_t(s)])));
    }
    if (tn.kind == gs::NodeKind::kDecision) {
      for (int a = 0; a < tn.num_children; ++a) h.actions.push_back(action_of(node, a));
      h.action_freq = action_freq(ev, i, reach(ev, i, int(tn.player)));
      if (i + 1 < w.size()) h.taken = taken(w, i);
    }
    if (line_freq) {
      double f = 1.0;
      for (size_t k = 0; k < i; ++k) {
        if (is_decision(w, k)) {
          f *= action_freq(ev, k, reach(ev, k, actor_of(w, k)))[size_t(taken(w, k))];
        }
      }
      h.line_freq = f;
    }
    return h;
  }

  std::array<std::vector<float>, kPlayers> canon_reach_at(const Walk& w, size_t last,
                                                          const std::vector<float>& rch) const {
    const auto inv = inv_suit_map(w.suit_maps[last]);
    const size_t N = size_t(kNumCombos);
    std::array<std::vector<float>, kPlayers> out;
    for (int s = 0; s < kPlayers; ++s) {
      const auto& sh = solver_->hands(s);
      auto& dst = out[size_t(s)];
      dst.resize(sh.size());
      const float* src = rch.data() + size_t(s) * N;
      for (size_t ci = 0; ci < sh.size(); ++ci) {
        const int c_disp = combo_index(permute_suit(sh[ci], inv));
        dst[ci] = src[size_t(c_disp)];
      }
    }
    return out;
  }

  template <class T>
  void scatter_canon_to_display(int seat, const std::array<uint8_t, 4>& inv, const std::vector<uint8_t>& present,
                                const T* src, double scale, float* dst) const {
    const auto& sh = solver_->hands(seat);
    const size_t N = size_t(kNumCombos);
    const uint8_t* pres = present.data() + size_t(seat) * N;
    for (size_t ci = 0; ci < sh.size(); ++ci) {
      const int c_disp = combo_index(permute_suit(sh[ci], inv));
      if (!pres[size_t(c_disp)]) continue;
      dst[size_t(c_disp)] = float(double(src[ci]) * scale);
    }
  }

  struct CachedNodeVal {
    Mw3NodeValues nv;
    uint32_t solver_it = 0;
    uint32_t values_it = 0;
  };

  struct NodeValResult {
    const Mw3NodeValues* nv = nullptr;
    uint32_t values_it = 0;
    bool fresh = false;
  };

  NodeValResult node_values_at(const Walk& w, size_t last, const std::vector<float>& rch, bool allow_stale) {
    const std::string& key = w.resolved_paths[last];
    const uint32_t cur_it = iteration();
    if (auto it = node_val_cache_.find(key); it != node_val_cache_.end()) {
      if (loaded_ || it->second.solver_it == cur_it) {
        return {&it->second.nv, it->second.values_it, true};
      }
      if (allow_stale) {
        return {&it->second.nv, it->second.values_it, false};
      }
    }
    if (node_val_cache_.size() >= 256) {
      for (auto it = node_val_cache_.begin(); it != node_val_cache_.end();) {
        if (it->first != "-" && it->second.solver_it != cur_it) {
          it = node_val_cache_.erase(it);
        } else {
          ++it;
        }
      }
      if (node_val_cache_.size() >= 256) {
        node_val_cache_.clear();
      }
    }
    const uint32_t node = w.nodes[last];
    const int board = w.boards[last];
    ensure_loaded_threads(tree_->node(node).street);
    const auto canon_r = canon_reach_at(w, last, rch);
    Mw3NodeValues nv = solver_->node_values(node, board, canon_r);
    const uint32_t vit = loaded_ ? ev_it_ : std::max<uint32_t>(1, cur_it);
    auto [ins, inserted] = node_val_cache_.insert_or_assign(key, CachedNodeVal{std::move(nv), cur_it, vit});
    (void)inserted;
    return {&ins->second.nv, vit, true};
  }

  const Mw3NodeEquity& pot3_at(const Walk& w, size_t last, const std::vector<float>& rch,
                               const std::array<bool, kPlayers>& live, bool with_equity) {
    const std::string& key = w.resolved_paths[last];
    const uint32_t cur_it = iteration();
    if (pot3_it_ != cur_it || pot3_cache_.size() >= 256) {
      pot3_cache_.clear();
      pot3_it_ = cur_it;
    }
    auto it = pot3_cache_.find(key);
    const auto has_equity = [&](const Mw3NodeEquity& p) {
      for (int s = 0; s < kPlayers; ++s) {
        if (live[size_t(s)] && p.equity[size_t(s)].empty()) return false;
      }
      return true;
    };
    if (it != pot3_cache_.end() && (!with_equity || has_equity(it->second))) {
      return it->second;
    }
    const uint32_t node = w.nodes[last];
    const int board = w.boards[last];
    if (with_equity) ensure_loaded_threads(tree_->node(node).street);
    const auto canon_r = canon_reach_at(w, last, rch);
    Mw3NodeEquity pe = solver_->node_equity(node, board, canon_r, live, with_equity);
    if (it != pot3_cache_.end()) {
      it->second = std::move(pe);
      return it->second;
    }
    return pot3_cache_.emplace(key, std::move(pe)).first->second;
  }

  void fill(LineEval& le, const NodeQuery& q, NodeView& v) {
    const Walk& w = le.w;
    const size_t last = w.size() - 1;
    const spot::MwNode& tn = tree_->node(w.nodes[last]);
    const size_t N = size_t(kNumCombos);
    v.header = header(le, last, (q.fields & api::kLineFreq) != 0);

    const char* roles[kPlayers] = {"OOP", "MID", "IP"};
    std::array<bool, kPlayers> live{};
    int nlive = 0;
    for (int s = 0; s < kPlayers; ++s) {
      v.seats.push_back({s, spot_.ms.seat_id[size_t(s)], roles[s]});
      v.pot_seats.push_back(s);
      live[size_t(s)] = !((tn.folded >> s) & 1);
      if (live[size_t(s)]) {
        v.live_seats.push_back(s);
        ++nlive;
      }
    }

    v.resolved_path = w.resolved_paths[last];
    v.iteration = iteration();
    v.values_iteration = ev_it_;
    v.values_stale = ev_it_ == 0 || (!loaded_ && ev_solver_it_ != v.iteration);
    v.values_estimated = false;
    v.flags.abstracted = false;
    v.flags.runouts = false;
    v.flags.pot_players = kPlayers;

    if (q.fields & api::kCategories) classify_into(v.header.board, v.made_category, v.draw_flags);

    std::vector<float> rch(size_t(kPlayers) * N, 0.f);
    v.present.assign(size_t(kPlayers) * N, 0);
    for (int s = 0; s < kPlayers; ++s) {
      const auto r = reach(le, last, s);
      std::copy(r.begin(), r.end(), rch.begin() + std::ptrdiff_t(size_t(s) * N));
      double combos = 0.0;
      for (size_t c = 0; c < N; ++c) {
        v.present[size_t(s) * N + c] = r[c] > 0.f ? 1 : 0;
        combos += double(r[c]);
      }
      v.seat_combos.push_back(combos);
    }
    if (q.fields & api::kReach) v.reach = rch;

    const int A = tn.kind == gs::NodeKind::kDecision ? int(tn.num_children) : 0;
    const int actor = A > 0 ? int(tn.player) : -1;
    std::vector<float> strat;
    if (A > 0) {
      strat = strat_at(le, last);
      for (size_t c = 0; c < N; ++c) {
        if (!v.present[size_t(actor) * N + c]) {
          for (int a = 0; a < A; ++a) strat[size_t(a) * N + c] = 0.f;
        }
      }
      const double tot = v.seat_combos[size_t(actor)];
      for (int a = 0; a < A; ++a) {
        double cmb = 0.0;
        for (size_t c = 0; c < N; ++c) {
          cmb += double(rch[size_t(actor) * N + c]) * strat[size_t(a) * N + c];
        }
        v.action_combos.push_back(cmb);
        v.action_freq.push_back(tot > 0.0 ? cmb / tot : 0.0);
      }
      if (q.fields & api::kStrategy) v.strategy = strat;
    }

    const auto inv = inv_suit_map(w.suit_maps[last]);
    const double cu = spot_.ms.chip_unit;
    const bool want_values = have_ev_ && (q.fields & (api::kValues | api::kActionValues)) != 0;
    if (want_values) {
      const NodeValResult nvr = node_values_at(w, last, rch, q.allow_stale_values);
      const Mw3NodeValues& nv = *nvr.nv;
      v.values_iteration = nvr.values_it;
      v.values_stale = !nvr.fresh;

      if (q.fields & api::kValues) {
        v.ev.assign(size_t(kPlayers) * N, 0.f);
        v.seat_ev.assign(size_t(kPlayers), 0.0);
        for (int s = 0; s < kPlayers; ++s) {
          v.seat_ev[size_t(s)] = nv.seat_ev[size_t(s)] * cu;
          scatter_canon_to_display(s, inv, v.present, nv.ev[size_t(s)].data(), cu,
                                   v.ev.data() + size_t(s) * N);
        }
      }
      if ((q.fields & api::kActionValues) && A > 0) {
        const size_t nh_actor = size_t(solver_->num_hands(actor));
        v.action_ev.assign(size_t(A) * N, 0.f);
        v.action_ev_avg.assign(size_t(A), 0.0);
        for (int a = 0; a < A; ++a) {
          v.action_ev_avg[size_t(a)] = nv.action_ev_avg[size_t(a)] * cu;
          scatter_canon_to_display(actor, inv, v.present, nv.action_ev.data() + size_t(a) * nh_actor, cu,
                                   v.action_ev.data() + size_t(a) * N);
        }
      }
    }

    const bool contested = (nlive >= 2);
    const bool want_pot3 = contested && ((q.fields & (api::kEquity | api::kMatchups)) != 0 || A > 0);
    const bool want_equity = want_pot3 && (q.fields & api::kEquity) != 0;
    if (want_pot3) {
      const Mw3NodeEquity& pe = pot3_at(w, last, rch, live, want_equity);
      std::vector<double> wgt(size_t(kPlayers) * N, 0.0);
      if (q.fields & api::kMatchups) v.matchups.assign(size_t(kPlayers) * N, 0.f);

      for (int s = 0; s < kPlayers; ++s) {
        if (!live[size_t(s)]) continue;
        const auto& sh = solver_->hands(s);
        const auto& ms = pe.matchups[size_t(s)];
        const uint8_t* pres = v.present.data() + size_t(s) * N;
        for (size_t ci = 0; ci < sh.size(); ++ci) {
          const int c_disp = combo_index(permute_suit(sh[ci], inv));
          if (!pres[size_t(c_disp)]) continue;
          const size_t idx = size_t(s) * N + size_t(c_disp);
          const double m = ms[ci];
          if (q.fields & api::kMatchups) v.matchups[idx] = float(m);
          wgt[idx] = double(rch[idx]) * m;
        }
      }

      if (A > 0) {
        double wtot = 0.0;
        for (size_t c = 0; c < N; ++c) wtot += wgt[size_t(actor) * N + c];
        v.action_freq_real.reserve(size_t(A));
        for (int a = 0; a < A; ++a) {
          double wcmb = 0.0;
          for (size_t c = 0; c < N; ++c) {
            wcmb += wgt[size_t(actor) * N + c] * double(strat[size_t(a) * N + c]);
          }
          v.action_freq_real.push_back(wtot > 0.0 ? (wcmb / wtot) : 0.0);
        }
      }

      if (want_equity) {
        v.equity.assign(size_t(kPlayers) * N, 0.f);
        v.seat_equity.assign(size_t(kPlayers), 0.0);
        for (int s = 0; s < kPlayers; ++s) {
          if (!live[size_t(s)]) continue;
          const auto& sh = solver_->hands(s);
          const auto& eqs_canon = pe.equity[size_t(s)];
          const uint8_t* pres = v.present.data() + size_t(s) * N;
          double wsum = 0.0;
          double eq_num = 0.0;
          for (size_t ci = 0; ci < sh.size(); ++ci) {
            const int c_disp = combo_index(permute_suit(sh[ci], inv));
            if (!pres[size_t(c_disp)]) continue;
            const size_t idx = size_t(s) * N + size_t(c_disp);
            const float e = eqs_canon[ci];
            v.equity[idx] = e;
            wsum += wgt[idx];
            eq_num += wgt[idx] * double(e);
          }
          v.seat_equity[size_t(s)] = wsum > 0.0 ? (eq_num / wsum) : 0.0;
        }

        const double pot = double(v.header.pot);
        const bool fresh_eqr = want_values && (q.fields & api::kValues) != 0 && !v.values_stale && pot > 0.0;
        if (fresh_eqr) {
          v.eqr.assign(size_t(kPlayers) * N, 0.f);
          for (size_t i = 0; i < v.eqr.size(); ++i) {
            v.eqr[i] = v.equity[i] > 0.f ? float(double(v.ev[i]) / (double(v.equity[i]) * pot)) : 0.f;
          }
          v.seat_eqr.assign(size_t(kPlayers), 0.0);
          for (int s = 0; s < kPlayers; ++s) {
            const double seq = v.seat_equity[size_t(s)];
            v.seat_eqr[size_t(s)] = (live[size_t(s)] && seq > 0.0) ? (v.seat_ev[size_t(s)] / (seq * pot)) : 0.0;
          }
        }
      }
    }
  }

  bool loaded_ = false;
  bool loaded_threads_upgraded_ = false;
  Mw3EngineOptions eopt_;
  CheckedSpot spot_;
  std::unique_ptr<spot::MultiwayTree> tree_;
  std::unique_ptr<Mw3Solver> solver_;
  std::atomic<uint64_t> memory_bytes_{0};
  std::vector<std::array<int32_t, spot::kMwMaxPlayers>> street_base_;
  std::array<HandIndexMap, kPlayers> combo_to_hand_{};

  uint32_t measured_it_ = UINT32_MAX;
  api::MetricVec metrics_;
  std::array<double, kPlayers> ev_{};
  bool have_ev_ = false;
  uint32_t ev_it_ = 0;
  uint32_t ev_solver_it_ = UINT32_MAX;

  std::unordered_map<std::string, CachedNodeVal> node_val_cache_;
  std::unordered_map<std::string, Mw3NodeEquity> pot3_cache_;
  uint32_t pot3_it_ = UINT32_MAX;

  // Provenance / resume state
  std::string parent_solution_id_;
  std::string derived_from_;

  // Loaded file state
  solfile::FileInfo loaded_fi_;
  std::string loaded_mode_;
  std::string loaded_state_json_;
  uint32_t loaded_iteration_ = 0;
  std::string loaded_provenance_;
  std::string loaded_summary_;
  std::string loaded_id_;
};

}  // namespace

Mw3EngineOptions parse_mw3_engine_json(const std::string& engine_json) {
  Mw3EngineOptions o;
  bool blank = true;
  for (char ch : engine_json) blank = blank && std::isspace(static_cast<unsigned char>(ch));
  if (blank) return o;
  json j;
  try {
    j = json::parse(engine_json);
  } catch (const json::exception& e) {
    throw std::invalid_argument(std::string("engine options: not JSON: ") + e.what());
  }
  if (!j.is_object()) throw std::invalid_argument("engine options: not a JSON object");
  for (auto it = j.begin(); it != j.end(); ++it) {
    if (it.value().is_null()) continue;
    if (it.key() == "isomorphism") {
      if (!it->is_boolean()) throw std::invalid_argument("engine options: isomorphism must be true or false");
      o.isomorphism = *it;
      o.isomorphism_given = true;
    } else if (it.key() == "compressed_16bit") {
      if (!it->is_boolean()) throw std::invalid_argument("engine options: compressed_16bit must be true or false");
      o.compressed_16bit = *it;
      o.compressed_16bit_given = true;
    } else if (it.key() == "memory_check") {
      if (!it->is_boolean()) throw std::invalid_argument("engine options: memory_check must be true or false");
      o.memory_check = *it;
    } else if (it.key() == "derived_from") {
      if (!it->is_object()) throw std::invalid_argument("engine options: derived_from must be a JSON object");
      o.derived_from_json = sjson::canonical(sjson::parse(it->dump()));
    } else if (it.key() == "_resume_file") {
      if (!it->is_string()) throw std::invalid_argument("engine options: _resume_file must be a string");
      o.resume_file = it->get<std::string>();
    } else if (it.key() == "_test_available_bytes") {
      if (!it->is_number_unsigned()) {
        throw std::invalid_argument("engine options: _test_available_bytes must be an unsigned integer");
      }
      o.test_available_bytes = it->get<uint64_t>();
    } else {
      throw std::invalid_argument("engine options: unknown member \"" + it.key() + "\"");
    }
  }
  return o;
}

api::EngineInfo mw3_engine_info() {
  api::EngineInfo e;
  e.id = kMw3EngineId;
  e.name = "Three-way postflop NLHE (exact)";
  e.version = "0.1.0";
  e.primary_metric = "exploitability_pct";
  e.metrics = {
      {"exploitability_pct", "Mean best-response gain", "% pot", true},
      {"nash_conv_pct", "NashConv (sum of 3 gains)", "% pot", true},
      {"exploitability_chips", "Mean best-response gain", "chips", true},
      {"gain_pct_seat0", "Best-response gain seat 0", "% pot", true},
      {"gain_pct_seat1", "Best-response gain seat 1", "% pot", true},
      {"gain_pct_seat2", "Best-response gain seat 2", "% pot", true},
      {"ev_seat0", "EV seat 0", "chips", false},
      {"ev_seat1", "EV seat 1", "chips", false},
      {"ev_seat2", "EV seat 2", "chips", false},
  };
  e.caps.variants = {"nlhe"};
  e.caps.limits = {"nl", "pl"};
  e.caps.max_seats = kPlayers;
  e.caps.multiway = true;
  e.caps.preflop = false;
  e.caps.card_abstraction = false;
  e.caps.sampled = false;
  e.caps.exact_values = true;
  e.caps.exploitability = true;
  e.caps.isomorphism = true;
  e.caps.resumable = true;
  e.caps.runouts = false;
  e.caps.node_locking = false;
  e.caps.tree_editing = false;
  e.caps.hand_tables = false;
  e.caps.save_modes = (1u << uint32_t(SaveMode::kStandard)) | (1u << uint32_t(SaveMode::kFull)) |
                      (1u << uint32_t(SaveMode::kLean));
  e.options_schema_json =
      R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{)"
      R"("isomorphism":{"type":"boolean","default":true},)"
      R"("compressed_16bit":{"type":"boolean","default":false},)"
      R"("memory_check":{"type":"boolean","default":true},)"
      R"("derived_from":{"type":"object"}},)"
      R"("additionalProperties":false})";
  return e;
}

api::Estimate estimate_mw3(const std::string& spot_json, const api::EngineOptions& opts) {
  api::Estimate est_out;
  Mw3EngineOptions eopt;
  try {
    eopt = parse_mw3_engine_json(opts.engine_json);
  } catch (const std::invalid_argument& e) {
    est_out.status = {Code::kInvalidArgument, e.what(), "/engine/options"};
    return est_out;
  }

  const uint64_t avail =
      eopt.test_available_bytes > 0 ? eopt.test_available_bytes : platform::available_memory_bytes();

  const spot::CheckResult cr = spot::check_multiway(spot_json);
  if (const api::Diagnostic* e = cr.first_error()) {
    est_out.status = {cr.legacy ? Code::kFormat : Code::kInvalidArgument, e->message, e->pointer};
    if (cr.tree_too_large) {
      est_out.bytes_available = avail;
      est_out.warnings.push_back(e->message);
    }
    return est_out;
  }
  if (!cr.mw) {
    est_out.status = {Code::kInvalidArgument, "not a three-seat postflop spot", "/seats"};
    return est_out;
  }

  const spot::MultiwaySpot& ms = *cr.mw;
  const spot::MultiwayTree tree(ms.tree);
  const CardMask bm = mask_of(ms.board);

  std::array<std::vector<Hole>, kPlayers> holes;
  std::array<std::vector<float>, kPlayers> weights;
  for (int p = 0; p < kPlayers; ++p) {
    PrivateHands ph = private_hands(ms.ranges[size_t(p)], bm);
    if (ph.hands.empty()) {
      est_out.status = {Code::kInvalidArgument, "no hand of the range is left on this board",
                        "/seats/" + std::to_string(p) + "/range"};
      return est_out;
    }
    holes[size_t(p)] = std::move(ph.hands);
    weights[size_t(p)] = std::move(ph.weights);
  }

  const Mw3MemoryEstimate est =
      estimate_mw3_memory(tree, ms.board, holes, weights, {eopt.isomorphism, eopt.compressed_16bit});
  const uint64_t rank_bytes = estimate_rank_bytes(est, holes);
  const uint64_t arena = eopt.compressed_16bit ? uint64_t(est.total_bytes_c16) : uint64_t(est.total_bytes_f32);

  est_out.bytes = arena + rank_bytes;
  est_out.bytes_available = avail;
  est_out.fits_ram = est_out.bytes <= est_out.bytes_available;
  if (!est_out.fits_ram) {
    est_out.warnings.push_back("memory " + fmt_gb(est_out.bytes) + " exceeds available " +
                               fmt_gb(est_out.bytes_available));
  }

  const int s0 = street_index(ms.street);
  for (int s = s0; s < kNumStreets; ++s) {
    est_out.streets.push_back({api::Street(s + 1), est.decisions[size_t(s)], est.boards[size_t(s)]});
  }

  json d = {
      {"boards", json::array({est.boards[0], est.boards[1], est.boards[2]})},
      {"decisions", json::array({est.decisions[0], est.decisions[1], est.decisions[2]})},
      {"template_nodes", est.template_nodes},
      {"decision_nodes", est.decision_instances},
      {"hands", json::array({holes[0].size(), holes[1].size(), holes[2].size()})},
      {"arena_f32_bytes", est.total_bytes_f32},
      {"arena_c16_bytes", est.total_bytes_c16},
      {"rank_bytes", rank_bytes},
      {"compressed_16bit", eopt.compressed_16bit},
      {"isomorphism", eopt.isomorphism},
      {"memory_check", eopt.memory_check},
      {"spot_key", cr.spot_key},
  };
  est_out.details_json = d.dump();
  return est_out;
}

std::unique_ptr<session::SolveBackend> make_mw3_backend() { return std::make_unique<Mw3Backend>(false); }

std::unique_ptr<session::SolveBackend> open_mw3_solution(const std::string& path, api::Status& out,
                                                         bool browse_only) {
  out = {};
  try {
    auto b = std::make_unique<Mw3Backend>(true);
    b->load(path, browse_only);
    return b;
  } catch (const solfile::FormatError& e) {
    out = {Code::kFormat, e.what(), ""};
  } catch (const sjson::ParseError& e) {
    out = {Code::kFormat, std::string("gs.sol: ") + e.what(), ""};
  } catch (const json::exception& e) {
    out = {Code::kFormat, std::string("gs.sol: ") + e.what(), ""};
  } catch (const std::invalid_argument& e) {
    out = {Code::kFormat, std::string("gs.sol: ") + e.what(), ""};
  } catch (const session::BuildError& e) {
    out = {e.code(), e.what(), ""};
  } catch (const std::bad_alloc&) {
    out = {Code::kOutOfMemory, "out of memory opening " + path, ""};
  } catch (const std::exception& e) {
    out = {Code::kIo, e.what(), ""};
  } catch (...) {
    out = {Code::kInternal, "solution_open failed", ""};
  }
  return nullptr;
}

uint64_t mw3_open_bytes(const std::string& path, bool browse_only) {
  (void)browse_only;  // Opened mw3 solutions always allocate the cum-only c16 arena.
  const solfile::FileInfo fi = solfile::read_container(path, known_mw3_required);
  const sjson::Value& h = fi.header;

  bool iso = true;
  std::string mode;
  std::string spot_json;
  try {
    const std::string game = h["game"].as_string("game");
    if (game != kGameMw3Postflop) {
      throw solfile::FormatError("gs.sol: not an mw3_postflop solution (game " + game + ")");
    }
    if (h["seats"].as_int("seats") != kPlayers) {
      throw solfile::FormatError("gs.sol: an mw3_postflop solution must have 3 seats");
    }
    mode = h["save_mode"].as_string("save_mode");
    if (mode != "standard" && mode != "full" && mode != "lean") {
      throw solfile::FormatError("gs.sol: unsupported or unknown save_mode \"" + mode + "\"");
    }
    const sjson::Value& layout = h["layout"];
    if (!layout.is_object()) throw solfile::FormatError("gs.sol: header missing layout");
    iso = layout["isomorphism"].as_bool("layout.isomorphism");
    const std::string quant = layout["quant"].as_string("layout.quant");
    if (quant != "u16" && quant != "u8") {
      throw solfile::FormatError("gs.sol: mw3_postflop layout.quant must be u16 or u8");
    }
    if (mode == "full" && quant == "u8") {
      throw solfile::FormatError("gs.sol: mw3_postflop Full save layout.quant must be u16");
    }
    const sjson::Value* sp = h.find("spot");
    if (!sp || !sp->is_object()) throw solfile::FormatError("gs.sol: header missing spot");
    spot_json = sjson::canonical(*sp);
  } catch (const std::invalid_argument& e) {
    throw solfile::FormatError(std::string("gs.sol: bad header: ") + e.what());
  }

  for (const char* req : {"tree/mw", "hands", "summary/root"}) {
    if (!fi.find(req)) throw solfile::FormatError(std::string("gs.sol: missing required section ") + req);
  }
  if (mode == "full") {
    (void)validate_full_state_sections(fi);
  }

  const spot::CheckResult cr = spot::check_multiway(spot_json);
  if (const api::Diagnostic* e = cr.first_error()) {
    throw solfile::FormatError("gs.sol: stored spot is invalid: " + e->pointer + ": " + e->message);
  }
  if (!cr.mw) throw solfile::FormatError("gs.sol: stored spot is not a three-seat postflop spot");
  const spot::MultiwaySpot& ms = *cr.mw;
  const spot::MultiwayTree tree(ms.tree);
  if (tree.config().initial_street != Street::kRiver) {
    if (!fi.find("boards")) throw solfile::FormatError("gs.sol: missing required section boards");
  } else if (fi.find("boards")) {
    throw solfile::FormatError("gs.sol: unexpected boards section for river root");
  }

  const CardMask bm = mask_of(ms.board);
  std::array<std::vector<Hole>, kPlayers> holes;
  std::array<std::vector<float>, kPlayers> weights;
  for (int p = 0; p < kPlayers; ++p) {
    PrivateHands ph = private_hands(ms.ranges[size_t(p)], bm);
    if (ph.hands.empty()) {
      throw solfile::FormatError("gs.sol: stored spot has empty range for seat " + std::to_string(p));
    }
    holes[size_t(p)] = std::move(ph.hands);
    weights[size_t(p)] = std::move(ph.weights);
  }
  if (!(compute_num_combinations(holes, weights, bm) > 0.0)) {
    throw solfile::FormatError("gs.sol: stored spot has no compatible 3-hand triples on root board");
  }

  const Mw3MemoryEstimate est = estimate_mw3_memory(tree, ms.board, holes, weights, {iso, true});
  const uint64_t rank_bytes = estimate_rank_bytes(est, holes);
  return uint64_t(est.total_bytes_c16 / 2) + rank_bytes;
}

}  // namespace gs::mw3
