// Reference-data dumper for postflop-solver (our own code; uses only pfs's public API).
//
// Solves one spot with postflop-solver and writes a ".pfsref" text file (format and field
// definitions: tools/pfs_baseline/README.md). Built as an example inside a pfs checkout:
//   cp tools/pfs_baseline/dump_ref.rs <pfs>/examples/ && cargo build --release --example dump_ref ...
//
// Arguments (all "--key value"; defaults in brackets):
//   --spot NAME            spot name written to the file                         [spot]
//   --board CARDS          3, 4 or 5 cards, e.g. QsJh2h8d3c; sets the initial street (required)
//   --pot N --stack N      starting pot and effective stack in chips              (required)
//   --flop SIZES --turn SIZES --river SIZES
//                          "bet;raise" (both players) or "oop_bet;oop_raise;ip_bet;ip_raise",
//                          pfs size syntax, '-' or empty = no sizes               [-;-]
//   --thresholds A,F,M     add_allin, force_allin, merging thresholds             [1.5,0.15,0.1]
//   --rake RATE,CAP        pfs rake_rate (0..1) and rake_cap (chips; "inf" = no cap)  [0,0 = none]
//   --oop RANGE --ip RANGE pfs range strings                                      [SRP BTN vs BB]
//   --max-iters N          iteration cap                                          [1000]
//   --target-pct X         stop once exploitability <= X % of the starting pot    [0 = run to cap]
//   --check-every N        exploitability check interval in iterations            [10]
//   --trace N              write a "trace" line every N iterations (0 = none)     [0]
//   --full 0|1             dump every decision node's strategy                    [0]
//   --compress 0|1         16-bit compressed storage (references use 0)           [0]
//   --out PATH             output file                                            (required)
// Threads: RAYON_NUM_THREADS (default: all cores).
use postflop_solver::*;
use std::collections::HashMap;
use std::fmt::Write as _;
use std::io::Write as _;
use std::time::Instant;

const SRP_OOP: &str = "99-22,AJs-A2s,AJo-A8o,KJs-K2s,KJo-K9o,QJs-Q4s,Q9o+,J6s+,J9o+,T6s+,T9o,96s+,98o,85s+,75s+,64s+,53s+,43s";
const SRP_IP: &str = "22+,A2s+,A2o+,K2s+,K8o+,Q5s+,Q9o+,J7s+,J9o+,T7s+,T9o,96s+,86s+,75s+,64s+,54s";

fn die(msg: &str) -> ! {
    eprintln!("dump_ref: {msg}");
    std::process::exit(2);
}

/// Shortest decimal string that round-trips the f32 (Rust's float formatting guarantees this).
fn fmt_f32(v: f32) -> String {
    let a = v.abs();
    if v == 0.0 {
        "0".into()
    } else if (1e-4..1e7).contains(&a) {
        format!("{v}")
    } else {
        format!("{v:e}")
    }
}

fn push_floats(line: &mut String, values: &[f32]) {
    for &v in values {
        line.push(' ');
        line.push_str(&fmt_f32(v));
    }
}

fn card_str(c: Card) -> String {
    card_to_string(c).unwrap()
}

fn action_token(a: Action) -> String {
    match a {
        Action::Fold => "F".into(),
        Action::Check => "X".into(),
        Action::Call => "C".into(),
        Action::Bet(x) => format!("B{x}"),
        Action::Raise(x) => format!("R{x}"),
        Action::AllIn(x) => format!("A{x}"),
        Action::Chance(c) => format!("D{}", card_str(c)),
        Action::None => die("unexpected Action::None"),
    }
}

/// Splits "bet;raise" or "oop_bet;oop_raise;ip_bet;ip_raise" into four pfs size strings.
fn parse_sizes(s: &str) -> [String; 4] {
    let clean = |t: &str| {
        let t = t.trim();
        if t == "-" {
            String::new()
        } else {
            t.replace(' ', "")
        }
    };
    let parts: Vec<String> = s.split(';').map(clean).collect();
    match parts.len() {
        2 => [parts[0].clone(), parts[1].clone(), parts[0].clone(), parts[1].clone()],
        4 => [parts[0].clone(), parts[1].clone(), parts[2].clone(), parts[3].clone()],
        _ => die(&format!("bad sizes '{s}': expected 2 or 4 ';'-separated fields")),
    }
}

