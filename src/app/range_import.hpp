// C3' app core, U6: clipboard / text range importer (standard syntax + bracket weights `[w]hand,hand[/w]`)
// and range arithmetic (+, -, Max, Min). Toolkit-free; std + gs::api only.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gs::app {

struct RangeImportResult {
  bool ok = false;
  std::vector<float> weights;  // 1326 weights in engine combo order when ok
  std::string error;           // human-readable diagnostic when !ok
  bool used_brackets = false;  // true when [w]...[/w] bracket blocks were parsed
};

// Parses range text from the clipboard, a range file, or the editor:
//   - standard solver syntax ("AA,KK,AKs:0.5,TT-66,AJs+,AhKh:0.25")
//   - bracket-weight blocks ("[50]AKs,AQs[/50],[25.5]TT-88[/25.5]" or "[0.5]AKs[/0.5]")
//   - percentage colon suffix ("AKs:50%")
//   - comma, semicolon, or whitespace/newline separated tokens
// Bracket weight scale: if any bracket tag has '%', a value > 1, or is an integer '1' (no '.') with no
// fractional decimal tag in (0, 1), all bracket weights in the string are interpreted as percentages
// (0..100 -> 0..1); otherwise they are fractions (0..1). Thus "[1]72o[/1]" is 1%, whereas "[1.0]72o[/1.0]"
// and "[0.5]AA[/0.5],[1]KK[/1]" use fraction scale.
RangeImportResult import_range_text(std::string_view text);

// Binary range arithmetic (gui.md §2.4, ui_layout_plan.md §3.4).
enum class RangeArithOp : uint8_t { kAdd, kSub, kMax, kMin };

// Combines `a` and `b` combo-by-combo (clamped to [0, 1]). Combos marked non-zero in `locked` keep `a[c]`.
std::vector<float> combine_ranges(std::span<const float> a, std::span<const float> b, RangeArithOp op,
                                  const std::vector<uint8_t>* locked = nullptr);

// Undo label for `op` ("Add Range", "Subtract Range", "Max Range", "Min Range").
std::string arith_label(RangeArithOp op);

}  // namespace gs::app
