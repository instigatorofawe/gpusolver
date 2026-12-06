#!/usr/bin/env python3
"""Mock of our solver CLI build/bench/solve (the M4/M6 contract), and of pfs's poc_flop, for testing tools/poc.

    mock_solve.py --backend cpu --board QsJh2d --pot 55 --stack 975 ... --targets 1,0.5,0.3   (bench/solve)
    mock_solve.py --as-pfs     (poc_flop.rs: spot and check rule from FLOP, COMPRESS, TARGETS, ... env vars)

Nothing is solved. Exploitability follows a deterministic model, pct(i) = A / i^1.25 (A scaled by the tree:
~1% at 77, 0.5% at 135, 0.3% at 200 iterations on S3, like pfs on S3 QsJh2d), with a small ripple. Times
are simulated: i x ms/iter (cpu 60, hybrid 40, ref 900, pfs fp32 180, pfs c16 190 ms on S3, x5 on S4),
best response 0.8 x (pfs: 1 x) ms/iter per check, setup 0.1 s (pfs 0.05 s), all multiplied by
MOCK_TIME_SCALE (default 0.01, so tests are fast while ratios stay exact). The mock then sleeps for the total
it reported (setup + solve + best response), so wall-time accounting closes like a real solver's. The check
rule is the one of tools/pfs_baseline/poc_flop.rs (every --check-every iterations, every iteration while
within --fine-ratio x the loosest unreached target), and the output follows the contract exactly: "  iter N
solve Xs  exploitability Y% pot" lines and a final "RESULT key=value ..." line with the contract keys plus
the OPTIONAL keys ev_oop / ev_ip (root game values in chips under the final average strategies, summing to
the pot: the pfs .pfsref "ev" convention). The mock's values stay within 0.02 x exploitability of a fixed
per-(board, tree) game value (MOCK_EV_OOP overrides it), so they pass the report's cross-checks.

Test hooks (env): MOCK_NO_EV=1 (omit ev_oop/ev_ip), MOCK_EV_BIAS=X (add X chips to ev_oop, subtract from
ev_ip), MOCK_FAIL=<backend|pfs> (exit 1 for that backend), MOCK_SPEED=<backend|pfs>=F,... (ms/iter factor),
MOCK_CONV=<backend|pfs>=F,... (exploitability factor: F > 1 needs more iterations), MOCK_HIDDEN_S=<backend|pfs>=S,...
(sleep S extra seconds outside the reported times), MOCK_BR_SHIFT=<backend|pfs>=F,... (report fraction F of the
solve time as best-response time instead, total unchanged: a pipeline drained inside the best-response timer),
MOCK_BUILD_S=<backend|pfs>=S,... (S model seconds of extra setup, i.e. x MOCK_TIME_SCALE), MOCK_SET=key=value,... (override RESULT values, e.g.
iso=auto), MOCK_PFS_ALLOC=custom|system (pfs alloc key), MOCK_TIME_SCALE=F, MOCK_STDERR=text (to stderr).
"""
import math
import os
import sys
import time
import zlib

USAGE_FLAGS = {
    # flag: takes a value
    "--backend": True, "--threads": True, "--iso": False, "--no-iso": False, "--targets": True,
    "--max-iters": True, "--check-every": True, "--fine-ratio": True, "--chunk": True, "--ring": True,
    "--board": True, "--pot": True, "--stack": True, "--thresholds": True, "--oop-range": True,
    "--ip-range": True, "--ref": True, "--check-rule": True,
}
for _s in ("flop", "turn", "river"):
    USAGE_FLAGS["--%s-bet" % _s] = True
    USAGE_FLAGS["--%s-raise" % _s] = True

MS_PER_ITER = {"cpu": 60.0, "hybrid": 40.0, "ref": 900.0, "pfs0": 180.0, "pfs1": 190.0}
# Root game values of pfs where known: S3 QsJh2d from S3.pfsref (0.3% pot solution), S3 QsJh2h from a pfs run
# to 1% pot (poc_flop). Other (board, tree) pairs get a made-up value, which a real pfs run will (rightly) flag.
DEFAULT_EV_OOP = {("QsJh2d", "S3"): 21.376917, ("QsJh2h", "S3"): 22.384}


def die(msg, code=2):
    sys.stderr.write("mock_solve: %s\n" % msg)
    sys.exit(code)


def tree_scale(sizes):
    """1 for the S3-like tree, 5 for a tree with more sizes (S4-like): drives ms/iter and convergence."""
    n = sum(len([x for x in s.split(",") if x.strip()]) for s in sizes)
    return 1.0 if n <= 5 else 5.0


def model_pct(i, scale, seed, conv=1.0):
    a = 230.0 * (1.0 + 0.1 * (scale > 1)) * conv
    ripple = 1.0 + 0.03 * math.sin(0.7 * i + seed)
    return a / i ** 1.25 * ripple


