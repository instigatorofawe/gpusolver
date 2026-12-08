// isolver pio: PioSOLVER tree configuration text <-> gs.spot/2 (import_pio_config / export_pio_config;
// format and mapping: docs/design/spot_adapter.md §6). Every line that cannot be mapped (import) and every spot
// field Pio cannot express (export) is reported; nothing is dropped silently.
#include <cstdio>
#include <string>

#include "cli.hpp"
#include "gpusolver/api/poker.hpp"
#include "nlohmann/json.hpp"

namespace isolver {

namespace {

const char* const kHelp =
    "usage: isolver pio import CONFIG [--base SPOT] [--tree-only] [-o SPOT.json]\n"
    "       isolver pio export SPOT [-o CONFIG.txt]\n"
    "\n"
    "import  reads PioSOLVER tree configuration text (Tree > Copy Config; a saved preflop+postflop setup works\n"
    "        too: its first flop block is used) and writes a gs.spot/2 file. The configuration carries ranges,\n"
    "        board, pot, stacks and the betting tree; --base supplies everything else (seat names, game, rake\n"
    "        when the text has none). Lines that cannot be mapped are reported with their line number.\n"
    "export  writes the configuration text of a spot (or .ispot) and reports what Pio cannot express.\n"
    "\n"
    "'-' reads stdin; without -o the result goes to stdout. Files are written atomically.\n"
    "\n"
    "Options:\n"
    "  --base SPOT     import: the spot the configuration is applied to (default: a blank OOP / IP spot)\n"
    "  --tree-only     import: change only the betting tree; keep the base's ranges, board, pot and stacks\n"
    "  -o, --output F  file to write (default: stdout)\n"
    "  -q, --quiet     report errors only\n"
    "  -h, --help      show this help\n"
    "\n"
    "Exit codes: 0 ok (warnings allowed), 1 errors (nothing written), 2 usage error.\n";

int pio_import(const Args& a) {
  if (a.positional.size() != 2) throw UsageError("pio", "import expects one configuration file");
  const std::string file = a.positional[1];
  const std::string text = read_input(file);
  std::string base;
  if (const auto b = a.get("base")) base = read_input(*b);
  if (a.flag("tree-only") && base.empty()) throw UsageError("pio", "--tree-only needs --base");
  const gs::api::PioConfigImport im = gs::api::import_pio_config(text, base, a.flag("tree-only"));
  const bool quiet = a.flag("quiet");
  const int errors = print_diagnostics(file, im.diagnostics, !quiet, !quiet);
  if (!im.status.ok()) throw Failure(file + ": " + status_text(im.status));
  if (errors > 0) throw Failure(file + ": " + std::to_string(errors) + " error(s); nothing written");
  // The result must be a valid spot (e.g. a range the base lacks); these diagnostics point into the spot.
  const gs::api::SpotCheck c = gs::api::check_spot(im.spot_json);
  int spot_errors = 0;
  for (const gs::api::Diagnostic& d : c.diagnostics)
    if (d.severity >= 2) {
      ++spot_errors;
      std::fprintf(stderr, "%s: error: resulting spot: %s: %s\n", file.c_str(), d.pointer.c_str(), d.message.c_str());
    }
  if (spot_errors > 0 || !c.status.ok())
    throw Failure(file + ": the configuration does not make a valid spot; nothing written");
  const nlohmann::ordered_json j = nlohmann::ordered_json::parse(im.spot_json, nullptr, false);
  write_output(a.get("output").value_or("-"), (j.is_discarded() ? im.spot_json : j.dump(2)) + "\n");
  return kExitOk;
}

int pio_export(const Args& a) {
  if (a.positional.size() != 2) throw UsageError("pio", "export expects one spot file");
  if (a.get("base") || a.flag("tree-only")) throw UsageError("pio", "--base and --tree-only are import options");
  const std::string file = a.positional[1];
  const gs::api::PioConfigText x = gs::api::export_pio_config(read_input(file));
  const int errors = print_diagnostics(file, x.diagnostics, !a.flag("quiet"), !a.flag("quiet"), true);
  if (!x.status.ok()) throw Failure(file + ": " + status_text(x.status));
  if (errors > 0) throw Failure(file + ": export failed; nothing written");
  write_output(a.get("output").value_or("-"), x.text);
  return kExitOk;
}

}  // namespace

int cmd_pio(int argc, char** argv, int first) {
  const Args a = parse_args("pio", argc, argv, first,
                            {{"base", true}, {"tree-only", false}, {"output", true, "-o"}, {"quiet", false, "-q"}});
  if (a.help) {
    std::fputs(kHelp, stdout);
    return kExitOk;
  }
  if (a.positional.empty()) throw UsageError("pio", "expected 'import' or 'export'");
  const std::string& sub = a.positional[0];
  if (sub == "import") return pio_import(a);
  if (sub == "export") return pio_export(a);
  throw UsageError("pio", "unknown subcommand '" + sub + "' (expected import or export)");
}

}  // namespace isolver
