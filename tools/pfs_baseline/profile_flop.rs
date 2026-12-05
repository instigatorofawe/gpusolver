// Benchmark/profiling harness for postflop-solver (scratch use only).
// Env: ITERS (default 200), COMPRESS (0/1), TARGET_PCT (if set: solve until
// exploitability <= TARGET_PCT % of pot, checking every 10 iterations).
use postflop_solver::*;
use std::time::Instant;

fn env_or<T: std::str::FromStr>(k: &str, d: T) -> T {
    std::env::var(k).ok().and_then(|v| v.parse().ok()).unwrap_or(d)
}

fn main() {
    // SRP, BTN open vs BB call, 100bb (units: 0.1bb). BB is OOP.
    let oop_range = "99-22,AJs-A2s,AJo-A8o,KJs-K2s,KJo-K9o,QJs-Q4s,Q9o+,J6s+,J9o+,T6s+,T9o,96s+,98o,85s+,75s+,64s+,53s+,43s";
    let ip_range = "22+,A2s+,A2o+,K2s+,K8o+,Q5s+,Q9o+,J7s+,J9o+,T7s+,T9o,96s+,86s+,75s+,64s+,54s";
    let flop = std::env::var("FLOP").unwrap_or("QsJh2h".into());

    let card_config = CardConfig {
        range: [oop_range.parse().unwrap(), ip_range.parse().unwrap()],
        flop: flop_from_str(&flop).unwrap(),
        turn: NOT_DEALT,
        river: NOT_DEALT,
    };
    let ev = |k: &str, d: &str| { let v = std::env::var(k).unwrap_or(d.into()); if v == "none" { String::new() } else { v } };
    let (fb, fr, lb, lr) = (ev("FLOP_BET", "33%, 75%"), ev("FLOP_RAISE", "3x"), ev("LATER_BET", "50%, 100%"), ev("LATER_RAISE", "3x"));
    println!("tree: flop bet [{}] raise [{}] | turn/river bet [{}] raise [{}]", fb, fr, lb, lr);
    let flop_sizes = BetSizeOptions::try_from((fb.as_str(), fr.as_str())).unwrap();
    let later_sizes = BetSizeOptions::try_from((lb.as_str(), lr.as_str())).unwrap();
    let tree_config = TreeConfig {
        initial_state: BoardState::Flop,
        starting_pot: 55,
        effective_stack: 975,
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
    let compress = env_or("COMPRESS", 0) != 0;
    let (mem, mem_c) = game.memory_usage();
    game.allocate_memory(compress);
    println!(
        "flop={} hands oop={} ip={} | mem f32={:.2} GiB, i16={:.2} GiB | compress={} | threads={} | build {:.2}s",
        flop,
        game.private_cards(0).len(),
        game.private_cards(1).len(),
        mem as f64 / (1u64 << 30) as f64,
        mem_c as f64 / (1u64 << 30) as f64,
        compress,
        rayon::current_num_threads(),
        t0.elapsed().as_secs_f64()
    );

    if let Ok(path) = std::env::var("DUMP_RANGES") {
        let mut out = format!("flop {}\n", flop);
        for p in 0..2 {
            out += &format!("{} {}\n", if p == 0 { "oop" } else { "ip" }, holes_to_strings(game.private_cards(p)).unwrap().join(" "));
        }
        std::fs::write(&path, out).unwrap();
        println!("wrote {}", path);
        return;
    }
    let pot = game.tree_config().starting_pot as f32;
    let target_pct: f32 = env_or("TARGET_PCT", -1.0);
    let iters: u32 = env_or("ITERS", 200);
    let mut solve_secs = 0.0;
    let mut expl_secs = 0.0;
    let mut done = 0;
    for i in 0..iters {
        let t = Instant::now();
        solve_step(&game, i);
        solve_secs += t.elapsed().as_secs_f64();
        done = i + 1;
        if target_pct > 0.0 && done % 10 == 0 {
            let t = Instant::now();
            let e = compute_exploitability(&game);
            expl_secs += t.elapsed().as_secs_f64();
            println!("  iter {:5}  solve {:7.2}s  exploitability {:.3}% pot", done, solve_secs, 100.0 * e / pot);
            if 100.0 * e / pot <= target_pct {
                break;
            }
        }
    }
    let (sd, fo, sdh, foh) = postflop_solver::prof_counters();
    println!("terminal evals over {} iters: showdown {} ({:.0}/iter, avg {:.0} trav hands) | fold {} ({:.0}/iter, avg {:.0} trav hands)",
        done, sd, sd as f64 / done as f64, sdh as f64 / sd.max(1) as f64, fo, fo as f64 / done as f64, foh as f64 / fo.max(1) as f64);
    let t = Instant::now();
    let e = compute_exploitability(&game);
    expl_secs += t.elapsed().as_secs_f64();
    println!(
        "iterations={} solve={:.2}s ({:.1} ms/iter) | exploitability={:.3}% pot | best-response time total={:.2}s ({:.1} ms/call)",
        done,
        solve_secs,
        1e3 * solve_secs / done as f64,
        100.0 * e / pot,
        expl_secs,
        1e3 * expl_secs / (done / 10 * (target_pct > 0.0) as u32 + 1) as f64
    );
}
