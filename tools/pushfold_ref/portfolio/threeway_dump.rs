// gpusolver MC5 driver for the portfolio's three-handed push/fold solver (docs/design/mc5.md §7).
// Copied by tools/pushfold_ref/portfolio_run.sh into <clone>/pushfold/threeway/examples/gs_dump_threeway.rs of a
// scratch clone pinned at e5e558b; calls the crate's public API only and prints one JSON object (class-level
// strategies and the solver's reported exploitability, which is NashConv).
//   cargo run --release --offline -p pushfold-threeway --example gs_dump_threeway -- \
//       <stack_bu> <stack_sb> <stack_bb> <sb> <ante> <iterations> <commit>
use pushfold_threeway::solver::ThreewaySolver;
use std::time::Instant;

fn list(v: &[f32]) -> String {
    v.iter().map(|x| format!("{}", x)).collect::<Vec<_>>().join(",")
}

fn main() {
    let a: Vec<String> = std::env::args().collect();
    let p = |i: usize| -> f32 { a[i].parse().unwrap() };
    let (bu, sbs, bb, sb, ante) = (p(1), p(2), p(3), p(4), p(5));
    let iterations: u32 = a[6].parse().unwrap();
    let commit = &a[7];
    let mut solver = ThreewaySolver::new();
    let t0 = Instant::now();
    let out = solver
        .solve(bu, sbs, bb, sb, ante, iterations, None)
        .unwrap_or_else(|_| panic!("solve failed"));
    let secs = t0.elapsed().as_secs_f64();
    println!(
        "{{\"game\": \"threeway\", \"commit\": \"{}\", \"solver\": \"cfr+ f32\", \"stack_bu\": {}, \"stack_sb\": {}, \
         \"stack_bb\": {}, \"sb\": {}, \"ante\": {}, \"iterations\": {}, \"seconds\": {}, \"exploitability\": {}, \
         \"bu_push\": [{}], \"sb_call\": [{}], \"sb_push\": [{}], \"bb_call_both\": [{}], \"bb_call_bu\": [{}], \
         \"bb_call_sb\": [{}]}}",
        commit, bu, sbs, bb, sb, ante, iterations, secs, out.exploitability,
        list(&out.bu_push()), list(&out.sb_call()), list(&out.sb_push()),
        list(&out.bb_call_both()), list(&out.bb_call_bu()), list(&out.bb_call_sb())
    );
}
