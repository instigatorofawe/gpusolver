// isolver equity: all-in equity of hands (exact, every runout) or ranges (Monte Carlo), PLO and hold'em
// (PL2, docs/design/pl2.md §8; plo_scope.md §7.4).
#include <algorithm>
#include <charconv>
#include <cinttypes>
#include <cstdio>
#include <string>
#include <vector>

#include "cli.hpp"
#include "gpusolver/api/poker.hpp"
#include "nlohmann/json.hpp"

namespace isolver {

namespace {

const char* const kHelp =
    "usage: isolver equity [--variant V] PLAYER PLAYER [PLAYER...] [--board CARDS] [options]\n"
    "\n"
    "All-in equity at showdown, ties split. Each PLAYER is a hand (\"AsAhKsKh\") or a range in the variant's\n"
    "syntax (PLO: \"AA**:$ds\", \"15%\", \"(AA,KK)@50\"; hold'em: \"QQ+,AKs\"); \"*\" is a random hand. When every\n"
    "player is a hand the equity is exact over every runout; otherwise it is a seeded Monte Carlo estimate\n"
    "with its standard error.\n"
    "\n"
    "Options:\n"
    "  --variant V    plo4 (default), plo5, plo6 or nlhe\n"
    "  --board CARDS  0, 3, 4 or 5 board cards (\"Ks9h4c\"); any 0 to 5 are accepted\n"
    "  --mc           Monte Carlo even for hands\n"
    "  --samples N    Monte Carlo deals (default 1000000)\n"
    "  --seed S       Monte Carlo seed (default 1); the result does not depend on --threads\n"
    "  --threads T    Monte Carlo threads (default: all cores)\n"
    "  --json         machine-readable result on stdout\n"
    "  -h, --help     show this help\n"
    "\n"
    "Exit codes: 0 ok, 1 a bad hand, range or board, 2 usage error.\n";

using ojson = nlohmann::ordered_json;

// Card text ("As", "Td") -> index 4 * rank + suit (ranks 2..A = 0..12, suits c d h s = 0..3); -1 if not a card.
int card_index(char r, char s) {
  const std::string ranks = "23456789TJQKA", suits = "cdhs";
  const size_t ri = ranks.find(char(r >= 'a' && r <= 'z' ? r - 32 : r));
  const size_t si = suits.find(char(s >= 'A' && s <= 'Z' ? s + 32 : s));
  if (r == 0 || s == 0 || ri == std::string::npos || si == std::string::npos) return -1;
  return int(4 * ri + si);
}

// "Ks9h4c" -> card indices; throws UsageError.
gs::api::I32Vec parse_board(const std::string& text) {
  gs::api::I32Vec out;
  if (text.size() % 2) throw UsageError("equity", "--board: \"" + text + "\" is not a list of cards");
  for (size_t i = 0; i < text.size(); i += 2) {
    const int c = card_index(text[i], text[i + 1]);
    if (c < 0) throw UsageError("equity", "--board: \"" + text.substr(i, 2) + "\" is not a card");
    out.push_back(c);
  }
  return out;
}

// A specific hand of k cards (k card texts and nothing else)?
bool is_hand(const std::string& t, int k) {
  if (t.size() != size_t(2 * k)) return false;
  for (size_t i = 0; i < t.size(); i += 2)
    if (card_index(t[i], t[i + 1]) < 0) return false;
  return true;
}

// A whole number 0..2^64-1 (digits only: no sign, so "-1" does not wrap); throws UsageError.
uint64_t parse_u64(const std::string& option, const std::string& text) {
  uint64_t v = 0;
  const auto [p, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
  if (text.empty() || ec != std::errc() || p != text.data() + text.size())
    throw UsageError("equity", "--" + option + ": expected a whole number 0 to 18446744073709551615, got '" + text +
                                   "'");
  return v;
}

std::string pct(double x, int digits) {
  char b[48];
  std::snprintf(b, sizeof(b), "%.*f%%", digits, 100.0 * x);
  return b;
}

std::string with_commas(uint64_t n) {
  std::string s = std::to_string(n);
  for (int i = int(s.size()) - 3; i > 0; i -= 3) s.insert(size_t(i), ",");
  return s;
}

}  // namespace

int cmd_equity(int argc, char** argv, int first) {
  const Args a = parse_args("equity", argc, argv, first,
                            {{"variant", true}, {"board", true}, {"mc", false}, {"samples", true}, {"seed", true},
                             {"threads", true}, {"json", false}});
  if (a.help) {
    std::fputs(kHelp, stdout);
    return kExitOk;
  }
  const std::string variant = a.get("variant").value_or("plo4");
  const int k = variant == "nlhe" ? 2 : variant == "plo4" ? 4 : variant == "plo5" ? 5 : variant == "plo6" ? 6 : 0;
  if (!k) throw UsageError("equity", "--variant: \"" + variant + "\" is not plo4, plo5, plo6 or nlhe");
  if (a.positional.size() < 2) throw UsageError("equity", "expected at least two hands or ranges");
  if (a.positional.size() > 10) throw UsageError("equity", "at most 10 players");
  const gs::api::I32Vec board = parse_board(a.get("board").value_or(""));
  if (board.size() > 5) throw UsageError("equity", "--board: at most 5 cards");
  const uint64_t samples = a.get("samples") ? parse_u64("samples", *a.get("samples")) : 1000000;
  const uint64_t seed = a.get("seed") ? parse_u64("seed", *a.get("seed")) : 1;
  const uint32_t threads = a.get("threads") ? parse_count("equity", "threads", *a.get("threads")) : 0;
  if (samples == 0) throw UsageError("equity", "--samples must be positive");
  if (threads > 4096) throw UsageError("equity", "--threads: at most 4096");

  bool hands = !a.flag("mc");
  for (const std::string& p : a.positional) hands = hands && is_hand(p, k);
  const gs::api::StringVec players(a.positional.begin(), a.positional.end());
  const gs::api::HandEquity r = hands ? gs::api::equity(variant, players, board)
                                      : gs::api::equity_mc(variant, players, board, samples, seed, int32_t(threads));
  if (!r.status.ok()) throw Failure(status_text(r.status));

  std::string board_text;
  for (int32_t c : board) board_text += std::string(1, "23456789TJQKA"[c / 4]) + "cdhs"[c % 4];
  if (a.flag("json")) {
    ojson j;
    j["variant"] = variant;
    j["board"] = board_text;
    j["exact"] = r.exact;
    j[r.exact ? "boards" : "samples"] = r.boards;
    if (!r.exact) {
      j["attempts"] = r.attempts;
      j["seed"] = seed;
    } else {
      j["denominator"] = r.denominator;
    }
    ojson ps = ojson::array();
    for (size_t i = 0; i < players.size(); ++i) {
      ojson p = {{"player", players[i]}, {"equity", r.equity[i]}};
      if (r.exact) {
        p["share"] = r.share[i];
        p["wins"] = r.wins[i];
        p["ties"] = r.ties[i];
      } else {
        p["se"] = r.se[i];
      }
      ps.push_back(p);
    }
    j["players"] = ps;
    std::printf("%s\n", j.dump(2).c_str());
    return kExitOk;
  }
  std::printf("%s, %s: ", variant.c_str(), board_text.empty() ? "preflop" : ("board " + board_text).c_str());
  if (r.exact)
    std::printf("exact over %s runouts\n", with_commas(r.boards).c_str());
  else
    std::printf("Monte Carlo, %s deals (%s drawn), seed %" PRIu64 "\n", with_commas(r.boards).c_str(),
                with_commas(r.attempts).c_str(), seed);
  size_t width = 0;
  for (const auto& p : players) width = std::max(width, p.size());
  for (size_t i = 0; i < players.size(); ++i) {
    std::printf("  %-*s  %9s", int(width), players[i].c_str(), pct(r.equity[i], 4).c_str());
    if (r.exact)
      std::printf("   win %s  tie %s   %" PRIu64 "/%" PRIu64 "\n", pct(double(r.wins[i]) / double(r.boards), 2).c_str(),
                  pct(double(r.ties[i]) / double(r.boards), 2).c_str(), r.share[i], r.denominator);
    else
      std::printf(" +- %s\n", pct(r.se[i], 4).c_str());
  }
  return kExitOk;
}

}  // namespace isolver
