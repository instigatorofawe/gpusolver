// isolver range count: how many hands a range expression matches (PL2, docs/design/pl2.md §8; plo_scope.md §7.4).
#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <string>

#include "cli.hpp"
#include "gpusolver/api/poker.hpp"
#include "nlohmann/json.hpp"

namespace isolver {

namespace {

const char* const kHelp =
    "usage: isolver range count [--variant V] EXPR [--json]\n"
    "\n"
    "Counts the hands a range matches: PLO syntax for plo4 / plo5 / plo6 (\"AA**!AAA*:$ds\", \"15%\",\n"
    "\"(AA,KK)@50\"), the hold'em syntax for nlhe (\"QQ+,AKs\"). Prints the count, the weighted count, the share\n"
    "of all hands and the normalized expression; diagnostics point at the offending part of EXPR.\n"
    "\n"
    "Options:\n"
    "  --variant V  plo4 (default), plo5, plo6 or nlhe\n"
    "  --json       machine-readable result on stdout\n"
    "  -h, --help   show this help\n"
    "\n"
    "Exit codes: 0 ok, 1 the expression does not parse or matches no hands, 2 usage error.\n";

using ojson = nlohmann::ordered_json;

// "message" and the expression with a caret line under the offending bytes.
void print_diagnostic(const std::string& expr, const gs::api::HandRangeDiagnostic& d) {
  std::fprintf(stderr, "isolver: %s: %s\n  %s\n  %s%s\n", d.severity >= 2 ? "error" : "warning", d.message.c_str(),
               expr.c_str(), std::string(size_t(std::max(0, d.offset)), ' ').c_str(),
               std::string(size_t(std::max(1, d.length)), '^').c_str());
}

std::string with_commas(uint64_t n) {
  std::string s = std::to_string(n);
  for (int i = int(s.size()) - 3; i > 0; i -= 3) s.insert(size_t(i), ",");
  return s;
}

}  // namespace

int cmd_range(int argc, char** argv, int first) {
  const Args a = parse_args("range", argc, argv, first, {{"variant", true}, {"json", false}});
  if (a.help) {
    std::fputs(kHelp, stdout);
    return kExitOk;
  }
  if (a.positional.empty()) throw UsageError("range", "expected 'count'");
  if (a.positional[0] != "count") throw UsageError("range", "unknown subcommand '" + a.positional[0] + "' (expected count)");
  if (a.positional.size() != 2) throw UsageError("range", "expected one range expression (quote it)");
  const std::string variant = a.get("variant").value_or("plo4");
  const std::string& expr = a.positional[1];
  uint64_t hands = 0, total = 0;
  double weighted = 0;
  std::string normalized;
  gs::api::HandRangeDiagnosticVec diags;
  if (variant == "nlhe") {
    const gs::api::RangeParse r = gs::api::parse_range(expr);
    if (!r.status.ok()) throw Failure(status_text(r.status));
    for (float w : r.weights) hands += w > 0;
    weighted = r.combos;
    normalized = r.normalized;
    total = 1326;
  } else if (variant == "plo4" || variant == "plo5" || variant == "plo6") {
    const gs::api::HandCount r = gs::api::count_hands(variant, expr);
    diags = r.diagnostics;
    if (!r.status.ok()) {
      for (const auto& d : diags) print_diagnostic(expr, d);
      if (diags.empty()) throw Failure(status_text(r.status));
      throw Failure("");
    }
    hands = r.hands;
    weighted = r.weighted;
    normalized = r.normalized;
    total = variant == "plo4" ? 270725 : variant == "plo5" ? 2598960 : 20358520;
  } else {
    throw UsageError("range", "--variant: \"" + variant + "\" is not plo4, plo5, plo6 or nlhe");
  }
  if (a.flag("json")) {
    ojson j = {{"variant", variant}, {"expr", expr},       {"normalized", normalized},
               {"hands", hands},     {"weighted", weighted}, {"total", total}};
    ojson ds = ojson::array();
    for (const auto& d : diags)
      ds.push_back({{"severity", d.severity >= 2 ? "error" : "warning"},
                    {"offset", d.offset},
                    {"length", d.length},
                    {"message", d.message}});
    j["diagnostics"] = ds;
    std::printf("%s\n", j.dump(2).c_str());
  } else {
    for (const auto& d : diags) print_diagnostic(expr, d);
    std::printf("%s hands (%.6g weighted) of %s, %.4f%%\nnormalized: %s\n", with_commas(hands).c_str(), weighted,
                with_commas(total).c_str(), 100.0 * double(hands) / double(total), normalized.c_str());
  }
  return hands == 0 ? kExitError : kExitOk;
}

}  // namespace isolver