fn bet_options(s: &[String; 4]) -> [BetSizeOptions; 2] {
    let mk = |b: &str, r: &str| {
        BetSizeOptions::try_from((b, r)).unwrap_or_else(|e| die(&format!("bad sizes '{b}' / '{r}': {e}")))
    };
    [mk(&s[0], &s[1]), mk(&s[2], &s[3])]
}

fn sizes_line(street: &str, s: &[String; 4]) -> String {
    let f = |t: &String| if t.is_empty() { "-".to_string() } else { t.clone() };
    format!("sizes {street} {};{};{};{}", f(&s[0]), f(&s[1]), f(&s[2]), f(&s[3]))
}

/// Writes one node/strat pair per decision node in preorder; chance nodes recurse into every
/// card in possible_cards(). `history` holds the play() arguments from the root.
fn dump_nodes(game: &mut PostFlopGame, history: &mut Vec<usize>, path: &mut Vec<String>, out: &mut String, count: &mut usize) {
    game.apply_history(history);
    if game.is_terminal_node() {
        return;
    }
    if game.is_chance_node() {
        let cards = game.possible_cards();
        for c in 0..52u8 {
            if cards & (1u64 << c) == 0 {
                continue; // board card, or a card pfs rules out (no compatible hand pair)
            }
            history.push(c as usize);
            path.push(format!("D{}", card_str(c)));
            dump_nodes(game, history, path, out, count);
            path.pop();
            history.pop();
        }
        return;
    }
    let actions = game.available_actions();
    let player = game.current_player();
    let strat = game.strategy();
    let n = game.private_cards(player).len();
    if strat.len() != actions.len() * n {
        die("strategy length mismatch");
    }
    let path_str = if path.is_empty() { "-".to_string() } else { path.join("/") };
    let _ = write!(out, "node {} {} {}", path_str, player, actions.len());
    for &a in &actions {
        out.push(' ');
        out.push_str(&action_token(a));
    }
    out.push_str("\nstrat");
    push_floats(out, &strat);
    out.push('\n');
    *count += 1;
    for (i, &a) in actions.iter().enumerate() {
        history.push(i);
        path.push(action_token(a));
        dump_nodes(game, history, path, out, count);
        path.pop();
        history.pop();
    }
}

