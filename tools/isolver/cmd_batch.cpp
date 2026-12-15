// isolver batch: resumable flop-set batch solving over gs::api::FlopSetJob (TR4; docs/design/tr4.md).
//
// Solves a postflop spot template or a projected blueprint flop root across a preset flop subset
// (25, 49, 95, 184, all) or custom @FILE list, persists <out_dir>/flopset.json atomically after
// every flop, optionally indexes each solved flop into a library Store, and supports clean Ctrl-C
// stopping with --resume. Public gs::api facade only.
#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include <nlohmann/json.hpp>

#include "cli.hpp"
#include "engine_opts.hpp"
#include "gpusolver/api/canon.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "gpusolver/api/practice.hpp"
#include "gpusolver/api/types.hpp"

namespace isolver {

namespace {

using ojson = nlohmann::ordered_json;

const char* const kHelp =
    "usage: isolver batch --spot FILE [-o DIR] [options]\n"
    "       isolver batch --blueprint FILE --path PATH [--tree FILE] [-o DIR] [options]\n"
    "       isolver batch --resume DIR [options]\n"
    "\n"
    "Solves a postflop spot template or a blueprint flop root across a preset or custom flop subset,\n"
    "saving <board>.isol files and a resumable flopset.json manifest in the output directory.\n"
    "Progress goes to stderr; the final summary table (or JSON with --json) goes to stdout.\n"
    "Ctrl-C stops cleanly at the next batch boundary and preserves flopset.json for --resume.\n"
    "\n"
    "Sources (choose one):\n"
    "  --spot FILE             postflop gs.spot/2 or .ispot template ('-' reads stdin)\n"
    "  --blueprint FILE        blueprint solution (.isol) to project flop roots from\n"
    "  --path PATH             preflop flop-root path inside --blueprint (e.g. 'C/X' or 'R250/C')\n"
    "  --tree FILE             optional postflop tree JSON override when projecting from --blueprint\n"
    "  --resume DIR            load request metadata from DIR/flopset.json and resume remaining flops\n"
    "\n"
    "Subset & output:\n"
    "  --subset ID             25 (default), 49, 95, 184, all, or @FILE (lines of '<board> [weight]',\n"
    "                          ignoring '#' comments and blank lines; weights renormalized to 1.0)\n"
    "  -o, --output DIR        output directory for <board>.isol files and flopset.json\n"
    "  --no-resume             re-solve all flops even if already completed in the output directory\n"
    "  --library DIR           index each solved flop into this library root\n"
    "\n"
    "Engine & targets:\n"
    "  --engine ID             solver engine (default: auto from spot/variant)\n"
    "  --engine-json JSON      extra engine options JSON object (or @FILE)\n"
    "  --backend B             hybrid or cpu (applies to hu_postflop)\n"
    "  --threads N             worker threads (default 0 = profile default)\n"
    "  --perf P                background, balanced (default), or max\n"
    "  --no-isomorphism        solve without suit isomorphism\n"
    "  --target PCT            per-flop exploitability target, % of pot (default 0.5)\n"
    "  --max-iters N           maximum iterations per flop (default 0 = no limit)\n"
    "  --max-seconds S         maximum solve seconds per flop (default 0 = no limit)\n"
    "  --save MODE             lean (default; no-rivers for PLO), standard, full, or no-rivers\n"
    "\n"
    "Output formatting:\n"
    "  --json                  print machine-readable JSON summary to stdout\n"
    "  -q, --quiet             suppress per-flop progress on stderr\n"
    "  -h, --help              show this help\n"
    "\n"
    "Exit codes: 0 ok (including clean Ctrl-C stop), 1 error or failed flops, 2 usage error.\n";

std::atomic<int> g_batch_signals{0};
static_assert(std::atomic<int>::is_always_lock_free);

extern "C" void on_batch_signal(int sig) {
  if (g_batch_signals.fetch_add(1) == 0) return;
  std::signal(sig, SIG_DFL);
  std::raise(sig);
}

class BatchSignalScope {
 public:
  BatchSignalScope() {
    g_batch_signals.store(0);
    old_int_ = std::signal(SIGINT, on_batch_signal);
    old_term_ = std::signal(SIGTERM, on_batch_signal);
  }
  ~BatchSignalScope() {
    std::signal(SIGINT, old_int_ == SIG_ERR ? SIG_DFL : old_int_);
    std::signal(SIGTERM, old_term_ == SIG_ERR ? SIG_DFL : old_term_);
  }
  BatchSignalScope(const BatchSignalScope&) = delete;
  BatchSignalScope& operator=(const BatchSignalScope&) = delete;

