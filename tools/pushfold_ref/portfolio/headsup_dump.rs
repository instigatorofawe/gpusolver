// gpusolver MC5 driver for the portfolio's heads-up push/fold solver (docs/design/mc5.md §7).
// Copied by tools/pushfold_ref/portfolio_run.sh into <clone>/pushfold/headsup/examples/gs_dump_headsup.rs of a
// scratch clone pinned at e5e558b; calls the crate's public API only and prints one JSON object (class-level
// strategies and the solver's reported exploitability).
//   cargo run --release --offline -p pushfold-headsup --example gs_dump_headsup -- \
//       <stack> <sb> <ante> <iterations> <commit>
use pushfold_headsup::solver::HeadsUpSolver;
use std::time::Instant;

fn list(v: &[f32]) -> String {
    v.iter().map(|x| format!("{}", x)).collect::<Vec<_>>().join(",")
}

fn main() {
    let a: Vec<String> = std::env::args().collect();
    let stack: f32 = a[1].parse().unwrap();
    let sb: f32 = a[2].parse().unwrap();
    let ante: f32 = a[3].parse().unwrap();
    let iterations: u32 = a[4].parse().unwrap();
    let commit = &a[5];
    let mut solver = HeadsUpSolver::new();
    let t0 = Instant::now();
    let out = solver
        .solve(stack, sb, ante, iterations)
        .unwrap_or_else(|_| panic!("solve failed"));
    let secs = t0.elapsed().as_secs_f64();
    println!(
        "{{\"game\": \"headsup\", \"commit\": \"{}\", \"solver\": \"cfr+ f32\", \"stack\": {}, \"sb\": {}, \"ante\": {}, \
         \"iterations\": {}, \"seconds\": {}, \"exploitability\": {}, \"bu_push\": [{}], \"bb_call\": [{}]}}",
        commit, stack, sb, ante, iterations, secs, out.exploitability,
        list(&out.bu_push()), list(&out.bb_call())
    );
}
