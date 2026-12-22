# Less memory traffic per iteration

Follow-up to eng_cpu_x86.md: on the x86 box the CPU path is limited by DRAM bandwidth, so these options move fewer
bytes per iteration. All are off by default (`CpuSolverOptions`, bench/solve flags).

| Option | What it does | Result vs. plain | Backends |
|---|---|---|---|
| `average_start` (64) | no average strategy before a DCFR restart | bitwise the same from then on | CPU, hybrid |
| `pair_average` | one average update per two iterations | bitwise the same after even iterations | CPU, hybrid |
| `compact_average` | average as u16 fractions, last action not stored | iterates bitwise the same, average rounded | CPU, hybrid |
| `compact_river` | river rows without blocked hands; suit twins share an entry | bitwise without twins, else rounding | CPU |
| `half_regrets` | regrets as half floats, scaled by a power of two per node | different trajectory (rounding) | CPU |

## Measurements

Zen 5 box, 16 threads, pot 55, stack 975, SRP ranges, one run per cell. Seconds to 1 / 0.5 / 0.3% pot, including the
exploitability checks. "All" was timed while another job used one core and the GPU.

| Spot | Plain | All five | ms per iteration, first three -> + compact_river -> + half_regrets |
|---|---|---|---|
| S3 QsJh2d | 12.8 / 19.1 / 28.3 | 5.5 / 8.5 / 13.2 | 100.2 -> 95.1 -> 69.4 |
| S3 QsJh2h | 8.5 / 13.4 / 20.2 | 3.3 / 5.5 / 9.1 | 63.8 -> 55.1 -> 41.4 |
| S4 QsJh2h | 118.4 / 188.8 / 220.3 | 42.0 / 86.9 / 101.5 | 427.9 -> 365.1 -> 275.1 |

S4 QsJh2h memory: 8.3 GB with compact_average, 5.2 GB with half_regrets as well.

**Iteration counts are noisy.** Setting one hand class's weight to 0.999999 moves the count to 0.3% pot between 189 and
213 on S3 QsJh2h (f32, 6 runs) and between 307 and 451 on S4 (f32, 4 runs, mean 363). Half-float regrets give 199-223
and 303-445 (mean 361). Judge a storage format by several such runs, or by ms per iteration, never by one count.

Tried and dropped: no restart of the average after iteration 64 (gamma 3 or 5); no fewer iterations.

## Open

- The CUDA kernels of the first three options compile but have not run on a GPU; `gpu_fraction` needs re-tuning after.
- `compact_river` and `half_regrets`: hybrid, locked nodes, gs.sol state saves, a smaller arena for the packed rows.
- `compact_average` in the hybrid refuses locked rows on the device's boards. Metal refuses the options.
- None of the options is exposed in the session layer or isolver.
