// isolver: shared command-line helpers (argument parsing, errors, files, formatting).
//
// isolver drives the engine through the public gs::api facade only (include/gpusolver/api/*.hpp), the same
// path the GUI uses; nothing here includes engine headers from src/ (checked by the isolver_includes test).
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "gpusolver/api/poker.hpp"
#include "gpusolver/api/types.hpp"

namespace isolver {

// Exit codes (docs/design/multiplatform.md §6).
inline constexpr int kExitOk = 0, kExitError = 1, kExitUsage = 2;

// Bad command line: printed with a pointer to `isolver <command> --help`, exit 2.
struct UsageError : std::runtime_error {
  std::string command;
  UsageError(std::string cmd, const std::string& msg) : std::runtime_error(msg), command(std::move(cmd)) {}
};
// Anything else that stops a command: printed as "isolver: error: ...", exit 1. An empty message means the
// details were already printed.
struct Failure : std::runtime_error {
  using std::runtime_error::runtime_error;
};

struct OptSpec {
  std::string name;  // long name without the dashes
  bool takes_value = false;
  std::string short_name = {};  // e.g. "-o"
};

struct Args {
  std::vector<std::string> positional;
  std::map<std::string, std::string> values;  // options with a value (last one wins)
  std::map<std::string, bool> flags;
  bool help = false;
  std::optional<std::string> get(const std::string& name) const;
  bool flag(const std::string& name) const;
};
// Parses argv[first..argc): `--name value`, `--name=value`, short aliases, `--` ends the options, a lone `-` is
// a positional argument (stdin / stdout). `-h` / `--help` set `help`. Throws UsageError.
Args parse_args(const std::string& command, int argc, char** argv, int first, const std::vector<OptSpec>& specs);

double parse_number(const std::string& command, const std::string& option, std::string text, double min_value);
uint32_t parse_count(const std::string& command, const std::string& option, const std::string& text);

// Files. "-" is stdin / stdout. Errors throw Failure naming the path.
std::string read_input(const std::string& path);
// Writes `bytes` to `<path>.tmp-<random>` and renames it over `path` (or writes stdout for "-").
void write_output(const std::string& path, const std::string& bytes);
// Fails (Failure) unless a file can be created next to `path`: creates and removes `<path>.tmp-probe-<random>`.
// `solve` calls it before the build, so a bad output path does not cost the solve.
void check_writable(const std::string& path);
std::string unique_suffix();  // 16 random hex digits, for temporary file names

// Formatting.
std::string code_name(gs::api::Code c);
std::string status_text(const gs::api::Status& s);  // "message (at /pointer) [code]"
std::string fmt_bytes(uint64_t bytes);              // "1.23 GiB"
const char* severity_name(int32_t severity);        // "info" / "warning" / "error"
std::string street_name(gs::api::Street s);
// Prints diagnostics to stderr as "<file>[:<line>]: <severity>: <pointer>: <message>"; warnings and infos
// only when asked. `output_lines`: a diagnostic's line is a line of the text being written (Pio export), shown
// as "(output line N)" instead of a position in `file`. Returns the number of errors.
int print_diagnostics(const std::string& file, const gs::api::DiagnosticVec& ds, bool warnings, bool infos,
                      bool output_lines = false);

void print_error(const std::string& message);  // "isolver: error: <message>" on stderr
void print_note(const std::string& message);   // "isolver: <message>" on stderr

// Commands (cmd_*.cpp). argv[first] is the first argument after the command name.
int cmd_solve(int argc, char** argv, int first);
int cmd_check(int argc, char** argv, int first);
int cmd_chart(int argc, char** argv, int first);
int cmd_info(int argc, char** argv, int first);
int cmd_pio(int argc, char** argv, int first);
int cmd_eval(int argc, char** argv, int first);      // MC11
int cmd_equity(int argc, char** argv, int first);    // PL2
int cmd_range(int argc, char** argv, int first);     // PL2
int cmd_practice(int argc, char** argv, int first);  // TR1/TR3
int cmd_batch(int argc, char** argv, int first);     // TR4

}  // namespace isolver