def solve_loop(targets_tok, max_iters, check_every, fine_ratio, ms_per_iter, scale, seed, conv):
    """The poc_flop.rs check rule. Returns (done, solve_s, last_pct, br_calls, cross[tok] = (t, it, gap), lines)."""
    targets = sorted(((t, float(t)) for t in targets_tok), key=lambda x: -x[1])  # loosest first
    cross = {t: (-1.0, -1, -1) for t in targets_tok}
    done, last_check, last_pct, br_calls = 0, 0, float("nan"), 0
    solve_s = 0.0
    lines = []
    for t in range(max_iters):
        solve_s += ms_per_iter / 1e3
        done = t + 1
        nxt = next((v for tok, v in targets if cross[tok][1] < 0), None)
        fine = nxt is not None and not math.isnan(last_pct) and last_pct <= fine_ratio * nxt
        if fine or done % check_every == 0 or done == max_iters:
            br_calls += 1
            last_pct = model_pct(done, scale, seed, conv)
            lines.append("  iter %5d  solve %8.3fs  exploitability %.4f%% pot" % (done, solve_s, last_pct))
            for tok, v in targets:
                if cross[tok][1] < 0 and last_pct <= v:
                    cross[tok] = (solve_s, done, done - last_check)
            last_check = done
            if all(c[1] >= 0 for c in cross.values()):
                break
    return done, solve_s, last_pct, br_calls, cross, lines


def evs(board, spot_key, pot, pct):
    v = float(os.environ.get("MOCK_EV_OOP", DEFAULT_EV_OOP.get((board, spot_key),
                                                               pot * (0.3 + 0.1 * (zlib.crc32(board.encode()) % 7) / 7))))
    e_chips = pct * pot / 100.0
    ev_oop = v + 0.02 * e_chips * math.sin(pct) + float(os.environ.get("MOCK_EV_BIAS", "0"))
    return ev_oop, pot - ev_oop


def env_factor(var, name, default=1.0):
    for item in os.environ.get(var, "").split(","):
        if "=" in item:
            k, v = item.split("=", 1)
            if k.strip() == name:
                return float(v)
    return default


def time_scale():
    return float(os.environ.get("MOCK_TIME_SCALE", "0.01"))


def finish(res, name, build_s, solve_s, br_calls, br_ms):
    """Applies MOCK_SET, sleeps for the reported time (+ MOCK_HIDDEN_S), prints the RESULT line."""
    toks = res.split()
    for item in os.environ.get("MOCK_SET", "").split(","):
        if "=" in item:
            k = item.split("=", 1)[0]
            toks = [t for t in toks if not t.startswith(k + "=")] + [item]
    time.sleep(build_s + solve_s + br_calls * br_ms / 1e3 + env_factor("MOCK_HIDDEN_S", name, 0.0))
    print(" ".join(toks))


def run_ours(argv):
    opts = {}
    i = 0
    while i < len(argv):
        a = argv[i]
        if a not in USAGE_FLAGS:
            die("unknown flag " + a)
        if USAGE_FLAGS[a]:
            if i + 1 >= len(argv):
                die("missing value for " + a)
            opts[a] = argv[i + 1]
            i += 2
        else:
            opts[a] = "1"
            i += 1
    if "--ref" in opts:
        spot_flags = [f for f in opts if f not in ("--ref", "--backend", "--threads", "--iso", "--no-iso", "--targets",
                                                  "--max-iters", "--check-every", "--fine-ratio", "--chunk", "--ring")]
        if spot_flags:
            die("--ref excludes spot flags (%s)" % " ".join(spot_flags))
        hdr = {}
        with open(opts["--ref"]) as f:
            ref_lines = f.read().splitlines()
        for ln in ref_lines:
            p = ln.split()
            if p and p[0] in ("board", "pot", "sizes"):
                hdr.setdefault(p[0], []).append(p[1:])
        board, pot = hdr["board"][0][0], int(hdr["pot"][0][0])
        sizes = [";".join(s[1:]) for s in hdr.get("sizes", [])]
    else:
        for req in ("--board", "--pot", "--stack"):
            if req not in opts:
                die("missing " + req)
        board, pot = opts["--board"], int(opts["--pot"])
        sizes = [opts.get("--%s-%s" % (s, k), "") for s in ("flop", "turn", "river") for k in ("bet", "raise")]
    backend = opts.get("--backend", "cpu")
    if backend not in ("cpu", "hybrid", "ref"):
        die("bad --backend " + backend)
    if "--iso" in opts and "--no-iso" in opts:
        die("--iso and --no-iso")
    iso = 0 if "--no-iso" in opts else 1
    targets = [t.strip() for t in opts.get("--targets", "1,0.5,0.3").split(",") if t.strip()]
    max_iters = int(opts.get("--max-iters", "5000"))
    check_every = max(1, int(opts.get("--check-every", "10")))
    fine_ratio = float(opts.get("--fine-ratio", "1.5"))
    threads = int(opts.get("--threads", str(os.cpu_count() or 12)))
    if os.environ.get("MOCK_FAIL") == backend:
        die("injected failure (MOCK_FAIL=%s)" % backend, 1)
    if os.environ.get("MOCK_STDERR"):
        sys.stderr.write(os.environ["MOCK_STDERR"] + "\n")
    scale = tree_scale(sizes)
    seed = zlib.crc32((board + backend).encode()) % 100 / 10.0
    msi = MS_PER_ITER[backend] * scale * env_factor("MOCK_SPEED", backend) * time_scale()
    shift = env_factor("MOCK_BR_SHIFT", backend, 0.0)
    done, solve_s, pct, br_calls, cross, lines = solve_loop(
        targets, max_iters, check_every, fine_ratio, msi * (1.0 - shift), scale, seed,
        env_factor("MOCK_CONV", backend))
    print("board=%s backend=%s threads=%d iso=%d (mock_solve: simulated)" % (board, backend, threads, iso))
    for ln in lines:
        print(ln)
    build_s = (0.1 + env_factor("MOCK_BUILD_S", backend, 0.0)) * time_scale()
    br_ms = msi * 0.8 + (msi * shift * done / max(br_calls, 1))
    res = ("RESULT flop=%s backend=%s threads=%d iso=%d iters=%d solve_s=%.4f ms_per_iter=%.3f final_pct=%.5f "
           "br_calls=%d br_ms_per_call=%.3f mem_bytes=%d build_s=%.4f check_every=%d fine_ratio=%s"
           % (board, backend, threads, iso, done, solve_s, 1e3 * solve_s / max(done, 1), pct, br_calls,
              br_ms, int(1.0e9 * scale), build_s, check_every, opts.get("--fine-ratio", "1.5")))
    if os.environ.get("MOCK_NO_EV") != "1":
        spot_key = "S3" if scale == 1.0 else "S4"
        res += " ev_oop=%.6f ev_ip=%.6f" % evs(board, spot_key, pot, pct)
    for tok in targets:
        t, it, gap = cross[tok]
        res += " t_%s=%.4f it_%s=%d gap_%s=%d" % (tok, t, tok, it, tok, gap)
    finish(res, backend, build_s, solve_s, br_calls, br_ms)


