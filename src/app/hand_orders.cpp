#include "app/hand_orders.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <numeric>
#include <system_error>

#include "app/file_io.hpp"
#include "app/paths.hpp"
#include "app/pk_range.hpp"

namespace gs::app {

namespace fs = std::filesystem;

namespace {

std::string lower_str(std::string s) {
  for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool is_hidden(const fs::path& p) {
  const std::string n = p.filename().string();
  return n.empty() || n[0] == '.';
}

int parse_rank_char(char c) {
  static constexpr std::string_view kRanks = "23456789TJQKA";
  const auto p = kRanks.find(char(std::toupper(static_cast<unsigned char>(c))));
  return p == std::string_view::npos ? -1 : int(p);
}

// Parses one class name ("AA", "AKs", "AKo") into its grid index 0..168, or -1 if invalid.
int parse_class_token(std::string_view tok) {
  if (tok.size() != 2 && tok.size() != 3) return -1;
  const int r1 = parse_rank_char(tok[0]);
  const int r2 = parse_rank_char(tok[1]);
  if (r1 < 0 || r2 < 0) return -1;
  if (r1 == r2) {
    if (tok.size() != 2) return -1;
    const int idx = 12 - r1;
    return class_at(idx, idx);
  }
  if (tok.size() != 3) return -1;
  const char q = char(std::tolower(static_cast<unsigned char>(tok[2])));
  if (q != 's' && q != 'o') return -1;
  const int hi = std::max(r1, r2);
  const int lo = std::min(r1, r2);
  const int r_hi = 12 - hi;
  const int r_lo = 12 - lo;
  // Grid order: suited above diagonal (row = r_hi, col = r_lo); offsuit below (row = r_lo, col = r_hi).
  return q == 's' ? class_at(r_hi, r_lo) : class_at(r_lo, r_hi);
}

std::array<int, kNumClasses> order_from_names(std::string_view csv) {
  std::array<int, kNumClasses> out{};
  std::array<bool, kNumClasses> seen{};
  int pos = 0;
  size_t i = 0;
  while (i < csv.size() && pos < kNumClasses) {
    while (i < csv.size() && (csv[i] == ',' || std::isspace(static_cast<unsigned char>(csv[i])))) ++i;
    const size_t start = i;
    while (i < csv.size() && csv[i] != ',' && !std::isspace(static_cast<unsigned char>(csv[i]))) ++i;
    if (i > start) {
      const int cls = parse_class_token(csv.substr(start, i - start));
      if (cls >= 0 && !seen[size_t(cls)]) {
        seen[size_t(cls)] = true;
        out[size_t(pos++)] = cls;
      }
    }
  }
  for (int k = 0; k < kNumClasses && pos < kNumClasses; ++k) {
    if (!seen[size_t(k)]) out[size_t(pos++)] = k;
  }
  return out;
}

// Equity vs 1 random hand (HU all-in preflop equity, best to worst across all 169 NLHE hand classes).
constexpr std::string_view kEquityVsRandomCsv =
    "AA,KK,QQ,JJ,TT,99,88,AKs,77,AQs,AJs,AKo,ATs,AQo,AJo,KQs,66,A9s,ATo,KJs,"
    "A8s,KTs,KQo,A7s,A9o,KJo,55,QJs,K9s,A5s,A6s,A8o,KTo,QTs,A4s,A7o,K8s,A3s,QJo,K9o,"
    "A5o,A6o,Q9s,K7s,JTs,A2s,QTo,44,A4o,K6s,K8o,Q8s,A3o,K5s,J9s,Q9o,JTo,K7o,A2o,K4s,"
    "Q7s,K6o,K3s,T9s,J8s,33,Q6s,Q8o,K5o,J9o,K2s,Q5s,T8s,K4o,J7s,Q4s,Q7o,T9o,J8o,K3o,"
    "Q6o,Q3s,98s,T7s,J6s,K2o,22,Q2s,Q5o,J5s,T8o,J7o,Q4o,97s,J4s,T6s,J3s,Q3o,98o,87s,"
    "T7o,J6o,96s,J2s,Q2o,T5s,J5o,T4s,97o,86s,J4o,T6o,95s,T3s,76s,J3o,87o,T2s,85s,96o,"
    "J2o,T5o,94s,75s,T4o,93s,86o,65s,84s,95o,T3o,92s,76o,74s,T2o,54s,85o,64s,83s,94o,"
    "75o,82s,73s,93o,65o,53s,63s,84o,92o,43s,74o,72s,54o,64o,52s,62s,83o,42s,82o,73o,"
    "53o,63o,32s,43o,72o,52o,62o,42o,32o";

// Default balanced NLHE preflop strength ranking (combines equity, suitedness, and playability).
constexpr std::string_view kDefaultOrderCsv =
    "AA,KK,QQ,JJ,AKs,TT,AQs,AJs,KQs,99,ATs,AKo,KJs,QJs,88,KTs,QTs,JTs,AQo,A9s,"
    "77,A8s,KQo,A5s,AJo,K9s,A7s,A4s,T9s,Q9s,66,J9s,A6s,A3s,ATo,KJo,A2s,98s,K8s,QJo,"
    "55,T8s,KTo,K7s,J8s,Q8s,87s,QTo,K6s,A9o,JTo,97s,K5s,44,76s,K4s,A8o,Q7s,T7s,K9o,"
    "86s,K3s,J7s,65s,A5o,Q6s,A7o,33,K2s,96s,Q9o,J9o,54s,A4o,Q5s,75s,T9o,A6o,Q4s,85s,"
    "J6s,64s,22,T6s,K8o,A3o,Q3s,98o,J5s,53s,Q2s,74s,A2o,J4s,K7o,95s,87o,T8o,63s,43s,"
    "J3s,Q8o,J8o,T5s,84s,K6o,76o,97o,J2s,T4s,52s,65o,K5o,T3s,94s,73s,42s,Q7o,T7o,86o,"
    "T2s,K4o,62s,93s,54o,J7o,83s,32s,92s,K3o,Q6o,96o,75o,82s,72s,K2o,Q5o,85o,64o,T6o,"
    "J6o,Q4o,53o,95o,74o,J5o,Q3o,43o,84o,J4o,Q2o,63o,T5o,J3o,94o,T4o,52o,73o,J2o,93o,"
    "42o,T3o,83o,62o,92o,T2o,82o,32o,72o";

// Deep-stack cash playability ranking: elevates suited connectors, suited aces, and pocket pairs.
std::array<int, kNumClasses> build_playability_order() {
  std::array<int, kNumClasses> idx{};
  std::iota(idx.begin(), idx.end(), 0);
  auto score = [](int cls) -> double {
    const int row = cls / kGridSize;
    const int col = cls % kGridSize;
    const int hi = 12 - std::min(row, col);  // 0=2 .. 12=A
    const int lo = 12 - std::max(row, col);
    const bool pair = (row == col);
    const bool suited = (row < col);
    const int gap = hi - lo;
    if (pair) {
      // AA..22: strong playability across all pairs, slight curve for top pairs.
      return 38.0 + double(hi) * 4.8 + (hi >= 8 ? double(hi - 7) * 1.4 : 0.0);
    }
    double s = double(hi) * 3.1 + double(lo) * 2.0;
    if (suited) {
      s += 13.5;
      if (hi == 12) s += 6.0;  // nut flush potential (Axs)
      if (hi == 11) s += 2.0;  // Kxs
      if (gap == 1 && lo >= 2) s += 9.5;   // suited connectors (54s..AKs)
      else if (gap == 2 && lo >= 2) s += 5.5;  // suited 1-gappers
      else if (gap == 3 && lo >= 3) s += 2.5;
      if (hi == 12 && lo <= 3) s += 2.5;  // wheel suited aces (A5s-A2s)
    } else {
      if (hi >= 8 && lo >= 8) s += 5.0;  // offsuit broadways
      if (gap == 1 && lo >= 6) s += 2.0;
    }
    return s;
  };
  std::stable_sort(idx.begin(), idx.end(), [&](int a, int b) {
    const double sa = score(a), sb = score(b);
    if (std::fabs(sa - sb) > 1e-9) return sa > sb;
    return a < b;
  });
  return idx;
}

// Pairs & High Cards: all pocket pairs first (AA..22), then suited high cards, then offsuit high cards.
std::array<int, kNumClasses> build_pairs_first_order() {
  std::array<int, kNumClasses> idx{};
  std::iota(idx.begin(), idx.end(), 0);
  auto key = [](int cls) {
    const int row = cls / kGridSize;
    const int col = cls % kGridSize;
    const int hi = 12 - std::min(row, col);
    const int lo = 12 - std::max(row, col);
    const bool pair = (row == col);
    const bool suited = (row < col);
    const int tier = pair ? 3 : suited ? 2 : 1;
    return std::tuple<int, int, int>{tier, hi, lo};
  };
  std::stable_sort(idx.begin(), idx.end(), [&](int a, int b) { return key(a) > key(b); });
  return idx;
}

void scan_order_dir(const fs::path& dir, const fs::path& base, int depth, std::vector<HandOrderEntry>& out) {
  if (depth > 8) return;
  std::error_code ec;
  std::vector<fs::path> dirs, files;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    const fs::path p = it->path();
    if (is_hidden(p)) continue;
    std::error_code e2;
    if (it->is_directory(e2))
      dirs.push_back(p);
    else if (lower_str(p.extension().string()) == ".txt")
      files.push_back(p);
  }
  auto by_name = [](const fs::path& a, const fs::path& b) {
    return lower_str(a.filename().string()) < lower_str(b.filename().string());
  };
  std::sort(dirs.begin(), dirs.end(), by_name);
  std::sort(files.begin(), files.end(), by_name);
  for (const auto& d : dirs) {
    out.push_back({d.filename().string(), depth, true, false, {}, {}});
    scan_order_dir(d, base, depth + 1, out);
  }
  for (const auto& f : files) {
    std::error_code e2;
    const std::string rel = fs::relative(f, base, e2).generic_string();
    out.push_back({f.stem().string(), depth, false, false, "file:" + (e2 ? f.filename().string() : rel), f});
  }
}

}  // namespace

const std::vector<HandOrder>& builtin_hand_orders() {
  static const std::vector<HandOrder> kOrders = {
      {"default", "Default", true, order_from_names(kDefaultOrderCsv)},
      {"equity_vs_random", "Equity vs Random", true, order_from_names(kEquityVsRandomCsv)},
      {"playability", "Playability (Suited & Connected)", true, build_playability_order()},
      {"pairs_first", "Pairs & High Cards", true, build_pairs_first_order()},
  };
  return kOrders;
}

const HandOrder& default_hand_order() { return builtin_hand_orders()[0]; }

const HandOrder* find_builtin_hand_order(std::string_view id) {
  for (const auto& o : builtin_hand_orders())
    if (o.id == id) return &o;
  return nullptr;
}

std::string format_hand_order(const std::array<int, kNumClasses>& order) {
  std::string out;
  out.reserve(kNumClasses * 4);
  const auto& tbl = class_table();
  for (size_t i = 0; i < size_t(kNumClasses); ++i) {
    if (i > 0) out += ',';
    const int cls = order[i];
    out += (cls >= 0 && cls < kNumClasses) ? tbl[size_t(cls)].name : "??";
  }
  return out;
}

HandOrderParse parse_hand_order(std::string_view text) {
  HandOrderParse res;
  std::array<bool, kNumClasses> seen{};
  int pos = 0;
  size_t i = 0;
  const size_t n = text.size();
  auto is_sep = [](char c) {
    return c == ',' || c == ';' || std::isspace(static_cast<unsigned char>(c)) != 0;
  };
  while (i < n) {
    while (i < n && is_sep(text[i])) ++i;
    if (i >= n) break;
    const size_t start = i;
    while (i < n && !is_sep(text[i])) ++i;
    const std::string_view tok = text.substr(start, i - start);
    const int cls = parse_class_token(tok);
    if (cls < 0) {
      res.error = "unknown hand class '" + std::string(tok) + "' in preflop order";
      return res;
    }
    if (seen[size_t(cls)]) {
      res.error = "duplicate hand class '" + std::string(tok) + "' in preflop order";
      return res;
    }
    seen[size_t(cls)] = true;
    res.order[size_t(pos++)] = cls;
  }
  if (pos == 0) {
    res.error = "preflop hand order is empty";
    return res;
  }
  res.parsed_count = pos;
  // Fill any omitted classes from the default hand order so the result is always a valid 169-class ordering.
  if (pos < kNumClasses) {
    for (const int cls : default_hand_order().order) {
      if (!seen[size_t(cls)] && pos < kNumClasses) {
        seen[size_t(cls)] = true;
        res.order[size_t(pos++)] = cls;
      }
    }
  }
  res.ok = true;
  return res;
}

std::vector<float> range_from_hand_order(const std::array<int, kNumClasses>& order, double from_pct, double to_pct,
                                         float active_weight, std::span<const float> current,
                                         std::span<const uint8_t> suit_masks, const std::vector<uint8_t>* locked) {
  std::vector<float> out(size_t(kNumCombos), 0.0f);
  for (size_t c = 0; c < size_t(kNumCombos); ++c)
    out[c] = c < current.size() ? clamp_weight(current[c]) : 0.0f;

  from_pct = std::clamp(from_pct, 0.0, 100.0);
  to_pct = std::clamp(to_pct, 0.0, 100.0);
  if (to_pct < from_pct) std::swap(from_pct, to_pct);

  const double lo = (from_pct / 100.0) * double(kNumCombos);
  const double hi = (to_pct / 100.0) * double(kNumCombos);
  const float aw = clamp_weight(active_weight);

  const auto& classes = class_table();
  double cum = 0.0;
  for (int rank = 0; rank < kNumClasses; ++rank) {
    const int cls = order[size_t(rank)];
    if (cls < 0 || cls >= kNumClasses) continue;
    const HandClassInfo& info = classes[size_t(cls)];
    const double c0 = cum;
    const double c1 = cum + double(info.count);
    cum = c1;

    const double overlap = std::max(0.0, std::min(c1, hi) - std::max(c0, lo));
    const double frac = info.count > 0 ? std::clamp(overlap / double(info.count), 0.0, 1.0) : 0.0;
    const float w = frac <= 1e-6 ? 0.0f
                  : frac >= 1.0 - 1e-6 ? aw
                  : clamp_weight(float(std::round(frac * double(aw) * 100.0) / 100.0));

    for (int i = 0; i < info.count; ++i) {
      const int c = info.combos[size_t(i)];
      if (locked && size_t(c) < locked->size() && (*locked)[size_t(c)] != 0) continue;
      if (!combo_matches_suits(c, suit_masks)) continue;
      out[size_t(c)] = w;
    }
  }
  return out;
}

std::vector<HandOrderEntry> list_hand_orders(const fs::path& library_root) {
  std::vector<HandOrderEntry> out;
  out.push_back({"Built-in", 0, true, true, {}, {}});
  for (const auto& o : builtin_hand_orders()) {
    out.push_back({o.title, 1, false, true, o.id, {}});
  }
  if (!library_root.empty()) {
    const fs::path dir = library_folder(library_root, LibraryFolder::kPreflopOrders);
    std::error_code ec;
    if (fs::exists(dir, ec)) {
      std::vector<HandOrderEntry> user_entries;
      scan_order_dir(dir, dir, 1, user_entries);
      if (!user_entries.empty()) {
        out.push_back({"Saved", 0, true, false, {}, {}});
        out.insert(out.end(), std::make_move_iterator(user_entries.begin()),
                   std::make_move_iterator(user_entries.end()));
      }
    }
  }
  return out;
}

std::optional<fs::path> hand_order_file_path(const fs::path& library_root, const std::string& relative,
                                             std::string* error) {
  fs::path p = library_folder(library_root, LibraryFolder::kPreflopOrders);
  std::string part;
  std::vector<std::string> parts;
  for (const char c : relative + "/") {
    if (c == '/' || c == '\\') {
      while (!part.empty() && std::isspace(static_cast<unsigned char>(part.back()))) part.pop_back();
      if (!part.empty() && part != "." && part != "..") parts.push_back(sanitize_file_name(part));
      part.clear();
    } else {
      part += c;
    }
  }
  if (parts.empty()) {
    if (error) *error = "empty preflop order name";
    return std::nullopt;
  }
  std::string name = parts.back();
  parts.pop_back();
  for (const auto& d : parts) p /= d;
  if (lower_str(fs::path(name).extension().string()) != ".txt") name += ".txt";
  p /= name;
  return p;
}

std::optional<fs::path> save_hand_order_file(const fs::path& library_root, const std::string& relative,
                                             const std::array<int, kNumClasses>& order, std::string* error) {
  const auto p = hand_order_file_path(library_root, relative, error);
  if (!p) return std::nullopt;
  if (!write_file_atomic(*p, format_hand_order(order) + "\n", error)) return std::nullopt;
  return p;
}

HandOrderParse load_hand_order_file(const fs::path& file) {
  std::string err;
  const auto text = read_file(file, &err);
  if (!text) {
    HandOrderParse r;
    r.error = err.empty() ? "cannot read " + file.filename().string() : err;
    return r;
  }
  return parse_hand_order(*text);
}

}  // namespace gs::app
