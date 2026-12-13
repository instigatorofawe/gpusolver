// MC11c step 2 (work unit U4; docs/design/mc11c.md §10.11): the full-width blueprint trainer as an mc11c_converge
// trainer (converge.hpp §4.2; `--trainer fw`), and the harness's setup of it per game: the options (validated) and
// the class tables of the game's preflop terminals.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "mccfr_engine/converge.hpp"
#include "mccfr_engine/fw_trainer.hpp"

namespace gs {
class ThreadPool;
}  // namespace gs

namespace gs::mccfr::nlhe::converge {

// One step = `per_step` full-width iterations (<= 0: 1). `game` (the same tree and settings, for the postflop rows as
// a TablePolicy) may be null without postflop; `tree` and `game` must outlive the trainer. proxy_mbb() is NaN.
// Throws std::invalid_argument: a postflop without `game`; whatever FullWidthTrainer refuses.
std::unique_ptr<ConvergeTrainer> make_fw_trainer(const rules::PreflopTree& tree, GameSettings settings,
                                                 pushfold::ClassTables tables, FwOptions options, int64_t per_step,
                                                 const PreflopGame* game);

// What the wrapper drives of a full-width trainer: FullWidthTrainer, or a test's fake. trainer(): the
// FullWidthTrainer behind it (null for a fake).
class FwCore {
 public:
  virtual ~FwCore() = default;
  virtual void iterate(int64_t n) = 0;
  virtual int64_t iterations() const = 0;
  virtual std::vector<double> average_profile() const = 0;
  virtual bool has_postflop() const = 0;
  virtual std::vector<float> average_postflop() const = 0;  // TablePolicy rows of `game` (store order)
  virtual const FullWidthTrainer* trainer() const { return nullptr; }
};
// The same wrapper over any core (make_fw_trainer above wraps a FullWidthTrainer).
std::unique_ptr<ConvergeTrainer> make_fw_trainer(std::unique_ptr<FwCore> core, int64_t per_step,
                                                 const PreflopGame* game);
// The FullWidthTrainer behind a trainer of make_fw_trainer; null for any other trainer (and for fakes).
const FullWidthTrainer* full_width_of(const ConvergeTrainer& t);

// ---- The harness's setup per game (mc11c.md §1, §10.5, §10.11 U4)

enum class FwGame {
  kClass,    // (a) push/fold, (b) HU preflop with leaf flop roots: the class game alone, the full deck's tables
  kFlopSet,  // (c) the reduced blueprint over GameSettings::flops: flop_set_class_tables, full width over the set
  kFull,     // (d) the whole blueprint: the full deck's tables, the 1,755 canonical flops sampled (m, R required)
};
const char* fw_game_name(FwGame g);  // "class", "flop-set", "full"

// The command line's full-width options (mc11c_converge --trainer fw).
struct FwArgs {
  std::string preflop = "dcfr";        // --fw-preflop dcfr|cfr+ (pushfold_exact's algorithms, their default parameters)
  std::string postflop_avg = "reach";  // --fw-postflop-avg legacy|linear|dcfr|reach (T0 average weighting)
  std::string backend = "cpu";         // --backend cpu|hybrid
  double gpu_fraction = -1;      // --gpu-fraction (hybrid; < 0: the device default)
  double gpu_memory_gb = 0;      // --gpu-memory-gb (hybrid; over all engines; 0: the device's free memory)
  int flops_per_iteration = 0;   // --flops-per-iter m (0: full width over the flop set)
  int resident = 0;              // --resident R (engines kept built per root; 0: all)
  int threads = 0;               // --fw-threads (each engine's pool and T0's apply pool; <= 0: the hardware threads)
};

// Validates `a` for `game` and builds the trainer's options; throws std::invalid_argument naming the problem:
// unknown preflop algorithm or backend, a backend this build lacks (fw_backend_available), GPU options without
// --backend hybrid or out of range (NaN included), negative m or R, flop sampling, residency or GPU options on a game
// without postflop (kClass),
// kFull without m > 0 and R > 0 (§10.5: (d) at full width does not fit) or without `all_flops`. `seed`: the flop
// draw's. `all_flops`: kFull's flop set (the canonical flops with their class sizes), ignored otherwise.
FwOptions fw_options(FwGame game, const FwArgs& a, uint64_t seed, std::vector<GameSettings::Flop> all_flops = {});

// The class tables of the game's preflop terminals: a copy of `full_deck` for kClass and kFull (it must be given),
// flop_set_class_tables(settings.flops, pool) for kFlopSet (settings.flops must be non-empty). Throws
// std::invalid_argument otherwise.
pushfold::ClassTables fw_class_tables(FwGame game, const GameSettings& settings, const pushfold::ClassTables* full_deck,
                                      ThreadPool* pool);

// One "# fw: ..." setup line: the preflop (profile size), the roots and flops per root, the sampling, the backend,
// the table and engine memory (mc11c.md §10.6).
std::string fw_describe(const FullWidthTrainer& t, const FwOptions& o);

}  // namespace gs::mccfr::nlhe::converge
