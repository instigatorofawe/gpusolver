// Host-side mirror of the terminal_eval.metal interface: argument struct and buffer indices.
#pragma once

#include <cstdint>

namespace gs::metal {

// Must match `TerminalParams` in shaders/terminal_eval.metal.
struct TerminalParams {
  uint32_t n_trav = 0;
  uint32_t n_opp = 0;
  uint32_t trav_stride = 0;    // floats between consecutive (terminal, row) output rows
  uint32_t opp_stride = 0;     // floats between consecutive (terminal, row) reach rows
  uint32_t concat_stride = 0;  // RiverTerminalIndex::concat_stride()
  uint32_t n_boards = 0;       // rows (boards) per terminal in this batch
  uint32_t n_terminals = 0;
  uint32_t board_offset = 0;   // index of the batch's first row in the board_index buffer
  uint32_t mode = 0;           // benchmark ablation bits; 0 in production
};

// Buffer slots of showdown_scan_l* / fold_scan_l*. The table board of batch row b is
// board_index[board_offset + b] (ushort): TreeLayout::river_board_index() for a layout's tables built over
// unique_river_boards(), or the identity for tables built in row order.
enum TerminalBuffer : uint32_t {
  kTermReach = 0,
  kTermOut = 1,
  kTermPayoff = 2,
  kTermConcatOrder = 3,
  kTermSegments = 4,
  kTermLookups = 5,
  kTermParams = 6,
  kTermSameHand = 7,  // fold kernels only
  kTermBoardIndex = 8,
};

}  // namespace gs::metal