fn main() {
    let mut args: HashMap<String, String> = HashMap::new();
    let argv: Vec<String> = std::env::args().skip(1).collect();
    let mut it = argv.iter();
    while let Some(k) = it.next() {
        let key = k.strip_prefix("--").unwrap_or_else(|| die(&format!("unexpected argument '{k}'")));
        let v = it.next().unwrap_or_else(|| die(&format!("missing value for --{key}")));
        args.insert(key.to_string(), v.clone());
    }
    let get = |k: &str, d: &str| args.get(k).cloned().unwrap_or_else(|| d.to_string());
    let req = |k: &str| args.get(k).cloned().unwrap_or_else(|| die(&format!("--{k} is required")));
    let num = |k: &str, d: &str| -> f64 { get(k, d).parse().unwrap_or_else(|_| die(&format!("bad --{k}"))) };

    let spot = get("spot", "spot");
    let board_str = req("board");
    let pot: i32 = req("pot").parse().unwrap_or_else(|_| die("bad --pot"));
    let stack: i32 = req("stack").parse().unwrap_or_else(|_| die("bad --stack"));
    let oop_range = get("oop", SRP_OOP).replace(' ', "");
    let ip_range = get("ip", SRP_IP).replace(' ', "");
    let thr: Vec<f64> = get("thresholds", "1.5,0.15,0.1")
        .split(',')
        .map(|t| t.trim().parse().unwrap_or_else(|_| die("bad --thresholds")))
        .collect();
    if thr.len() != 3 {
        die("--thresholds needs 3 values");
    }
    let rake: Vec<f64> = get("rake", "0,0")
        .split(',')
        .map(|t| t.trim().parse().unwrap_or_else(|_| die("bad --rake")))
        .collect();
    if rake.len() != 2 {
        die("--rake needs RATE,CAP");
    }
    let max_iters = num("max-iters", "1000") as u32;
    let target_pct = num("target-pct", "0") as f32;
    let check_every = (num("check-every", "10") as u32).max(1);
    let trace_every = num("trace", "0") as u32;
    let full = num("full", "0") != 0.0;
    let compress = num("compress", "0") != 0.0;
    let out_path = req("out");

    // Board -> initial street.
    let mut board: Vec<Card> = Vec::new();
    let mut chars = board_str.chars();
    while chars.clone().next().is_some() {
        board.push(card_from_chars(&mut chars).unwrap_or_else(|e| die(&format!("bad board: {e}"))));
    }
    let (initial, initial_name) = match board.len() {
        3 => (BoardState::Flop, "flop"),
        4 => (BoardState::Turn, "turn"),
        5 => (BoardState::River, "river"),
        _ => die("board must have 3, 4 or 5 cards"),
    };
    let street_names = ["flop", "turn", "river"];
    let sizes: Vec<[String; 4]> = street_names.iter().map(|s| parse_sizes(&get(s, "-;-"))).collect();

    let card_config = CardConfig {
        range: [
            oop_range.parse().unwrap_or_else(|e| die(&format!("bad OOP range: {e}"))),
            ip_range.parse().unwrap_or_else(|e| die(&format!("bad IP range: {e}"))),
        ],
        flop: [board[0], board[1], board[2]],
        turn: if board.len() >= 4 { board[3] } else { NOT_DEALT },
        river: if board.len() >= 5 { board[4] } else { NOT_DEALT },
    };
    let tree_config = TreeConfig {
        initial_state: initial,
        starting_pot: pot,
        effective_stack: stack,
        rake_rate: rake[0],
        rake_cap: rake[1],
        flop_bet_sizes: bet_options(&sizes[0]),
        turn_bet_sizes: bet_options(&sizes[1]),
        river_bet_sizes: bet_options(&sizes[2]),
        turn_donk_sizes: None,
        river_donk_sizes: None,
        add_allin_threshold: thr[0],
        force_allin_threshold: thr[1],
        merging_threshold: thr[2],
    };

    let t_build = Instant::now();
    let action_tree = ActionTree::new(tree_config).unwrap_or_else(|e| die(&e));
    let mut game = PostFlopGame::with_config(card_config, action_tree).unwrap_or_else(|e| die(&e));
    let (mem, mem_c) = game.memory_usage();
    game.allocate_memory(compress);
    eprintln!(
        "[{spot}] board={board_str} hands oop={} ip={} mem={:.1} MiB (compressed {:.1} MiB) compress={compress} threads={} build={:.2}s",
        game.private_cards(0).len(),
        game.private_cards(1).len(),
        mem as f64 / (1 << 20) as f64,
        mem_c as f64 / (1 << 20) as f64,
        rayon::current_num_threads(),
        t_build.elapsed().as_secs_f64()
    );

    // Solve: same loop shape as pfs's solve(), but with our own stopping/trace bookkeeping.
    let mut trace: Vec<(u32, f32)> = Vec::new();
    let (mut solve_secs, mut br_secs) = (0.0, 0.0);
    let mut done = 0u32;
    let pct = |e: f32| 100.0 * e / pot as f32;
    for t in 0..max_iters {
        let t0 = Instant::now();
        solve_step(&game, t);
        solve_secs += t0.elapsed().as_secs_f64();
        done = t + 1;
        let want_trace = trace_every > 0 && done % trace_every == 0;
        let want_check = target_pct > 0.0 && done % check_every == 0;
        if want_trace || want_check {
            let t0 = Instant::now();
            let e = compute_exploitability(&game);
            br_secs += t0.elapsed().as_secs_f64();
            if want_trace {
                trace.push((done, e));
            }
            eprintln!("  iter {done:6}  solve {solve_secs:8.2}s  exploitability {:.4}% pot", pct(e));
            if want_check && pct(e) <= target_pct {
                break;
            }
        }
    }
    finalize(&mut game);
    let t0 = Instant::now();
    let expl = compute_exploitability(&game);
    br_secs += t0.elapsed().as_secs_f64();
    let cur_ev = compute_current_ev(&game);
    eprintln!(
        "[{spot}] iterations={done} solve={solve_secs:.2}s ({:.2} ms/iter) best-response={br_secs:.2}s exploitability={:.5}% pot ({expl} chips)",
        1e3 * solve_secs / done.max(1) as f64,
        pct(expl)
    );

    // Root summaries.
    let t_dump = Instant::now();
    game.back_to_root();
    game.cache_normalized_weights();
    let mut out = String::new();
    let _ = writeln!(out, "pfsref 1");
    let _ = writeln!(out, "spot {spot}");
    let _ = writeln!(out, "board {board_str}");
    let _ = writeln!(out, "initial {initial_name}");
    let _ = writeln!(out, "pot {pot}");
    let _ = writeln!(out, "stack {stack}");
    for (s, name) in street_names.iter().enumerate().skip(initial as usize) {
        let _ = writeln!(out, "{}", sizes_line(name, &sizes[s]));
    }
    let _ = writeln!(out, "thresholds {} {} {}", thr[0], thr[1], thr[2]);
    if rake[0] != 0.0 || rake[1] != 0.0 {
        // Optional record (absent = no rake), so unraked references stay byte-identical.
        let _ = writeln!(out, "rake {} {}", rake[0], rake[1]);
    }
    let _ = writeln!(out, "range oop {oop_range}");
    let _ = writeln!(out, "range ip {ip_range}");
    let names = ["oop", "ip"];
    for p in 0..2 {
        let holes = holes_to_strings(game.private_cards(p)).unwrap();
        let _ = writeln!(out, "hands {} {} {}", names[p], holes.len(), holes.join(" "));
    }
    let _ = writeln!(out, "iterations {done}");
    for (i, e) in &trace {
        let _ = writeln!(out, "trace {i} {}", fmt_f32(*e));
    }
    let _ = writeln!(out, "exploitability {}", fmt_f32(expl));
    let mut hand_ev = [Vec::new(), Vec::new()];
    for p in 0..2 {
        hand_ev[p] = game.expected_values(p);
        // ev = pot/2 + pfs compute_current_ev (which has the pot/2 bias subtracted).
        let ev = pot as f32 * 0.5 + cur_ev[p];
        let _ = writeln!(out, "ev {} {}", names[p], fmt_f32(ev));
        // Self-check: the normalized-weight average of hand_ev must match.
        let avg = compute_average(&hand_ev[p], game.normalized_weights(p));
        eprintln!("[{spot}] ev {}: {ev:.6} (normalized-weight average of hand_ev: {avg:.6})", names[p]);
    }
    for p in 0..2 {
        let mut line = format!("hand_ev {} {}", names[p], hand_ev[p].len());
        push_floats(&mut line, &hand_ev[p]);
        let _ = writeln!(out, "{line}");
    }
    for p in 0..2 {
        let eq = game.equity(p);
        let mut line = format!("hand_eq {} {}", names[p], eq.len());
        push_floats(&mut line, &eq);
        let _ = writeln!(out, "{line}");
    }
    let mut num_nodes = 0usize;
    if full {
        let (mut history, mut path) = (Vec::new(), Vec::new());
        dump_nodes(&mut game, &mut history, &mut path, &mut out, &mut num_nodes);
    }
    out.push_str("end\n");
    let mut f = std::fs::File::create(&out_path).unwrap_or_else(|e| die(&format!("{out_path}: {e}")));
    f.write_all(out.as_bytes()).unwrap();
    eprintln!(
        "[{spot}] wrote {out_path}: {} bytes, {num_nodes} decision nodes, dump {:.2}s",
        out.len(),
        t_dump.elapsed().as_secs_f64()
    );
}
