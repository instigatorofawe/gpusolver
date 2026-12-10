// UA6 (docs/design/ua6.md; unified_app.md §3.9): the formats and templates of the numbers that change while a
// job solves (the status bar's readout, the tabs' metric lines, Run details, the preflop tab's lock rows, the
// combo tiles' values). Each live field sits in a box as wide as its template, the widest text its format gives
// (the Slint side measures the template once in the field's own font and zoom: components/live_text.slint), so a
// new value never moves or resizes anything. Formats keep their width while they update: fixed decimals, a
// stable abbreviation past the template's range ("12.3M"), never a wider text.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "app/preflop.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

class JobModel;

namespace live {

// ---- Templates (the digit '8' stands for any digit; the Slint side measures them in the field's font).
inline constexpr std::string_view kIterationTemplate = "8,888,888";  // iteration() below 10 M
inline constexpr std::string_view kElapsedTemplate = "88 min 88 s";  // elapsed(): "119.9 s", "59 min 59 s", "99 h 59 min"
// The running phases an engine reports while a job is Running (session/job_core.cpp: the first batch of a GPU
// solve). The build phases ("tree", "allocating") are cleared before the job runs: the readout never shows them.
inline constexpr std::string_view kRunningPhases[] = {"warming GPU"};
// The tree tab's big line (Title font): "Exploitable for 0.123 % of the pot per hand".
inline constexpr std::string_view kExploitTemplate = "Exploitable for 888.888 % of the pot per hand";

// The state field's template: the widest readout_state() over every state the split readout shows, each running
// phase (kRunningPhases) and saving where a save can run (Stopped, Finished): "Running (warming GPU)".
std::string state_template();

// A metric's template in its unit: "888.88% pot", "888.8%", "88888 mbb/hand" (metric() never gives more).
std::string metric_template(const MetricDisplay& m);
// The status bar's metric field shows the HU exploitability or the engine's primary metric: the wider template.
std::string readout_metric_template(std::string_view engine_id);

// ---- Formats.
// "1,204"; from 10,000,000 on "12.3M", from 10,000 M on "12.3G" (never wider than kIterationTemplate).
std::string iteration(uint64_t it);
// NumberFormat::seconds() below 100 hours ("31.4 s", "2 min 05 s", "1 h 05 min"); from 100 h on "123 h".
std::string elapsed(double seconds);
// `v` with `decimals` decimals while its integer part has at most `int_digits` digits; past that the decimals
// give way one by one (1234.5 at 3 + 2 -> "1234.5", 12345.6 -> "12346"), so the text keeps its width as long as
// it can. "-" for NaN. The sign takes a place of its own.
std::string fixed_width(double v, int int_digits, int decimals);
// format_metric() held to metric_template(): "0.27% pot" (fixed_width 3 + 2), "12.3%" (3 + 1), "115 mbb/hand"
// (three significant digits; from 100,000 on "123k mbb/hand").
std::string metric(const MetricDisplay& m, double v);

// ---- The status bar's readout, field by field.
struct Readout {
  bool split = false;  // Running, Stopping, Stopped or Finished (from iteration 0 on): the four fields; else `text`
  std::string iteration, metric, elapsed, state;
  std::string text;  // the whole line ("it 1,204 · 0.27% pot · 4.7 s · Running"; "Ready", "Failed: …")
};
struct ReadoutInput {
  gs::api::JobState state = gs::api::JobState::kEmpty;
  std::string status_line;  // JobModel::status_line() for the states without a solve ("Ready", "Failed: …")
  uint64_t iteration = 0;
  bool has_metric = false;
  MetricDisplay metric_display;  // the shown metric's unit
  double metric_value = 0;
  double elapsed_s = 0;
  std::string phase;  // the running phase (kRunningPhases: "warming GPU"), may be ""
  bool saving = false;
};
Readout readout(const ReadoutInput& in);
// The readout's state field: "Running", "Running (warming GPU)", "Finished", "Stopped · saving".
std::string readout_state(gs::api::JobState s, std::string_view phase, bool saving);

// ---- Checks (app-core tests, the gate): does `value` fit the box of `tmpl`? No more digits and no more code
// points than the template: a model of the font (every digit as wide as '8', a letter or mark about a digit's
// width) that is good enough for the numeric templates above, whose other characters are the same few marks
// and unit letters as their values'.
bool fits(std::string_view value, std::string_view tmpl);
// The widest text of the same shape as `value`: each number gets at least three integer digits, every digit an
// '8', and a sign place when it `can_be_negative` or carries a sign ("24.10" -> "-888.88"; "52%" with
// can_be_negative false -> "888%"). A number is a run of digits (',' grouping, '.' decimals) that touches no
// letter: the digits of a token such as "As2c" stay as they are. The combo tiles size their lines from it
// (TileLine::value_template, built part by part where a line mixes frequencies and EVs), so a value that changes
// from "5%" to "52%" to "100%" does not change how the line's label fits.
std::string widest_like(std::string_view value, bool can_be_negative);

// ---- Run details (the tree and preflop tabs' collapsible stats block): the same rows in the same order for
// the whole life of a job, "–" until a value is reported, so the block (and the log under it) keeps its rows
// while a solve updates them. Gains appear with the locks that report them.
std::vector<std::pair<std::string, std::string>> run_detail_rows(const JobModel& job, const gs::api::Targets& targets);
inline constexpr std::string_view kNone = "–";

}  // namespace live
}  // namespace gs::app
