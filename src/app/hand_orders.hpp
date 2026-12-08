// C3' app core, U6: preflop hand orders, Top-X % / From-To selection, and library persistence
// (<library_root>/PreflopOrders/*.txt). Toolkit-free; std + gs::api only.
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "app/cards.hpp"

namespace gs::app {

// A total ordering of the 169 NLHE starting hand classes (order[0] = best, order[168] = worst).
struct HandOrder {
  std::string id;
  std::string title;
  bool builtin = false;
  std::array<int, kNumClasses> order{};
};

// The built-in preflop hand orders: Default, Equity vs Random, Playability (Suited & Connected), Pairs & High Cards.
const std::vector<HandOrder>& builtin_hand_orders();
const HandOrder& default_hand_order();
const HandOrder* find_builtin_hand_order(std::string_view id);

// Comma-separated 169 class names from best to worst ("AA,KK,QQ,...").
std::string format_hand_order(const std::array<int, kNumClasses>& order);

struct HandOrderParse {
  bool ok = false;
  std::array<int, kNumClasses> order{};
  int parsed_count = 0;  // classes explicitly listed in the input (remaining filled from Default)
  std::string error;
};
// Parses a comma / whitespace / semicolon separated list of hand classes ("AA,KK,AKs,...").
// Rejects empty text, unknown hand tokens, and duplicates. If 1..168 valid unique classes are provided,
// appends the remaining classes in Default order.
HandOrderParse parse_hand_order(std::string_view text);

// Computes combo weights for the [from_pct, to_pct] percentile slice (0..100, by preflop combos out of 1,326)
// of `order`. Boundary classes receive fractional weight proportional to their overlap with [from_pct, to_pct],
// scaled by `active_weight` (in [0, 1]; pass brush > 0 ? brush : 1.0f). Locked combos and combos not matching
// `suit_masks` retain their weight from `current`.
std::vector<float> range_from_hand_order(const std::array<int, kNumClasses>& order, double from_pct, double to_pct,
                                         float active_weight, std::span<const float> current,
                                         std::span<const uint8_t> suit_masks = {},
                                         const std::vector<uint8_t>* locked = nullptr);

// ---- Library persistence (<library_root>/PreflopOrders/*.txt, subfolders supported) ----------------------
struct HandOrderEntry {
  std::string title;
  int depth = 0;
  bool folder = false;
  bool builtin = false;
  std::string id;               // built-in id or relative path key
  std::filesystem::path path;   // empty for folders and built-ins
};

// Returns the flattened hand-orders tree: "Built-in" folder with the built-in orders, followed by any user
// saved orders under `<library_root>/PreflopOrders/`.
std::vector<HandOrderEntry> list_hand_orders(const std::filesystem::path& library_root);

std::optional<std::filesystem::path> hand_order_file_path(const std::filesystem::path& library_root,
                                                          const std::string& relative, std::string* error = nullptr);
std::optional<std::filesystem::path> save_hand_order_file(const std::filesystem::path& library_root,
                                                          const std::string& relative,
                                                          const std::array<int, kNumClasses>& order,
                                                          std::string* error = nullptr);
HandOrderParse load_hand_order_file(const std::filesystem::path& file);

}  // namespace gs::app
