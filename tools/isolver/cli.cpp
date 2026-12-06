#include "cli.hpp"

#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <random>
#include <sstream>
#include <system_error>

namespace isolver {

std::optional<std::string> Args::get(const std::string& name) const {
  const auto it = values.find(name);
  if (it == values.end()) return std::nullopt;
  return it->second;
}
bool Args::flag(const std::string& name) const { return flags.count(name) != 0; }

Args parse_args(const std::string& command, int argc, char** argv, int first, const std::vector<OptSpec>& specs) {
  Args a;
  bool options_done = false;
  for (int i = first; i < argc; ++i) {
    const std::string arg = argv[i];
    if (options_done || arg == "-" || arg.empty() || arg[0] != '-') {
      a.positional.push_back(arg);
      continue;
    }
    if (arg == "--") {
      options_done = true;
      continue;
    }
    if (arg == "-h" || arg == "--help") {
      a.help = true;
      continue;
    }
    std::string name = arg, value;
    bool inline_value = false;
    const OptSpec* spec = nullptr;
    if (arg.rfind("--", 0) == 0) {
      name = arg.substr(2);
      if (const size_t eq = name.find('='); eq != std::string::npos) {
        value = name.substr(eq + 1);
        name.resize(eq);
        inline_value = true;
      }
      for (const OptSpec& s : specs)
        if (s.name == name) spec = &s;
    } else {
      for (const OptSpec& s : specs)
        if (!s.short_name.empty() && s.short_name == arg) spec = &s;
    }
    if (!spec) throw UsageError(command, "unknown option '" + arg + "'");
    if (!spec->takes_value) {
      if (inline_value) throw UsageError(command, "option --" + spec->name + " takes no value");
      a.flags[spec->name] = true;
      continue;
    }
    if (!inline_value) {
      if (i + 1 >= argc) throw UsageError(command, "option " + arg + " needs a value");
      value = argv[++i];
    }
    a.values[spec->name] = value;
  }
  return a;
}

double parse_number(const std::string& command, const std::string& option, std::string text, double min_value) {
  const std::string original = text;
  if (!text.empty() && text.back() == '%') text.pop_back();
  double v = 0;
  const auto [p, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
  if (text.empty() || ec != std::errc() || p != text.data() + text.size() || !std::isfinite(v) || v < min_value)
    throw UsageError(command, "--" + option + ": expected a number >= " + std::to_string(int(min_value)) + ", got '" +
                                  original + "'");
  return v;
}

uint32_t parse_count(const std::string& command, const std::string& option, const std::string& text) {
  uint32_t v = 0;
  const auto [p, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
  if (text.empty() || ec != std::errc() || p != text.data() + text.size())
    throw UsageError(command, "--" + option + ": expected a whole number >= 0, got '" + text + "'");
  return v;
}

std::string read_input(const std::string& path) {
  if (path == "-") return std::string(std::istreambuf_iterator<char>(std::cin), {});
  std::ifstream f(path, std::ios::binary);
  if (!f) throw Failure("cannot read " + path + ": " + std::strerror(errno));
  std::ostringstream ss;
  ss << f.rdbuf();
  if (f.bad()) throw Failure("cannot read " + path);
  return ss.str();
}

std::string unique_suffix() {
  std::random_device rd;
  char buf[17];
  std::snprintf(buf, sizeof buf, "%08x%08x", unsigned(rd()), unsigned(rd()));
  return buf;
}

void check_writable(const std::string& path) {
  std::error_code ec;
  if (std::filesystem::is_directory(std::filesystem::path(path), ec))
    throw Failure("cannot write " + path + ": it is a directory");
  const std::string probe = path + ".tmp-probe-" + unique_suffix();
  std::FILE* f = std::fopen(probe.c_str(), "wb");
  if (!f) throw Failure("cannot write " + path + ": " + std::strerror(errno));
  std::fclose(f);
  std::remove(probe.c_str());
}

void write_output(const std::string& path, const std::string& bytes) {
  if (path == "-") {
    std::fwrite(bytes.data(), 1, bytes.size(), stdout);
    std::fflush(stdout);
    return;
  }
  const std::string tmp = path + ".tmp-" + unique_suffix();
  std::FILE* f = std::fopen(tmp.c_str(), "wb");
  if (!f) throw Failure("cannot write " + path + ": " + std::strerror(errno));
  const bool ok = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
  if (std::fclose(f) != 0 || !ok) {
    std::remove(tmp.c_str());
    throw Failure("cannot write " + path);
  }
  // std::filesystem::rename replaces an existing file on every platform (MoveFileExW with
  // MOVEFILE_REPLACE_EXISTING on Windows, where std::rename fails when the target exists).
  std::error_code ec;
  std::filesystem::rename(std::filesystem::path(tmp), std::filesystem::path(path), ec);
  if (ec) {
    std::remove(tmp.c_str());
    throw Failure("cannot write " + path + ": " + ec.message());
  }
}

std::string code_name(gs::api::Code c) {
  using gs::api::Code;
  switch (c) {
    case Code::kOk: return "ok";
    case Code::kInvalidArgument: return "invalid_argument";
    case Code::kParseError: return "parse_error";
    case Code::kOutOfMemory: return "out_of_memory";
    case Code::kMetalUnavailable: return "gpu_unavailable";
    case Code::kNotFound: return "not_found";
    case Code::kBusy: return "busy";
    case Code::kStale: return "stale";
    case Code::kCancelled: return "cancelled";
    case Code::kUnsupported: return "unsupported";
    case Code::kIo: return "io";
    case Code::kFormat: return "format";
    case Code::kInternal: return "internal";
  }
  return "unknown";
}

std::string status_text(const gs::api::Status& s) {
  std::string t = s.message.empty() ? code_name(s.code) : s.message;
  if (!s.location.empty()) t += " (at " + s.location + ")";
  if (!s.message.empty()) t += " [" + code_name(s.code) + "]";
  return t;
}

std::string fmt_bytes(uint64_t b) {
  char buf[32];
  if (b < 1024) std::snprintf(buf, sizeof buf, "%llu B", static_cast<unsigned long long>(b));
  else if (b < (1u << 20)) std::snprintf(buf, sizeof buf, "%.1f KiB", double(b) / 1024);
  else if (b < (1u << 30)) std::snprintf(buf, sizeof buf, "%.1f MiB", double(b) / (1 << 20));
  else std::snprintf(buf, sizeof buf, "%.2f GiB", double(b) / (1 << 30));
  return buf;
}

const char* severity_name(int32_t s) { return s >= 2 ? "error" : s == 1 ? "warning" : "info"; }

std::string street_name(gs::api::Street s) {
  switch (s) {
    case gs::api::Street::kPreflop: return "preflop";
    case gs::api::Street::kFlop: return "flop";
    case gs::api::Street::kTurn: return "turn";
    case gs::api::Street::kRiver: return "river";
  }
  return "?";
}

int print_diagnostics(const std::string& file, const gs::api::DiagnosticVec& ds, bool warnings, bool infos,
                      bool output_lines) {
  int errors = 0;
  for (const gs::api::Diagnostic& d : ds) {
    errors += d.severity >= 2;
    if ((d.severity == 1 && !warnings) || (d.severity <= 0 && !infos)) continue;
    std::string where = file;
    if (d.line > 0 && !output_lines) where += ":" + std::to_string(d.line);
    std::string msg = d.message;
    if (!d.pointer.empty()) msg = d.pointer + ": " + msg;
    if (d.line > 0 && output_lines) msg += " (output line " + std::to_string(d.line) + ")";
    std::fprintf(stderr, "%s: %s: %s\n", where.c_str(), severity_name(d.severity), msg.c_str());
  }
  return errors;
}

void print_error(const std::string& message) { std::fprintf(stderr, "isolver: error: %s\n", message.c_str()); }
void print_note(const std::string& message) { std::fprintf(stderr, "isolver: %s\n", message.c_str()); }

}  // namespace isolver
