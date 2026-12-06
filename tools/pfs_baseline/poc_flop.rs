// PoC baseline timing for postflop-solver (our own code; uses only pfs's public API).
// Built as an example inside a clean (uninstrumented) pfs checkout; driven by poc_baseline.sh.
//
// Solves one SRP flop spot until exploitability <= the smallest target (or MAX_ITERS) and reports
// the solve time (best-response time excluded) at which each target was first reached.
//
// Check rule: exploitability is computed after every iteration that is a multiple of CHECK_EVERY
// (as pfs's own solve() does), and after every iteration while the last computed value is within
// FINE_RATIO x the loosest target not yet reached (FINE_RATIO 0 disables this). With the default
// 1.5 the crossings are exact unless exploitability falls from above 1.5x a target to below it
// within CHECK_EVERY iterations; gap_<t> reports the iterations between the crossing check and the
// previous check (1 = exact crossing iteration).
//
// Env (defaults in brackets):
//   FLOP [QsJh2d]  FLOP_BET [33%]  FLOP_RAISE [none]  LATER_BET [75%]  LATER_RAISE [3x]
//   ('none' = no sizes; same sizes for both players, no donk sizes)
//   POT [55]  STACK [975]  COMPRESS [0]  TARGETS [1,0.5,0.3] (% of starting pot)
//   MAX_ITERS [5000]  CHECK_EVERY [10]  FINE_RATIO [1.5]  RAYON_NUM_THREADS [all cores]
// The last stdout line is machine-readable: "RESULT key=value ...". Per-target keys use the TARGETS
// tokens verbatim (t_<token>, it_<token>, gap_<token>). A target that was not reached is -1.
// ev_oop / ev_ip: root game values (chips, pfs .pfsref "ev" convention: pot/2 + compute_current_ev,
// so they sum to the pot) under the average strategies at the last iteration, computed after the
// solve loop (outside solve_s); tools/poc compares them with our solver's. alloc: "custom" when built
// with pfs's custom-alloc feature (as Desktop Postflop ships it), else "system"; tools/poc checks it.
use postflop_solver::*;
use std::time::Instant;

const SRP_OOP: &str = "99-22,AJs-A2s,AJo-A8o,KJs-K2s,KJo-K9o,QJs-Q4s,Q9o+,J6s+,J9o+,T6s+,T9o,96s+,98o,85s+,75s+,64s+,53s+,43s";
const SRP_IP: &str = "22+,A2s+,A2o+,K2s+,K8o+,Q5s+,Q9o+,J7s+,J9o+,T7s+,T9o,96s+,86s+,75s+,64s+,54s";

fn env_or<T: std::str::FromStr>(k: &str, d: T) -> T {
    std::env::var(k).ok().and_then(|v| v.parse().ok()).unwrap_or(d)
}

fn sizes_env(k: &str, d: &str) -> String {
    let v = std::env::var(k).unwrap_or(d.into());
    if v == "none" {
        String::new()
    } else {
        v
    }
}

