#include "app/live_fields.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <iterator>

#include "app/format.hpp"
#include "app/job_model.hpp"

namespace gs::app::live {

using gs::api::JobState;

namespace {

bool is_digit(char c) { return c >= '0' && c <= '9'; }

// UTF-8 code points that are not digits / that are digits.
struct Shape {
  size_t digits = 0, others = 0;
};
Shape shape(std::string_view s) {
  Shape r;
  for (const char c : s) {
    if (is_digit(c))
      ++r.digits;
    else if ((static_cast<unsigned char>(c) & 0xC0) != 0x80)  // not a continuation byte
      ++r.others;
  }
  return r;
}

// The numeric part of a metric in a unit other than "%" / "% pot": format_metric()'s three significant digits
// (its decimals drop exactly where the rounded text gains an integer digit), then k / M past five digits.
std::string metric_number(double v) {
  if (!std::isfinite(v)) return "-";
  const double a = std::fabs(v);
  if (a < 99999.5) return format_metric(MetricDisplay{}, v);  // 99999.6 would round to "100000"
  if (a < 9999.5e3) return NumberFormat::fixed(v / 1e3, 0) + "k";
  return NumberFormat::fixed(v / 1e6, 0) + "M";
}

bool is_letter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

}  // namespace

std::string state_template() {
  std::string best;
  for (const auto s : {JobState::kRunning, JobState::kStopping, JobState::kStopped, JobState::kFinished})
    for (const bool saving : {false, true}) {
      // A save runs only on a stopped or finished solve (JobModel::save_solution; Go waits for it).
      if (saving && (s == JobState::kRunning || s == JobState::kStopping)) continue;
      std::vector<std::string_view> phases{""};
      if (s == JobState::kRunning) phases.insert(phases.end(), std::begin(kRunningPhases), std::end(kRunningPhases));
      for (const auto phase : phases) {
        const std::string t = readout_state(s, phase, saving);
        const Shape a = shape(t), b = shape(best);
        if (a.digits + a.others > b.digits + b.others) best = t;
      }
    }
  return best;
}

std::string metric_template(const MetricDisplay& m) {
  // Values that can fall below zero (seat values, higher is better) get a sign place.
  const std::string sign = m.lower_is_better ? "" : "-";
  if (m.unit == "% pot") return sign + "888.88% pot";
  if (m.unit == "%") return sign + "888.8%";
  return sign + "88888" + (m.unit.empty() ? std::string() : " " + m.unit);
}

std::string readout_metric_template(std::string_view engine_id) {
  const std::string a = metric_template(primary_metric_display(engine_id));
  const std::string b = metric_template({"exploitability_pct", "Exploitability", "% pot", true, true});
  const Shape sa = shape(a), sb = shape(b);
  return sa.digits + sa.others >= sb.digits + sb.others ? a : b;
}

std::string iteration(uint64_t it) {
  if (it < 10'000'000) return NumberFormat::thousands(int64_t(it));
  const double v = double(it);
  if (it < 10'000'000'000ull) return NumberFormat::fixed(std::floor(v / 1e5) / 10, 1) + "M";
  return NumberFormat::fixed(std::floor(v / 1e8) / 10, 1) + "G";
}

std::string elapsed(double s) {
  if (std::isfinite(s) && s >= 100 * 3600.0) return std::to_string(int64_t(s / 3600)) + " h";
  return NumberFormat::seconds(s);
}

std::string fixed_width(double v, int int_digits, int decimals) {
  if (!std::isfinite(v)) return "-";
  // Rounding can add an integer digit (9999.96 at one decimal is "10000.0"), so drop decimals until the text
  // stops changing.
  for (int d = decimals;;) {
    const std::string s = NumberFormat::fixed(v, d);
    const size_t start = s[0] == '-' ? 1 : 0, dot = s.find('.');
    const int over = int((dot == std::string::npos ? s.size() : dot) - start) - int_digits;
    const int want = std::max(0, decimals - std::max(0, over));
    if (want >= d) return s;
    d = want;
  }
}

std::string metric(const MetricDisplay& m, double v) {
  if (m.unit == "% pot") return fixed_width(v, 3, 2) + "% pot";
  if (m.unit == "%") return fixed_width(v, 3, 1) + "%";
  return metric_number(v) + (m.unit.empty() ? std::string() : " " + m.unit);
}

std::string readout_state(JobState s, std::string_view phase, bool saving) {
  std::string name(state_name(s));
  if (!name.empty()) name[0] = char(std::toupper(static_cast<unsigned char>(name[0])));
  if (s == JobState::kRunning && !phase.empty()) name += " (" + std::string(phase) + ")";
  if (saving) name += " · saving";
  return name;
}

Readout readout(const ReadoutInput& in) {
  Readout r;
  switch (in.state) {
    case JobState::kEmpty:
    case JobState::kBuilding:
    case JobState::kReady:
    case JobState::kFailed:
    case JobState::kClosed:
      r.text = in.status_line + (in.saving ? " · saving" : "");
      return r;
    default:
      break;
  }
  r.split = true;
  r.iteration = iteration(in.iteration);
  r.metric = in.has_metric ? metric(in.metric_display, in.metric_value) : std::string(kNone);
  r.elapsed = elapsed(in.elapsed_s);
  r.state = readout_state(in.state, in.phase, in.saving);
  r.text = "it " + r.iteration + (in.has_metric ? " · " + r.metric : std::string()) + " · " + r.elapsed + " · " +
           r.state;
  return r;
}

bool fits(std::string_view value, std::string_view tmpl) {
  const Shape v = shape(value), t = shape(tmpl);
  return v.digits <= t.digits && v.digits + v.others <= t.digits + t.others;
}

std::string widest_like(std::string_view value, bool can_be_negative) {
  std::string out;
  size_t i = 0;
  const auto digit_at = [&](size_t k) { return k < value.size() && is_digit(value[k]); };
  while (i < value.size()) {
    const char c = value[i];
    const bool sign = (c == '-' || c == '+') && digit_at(i + 1);
    if (!sign && !is_digit(c)) {
      out += c;
      ++i;
      continue;
    }
    if (i > 0 && is_letter(value[i - 1])) {  // a word's digits ("As2c", "B18"): kept with the rest of the word
      while (i < value.size() && (is_digit(value[i]) || is_letter(value[i]))) out += value[i++];
      continue;
    }
    // The token: an optional sign, integer digits (with ',' grouping), then the decimals.
    const size_t begin = i;
    if (sign) ++i;
    int int_digits = 0, frac_digits = 0;
    while (digit_at(i) || (i < value.size() && value[i] == ',' && digit_at(i + 1))) {
      if (is_digit(value[i])) ++int_digits;
      ++i;
    }
    bool dot = false;
    if (i < value.size() && value[i] == '.' && digit_at(i + 1)) {
      dot = true;
      ++i;
      while (digit_at(i)) ++frac_digits, ++i;
    }
    // Digits that run into a letter ("2c", "3x") are part of a word, not a number.
    if (i < value.size() && is_letter(value[i])) {
      out.append(value.substr(begin, i - begin));
      while (i < value.size() && (is_digit(value[i]) || is_letter(value[i]))) out += value[i++];
      continue;
    }
    if (sign || can_be_negative) out += '-';
    out.append(size_t(std::max(3, int_digits)), '8');
    if (dot) out += '.' + std::string(size_t(frac_digits), '8');
  }
  return out;
}

std::vector<std::pair<std::string, std::string>> run_detail_rows(const JobModel& job, const gs::api::Targets& targets) {
  const auto& p = job.progress();
  const JobModel::Stats s = job.stats();
  const auto or_none = [](const std::string& v) { return v.empty() ? std::string(kNone) : v; };
  std::vector<std::pair<std::string, std::string>> rows;
  std::string state(state_name(p.state));
  if (!state.empty()) state[0] = char(std::toupper(static_cast<unsigned char>(state[0])));
  if (p.state == JobState::kFailed && !p.error.message.empty()) state += ": " + p.error.message;
  if (job.saving()) state += " (saving)";
  rows.emplace_back("State", state);
  rows.emplace_back("Iteration", p.state == JobState::kEmpty ? std::string(kNone) : iteration(p.iteration));
  const MetricDisplay md = job.primary_metric();  // UA4: a 3-way document's metric is exploitability_pct
  if (md.exploitability || !s.exploitability.empty())
    rows.emplace_back("Exploitability", s.exploitability.empty() ? std::string(kNone)
                                        : s.exploitability +
                                              (s.exploitability_chips.empty() ? "" : "  (" + s.exploitability_chips + ")"));
  else
    rows.emplace_back(md.label, or_none(s.primary));
  if (!s.gains.empty()) rows.emplace_back("Gains", s.gains);
  // The sampled engines' traversal count: a row from the start when the engine lists the metric.
  if (!s.samples.empty() || metric_display(job.engine_id(), "samples").label != "samples")
    rows.emplace_back("Traversals", or_none(s.samples));
  std::string tgt = targets.target_metric > 0 ? format_metric(md, targets.target_metric) : std::string("none");
  if (targets.max_iterations) tgt += ", max " + std::to_string(targets.max_iterations) + " it";
  if (targets.max_seconds > 0) tgt += ", max " + NumberFormat::fixed(targets.max_seconds, 0) + " s";
  rows.emplace_back("Target", tgt);
  rows.emplace_back("Elapsed", p.state == JobState::kEmpty ? std::string(kNone) : elapsed(p.elapsed_s));
  rows.emplace_back("Speed", or_none(s.it_per_s));
  rows.emplace_back("ETA", or_none(s.eta));
  rows.emplace_back("Memory", or_none(s.memory));
  std::string backend = s.backend;
  if (!s.threads.empty()) backend += (backend.empty() ? "" : ", ") + s.threads;
  if (!s.profile.empty()) backend += (backend.empty() ? "" : ", ") + s.profile;
  rows.emplace_back("Backend", or_none(backend));
  rows.emplace_back("Values", or_none(s.values_at));
  rows.emplace_back("Stopped", or_none(s.stop_reason));
  return rows;
}

}  // namespace gs::app::live
