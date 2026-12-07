#include "frame_probe.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace isolver {

bool FrameProbe::attach(const slint::Window& w, std::string* why) {
  const auto err = w.set_rendering_notifier([this](slint::RenderingState state, slint::GraphicsAPI api) {
    if (api_.empty()) {
      switch (api) {
        case slint::GraphicsAPI::OpenGL:
          api_ = "OpenGL";
          break;
        case slint::GraphicsAPI::OpenGLES:
          api_ = "OpenGL ES";
          break;
        case slint::GraphicsAPI::Metal:
          api_ = "Metal";
          break;
        case slint::GraphicsAPI::Vulkan:
          api_ = "Vulkan";
          break;
        case slint::GraphicsAPI::Direct3D:
          api_ = "Direct3D";
          break;
        default:
          api_ = "inaccessible";
          break;
      }
    }
    if (state == slint::RenderingState::AfterRendering && on_after_render) on_after_render();
    if (!running_) return;
    const auto now = Clock::now();
    if (state == slint::RenderingState::BeforeRendering) {
      if (have_last_)
        interval_ms_.push_back(std::chrono::duration<double, std::milli>(now - last_before_).count());
      last_before_ = now;
      before_ = now;
      have_last_ = true;
    } else if (state == slint::RenderingState::AfterRendering && have_last_) {
      render_ms_.push_back(std::chrono::duration<double, std::milli>(now - before_).count());
    }
  });
  if (err) {
    if (why) *why = "rendering notifier unsupported by this renderer";
    return false;
  }
  return true;
}

void FrameProbe::start() {
  interval_ms_.clear();
  render_ms_.clear();
  update_ms_.clear();
  latency_ms_.clear();
  offscreen_ms_.clear();
  offscreen_ = false;
  have_last_ = false;
  running_ = true;
  t_start_ = Clock::now();
}

void FrameProbe::stop() {
  if (!running_) return;
  running_ = false;
  t_stop_ = Clock::now();
}

FrameProbe::Pct FrameProbe::percentiles(std::vector<double> v) {
  Pct p;
  p.n = v.size();
  if (v.empty()) return p;
  std::sort(v.begin(), v.end());
  auto at = [&](double q) {
    return v[std::min(v.size() - 1, size_t(std::floor(q * double(v.size() - 1) + 0.5)))];
  };
  p.p50 = at(0.50);
  p.p95 = at(0.95);
  p.p99 = at(0.99);
  p.max = v.back();
  return p;
}

FrameProbe::Stats FrameProbe::stats() const {
  Stats s;
  s.seconds = std::chrono::duration<double>((running_ ? Clock::now() : t_stop_) - t_start_).count();
  s.interval_ms = percentiles(interval_ms_);
  s.render_ms = percentiles(render_ms_);
  s.update_ms = percentiles(update_ms_);
  s.latency_ms = percentiles(latency_ms_);
  s.offscreen_ms = percentiles(offscreen_ms_);
  s.offscreen = offscreen_;
  s.graphics_api = api_;
  return s;
}

std::string FrameProbe::format(const Stats& s) {
  char buf[1024];
  auto line = [](const char* name, const Pct& p) {
    char b[200];
    std::snprintf(b, sizeof b, "  %-22s n=%-5zu p50=%7.2f  p95=%7.2f  p99=%7.2f  max=%7.2f ms\n", name, p.n,
                  p.p50, p.p95, p.p99, p.max);
    return std::string(b);
  };
  std::snprintf(
      buf, sizeof buf, "frame probe: %.1f s, %.1f frames/s, graphics API %s, %s\n", s.seconds,
      s.seconds > 0 ? double(s.render_ms.n) / s.seconds : 0.0, s.graphics_api.c_str(),
      s.offscreen ? "OFFSCREEN (window not composited: take_snapshot() pumped at 60 Hz)" : "on screen");
  std::string out = buf + line("frame interval", s.interval_ms) + line("render (CPU)", s.render_ms);
  if (s.offscreen) out += line("snapshot (render+read)", s.offscreen_ms);
  return out + line("grid update (UI)", s.update_ms) + line("refresh latency", s.latency_ms);
}

}  // namespace isolver
