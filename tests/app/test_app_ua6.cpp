// UA6 (docs/design/ua6.md; unified_app.md §3.9): the live fields' formats keep to their templates, so the boxes
// sized from the templates never need to grow; the readout splits into fields; Run details keeps its rows for the
// whole solve; the combo tiles' value templates keep their shape while a value changes.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>

#include "api/stub/stub_backend.hpp"
#include "app/job_model.hpp"
#include "app/live_fields.hpp"
#include "fixtures.hpp"
#include "test_framework.hpp"

using namespace gs::app;
namespace api = gs::api;

// CHECK with what failed (the value that did not fit).
#define UA6_CHECK_MSG(cond, msg)                                                                  \
  do {                                                                                            \
    if (!(cond)) ::gs::test::report(__FILE__, __LINE__, std::string("CHECK(" #cond "): ") + (msg)); \
  } while (0)

namespace {

MetricDisplay pct_pot() { return {"exploitability_pct", "Exploitability", "% pot", true, true}; }
MetricDisplay mbb() { return {"avg_pos_regret_mbb", "Average positive regret", "mbb/hand", true, false}; }
MetricDisplay seat_value() { return {"ev_seat0", "SB value", "mbb/hand", false, false}; }
MetricDisplay percent() { return {"pruned_pct", "Pruned", "%", true, false}; }

// Values from 0 up past `hi` on a fine log scale (and their negatives when `negative`), plus the decade edges
// where formats change length (9.995, 99.95, ...).
std::vector<double> sweep(double hi, bool negative) {
  std::vector<double> v = {0.0};
  for (double x = 1e-4; x < hi; x *= 1.0137) v.push_back(x);
  for (double e = 1e-3; e < hi; e *= 10)
    for (const double f : {0.9995, 0.99995, 1.0, 9.9949, 9.995, 9.9951})
      if (e * f < hi) v.push_back(e * f);
  if (negative) {
    const size_t n = v.size();
    for (size_t i = 0; i < n; ++i) v.push_back(-v[i]);
  }
  return v;
}

std::string first_miss(const std::vector<double>& vals, const MetricDisplay& m) {
  const std::string t = live::metric_template(m);
  for (const double x : vals)
    if (!live::fits(live::metric(m, x), t)) return live::metric(m, x) + " vs " + t;
  return {};
}

}  // namespace

TEST(app_ua6_fits_model) {
  CHECK(live::fits("1,204", live::kIterationTemplate));
  CHECK(live::fits("9,999,999", live::kIterationTemplate));
  CHECK(!live::fits("10,000,000", live::kIterationTemplate));  // one digit too many: iteration() abbreviates
  CHECK(live::fits("12.3M", live::kIterationTemplate));
  CHECK(live::fits("0.27% pot", "888.88% pot"));
  CHECK(!live::fits("1234.56% pot", "888.88% pot"));
  CHECK(live::fits("–", "8"));  // a code point, not three bytes
}

TEST(app_ua6_iteration_keeps_its_width) {
  CHECK(live::iteration(0) == "0");
  CHECK(live::iteration(1204) == "1,204");
  CHECK(live::iteration(9'999'999) == "9,999,999");
  CHECK(live::iteration(10'000'000) == "10.0M");
  CHECK(live::iteration(12'345'678) == "12.3M");
  CHECK(live::iteration(4'294'967'295ull) == "4294.9M");
  CHECK(live::iteration(12'345'678'901ull) == "12.3G");
  std::string miss;
  for (uint64_t it = 0; it < 2'000'000'000'000ull && miss.empty(); it = it * 11 / 10 + 1)
    if (!live::fits(live::iteration(it), live::kIterationTemplate)) miss = live::iteration(it);
  for (const uint64_t it : {99ull, 100ull, 999ull, 1000ull, 9'999'999ull, 10'000'000ull, 9'999'999'999ull,
                            10'000'000'000ull, 4'294'967'295ull})
    if (!live::fits(live::iteration(it), live::kIterationTemplate)) miss = live::iteration(it);
  UA6_CHECK_MSG(miss.empty(), "iteration " + miss + " is wider than " + std::string(live::kIterationTemplate));
}

TEST(app_ua6_elapsed_keeps_its_width) {
  CHECK(live::elapsed(4.71) == "4.7 s");
  CHECK(live::elapsed(119.94) == "119.9 s");
  CHECK(live::elapsed(125) == "2 min 05 s");
  CHECK(live::elapsed(3599) == "59 min 59 s");
  CHECK(live::elapsed(3900) == "1 h 05 min");
  CHECK(live::elapsed(99 * 3600.0 + 59 * 60) == "99 h 59 min");
  CHECK(live::elapsed(123 * 3600.0) == "123 h");
  CHECK(live::elapsed(std::nan("")) == "-");
  std::string miss;
  for (double s = 0; s < 3.5e7 && miss.empty(); s = s * 1.01 + 0.05)  // to ~9,700 h
    if (!live::fits(live::elapsed(s), live::kElapsedTemplate)) miss = live::elapsed(s);
  for (const double s : {119.94, 119.96, 120.0, 3599.4, 3599.6, 359999.0, 360000.0})
    if (!live::fits(live::elapsed(s), live::kElapsedTemplate)) miss = live::elapsed(s);
  UA6_CHECK_MSG(miss.empty(), "elapsed " + miss + " is wider than " + std::string(live::kElapsedTemplate));
}

TEST(app_ua6_fixed_width) {
  CHECK(live::fixed_width(0.274, 3, 2) == "0.27");
  CHECK(live::fixed_width(12.345, 3, 2) == "12.35");  // decimals kept: no 9.5 -> 10 -> 9.98 changes in length
  CHECK(live::fixed_width(9.999, 3, 2) == "10.00");
  CHECK(live::fixed_width(999.994, 3, 2) == "999.99");
  CHECK(live::fixed_width(1234.56, 3, 2) == "1234.6");
  CHECK(live::fixed_width(12345.6, 3, 2) == "12346");
  CHECK(live::fixed_width(123456.7, 3, 2) == "123457");  // past every decimal: the integer
  CHECK(live::fixed_width(-1234.56, 3, 2) == "-1234.6");
  CHECK(live::fixed_width(-0.0001, 3, 2) == "0.00");
  CHECK(live::fixed_width(999.996, 3, 2) == "1000.0");  // rounding into a fourth digit gives a decimal up
  CHECK(live::fixed_width(std::nan(""), 3, 2) == "-");
}

TEST(app_ua6_metrics_keep_to_their_templates) {
  CHECK(live::metric_template(pct_pot()) == "888.88% pot");
  CHECK(live::metric_template(mbb()) == "88888 mbb/hand");
  CHECK(live::metric_template(seat_value()) == "-88888 mbb/hand");
  CHECK(live::metric_template(percent()) == "888.8%");
  CHECK(live::metric(pct_pot(), 0.274) == "0.27% pot");
  CHECK(live::metric(pct_pot(), 25.0) == "25.00% pot");
  CHECK(live::metric(mbb(), 115.4) == "115 mbb/hand");  // three significant digits, as format_metric()
  CHECK(live::metric(mbb(), 12.34) == "12.3 mbb/hand");
  CHECK(live::metric(mbb(), 9.876) == "9.88 mbb/hand");
  CHECK(live::metric(mbb(), 123456) == "123k mbb/hand");
  CHECK(live::metric(mbb(), 12345678) == "12M mbb/hand");
  CHECK(live::metric(seat_value(), -42.5) == "-42.5 mbb/hand");
  // The decimals drop exactly where the rounded text gains an integer digit (three significant digits).
  CHECK(live::metric(mbb(), 9.9949) == "9.99 mbb/hand");
  CHECK(live::metric(mbb(), 9.9951) == "10.0 mbb/hand");
  CHECK(live::metric(mbb(), 9.997) == "10.0 mbb/hand");
  CHECK(live::metric(mbb(), 10.02) == "10.0 mbb/hand");
  CHECK(live::metric(mbb(), 99.949) == "99.9 mbb/hand");
  CHECK(live::metric(mbb(), 99.951) == "100 mbb/hand");
  CHECK(live::metric(mbb(), 99.97) == "100 mbb/hand");
  CHECK(live::metric(mbb(), 100.2) == "100 mbb/hand");
  CHECK(live::metric(mbb(), 99999.4) == "99999 mbb/hand");
  CHECK(live::metric(mbb(), 99999.6) == "100k mbb/hand");
  CHECK(live::metric(seat_value(), -9.997) == "-10.0 mbb/hand");
  CHECK(live::metric(seat_value(), -99.97) == "-100 mbb/hand");
  // Over a fine sweep the number never gains a decimal as it grows, nor loses an integer digit.
  {
    std::string miss;
    int last_dec = 2, last_int = 1;
    std::vector<double> up = sweep(99999.0, false);
    std::sort(up.begin(), up.end());
    for (const double v : up) {
      const std::string n = live::metric(MetricDisplay{}, v);
      const size_t dot = n.find('.');
      const int dec = dot == std::string::npos ? 0 : int(n.size() - dot - 1);
      const int ints = int(dot == std::string::npos ? n.size() : dot);
      if (miss.empty() && (dec > last_dec || ints < last_int)) miss = n;
      last_dec = dec;
      last_int = ints;
    }
    UA6_CHECK_MSG(miss.empty(), "the metric gained a decimal or lost a digit on the way up at " + miss);
  }
  for (const double v : {0.274, 9.997, 12.34, 99.97, 115.4, 2000.0})
    CHECK(live::metric(mbb(), v) == format_metric(mbb(), v));  // the same text as everywhere else below 100,000
  UA6_CHECK_MSG(first_miss(sweep(1e5, false), pct_pot()).empty(), first_miss(sweep(1e5, false), pct_pot()));
  UA6_CHECK_MSG(first_miss(sweep(1e9, false), mbb()).empty(), first_miss(sweep(1e9, false), mbb()));
  UA6_CHECK_MSG(first_miss(sweep(1e9, true), seat_value()).empty(), first_miss(sweep(1e9, true), seat_value()));
  UA6_CHECK_MSG(first_miss(sweep(1e3, false), percent()).empty(), first_miss(sweep(1e3, false), percent()));
  // The status bar's field holds either the HU exploitability or the engine's primary metric.
  CHECK(live::readout_metric_template("hu_postflop") == "888.88% pot");
  CHECK(live::readout_metric_template("nlhe_mccfr") == "88888 mbb/hand");
  CHECK(live::fits("0.27% pot", live::readout_metric_template("nlhe_mccfr")));
}

TEST(app_ua6_readout_fields) {
  live::ReadoutInput in;
  in.state = api::JobState::kReady;
  in.status_line = "Ready";
  live::Readout r = live::readout(in);
  CHECK(!r.split && r.text == "Ready");
  in.saving = true;
  CHECK(live::readout(in).text == "Ready · saving");
  in.saving = false;
  in.state = api::JobState::kRunning;
  in.iteration = 1204;
  in.has_metric = true;
  in.metric_display = pct_pot();
  in.metric_value = 0.274;
  in.elapsed_s = 4.71;
  r = live::readout(in);
  CHECK(r.split);
  CHECK(r.iteration == "1,204" && r.metric == "0.27% pot" && r.elapsed == "4.7 s" && r.state == "Running");
  CHECK(r.text == "it 1,204 · 0.27% pot · 4.7 s · Running");
  in.phase = "warming GPU";
  CHECK(live::readout(in).state == "Running (warming GPU)");
  CHECK(live::fits(live::readout(in).state, live::state_template()));
  in.has_metric = false;
  r = live::readout(in);
  CHECK(r.metric == std::string(live::kNone) && r.text == "it 1,204 · 4.7 s · Running (warming GPU)");
  // Split from iteration 0 on (just after Go, before the first batch).
  in.phase.clear();
  in.iteration = 0;
  in.elapsed_s = 0;
  r = live::readout(in);
  CHECK(r.split && r.iteration == "0" && r.state == "Running");
  // The state template is the widest state the split readout can show: every state, phase and saving fits.
  CHECK(live::state_template() == "Running (warming GPU)");
  for (const auto s : {api::JobState::kRunning, api::JobState::kStopping, api::JobState::kStopped,
                       api::JobState::kFinished})
    for (const bool saving : {false, true}) {
      // A save runs only on a stopped or finished solve.
      if (saving && (s == api::JobState::kRunning || s == api::JobState::kStopping)) continue;
      CHECK(live::fits(live::readout_state(s, "", saving), live::state_template()));
      for (const auto phase : live::kRunningPhases)
        UA6_CHECK_MSG(live::fits(live::readout_state(s, phase, saving), live::state_template()),
                      live::readout_state(s, phase, saving));
    }
}

// The phases a running job really reports (session/job_core.cpp) are the ones the state template counts: a GPU
// solve's first batch ("warming GPU", the stub that simulates it), and none other while Running.
// The stub's warm-up batch is held until the test has seen the phase: polling an 8 ms batch missed it on a loaded
// runner.
TEST(app_ua6_running_phases_fit_the_state_template) {
  JobModel m("hu_postflop_stub_warmup");
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = 12;
  CHECK(m.build("", {}).ok());
  CHECK(test::wait_until(10, [&] {
    m.poll();
    return m.state() == api::JobState::kReady;
  }));
  struct Hold {
    Hold() { gs::api::stub::hold_warmup(true); }
    ~Hold() { gs::api::stub::hold_warmup(false); }
  };
  std::vector<std::string> phases;
  auto record = [&] {
    m.poll();
    const auto& p = m.progress();
    if (p.state == api::JobState::kRunning && !p.phase.empty() &&
        std::find(phases.begin(), phases.end(), p.phase) == phases.end())
      phases.push_back(p.phase);
  };
  {
    Hold hold;
    CHECK(m.go(t).ok());
    CHECK(test::wait_until(10, [&] {
      record();
      return std::find(phases.begin(), phases.end(), "warming GPU") != phases.end();
    }));
  }
  CHECK(test::wait_until(20, [&] {
    record();
    return m.state() == api::JobState::kFinished;
  }));
  CHECK(std::find(phases.begin(), phases.end(), "warming GPU") != phases.end());
  // The phase ends with the warm-up batch.
  CHECK(m.progress().phase.empty());
  for (const auto& ph : phases) {
    bool listed = false;
    for (const auto k : live::kRunningPhases) listed |= ph == k;
    UA6_CHECK_MSG(listed, "running phase '" + ph + "' is not in live::kRunningPhases");
    UA6_CHECK_MSG(live::fits(live::readout_state(api::JobState::kRunning, ph, false), live::state_template()),
                  live::readout_state(api::JobState::kRunning, ph, false));
  }
}

TEST(app_ua6_widest_like) {
  // A sign place only where the value can be negative (or already carries a sign).
  CHECK(live::widest_like("52%", false) == "888%");
  CHECK(live::widest_like("52%", true) == "-888%");
  CHECK(live::widest_like("-3.20", false) == "-888.88");
  CHECK(live::widest_like("+1.5", false) == "-888.8");
  CHECK(live::widest_like("1,234.5", true) == "-8888.8");
  CHECK(live::widest_like("EV", true) == "EV");
  CHECK(live::widest_like("", true) == "");
  CHECK(live::widest_like("–", true) == "–");
  // Digits inside a word are not numbers.
  CHECK(live::widest_like("As2c", true) == "As2c");
  CHECK(live::widest_like("B18 52%", false) == "B18 888%");
  CHECK(live::widest_like("2c 5%", false) == "2c 888%");
  CHECK(live::widest_like("Ah7d 12.5 bb", true) == "Ah7d -888.8 bb");
  // The shape stays while a tile's value moves through its usual range: the line's label fits the same way.
  for (const int p : {0, 5, 52, 100}) CHECK(live::widest_like(std::to_string(p) + "%", false) == "888%");
  for (const double ev : {-123.45, -3.2, 0.0, 24.1, 999.99}) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.2f", ev);
    CHECK(live::widest_like(buf, true) == "-888.88");
  }
}

TEST(app_ua6_run_details_keep_their_rows) {
  JobModel m("hu_postflop_stub");
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = 40;
  const auto labels = [&] {
    std::vector<std::string> l;
    for (const auto& [label, value] : live::run_detail_rows(m, t)) l.push_back(label);
    return l;
  };
  const auto empty = labels();
  CHECK(!empty.empty() && empty.front() == "State");
  CHECK(m.build("", {}).ok());
  CHECK(test::wait_until(10, [&] {
    m.poll();
    return m.state() == api::JobState::kReady;
  }));
  const auto ready = labels();
  CHECK(ready == empty);
  CHECK(m.go(t).ok());
  bool changed = false, saw_running = false, values_moved = false;
  std::string first_iteration;
  CHECK(test::wait_until(20, [&] {
    m.poll();
    if (m.state() == api::JobState::kRunning) {
      saw_running = true;
      changed |= labels() != ready;
      for (const auto& [label, value] : live::run_detail_rows(m, t))
        if (label == "Iteration") {
          if (first_iteration.empty()) first_iteration = value;
          values_moved |= value != first_iteration;
        }
    }
    return m.state() == api::JobState::kFinished;
  }));
  CHECK(saw_running);
  CHECK(values_moved);
  UA6_CHECK_MSG(!changed, "Run details changed its rows while solving");
  CHECK(labels() == ready);  // the Stopped row was there from the start, "–" until the solve stopped
  const auto rows = live::run_detail_rows(m, t);
  for (const auto& [label, value] : rows) {
    if (label == "Iteration") CHECK(value == "40");
    if (label == "Exploitability") CHECK(value.find("% pot") != std::string::npos);
    if (label == "Stopped") CHECK(value != std::string(live::kNone));
    if (label == "ETA") CHECK(value == std::string(live::kNone));  // only while running
  }
}
