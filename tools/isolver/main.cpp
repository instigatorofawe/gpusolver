// isolver: the command-line solver (docs/design/multiplatform.md §6).
//
//   isolver solve spot.json -o out.isol [options]   solve a gs.spot/2 (or .ispot) and save a Standard .isol
//   isolver check spot.json [--json]                validate a spot and estimate its memory
//   isolver info  out.isol  [--json] [--open]       header, exploitability and settings of a solution
//   isolver chart out.isol  [--path P] [--format F] preflop charts of a preflop solution or a .pfref (MC6)
//   isolver eval  bp.isol   --path P [options]     a blueprint's flop root against its exact projection (MC11)
//   isolver pio   import config.txt [-o spot.json]  PioSOLVER tree configuration text -> gs.spot/2
//   isolver pio   export spot.json  [-o config.txt] gs.spot/2 -> PioSOLVER tree configuration text
//   isolver equity [--variant plo4] H1 H2 [--board B] all-in equity: exact for hands, Monte Carlo for ranges (PL2)
//   isolver range count [--variant plo4] EXPR       hands a PLO range matches (PL2)
//   isolver practice --solution F [options]         play hands against a solution (TR1/TR3)
//   isolver batch --spot F -o DIR [options]         solve a spot or blueprint root across a flop subset (TR4)
//
// Exit codes: 0 ok, 1 runtime error (bad spot, solve or file error), 2 usage error.
#include <cstdio>
#include <cstring>
#include <exception>
#include <string>

#include "cli.hpp"
#include "gpusolver/api/engine.hpp"

#ifndef ISOLVER_VERSION
#define ISOLVER_VERSION "0.0.0"
#endif

namespace {

const char* const kUsage =
    "usage: isolver <command> [options]\n"
    "\n"
    "Poker solver (gpusolver): heads-up postflop NLHE and PLO (hu_postflop, hu_postflop_omaha), and NLHE\n"
    "preflop for 2-10 seats (nlhe_mccfr, pushfold_exact).\n"
    "\n"
    "Commands:\n"
    "  solve SPOT -o OUT.isol    solve a gs.spot/2 file (or an .ispot document) and save the solution\n"
    "  solve SPOT --no-save      solve and print the results only\n"
    "  check SPOT                validate a spot and estimate the memory a solve needs\n"
    "  info  FILE.isol           show a solution's header: spot, settings, exploitability\n"
    "  chart FILE                preflop charts of a preflop solution (gs.sol/2) or a push/fold .pfref\n"
    "  eval  FILE.isol           a blueprint's heads-up flop roots against exact solves (T1-T3)\n"
    "  pio   import CONFIG       convert PioSOLVER tree configuration text to gs.spot/2\n"
    "  pio   export SPOT         convert gs.spot/2 to PioSOLVER tree configuration text\n"
    "  equity HAND|RANGE ...     all-in equity of PLO or hold'em hands (exact) or ranges (Monte Carlo)\n"
    "  range count EXPR          count the hands a PLO (or hold'em) range matches\n"
    "  practice --solution FILE  play hands against a solution (preflop, postflop, or end-to-end)\n"
    "  batch --spot FILE -o DIR  solve a spot or blueprint flop root across a flop subset (resumable)\n"
    "  help  [COMMAND]           show help for a command\n"
    "\n"
    "Run 'isolver <command> --help' for the options of a command.\n"
    "Exit codes: 0 ok, 1 error, 2 usage error.\n";

void print_version() {
  std::printf("isolver %s\n", ISOLVER_VERSION);
  for (const gs::api::EngineInfo& e : gs::api::engines())
    std::printf("engine %s %s (%s)\n", e.id.c_str(), e.version.c_str(), e.name.c_str());
}

int dispatch(int argc, char** argv) {
  if (argc < 2) {
    std::fputs(kUsage, stderr);
    return isolver::kExitUsage;
  }
  const std::string cmd = argv[1];
  if (cmd == "-h" || cmd == "--help") {
    std::fputs(kUsage, stdout);
    return isolver::kExitOk;
  }
  if (cmd == "--version" || cmd == "version") {
    print_version();
    return isolver::kExitOk;
  }
  if (cmd == "help") {
    if (argc < 3) {
      std::fputs(kUsage, stdout);
      return isolver::kExitOk;
    }
    char help[] = "--help";
    char* args[] = {argv[0], argv[2], help};
    return dispatch(3, args);
  }
  if (cmd == "solve") return isolver::cmd_solve(argc, argv, 2);
  if (cmd == "check") return isolver::cmd_check(argc, argv, 2);
  if (cmd == "info") return isolver::cmd_info(argc, argv, 2);
  if (cmd == "chart") return isolver::cmd_chart(argc, argv, 2);
  if (cmd == "pio") return isolver::cmd_pio(argc, argv, 2);
  if (cmd == "eval") return isolver::cmd_eval(argc, argv, 2);
  if (cmd == "equity") return isolver::cmd_equity(argc, argv, 2);
  if (cmd == "range") return isolver::cmd_range(argc, argv, 2);
  if (cmd == "practice") return isolver::cmd_practice(argc, argv, 2);
  if (cmd == "batch") return isolver::cmd_batch(argc, argv, 2);
  std::fprintf(stderr, "isolver: unknown command '%s'\n\n%s", cmd.c_str(), kUsage);
  return isolver::kExitUsage;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    return dispatch(argc, argv);
  } catch (const isolver::UsageError& e) {
    std::fprintf(stderr, "isolver %s: %s\nTry 'isolver %s --help'.\n", e.command.c_str(), e.what(),
                 e.command.c_str());
    return isolver::kExitUsage;
  } catch (const isolver::Failure& e) {
    if (std::strlen(e.what()) > 0) isolver::print_error(e.what());
    return isolver::kExitError;
  } catch (const std::exception& e) {
    isolver::print_error(e.what());
    return isolver::kExitError;
  }
}
