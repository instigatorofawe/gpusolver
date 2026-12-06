// GridBench (gui.md §3.10): full StrategyGrid redraw at 2x must take <= 5 ms (median).
//   swift run -c release GridBench [iterations]
// Exits 1 when a median exceeds the gate, cold text cache included. Uses the synthetic worst case (every class in range, four
// actions, corner values) and the S3 root fixture is not needed.
import Foundation
import PokerUI

let iterations = CommandLine.arguments.dropFirst().first.flatMap(Int.init) ?? 60
var worst = 0.0
for mode in [GridMode.strategy, .strategyEV] {
    for cold in [false, true] {
        let r = GridBenchmark.run(model: GridBenchmark.syntheticModel(mode: mode), iterations: iterations, coldTextCache: cold)
        print("\(mode.rawValue)\(cold ? " (cold text cache)" : ""): \(r)")
        worst = max(worst, r.median)
    }
}
let gate = 5.0
print(worst <= gate ? "GridBench: pass (median <= \(gate) ms)" : "GridBench: FAIL (median > \(gate) ms)")
exit(worst <= gate ? 0 : 1)