 private:
  using Handler = void (*)(int);
  Handler old_int_ = SIG_DFL;
  Handler old_term_ = SIG_DFL;
};

struct FlopSetJobHolder {
  gs::api::FlopSetJob* job = nullptr;
  ~FlopSetJobHolder() {
    if (job) gs_api_flopset_release(job);
  }
};

gs::api::SaveMode parse_batch_save_mode(const std::string& v) {
  if (v == "lean") return gs::api::SaveMode::kLean;
  if (v == "standard") return gs::api::SaveMode::kStandard;
  if (v == "full") return gs::api::SaveMode::kFull;
  if (v == "no-rivers" || v == "no_rivers") return gs::api::SaveMode::kNoRivers;
  throw UsageError("batch", "--save: expected lean, standard, full, or no-rivers, got '" + v + "'");
}

bool json_to_i32(const nlohmann::json& v, int32_t& out) {
  if (v.is_number_unsigned()) {
    const uint64_t u = v.get<uint64_t>();
    if (u > uint64_t(std::numeric_limits<int32_t>::max())) return false;
    out = int32_t(u);
    return true;
  }
  if (v.is_number_integer()) {
    const int64_t s = v.get<int64_t>();
    if (s < int64_t(std::numeric_limits<int32_t>::min()) || s > int64_t(std::numeric_limits<int32_t>::max())) {
      return false;
    }
    out = int32_t(s);
    return true;
  }
  return false;
}

bool json_to_u32(const nlohmann::json& v, uint32_t& out) {
  if (v.is_number_unsigned()) {
    const uint64_t u = v.get<uint64_t>();
    if (u > uint64_t(std::numeric_limits<uint32_t>::max())) return false;
    out = uint32_t(u);
    return true;
  }
  if (v.is_number_integer()) {
    const int64_t s = v.get<int64_t>();
    if (s < 0 || s > int64_t(std::numeric_limits<uint32_t>::max())) return false;
    out = uint32_t(s);
    return true;
  }
  return false;
}

std::string json_str_or(const nlohmann::json& obj, const char* key, const std::string& fallback = {}) {
  if (!obj.is_object()) return fallback;
  const auto it = obj.find(key);
  if (it != obj.end() && it->is_string()) return it->get<std::string>();
  return fallback;
}

bool is_plo_variant(const std::string& v) { return v == "plo4" || v == "plo5" || v == "plo6"; }

std::string detect_spot_variant(const std::string& spot_json) {
  const nlohmann::json norm = nlohmann::json::parse(spot_json, nullptr, false);
  if (norm.is_object() && norm.contains("game") && norm["game"].is_object()) {
    return json_str_or(norm["game"], "variant", "nlhe");
  }
  return "nlhe";
}

std::string detect_effective_engine_for_spot(const std::string& spot_json) {
  const nlohmann::json norm = nlohmann::json::parse(spot_json, nullptr, false);
  if (!norm.is_object()) return {};
  if (norm.contains("game") && norm["game"].is_object()) {
    const std::string v = json_str_or(norm["game"], "variant", "nlhe");
    if (is_plo_variant(v)) return "hu_postflop_omaha";
  }
  if (norm.contains("seats") && norm["seats"].is_array() && norm["seats"].size() == 3) {
    return "mw3_postflop";
  }
  return "hu_postflop";
}

std::optional<gs::api::SaveMode> parse_manifest_save_mode(const std::string& v) {
  if (v == "lean") return gs::api::SaveMode::kLean;
  if (v == "standard") return gs::api::SaveMode::kStandard;
  if (v == "full") return gs::api::SaveMode::kFull;
  if (v == "no_rivers" || v == "no-rivers") return gs::api::SaveMode::kNoRivers;
  if (v == "no_turns" || v == "no-turns") return gs::api::SaveMode::kNoTurns;
  if (v == "preflop_only" || v == "preflop-only") return gs::api::SaveMode::kPreflopOnly;
  return std::nullopt;
}

const char* batch_save_mode_name(gs::api::SaveMode m) {
  switch (m) {
    case gs::api::SaveMode::kFull: return "full";
    case gs::api::SaveMode::kStandard: return "standard";
    case gs::api::SaveMode::kNoRivers: return "no_rivers";
    case gs::api::SaveMode::kNoTurns: return "no_turns";
    case gs::api::SaveMode::kPreflopOnly: return "preflop_only";
    case gs::api::SaveMode::kLean: return "lean";
  }
  return "lean";
}

const char* item_state_name(gs::api::FlopItemState s) {
  switch (s) {
    case gs::api::FlopItemState::kPending: return "pending";
    case gs::api::FlopItemState::kRunning: return "running";
    case gs::api::FlopItemState::kDone: return "done";
    case gs::api::FlopItemState::kFailed: return "failed";
    case gs::api::FlopItemState::kSkipped: return "skipped";
  }
  return "unknown";
}

std::string trim(std::string s) {
  size_t a = 0;
  while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  size_t b = s.size();
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return s.substr(a, b - a);
}

// Parses a 3-card flop string (e.g. "AsKd7c") into descending-sorted normalized text and card indices (0..51 = 4*rank + suit).
bool parse_flop_board(const std::string& raw, std::string& norm_out, gs::api::I32Vec& cards_out,
                      std::string& err_out) {
  static constexpr const char* kRanks = "23456789TJQKA";
  static constexpr const char* kSuits = "cdhs";
  if (raw.size() != 6) {
    err_out = "expected a 6-character 3-card flop (e.g. AsKd7c), got '" + raw + "'";
    return false;
  }
  cards_out.clear();
  cards_out.reserve(3);
  for (size_t i = 0; i < 6; i += 2) {
    const char rc = char(std::toupper(static_cast<unsigned char>(raw[i])));
    const char sc = char(std::tolower(static_cast<unsigned char>(raw[i + 1])));
    const char* rp = std::strchr(kRanks, rc);
    const char* sp = std::strchr(kSuits, sc);
    if (!rp || !sp) {
      err_out = "invalid card '" + raw.substr(i, 2) + "' in flop '" + raw + "'";
      return false;
    }
    const int32_t card = int32_t(rp - kRanks) * 4 + int32_t(sp - kSuits);
    for (int32_t prev : cards_out) {
      if (prev == card) {
        err_out = "duplicate card in flop '" + raw + "'";
        return false;
      }
    }
    cards_out.push_back(card);
  }
  std::sort(cards_out.begin(), cards_out.end(), std::greater<int32_t>{});
  norm_out.clear();
  norm_out.reserve(6);
  for (int32_t card : cards_out) {
    norm_out.push_back(kRanks[card >> 2]);
    norm_out.push_back(kSuits[card & 3]);
  }
  return true;
}

bool parse_positive_double(const std::string& text, double& out) {
  if (text.empty()) return false;
  double v = 0.0;
  const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
  if (ec != std::errc() || ptr != text.data() + text.size() || !std::isfinite(v) || v <= 0.0) return false;
  out = v;
  return true;
}

gs::api::FlopSubsetEntryVec load_custom_subset_file(const std::string& path) {
  std::string content = read_input(path);
  if (content.size() >= 3 && static_cast<unsigned char>(content[0]) == 0xEF &&
      static_cast<unsigned char>(content[1]) == 0xBB && static_cast<unsigned char>(content[2]) == 0xBF) {
    content.erase(0, 3);
  }
  std::istringstream iss(content);
  std::string line;
  size_t line_no = 0;

  struct RawEntry {
    std::string board;
    int32_t flop_index = 0;
    std::optional<double> weight;
  };
  std::vector<RawEntry> rows;
  std::unordered_set<std::string> seen_boards;
  bool any_weight = false;
  bool any_unweighted = false;

  while (std::getline(iss, line)) {
    ++line_no;
    if (const size_t hash = line.find('#'); hash != std::string::npos) line.resize(hash);
    const std::string cleaned = trim(line);
    if (cleaned.empty()) continue;

    std::istringstream ls(cleaned);
    std::vector<std::string> toks;
    for (std::string tok; ls >> tok;) toks.push_back(std::move(tok));
    if (toks.size() > 2) {
      throw Failure(path + ":" + std::to_string(line_no) + ": expected '<board> [weight]'");
    }

    std::string norm_board;
    gs::api::I32Vec cards;
    std::string err;
    if (!parse_flop_board(toks[0], norm_board, cards, err)) {
      throw Failure(path + ":" + std::to_string(line_no) + ": " + err);
    }
    if (!seen_boards.insert(norm_board).second) {
      throw Failure(path + ":" + std::to_string(line_no) + ": duplicate flop '" + norm_board + "'");
    }

    const gs::api::CanonicalBoard cb = gs::api::canonicalize_board(cards);
    if (!cb.status.ok()) {
      throw Failure(path + ":" + std::to_string(line_no) + ": " + status_text(cb.status));
    }

    RawEntry row;
    row.board = norm_board;
    row.flop_index = int32_t(cb.index);
    if (toks.size() == 2) {
      double w = 0.0;
      if (!parse_positive_double(toks[1], w)) {
        throw Failure(path + ":" + std::to_string(line_no) + ": invalid weight '" + toks[1] + "' (expected > 0)");
      }
      row.weight = w;
      any_weight = true;
    } else {
      any_unweighted = true;
    }
    rows.push_back(std::move(row));
  }

  if (rows.empty()) {
    throw Failure(path + ": subset file contains no flops");
  }
  if (any_weight && any_unweighted) {
    throw Failure(path + ": subset file cannot mix weighted and unweighted flops");
  }

  gs::api::FlopSubsetEntryVec out;
  out.reserve(rows.size());
  double weight_sum = 0.0;
  for (const RawEntry& r : rows) {
    const double w = any_weight ? *r.weight : 1.0;
    weight_sum += w;
    out.push_back({r.board, r.flop_index, w});
  }
  if (!(weight_sum > 0.0) || !std::isfinite(weight_sum)) {
    throw Failure(path + ": subset weights sum is invalid");
  }
  for (gs::api::FlopSubsetEntry& e : out) {
    e.weight /= weight_sum;
  }
  return out;
}

// Validates a spot template (gs.spot/2 or gs.spotdoc/2) and returns normalized gs.spot/2 JSON.
// If a postflop template omits start.board, injects a placeholder flop to validate and normalize.
std::string prepare_spot_template(const std::string& file, const std::string& text, SolveSettings& s, bool quiet) {
  const gs::api::DiagnosticVec doc_errors = apply_spotdoc_defaults(text, s);
  std::string candidate = text;

  gs::api::SpotCheck chk = gs::api::check_spot(candidate);
  if (!chk.status.ok()) {
    // Allow a boardless flop template by substituting a placeholder flop during validation.
    nlohmann::json j = nlohmann::json::parse(text, nullptr, false);
    if (j.is_object()) {
      nlohmann::json* sp = &j;
      if (json_str_or(j, "schema") == "gs.spotdoc/2" && j.contains("spot") && j["spot"].is_object()) {
        sp = &j["spot"];
      }
      if (sp->contains("start") && (*sp)["start"].is_object() &&
          json_str_or((*sp)["start"], "street") == "flop" &&
          (!(*sp)["start"].contains("board") || (*sp)["start"]["board"].is_null() ||
           ((*sp)["start"]["board"].is_string() && (*sp)["start"]["board"].get<std::string>().empty()))) {
        (*sp)["start"]["board"] = "AsKd7c";
        candidate = j.dump();
        chk = gs::api::check_spot(candidate);
      }
    }
  }

  const int errors = print_diagnostics(file, chk.diagnostics, !quiet, false) +
                     print_diagnostics(file, doc_errors, false, false);
  if (!chk.status.ok() && errors == 0) print_error(file + ": " + status_text(chk.status));
  if (!chk.status.ok() || errors > 0) throw Failure(file + ": invalid spot");

  const nlohmann::json norm = nlohmann::json::parse(chk.normalized_json, nullptr, false);
  if (norm.is_object() && norm.contains("start") && norm["start"].is_object()) {
    const std::string street = json_str_or(norm["start"], "street");
    if (street != "flop") {
      throw Failure(file + ": batch solving requires a flop spot template (got start.street '" + street + "')");
    }
  }
  return chk.normalized_json;
}

std::string prepare_tree_override(const std::string& file, const std::string& text) {
  const nlohmann::json j = nlohmann::json::parse(text, nullptr, false);
  if (j.is_discarded() || !j.is_object()) {
    throw Failure(file + ": --tree must be a JSON object");
  }
  if (json_str_or(j, "schema") == "gs.spotdoc/2" && j.contains("spot") && j["spot"].is_object() &&
      j["spot"].contains("tree") && j["spot"]["tree"].is_object()) {
    return j["spot"]["tree"].dump();
  }
  if (j.contains("schema") && j.contains("tree") && j["tree"].is_object()) {
    return j["tree"].dump();
  }
  return j.dump();
}

// Loads request metadata from an existing flopset.json manifest when --resume DIR is used.
void load_request_from_manifest(const std::string& resume_dir, gs::api::FlopSetRequest& req,
                                gs::api::FlopSetProgress& manifest_out, bool& manifest_has_save_mode) {
  manifest_has_save_mode = false;
  manifest_out = gs::api::flopset_load_manifest(resume_dir);
  if (!manifest_out.status.ok()) {
    throw Failure(resume_dir + ": " + status_text(manifest_out.status));
  }

  const std::string mpath =
      !manifest_out.manifest_path.empty()
          ? manifest_out.manifest_path
          : (std::filesystem::path(resume_dir) / "flopset.json").string();
  const std::string raw = read_input(mpath);
  const nlohmann::json doc = nlohmann::json::parse(raw, nullptr, false);
  if (doc.is_discarded() || !doc.is_object()) {
    throw Failure(mpath + ": manifest is not a valid JSON object");
  }

  // Support both a nested "request" object and top-level metadata fields.
  const nlohmann::json& src = (doc.contains("request") && doc["request"].is_object()) ? doc["request"] : doc;

  auto get_str = [&](const char* key) -> std::optional<std::string> {
    if (auto it = src.find(key); it != src.end() && it->is_string()) return it->get<std::string>();
    if (&src != &doc) {
      if (auto it = doc.find(key); it != doc.end() && it->is_string()) return it->get<std::string>();
    }
    return std::nullopt;
  };

  if (auto v = get_str("spot_json"); v && !v->empty()) {
    req.spot_json = *v;
  } else if (auto it = src.find("spot"); it != src.end()) {
    if (it->is_string() && !it->get<std::string>().empty()) req.spot_json = it->get<std::string>();
    else if (it->is_object()) req.spot_json = it->dump();
  }

  if (auto v = get_str("blueprint_file"); v && !v->empty()) req.blueprint_file = *v;
  if (auto v = get_str("blueprint_path"); v && !v->empty()) req.blueprint_path = *v;
  if (auto v = get_str("blueprint_tree_json"); v && !v->empty()) req.blueprint_tree_json = *v;
  if (auto it = src.find("blueprint"); it != src.end() && it->is_object()) {
    if (req.blueprint_file.empty() && it->contains("file") && (*it)["file"].is_string())
      req.blueprint_file = (*it)["file"].get<std::string>();
    if (req.blueprint_path.empty() && it->contains("path") && (*it)["path"].is_string())
      req.blueprint_path = (*it)["path"].get<std::string>();
    if (req.blueprint_tree_json.empty() && it->contains("tree_json") && (*it)["tree_json"].is_string())
      req.blueprint_tree_json = (*it)["tree_json"].get<std::string>();
  }

  if (auto v = get_str("subset_id"); v && !v->empty()) req.subset_id = *v;
  else if (auto v2 = get_str("subset"); v2 && !v2->empty()) req.subset_id = *v2;

  if (auto v = get_str("library_root"); v && !v->empty()) req.library_root = *v;
  if (auto v = get_str("engine_id"); v && !v->empty()) req.engine_id = *v;
  else if (auto v2 = get_str("engine"); v2 && !v2->empty()) req.engine_id = *v2;

  if (auto v = get_str("save_mode"); v && !v->empty()) {
    if (const auto m = parse_manifest_save_mode(*v)) {
      req.save_mode = *m;
      manifest_has_save_mode = true;
    }
  }

  auto load_engine_opts = [&](const nlohmann::json& eo) {
    if (!eo.is_object()) return;
    if (eo.contains("engine_id") && eo["engine_id"].is_string() && !eo["engine_id"].get<std::string>().empty())
      req.engine_options.engine_id = eo["engine_id"].get<std::string>();
    if (eo.contains("threads")) {
      int32_t t = 0;
      if (json_to_i32(eo["threads"], t) && t >= 0) req.engine_options.threads = t;
    }
    if (eo.contains("perf") && eo["perf"].is_string()) {
      const std::string pf = eo["perf"].get<std::string>();
      if (pf == "background") req.engine_options.perf = gs::api::Performance::kBackground;
      else if (pf == "balanced") req.engine_options.perf = gs::api::Performance::kBalanced;
      else if (pf == "max") req.engine_options.perf = gs::api::Performance::kMax;
    }
    if (eo.contains("engine_json")) {
      if (eo["engine_json"].is_string()) req.engine_options.engine_json = eo["engine_json"].get<std::string>();
      else if (eo["engine_json"].is_object()) req.engine_options.engine_json = eo["engine_json"].dump();
    }
  };
  if (src.contains("engine_options")) load_engine_opts(src["engine_options"]);
  else if (&src != &doc && doc.contains("engine_options")) load_engine_opts(doc["engine_options"]);

  auto load_targets = [&](const nlohmann::json& t) {
    if (!t.is_object()) return;
    if (t.contains("target_metric") && t["target_metric"].is_number()) {
      const double v = t["target_metric"].get<double>();
      if (std::isfinite(v) && v >= 0.0) req.targets.target_metric = v;
    }
    if (t.contains("max_iterations")) {
      uint32_t v = 0;
      if (json_to_u32(t["max_iterations"], v)) req.targets.max_iterations = v;
    }
    if (t.contains("max_seconds") && t["max_seconds"].is_number()) {
      const double v = t["max_seconds"].get<double>();
      if (std::isfinite(v) && v >= 0.0) req.targets.max_seconds = v;
    }
    if (t.contains("target_seat")) {
      int32_t v = -1;
      if (json_to_i32(t["target_seat"], v)) req.targets.target_seat = v;
    }
  };
  if (src.contains("targets")) load_targets(src["targets"]);
  else if (&src != &doc && doc.contains("targets")) load_targets(doc["targets"]);

  if (req.subset_id == "custom" || req.subset_id.empty()) {
    req.subset_id = "custom";
    req.custom_flops.clear();
    if (src.contains("custom_flops") && src["custom_flops"].is_array() && !src["custom_flops"].empty()) {
      for (const auto& cf : src["custom_flops"]) {
        if (!cf.is_object() || !cf.contains("board") || !cf["board"].is_string()) continue;
        gs::api::FlopSubsetEntry e;
        e.board = cf["board"].get<std::string>();
        int32_t fi = 0;
        if (cf.contains("flop_index") && json_to_i32(cf["flop_index"], fi) && fi >= 0) {
          e.flop_index = fi;
        }
        if (cf.contains("weight") && cf["weight"].is_number()) {
          const double w = cf["weight"].get<double>();
          if (std::isfinite(w) && w >= 0.0) e.weight = w;
        }
        req.custom_flops.push_back(std::move(e));
      }
    } else if (!manifest_out.items.empty()) {
      for (const gs::api::FlopSetItem& item : manifest_out.items) {
        gs::api::FlopSubsetEntry e;
        e.board = item.board;
        e.weight = item.weight;
        std::string norm;
        gs::api::I32Vec cards;
        std::string err;
        if (parse_flop_board(item.board, norm, cards, err)) {
          const gs::api::CanonicalBoard cb = gs::api::canonicalize_board(cards);
          if (cb.status.ok()) e.flop_index = int32_t(cb.index);
        }
        req.custom_flops.push_back(std::move(e));
      }
    }
  }
}

std::string default_output_dir(const std::optional<std::string>& spot_file,
                               const std::optional<std::string>& bp_file,
                               const std::string& subset_tag) {
  std::string stem = "flopset";
  const std::optional<std::string>& src = spot_file ? spot_file : bp_file;
  if (src && *src != "-") {
    const std::string s = std::filesystem::path(*src).stem().string();
    if (!s.empty()) stem = s;
  }
  return stem + "_" + subset_tag;
}

double finite_or(double v, double fallback = 0.0) { return std::isfinite(v) ? v : fallback; }

std::string fmt_num(const char* f, double v) {
  char buf[64];
  std::snprintf(buf, sizeof buf, f, v);
  return buf;
}

void log_item_transition(const gs::api::FlopSetItem& item, int32_t total) {
  const std::string fname =
      item.file.empty() ? std::string() : std::filesystem::path(item.file).filename().string();
  switch (item.state) {
    case gs::api::FlopItemState::kDone:
      if (item.exploitability_pct >= 0.0 && std::isfinite(item.exploitability_pct)) {
        std::fprintf(stderr, "[%d/%d] %-6s  done     it=%-5u  expl=%6.3f%%  %6.2fs  %s\n",
                     int(item.index + 1), int(total), item.board.c_str(), item.iterations,
                     item.exploitability_pct, finite_or(item.wall_s), fname.c_str());
      } else {
        std::fprintf(stderr, "[%d/%d] %-6s  done     it=%-5u  %6.2fs  %s\n",
                     int(item.index + 1), int(total), item.board.c_str(), item.iterations,
                     finite_or(item.wall_s), fname.c_str());
      }
      break;
    case gs::api::FlopItemState::kSkipped:
      std::fprintf(stderr, "[%d/%d] %-6s  skipped  %s\n", int(item.index + 1), int(total),
                   item.board.c_str(), fname.c_str());
      break;
    case gs::api::FlopItemState::kFailed:
      std::fprintf(stderr, "[%d/%d] %-6s  FAILED   %s\n", int(item.index + 1), int(total),
                   item.board.c_str(), item.error.empty() ? "unknown error" : item.error.c_str());
      break;
    case gs::api::FlopItemState::kPending:
    case gs::api::FlopItemState::kRunning:
      break;
  }
}

void emit_transitions(const gs::api::FlopSetProgress& p, std::vector<gs::api::FlopItemState>& prev, bool quiet) {
  if (prev.size() < p.items.size()) {
    prev.resize(p.items.size(), gs::api::FlopItemState::kPending);
  }
  for (size_t i = 0; i < p.items.size(); ++i) {
    const gs::api::FlopItemState cur = p.items[i].state;
    if (cur != prev[i]) {
      if (!quiet && (cur == gs::api::FlopItemState::kDone || cur == gs::api::FlopItemState::kSkipped ||
                     cur == gs::api::FlopItemState::kFailed)) {
        log_item_transition(p.items[i], p.total);
      }
      prev[i] = cur;
    }
  }
}

void print_summary_json(const gs::api::FlopSetRequest& req, const gs::api::FlopSetProgress& p) {
  ojson doc;
  doc["schema"] = "gs.batch.summary/1";
  doc["status"] = {{"code", code_name(p.status.code)}, {"message", p.status.message}};
  doc["out_dir"] = req.out_dir;
  doc["manifest_path"] = p.manifest_path;
  doc["family_key"] = p.family_key;
  doc["subset"] = req.subset_id;
  doc["save_mode"] = batch_save_mode_name(req.save_mode);
  doc["cancelled"] = p.cancelled;
  doc["total"] = p.total;
  doc["done"] = p.done;
  doc["skipped"] = p.skipped;
  doc["failed"] = p.failed;
  doc["elapsed_s"] = finite_or(p.elapsed_s);

  ojson arr = ojson::array();
  for (const gs::api::FlopSetItem& item : p.items) {
    arr.push_back({
        {"index", item.index},
        {"board", item.board},
        {"weight", finite_or(item.weight)},
        {"state", item_state_name(item.state)},
        {"spot_key", item.spot_key},
        {"file", item.file},
        {"iterations", item.iterations},
        {"exploitability_pct", item.exploitability_pct >= 0.0 && std::isfinite(item.exploitability_pct)
                                   ? ojson(item.exploitability_pct)
                                   : ojson(nullptr)},
        {"wall_s", finite_or(item.wall_s)},
        {"error", item.error},
    });
  }
  doc["items"] = std::move(arr);
  write_output("-", doc.dump(2) + "\n");
}

void print_summary_text(const gs::api::FlopSetRequest& req, const gs::api::FlopSetProgress& p) {
  int32_t n_done = 0, n_skipped = 0, n_failed = 0, n_pending = 0;
  for (const gs::api::FlopSetItem& item : p.items) {
    switch (item.state) {
      case gs::api::FlopItemState::kDone: ++n_done; break;
      case gs::api::FlopItemState::kSkipped: ++n_skipped; break;
      case gs::api::FlopItemState::kFailed: ++n_failed; break;
      case gs::api::FlopItemState::kPending:
      case gs::api::FlopItemState::kRunning: ++n_pending; break;
    }
  }

  std::string out;
  out += "Batch summary: " + std::to_string(n_done) + " solved, " + std::to_string(n_skipped) +
         " skipped, " + std::to_string(n_failed) + " failed";
  if (n_pending > 0) out += ", " + std::to_string(n_pending) + " pending";
  out += " / " + std::to_string(p.total) + " total (" + fmt_num("%.2f", finite_or(p.elapsed_s)) + " s)\n";

  if (!p.manifest_path.empty()) out += "  Manifest:  " + p.manifest_path + "\n";
  if (!p.family_key.empty()) out += "  Family:    " + p.family_key + "\n";
  out += "  Save mode: " + std::string(batch_save_mode_name(req.save_mode)) + "\n";
  if (!p.status.ok()) {
    out += p.cancelled ? "  Status:    cancelled with error (" : "  Status:    error (";
    out += status_text(p.status) + ")\n";
  } else if (p.cancelled) {
    out += "  Status:    cancelled (resume with: isolver batch --resume " + req.out_dir + ")\n";
  } else if (n_failed > 0) {
    out += "  Status:    completed with errors\n";
  } else {
    out += "  Status:    completed\n";
  }

  if (!p.items.empty()) {
    out += "\n";
    out += "    #  Board   Weight   State     Iters   Expl %     Time  File / Error\n";
    for (const gs::api::FlopSetItem& item : p.items) {
      char row[128];
      const std::string expl = (item.exploitability_pct >= 0.0 && std::isfinite(item.exploitability_pct))
                                   ? fmt_num("%7.3f", item.exploitability_pct)
                                   : std::string("      -");
      const std::string wall =
          item.wall_s > 0.0 ? (fmt_num("%6.2f", finite_or(item.wall_s)) + "s") : std::string("      -");
      const std::string detail =
          item.state == gs::api::FlopItemState::kFailed
              ? item.error
              : (item.file.empty() ? std::string("-")
                                   : std::filesystem::path(item.file).filename().string());
      std::snprintf(row, sizeof row, "  %3d  %-6s  %6.4f   %-7s  %6u  %s  %s  ",
                    int(item.index + 1), item.board.c_str(), finite_or(item.weight),
                    item_state_name(item.state), item.iterations, expl.c_str(), wall.c_str());
      out += row;
      out += detail;
      out += "\n";
    }
  }

  write_output("-", out);
}

}  // namespace

int cmd_batch(int argc, char** argv, int first) {
  using namespace gs::api;

  const Args a = parse_args("batch", argc, argv, first,
                            {{"spot", true},
                             {"blueprint", true},
                             {"path", true},
                             {"tree", true},
                             {"subset", true},
                             {"output", true, "-o"},
                             {"resume", true},
                             {"no-resume", false},
                             {"library", true},
                             {"engine", true},
                             {"engine-json", true},
                             {"backend", true},
                             {"threads", true},
                             {"perf", true},
                             {"no-isomorphism", false},
                             {"target", true},
                             {"max-iters", true},
                             {"max-seconds", true},
                             {"save", true},
                             {"json", false},
                             {"quiet", false, "-q"}});

  if (a.help) {
    std::fputs(kHelp, stdout);
    return kExitOk;
  }

  if (!a.positional.empty()) {
    throw UsageError("batch", "unexpected positional argument '" + a.positional[0] + "'");
  }

  const auto spot_file = a.get("spot");
  const auto bp_file = a.get("blueprint");
  const auto bp_path = a.get("path");
  const auto tree_file = a.get("tree");
  const auto resume_dir = a.get("resume");
  const auto subset_arg = a.get("subset");
  const auto out_arg = a.get("output");
  const auto library_arg = a.get("library");
  const bool quiet = a.flag("quiet");
  const bool json_out = a.flag("json");
  const bool no_resume = a.flag("no-resume");

  if (spot_file && spot_file->empty()) {
    throw UsageError("batch", "--spot: file path cannot be empty");
  }
  if (bp_file && bp_file->empty()) {
    throw UsageError("batch", "--blueprint: file path cannot be empty");
  }
  if (resume_dir && resume_dir->empty()) {
    throw UsageError("batch", "--resume: directory path cannot be empty");
  }
  if (spot_file && bp_file) {
    throw UsageError("batch", "--spot and --blueprint exclude each other");
  }
  if (!spot_file && !bp_file && !resume_dir) {
    throw UsageError("batch", "specify --spot FILE, --blueprint FILE --path PATH, or --resume DIR");
  }
  if ((bp_path || tree_file) && spot_file) {
    throw UsageError("batch", "--path and --tree cannot be combined with --spot");
  }
  if ((bp_path || tree_file) && !bp_file && !resume_dir) {
    throw UsageError("batch", "--path and --tree require --blueprint FILE");
  }
  if (resume_dir && (spot_file || bp_file) && !no_resume) {
    throw UsageError("batch", "--resume cannot be combined with --spot or --blueprint unless --no-resume is passed");
  }
  if (bp_file && !bp_path && !resume_dir) {
    throw UsageError("batch", "--blueprint requires --path PATH");
  }

  // Validate numeric / enum flags upfront before any I/O.
  std::optional<std::string> backend_opt;
  if (const auto v = a.get("backend")) backend_opt = parse_backend("batch", *v);
  std::optional<double> target_opt, max_seconds_opt;
  std::optional<uint32_t> max_iters_opt;
  std::optional<int32_t> threads_opt;
  std::optional<Performance> perf_opt;
  std::optional<SaveMode> save_opt;
  std::optional<std::string> engine_opt, engine_json_opt;
  if (const auto v = a.get("engine")) engine_opt = *v;
  if (const auto v = a.get("engine-json"))
    engine_json_opt = v->rfind("@", 0) == 0 ? read_input(v->substr(1)) : *v;
  if (const auto v = a.get("target")) target_opt = parse_number("batch", "target", *v, 0);
  if (const auto v = a.get("max-iters")) max_iters_opt = parse_count("batch", "max-iters", *v);
  if (const auto v = a.get("max-seconds")) max_seconds_opt = parse_number("batch", "max-seconds", *v, 0);
  if (const auto v = a.get("threads")) {
    const uint32_t t = parse_count("batch", "threads", *v);
    if (t > uint32_t(std::numeric_limits<int32_t>::max())) {
      throw UsageError("batch", "--threads: value out of range '" + *v + "'");
    }
    threads_opt = int32_t(t);
  }
  if (const auto v = a.get("perf")) perf_opt = parse_perf("batch", *v);
  if (const auto v = a.get("save")) save_opt = parse_batch_save_mode(*v);
  const bool no_iso = a.flag("no-isomorphism");

  FlopSetRequest req;
  req.subset_id = "25";
  req.targets.target_metric = 0.5;
  req.save_mode = SaveMode::kLean;
  req.resume = true;

  // 1) If --resume DIR, load saved request metadata from DIR/flopset.json first.
  FlopSetProgress loaded_manifest;
  bool manifest_has_save_mode = false;
  std::filesystem::path resume_base;
  if (resume_dir) {
    load_request_from_manifest(*resume_dir, req, loaded_manifest, manifest_has_save_mode);
    resume_base = !loaded_manifest.manifest_path.empty()
                      ? std::filesystem::path(loaded_manifest.manifest_path).parent_path()
                      : std::filesystem::path(*resume_dir);
    if (resume_base.empty()) resume_base = ".";
    if (out_arg) {
      if (!no_resume) {
        std::error_code ec1, ec2;
        const auto norm_resume = std::filesystem::weakly_canonical(resume_base, ec1);
        const auto norm_out = std::filesystem::weakly_canonical(std::filesystem::path(*out_arg), ec2);
        const bool same =
            (!ec1 && !ec2) ? (norm_resume == norm_out)
                           : (resume_base.lexically_normal() == std::filesystem::path(*out_arg).lexically_normal());
        if (!same) {
          throw UsageError("batch", "-o '" + *out_arg + "' differs from --resume directory '" + resume_base.string() +
                                        "' (pass --no-resume to write to a new directory)");
        }
      }
      req.out_dir = *out_arg;
    } else {
      req.out_dir = resume_base.string();
    }
  }

  // 2) Apply explicit source options (--spot or --blueprint/--path/--tree).
  SolveSettings spot_defaults;
  spot_defaults.targets.target_metric = 0.5;
  bool has_spot_defaults = false;

  if (spot_file) {
    const std::string text = read_input(*spot_file);
    req.spot_json = prepare_spot_template(*spot_file, text, spot_defaults, quiet);
    req.blueprint_file.clear();
    req.blueprint_path.clear();
    req.blueprint_tree_json.clear();
    manifest_has_save_mode = false;
    has_spot_defaults = true;

    if (spot_defaults.engine_given && !engine_opt) {
      req.engine_id = spot_defaults.engine_id;
    }
    if (spot_defaults.target_given && !target_opt) {
      req.targets.target_metric = spot_defaults.targets.target_metric;
    }
    if (spot_defaults.targets.max_iterations > 0 && !max_iters_opt) {
      req.targets.max_iterations = spot_defaults.targets.max_iterations;
    }
    if (spot_defaults.targets.max_seconds > 0 && !max_seconds_opt) {
      req.targets.max_seconds = spot_defaults.targets.max_seconds;
    }
    if (spot_defaults.threads > 0 && !threads_opt) {
      req.engine_options.threads = spot_defaults.threads;
    }
    if (!perf_opt) {
      req.engine_options.perf = spot_defaults.perf;
    }
  } else if (bp_file) {
    req.blueprint_file = *bp_file;
    req.spot_json.clear();
    manifest_has_save_mode = false;
    if (bp_path) req.blueprint_path = *bp_path;
    if (tree_file) req.blueprint_tree_json = prepare_tree_override(*tree_file, read_input(*tree_file));
  } else if (resume_dir) {
    if ((bp_path || tree_file) && !req.spot_json.empty()) {
      throw UsageError("batch", "--path and --tree cannot be used with a spot-mode manifest");
    }
    if (bp_path) req.blueprint_path = *bp_path;
    if (tree_file) req.blueprint_tree_json = prepare_tree_override(*tree_file, read_input(*tree_file));
  }

  if (req.spot_json.empty() && req.blueprint_file.empty()) {
    const std::string where = resume_dir ? *resume_dir : req.out_dir;
    throw Failure("manifest in " + where +
                  " does not record spot or blueprint source metadata; pass --spot FILE or --blueprint FILE --path PATH");
  }
  if (!req.blueprint_file.empty() && req.blueprint_path.empty()) {
    throw UsageError("batch", "--blueprint requires --path PATH");
  }

  // 3) Subset selection (preset or @FILE).
  std::string subset_tag = req.subset_id.empty() ? "25" : req.subset_id;
  if (subset_arg) {
    if (subset_arg->rfind("@", 0) == 0) {
      const std::string fpath = subset_arg->substr(1);
      if (fpath.empty()) throw UsageError("batch", "--subset: missing file path after '@'");
      req.subset_id = "custom";
      req.custom_flops = load_custom_subset_file(fpath);
      subset_tag = "custom";
    } else {
      Status pst;
      const FlopSubsetPreset preset = flop_subset_preset(*subset_arg, pst);
      if (!pst.ok() || !preset.status.ok()) {
        throw UsageError("batch", "--subset: expected 25, 49, 95, 184, all, or @FILE, got '" + *subset_arg + "'");
      }
      req.subset_id = preset.id;
      req.custom_flops.clear();
      subset_tag = preset.id;
    }
  } else if (!resume_dir) {
    req.subset_id = "25";
    subset_tag = "25";
  }

  // 4) Output directory, library root, resume flag.
  if (!resume_dir) {
    req.out_dir = out_arg ? *out_arg : default_output_dir(spot_file, bp_file, subset_tag);
  }
  if (req.out_dir.empty() || req.out_dir == "-") {
    throw UsageError("batch", "-o/--output must be a directory path");
  }
  if (library_arg) req.library_root = *library_arg;
  if (no_resume) req.resume = false;

  // 5) Engine, options, targets, save mode overrides.
  if (engine_opt) req.engine_id = *engine_opt;
  req.engine_options.engine_id = req.engine_id;
  if (threads_opt) req.engine_options.threads = *threads_opt;
  if (perf_opt) req.engine_options.perf = *perf_opt;
  if (target_opt) req.targets.target_metric = *target_opt;
  if (max_iters_opt) req.targets.max_iterations = *max_iters_opt;
  if (max_seconds_opt) req.targets.max_seconds = *max_seconds_opt;

  const std::string effective_engine =
      !req.engine_id.empty() ? req.engine_id
                             : (!req.spot_json.empty() ? detect_effective_engine_for_spot(req.spot_json) : std::string());
  const bool is_plo_spot =
      effective_engine == "hu_postflop_omaha" ||
      (!req.spot_json.empty() && is_plo_variant(detect_spot_variant(req.spot_json)));

  if (save_opt) {
    req.save_mode = *save_opt;
  } else if (!manifest_has_save_mode) {
    req.save_mode = is_plo_spot ? SaveMode::kNoRivers : SaveMode::kLean;
  }

  // Merge engine_json carefully so we never pass unknown keys to mw3_postflop or hu_postflop_omaha.
  {
    ojson ej = ojson::object();
    if (!req.engine_options.engine_json.empty()) {
      const auto parsed = ojson::parse(req.engine_options.engine_json, nullptr, false);
      if (parsed.is_object()) ej = parsed;
    }
    if (has_spot_defaults && !spot_defaults.doc_options.empty()) {
      const auto parsed = ojson::parse(spot_defaults.doc_options, nullptr, false);
      if (parsed.is_object()) {
        for (auto it = parsed.begin(); it != parsed.end(); ++it) ej[it.key()] = it.value();
      }
    }
    if (effective_engine == "hu_postflop_omaha") {
      if (backend_opt || no_iso) {
        print_note(
            "note: --backend and --no-isomorphism do not apply to hu_postflop_omaha (CPU, no isomorphism); ignored");
      }
      ej.erase("backend");
      ej.erase("isomorphism");
    } else if (effective_engine == "mw3_postflop") {
      if (backend_opt) {
        print_note("note: --backend does not apply to mw3_postflop (CPU only); ignored");
      }
      ej.erase("backend");
      if (no_iso) ej["isomorphism"] = false;
      else if (has_spot_defaults && !spot_defaults.isomorphism) ej["isomorphism"] = false;
    } else if (effective_engine == "hu_postflop") {
      if (backend_opt) ej["backend"] = *backend_opt;
      else if (has_spot_defaults && !ej.contains("backend")) ej["backend"] = spot_defaults.backend;
      if (no_iso) ej["isomorphism"] = false;
      else if (has_spot_defaults && !ej.contains("isomorphism")) ej["isomorphism"] = spot_defaults.isomorphism;
    } else {
      // Auto-detected engine (e.g. blueprint projection): pass only explicitly requested keys.
      if (backend_opt) ej["backend"] = *backend_opt;
      if (no_iso) ej["isomorphism"] = false;
    }
    if (engine_json_opt) {
      const auto parsed = ojson::parse(*engine_json_opt, nullptr, false);
      if (parsed.is_discarded() || !parsed.is_object()) {
        throw Failure("--engine-json: not a JSON object");
      }
      for (auto it = parsed.begin(); it != parsed.end(); ++it) ej[it.key()] = it.value();
    }
    req.engine_options.engine_json = ej.empty() ? std::string() : ej.dump();
  }

  if (req.targets.target_metric <= 0.0 && req.targets.max_iterations == 0 && req.targets.max_seconds <= 0.0) {
    req.targets.target_metric = 0.5;
  }

  // 6) Create and start the batch job.
  Status st;
  FlopSetJobHolder holder;
  holder.job = flopset_create(req, st);
  if (!holder.job || !st.ok()) {
    throw Failure("flopset_create: " + status_text(st));
  }

  const BatchSignalScope signals;
  st = holder.job->start();
  if (!st.ok()) {
    throw Failure("flopset start: " + status_text(st));
  }

  const FlopSetProgress initial = holder.job->progress();
  if (!quiet) {
    std::fprintf(stderr, "Batch: %d flops (subset %s, save %s, target %g%% pot", int(initial.total),
                 req.subset_id.c_str(), batch_save_mode_name(req.save_mode), req.targets.target_metric);
    if (req.targets.max_iterations > 0) std::fprintf(stderr, ", max %u iters", req.targets.max_iterations);
    if (req.targets.max_seconds > 0.0) std::fprintf(stderr, ", max %g s", req.targets.max_seconds);
    if (!req.resume) std::fprintf(stderr, ", no-resume");
    std::fprintf(stderr, ") -> %s\n", req.out_dir.c_str());
  }

  std::vector<FlopItemState> prev_states(initial.items.size(), FlopItemState::kPending);
  emit_transitions(initial, prev_states, quiet);

  bool stop_sent = false;
  for (;;) {
    const FlopSetProgress p = holder.job->progress();
    emit_transitions(p, prev_states, quiet);
    if (p.finished) break;
    if (g_batch_signals.load() > 0 && !stop_sent) {
      stop_sent = true;
      print_note("interrupted: stopping after current batch boundary and preserving flopset.json for --resume "
                 "(Ctrl-C again quits immediately)");
      (void)holder.job->stop();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }

  const FlopSetProgress final_p = holder.job->wait();
  emit_transitions(final_p, prev_states, quiet);

  if (json_out) {
    print_summary_json(req, final_p);
  } else {
    print_summary_text(req, final_p);
  }

  if (!final_p.status.ok()) {
    if (!json_out) print_error("batch: " + status_text(final_p.status));
    return kExitError;
  }
  if (final_p.cancelled) return kExitOk;
  return final_p.failed > 0 ? kExitError : kExitOk;
}

}  // namespace isolver
