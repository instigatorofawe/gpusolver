// Frame-time probe for the S0 prototype (and later tools/gqos through the Slint event loop, R3.1).
//
// Uses Window::set_rendering_notifier: BeforeRendering -> AfterRendering is the renderer's CPU time for one
// frame (scene traversal + GL command submission; the swap is after AfterRendering), and the interval
// between consecutive BeforeRendering events is the frame period. While measuring, the Spot window shows an
// animated strip (frame-probe), so Slint redraws every frame (vsync-paced where the platform provides it)
// and the period reflects whether the UI thread kept up. Also records the UI-thread cost of applying each
// grid update (adapter apply + model notifications), timed by the caller.
#pragma once

#include <slint.h>

#include <chrono>
#include <functional>
#include <string>
#include <vector>

namespace isolver {

class FrameProbe {
 public:
  // False (and a reason) if the renderer has no rendering notifier (Slint's software renderer).
  bool attach(const slint::Window& w, std::string* why = nullptr);
  void start();
  void stop();
  bool running() const { return running_; }
  void note_update(double ms) {
    if (running_) update_ms_.push_back(ms);
  }
  void note_latency(double ms) {
    if (running_) latency_ms_.push_back(ms);
  }
  // Offscreen fallback: when the window is not composited (macOS with the screen locked, a minimised or
  // fully covered window), AppKit sends no redraws, so the caller renders through take_snapshot() and
  // records its duration here. BeforeRendering -> AfterRendering is still the renderer's time.
  void note_offscreen(double ms) {
    if (running_) offscreen_ = true, offscreen_ms_.push_back(ms);
  }
  size_t frames() const { return render_ms_.size(); }
  // Called on every AfterRendering, measuring or not (S3b: a navigation's end-to-end latency ends at the
  // first frame drawn after its answer was applied). Set before attach() or at any time after it.
  std::function<void()> on_after_render;

  struct Pct {
    size_t n = 0;
    double p50 = 0, p95 = 0, p99 = 0, max = 0;
  };
  struct Stats {
    double seconds = 0;
    Pct interval_ms, render_ms, update_ms, latency_ms, offscreen_ms;
    bool offscreen = false;
    std::string graphics_api;
  };
  Stats stats() const;
  static Pct percentiles(std::vector<double> v);
  static std::string format(const Stats& s);

 private:
  using Clock = std::chrono::steady_clock;
  bool running_ = false;
  Clock::time_point t_start_, t_stop_, last_before_, before_;
  bool have_last_ = false;
  std::vector<double> interval_ms_, render_ms_, update_ms_, latency_ms_, offscreen_ms_;
  bool offscreen_ = false;
  std::string api_;
};

}  // namespace isolver