fn main() {
    let flop = std::env::var("FLOP").unwrap_or("QsJh2d".into());
    let (fb, fr) = (sizes_env("FLOP_BET", "33%"), sizes_env("FLOP_RAISE", "none"));
    let (lb, lr) = (sizes_env("LATER_BET", "75%"), sizes_env("LATER_RAISE", "3x"));
    let pot: i32 = env_or("POT", 55);
    let stack: i32 = env_or("STACK", 975);
    let compress = env_or("COMPRESS", 0) != 0;
    let max_iters: u32 = env_or("MAX_ITERS", 5000);
    let check_every: u32 = env_or("CHECK_EVERY", 10u32).max(1);
    let fine_ratio: f32 = env_or("FINE_RATIO", 1.5f32);
    // (token as given, value), loosest first
    let mut targets: Vec<(String, f32)> = std::env::var("TARGETS")
        .unwrap_or("1,0.5,0.3".into())
        .split(',')
        .map(|t| (t.trim().to_string(), t.trim().parse().expect("bad TARGETS")))
        .collect();
    targets.sort_by(|a, b| b.1.partial_cmp(&a.1).unwrap());

    let card_config = CardConfig {
        range: [SRP_OOP.parse().unwrap(), SRP_IP.parse().unwrap()],
        flop: flop_from_str(&flop).unwrap(),
        turn: NOT_DEALT,
        river: NOT_DEALT,
    };
    let flop_sizes = BetSizeOptions::try_from((fb.as_str(), fr.as_str())).unwrap();
    let later_sizes = BetSizeOptions::try_from((lb.as_str(), lr.as_str())).unwrap();
    let tree_config = TreeConfig {
        initial_state: BoardState::Flop,
        starting_pot: pot,
        effective_stack: stack,
        rake_rate: 0.0,
        rake_cap: 0.0,
        flop_bet_sizes: [flop_sizes.clone(), flop_sizes],
        turn_bet_sizes: [later_sizes.clone(), later_sizes.clone()],
        river_bet_sizes: [later_sizes.clone(), later_sizes],
        turn_donk_sizes: None,
        river_donk_sizes: None,
        add_allin_threshold: 1.5,
        force_allin_threshold: 0.15,
        merging_threshold: 0.1,
    };

    let t0 = Instant::now();
    let action_tree = ActionTree::new(tree_config).unwrap();
    let mut game = PostFlopGame::with_config(card_config, action_tree).unwrap();
    let (mem, mem_c) = game.memory_usage();
    game.allocate_memory(compress);
    let build_secs = t0.elapsed().as_secs_f64();
    println!(
        "flop={flop} tree: flop [{fb}] [{fr}] later [{lb}] [{lr}] | hands {}/{} | mem f32 {:.3} GiB i16 {:.3} GiB | compress={compress} threads={} build {build_secs:.2}s",
        game.private_cards(0).len(),
        game.private_cards(1).len(),
        mem as f64 / (1u64 << 30) as f64,
        mem_c as f64 / (1u64 << 30) as f64,
        rayon::current_num_threads()
    );

    let mut cross_secs = vec![-1.0f64; targets.len()];
    let mut cross_iter = vec![-1i64; targets.len()];
    let mut cross_gap = vec![-1i64; targets.len()];
    let (mut solve_secs, mut br_secs, mut br_calls) = (0.0f64, 0.0f64, 0u32);
    let mut done = 0u32;
    let mut last_check = 0u32;
    let mut last_pct = f32::NAN;
    for t in 0..max_iters {
        let ts = Instant::now();
        solve_step(&game, t);
        solve_secs += ts.elapsed().as_secs_f64();
        done = t + 1;
        // loosest target not reached yet (the loop ends once all are reached)
        let next = (0..targets.len()).find(|&k| cross_secs[k] < 0.0).map(|k| targets[k].1);
        let fine = next.is_some_and(|tp| last_pct <= fine_ratio * tp); // false while last_pct is NaN
        if fine || done % check_every == 0 || done == max_iters {
            let tb = Instant::now();
            let e = compute_exploitability(&game);
            br_secs += tb.elapsed().as_secs_f64();
            br_calls += 1;
            last_pct = 100.0 * e / pot as f32;
            println!("  iter {done:5}  solve {solve_secs:8.3}s  exploitability {last_pct:.4}% pot");
            for (k, (_, tp)) in targets.iter().enumerate() {
                if cross_secs[k] < 0.0 && last_pct <= *tp {
                    cross_secs[k] = solve_secs;
                    cross_iter[k] = done as i64;
                    cross_gap[k] = (done - last_check) as i64;
                }
            }
            last_check = done;
            if cross_secs.iter().all(|&s| s >= 0.0) {
                break;
            }
        }
    }

    // Root game values of the final average strategies (not timed; finalize() is not needed).
    let ev = compute_current_ev(&game);
    let half_pot = 0.5 * pot as f32;

    let mut result = format!(
        "RESULT flop={flop} compress={} alloc={} threads={} iters={done} solve_s={solve_secs:.4} ms_per_iter={:.3} final_pct={last_pct:.5} br_calls={br_calls} br_ms_per_call={:.3} mem_est_bytes={} build_s={build_secs:.3} check_every={check_every} fine_ratio={fine_ratio} ev_oop={:.6} ev_ip={:.6}",
        compress as u8,
        if cfg!(feature = "custom-alloc") { "custom" } else { "system" },
        rayon::current_num_threads(),
        1e3 * solve_secs / done.max(1) as f64,
        1e3 * br_secs / br_calls.max(1) as f64,
        if compress { mem_c } else { mem },
        half_pot + ev[0],
        half_pot + ev[1],
    );
    for (k, (tok, _)) in targets.iter().enumerate() {
        result += &format!(
            " t_{tok}={:.4} it_{tok}={} gap_{tok}={}",
            cross_secs[k], cross_iter[k], cross_gap[k]
        );
    }
    println!("{result}");
}