def run_pfs():
    env = os.environ
    flop = env.get("FLOP", "QsJh2d")
    sizes = [env.get(k, d) for k, d in (("FLOP_BET", "33%"), ("FLOP_RAISE", "none"), ("LATER_BET", "75%"),
                                        ("LATER_RAISE", "3x"))]
    sizes = ["" if s == "none" else s for s in sizes]
    sizes = sizes[:2] + sizes[2:] * 2  # turn and river share the later sizes
    pot = int(env.get("POT", "55"))
    compress = 1 if env.get("COMPRESS", "0") != "0" else 0
    targets = [t.strip() for t in env.get("TARGETS", "1,0.5,0.3").split(",")]
    max_iters = int(env.get("MAX_ITERS", "5000"))
    check_every = max(1, int(env.get("CHECK_EVERY", "10")))
    fine_ratio = env.get("FINE_RATIO", "1.5")
    threads = int(env.get("RAYON_NUM_THREADS", str(os.cpu_count() or 12)))
    if env.get("MOCK_FAIL") == "pfs":
        die("injected failure (MOCK_FAIL=pfs)", 1)
    scale = tree_scale(sizes)
    seed = zlib.crc32((flop + "pfs%d" % compress).encode()) % 100 / 10.0
    msi = MS_PER_ITER["pfs%d" % compress] * scale * env_factor("MOCK_SPEED", "pfs") * time_scale()
    done, solve_s, pct, br_calls, cross, lines = solve_loop(
        targets, max_iters, check_every, float(fine_ratio), msi, scale, seed, env_factor("MOCK_CONV", "pfs"))
    print("flop=%s (mock poc_flop: simulated) compress=%d threads=%d" % (flop, compress, threads))
    for ln in lines:
        print(ln)
    spot_key = "S3" if scale == 1.0 else "S4"
    ev_oop, ev_ip = evs(flop, spot_key, pot, pct)
    ev_oop -= float(env.get("MOCK_EV_BIAS", "0"))  # bias applies to ours only
    ev_ip = pot - ev_oop
    build_s = (0.05 + env_factor("MOCK_BUILD_S", "pfs", 0.0)) * time_scale()
    res = ("RESULT flop=%s compress=%d alloc=%s threads=%d iters=%d solve_s=%.4f ms_per_iter=%.3f final_pct=%.5f "
           "br_calls=%d br_ms_per_call=%.3f mem_est_bytes=%d build_s=%.4f check_every=%d fine_ratio=%s "
           "ev_oop=%.6f ev_ip=%.6f"
           % (flop, compress, env.get("MOCK_PFS_ALLOC", "custom"), threads, done, solve_s,
              1e3 * solve_s / max(done, 1), pct, br_calls, msi, int(3.0e9 * scale / (1 + compress)), build_s,
              check_every, fine_ratio, ev_oop, ev_ip))
    for tok in targets:
        t, it, gap = cross[tok]
        res += " t_%s=%.4f it_%s=%d gap_%s=%d" % (tok, t, tok, it, tok, gap)
    finish(res, "pfs", build_s, solve_s, br_calls, msi)


if __name__ == "__main__":
    if sys.argv[1:2] == ["--as-pfs"]:
        run_pfs()
    else:
        run_ours(sys.argv[1:])
