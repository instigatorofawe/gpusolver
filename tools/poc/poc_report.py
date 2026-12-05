#!/usr/bin/env python3
"""PoC benchmark report: results/<run>/{raw.csv, meta.json} -> summary.csv, speedups.csv, report.md.

    poc_report.py results/<run>          (re)generates the files and prints report.md

summary.csv: one row per (spot, flop, contender) over its successful runs: medians of every numeric column,
t_<target>_min, final_pct_max, gap_<target> = max over runs, ev_oop/ev_ip medians and their spread.
A target that some run did not reach has median t_/it_ = -1 (t_<target>_min is still over the runs that did).
speedups.csv: per (spot, flop, target): best pfs (lower median time of fp32 / compressed) vs ours, from median
times, min-of-runs times (*_min) and times including setup (*_setup).
report.md: plain markdown tables, padded to read well in a terminal. Rows that --resume redid are history
(superseded), not results. Exit code as poc_run.py: 3 failed runs, 4 correctness failed, 5 correctness
incomplete unless ALLOW_NO_EV=1 (docs/design/poc_bench.md section 4).
"""
import csv
import os
import statistics
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import poc_common as pc  # noqa: E402

GIB = float(1 << 30)


def fnum(v):
    return pc.to_float(v)


def fmt_s(t):
    if t is None or t < 0:
        return "n/r"
    return "%.1f" % t if t >= 100 else "%.2f" % t


def fmt_x(a, b):
    """Speedup a / b (b faster when > 1)."""
    if a is None or b is None or a <= 0 or b <= 0:
        return "-"
    return "%.2fx" % (a / b)


def fmt_r(v):
    return "-" if v is None else "%.2fx" % v


def fmt_g(v, nd=2):
    return "-" if v is None else ("%.*f" % (nd, v))


def table(headers, rows, right=None):
    """Markdown table padded to column width. right: set of column indexes to right-align."""
    right = right if right is not None else set(range(1, len(headers)))
    cells = [[str(x) for x in headers]] + [[str(x) for x in r] for r in rows]
    w = [max(len(r[i]) for r in cells) for i in range(len(headers))]

    def line(r):
        return "| " + " | ".join(r[i].rjust(w[i]) if i in right else r[i].ljust(w[i]) for i in range(len(r))) + " |"
    sep = "|" + "|".join(("-" * (w[i] + 1) + ":") if i in right else ("-" * (w[i] + 2)) for i in range(len(w))) + "|"
    return "\n".join([line(cells[0]), sep] + [line(r) for r in cells[1:]])


def median(vals):
    vals = [v for v in vals if v is not None]
    return statistics.median(vals) if vals else None


# ---------------------------------------------------------------------------------------------- aggregation
def run_key(r):
    return (r["run"], r["spot"], r["flop"], r["contender"])


def split_superseded(rows):
    """(effective, superseded): per (run, spot, flop, contender) the last row counts; earlier rows are attempts
    that --resume redid (kept in raw.csv as history)."""
    last = {}
    for i, r in enumerate(rows):
        last[run_key(r)] = i
    eff = [r for i, r in enumerate(rows) if last[run_key(r)] == i]
    sup = [r for i, r in enumerate(rows) if last[run_key(r)] != i]
    return eff, sup


def peak_mem(r):
    """Measured peak memory of a run: max of peak RSS and peak footprint (Metal memory that is not mapped into
    the CPU can appear in the footprint only)."""
    vals = [fnum(r.get("max_rss_bytes")), fnum(r.get("peak_footprint_bytes"))]
    vals = [v for v in vals if v is not None]
    return max(vals) if vals else None


def aggregate(rows, targets):
    """{(spot, flop, contender): summary dict}; also keeps the ok runs under '_runs'. rows: effective rows."""
    groups = {}
    for r in rows:
        groups.setdefault((r["spot"], r["flop"], r["contender"]), []).append(r)
    out = {}
    for key, rs in groups.items():
        ok = [r for r in rs if r["status"].startswith("ok")]
        s = {"spot": key[0], "flop": key[1], "contender": key[2], "kind": rs[0]["kind"], "backend": rs[0]["backend"],
             "compress": rs[0]["compress"], "iso": rs[0]["iso"], "n_runs": len(rs), "n_ok": len(ok), "_runs": ok}
        for col in ("threads", "iters", "solve_s", "ms_per_iter", "final_pct", "br_calls", "br_ms_per_call",
                    "mem_bytes", "build_s", "max_rss_bytes", "peak_footprint_bytes", "ev_oop", "ev_ip", "load1",
                    "wall_s", "time_real_s", "cpu_util", "unaccounted_s"):
            s[col] = median([fnum(r.get(col)) for r in ok])
        s["peak_mem_bytes"] = median([peak_mem(r) for r in ok])
        s["final_pct_max"] = max([fnum(r["final_pct"]) for r in ok if fnum(r["final_pct"]) is not None], default=None)
        s["load1_max"] = max([fnum(r["load1"]) for r in ok if fnum(r["load1"]) is not None], default=None)
        evs = [fnum(r.get("ev_oop")) for r in ok if fnum(r.get("ev_oop")) is not None]
        s["ev_runs"] = len(evs)
        s["ev_spread"] = (max(evs) - min(evs)) if evs else None
        for t in targets:
            ts = [fnum(r["t_" + t]) for r in ok]
            its = [fnum(r["it_" + t]) for r in ok]
            gaps = [fnum(r["gap_" + t]) for r in ok]
            setup = [(v + (fnum(r.get("build_s")) or 0.0)) if v is not None else None for v, r in zip(ts, ok)]
            reached = [v for v in ts if v is not None and v >= 0]
            s["reached_" + t] = len(reached)
            all_reached = ok and len(reached) == len(ok)
            s["t_" + t] = median(ts) if all_reached else (-1.0 if ok else None)
            s["t_%s_min" % t] = min(reached) if reached else (-1.0 if ok else None)
            s["tsetup_" + t] = median(setup) if all_reached else (-1.0 if ok else None)
            s["it_" + t] = median(its) if all_reached else (-1.0 if ok else None)
            s["gap_" + t] = max([g for g in gaps if g is not None], default=None) if all_reached else (
                -1.0 if ok else None)
        out[key] = s
    return out


def best_pfs(summ, spot, flop, t):
    best = None
    for (sp, fl, name), s in summ.items():
        if sp == spot and fl == flop and s["kind"] == "pfs" and s["t_" + t] is not None and s["t_" + t] >= 0:
            if best is None or s["t_" + t] < best[1]["t_" + t]:
                best = (name, s)
    return best


def tval(s, t, suffix="", prefix="t_"):
    if s is None:
        return None
    v = s.get(prefix + t + suffix)
    return v if (v is not None and v >= 0) else None


def speedup_rows(summ, spots, flops, targets):
    rows = []
    for spot in spots:
        for flop in flops:
            for t in targets:
                bp = best_pfs(summ, spot, flop, t)
                cpu, hyb = summ.get((spot, flop, "cpu")), summ.get((spot, flop, "hybrid"))
                if bp is None and cpu is None and hyb is None:
                    continue
                pfs_s = bp[1] if bp else None
                r = {"spot": spot, "flop": flop, "target": t, "best_pfs": bp[0] if bp else "",
                     "t_best_pfs": tval(pfs_s, t), "t_cpu": tval(cpu, t), "t_hybrid": tval(hyb, t)}
                for name, a, b in (("cpu_vs_pfs", pfs_s, cpu), ("hybrid_vs_pfs", pfs_s, hyb), ("hybrid_vs_cpu", cpu, hyb)):
                    for suffix, prefix, sfx in (("", "t_", ""), ("_min", "t_", "_min"), ("_setup", "tsetup_", "")):
                        ta, tb = tval(a, t, sfx, prefix), tval(b, t, sfx, prefix)
                        r[name + suffix] = (ta / tb) if (ta and tb) else None
                rows.append(r)
    return rows


# ---------------------------------------------------------------------------------------------- correctness
def correctness(summ, spot, flop, contenders, targets, pot, ev_tol_pct):
    """Returns (markdown lines, n_failed, contenders whose missing ev_oop/ev_ip made a pair check SKIP)."""
    tight = min(targets, key=float)
    present = [n for n in contenders if (spot, flop, n) in summ and summ[(spot, flop, n)]["n_ok"] > 0]
    lines, n_bad, skipped = [], 0, set()
    rows = []
    for n in present:
        s = summ[(spot, flop, n)]
        notes = []
        if s["reached_" + tight] < s["n_ok"]:
            notes.append("FAIL: %s%% not reached in %d/%d runs" % (tight, s["n_ok"] - s["reached_" + tight], s["n_ok"]))
            n_bad += 1
        if s["ev_runs"] < s["n_ok"]:
            notes.append("INCOMPLETE: no ev_oop/ev_ip in RESULT (%d/%d runs)" % (s["n_ok"] - s["ev_runs"], s["n_ok"]))
        evsum = None
        for r in s["_runs"]:
            a, b = fnum(r.get("ev_oop")), fnum(r.get("ev_ip"))
            if a is not None and b is not None:
                d = a + b - pot
                evsum = d if evsum is None or abs(d) > abs(evsum) else evsum
        if evsum is not None and abs(evsum) > 1e-3 * pot:
            notes.append("FAIL: ev_oop + ev_ip != pot")
            n_bad += 1
        rows.append([n, "%d/%d" % (s["n_ok"], s["n_runs"]), fmt_g(s["final_pct"], 4), fmt_g(s["final_pct_max"], 4),
                     fmt_g(s["it_" + tight], 0) if s["it_" + tight] is not None and s["it_" + tight] >= 0 else "n/r",
                     fmt_g(s["ev_oop"], 4), fmt_g(s["ev_ip"], 4), fmt_g(s["ev_spread"], 4),
                     "-" if evsum is None else "%.1e" % evsum, "; ".join(notes) or "ok"])
    lines.append(table(["contender", "runs", "final %pot", "max", "it@" + tight + "%", "ev_oop", "ev_ip",
                        "ev spread", "sum-pot", "check"], rows, right={1, 2, 3, 4, 5, 6, 7, 8}))
    lines.append("")
    # Pairwise EV agreement: for every pair of runs, |ev_oop_a - ev_oop_b| <= 2 (e_a + e_b) chips (e = final
    # exploitability in chips), and <= EV_TOL_PCT % pot (empirical; 0 = off). A pair without EVs is INCOMPLETE.
    prow = []
    for i, a in enumerate(present):
        for b in present[i + 1:]:
            ra = [r for r in summ[(spot, flop, a)]["_runs"] if fnum(r.get("ev_oop")) is not None]
            rb = [r for r in summ[(spot, flop, b)]["_runs"] if fnum(r.get("ev_oop")) is not None]
            if not ra or not rb:
                miss = [n for n, rr in ((a, ra), (b, rb)) if not rr]
                skipped.update(miss)
                prow.append(["%s vs %s" % (a, b), "-", "-", "-", "-", "SKIP = INCOMPLETE (no ev from %s)" %
                             " and ".join(miss)])
                continue
            deltas, worst, worst_abs = [], 0.0, 0.0
            bound_med = []
            for x in ra:
                for y in rb:
                    d = fnum(x["ev_oop"]) - fnum(y["ev_oop"])
                    bound = 2.0 * (fnum(x["final_pct"]) + fnum(y["final_pct"])) * pot / 100.0 + 1e-4 * pot
                    deltas.append(d)
                    bound_med.append(bound)
                    worst = max(worst, abs(d) / bound)
                    worst_abs = max(worst_abs, abs(d))
            fail_tol = ev_tol_pct is not None and worst_abs > ev_tol_pct * pot / 100.0
            ok = worst <= 1.0 and not fail_tol
            if not ok:
                n_bad += 1
            verdict = "ok" if ok else ("FAIL (> bound)" if worst > 1.0 else "FAIL (> EV_TOL_PCT %g%%)" % ev_tol_pct)
            prow.append(["%s vs %s" % (a, b), "%+.4f" % statistics.median(deltas), "%.3f" % (100.0 * worst_abs / pot),
                         "%.4f" % statistics.median(bound_med), "%.2f" % worst, verdict])
    if prow:
        lines.append(table(["ev_oop pair", "delta (median)", "max abs delta %pot", "bound (median)",
                            "max abs delta / bound", "check"],
                           prow, right={1, 2, 3, 4}))
        lines.append("")
    return lines, n_bad, skipped


def iter_reference(summ, spot, flop):
    for name in ("pfs-fp32", "pfs-c16"):
        if (spot, flop, name) in summ and summ[(spot, flop, name)]["n_ok"] > 0:
            return name
    return None


def iteration_check(summ, spot, flop, contenders, targets, tol):
    """Iterations to each target: ours vs pfs (fp32, else c16) and cpu vs hybrid. Our cpu path runs pfs's exact
    DCFR, so a relative difference above tol points at a different game or an under-reporting best response
    (which would inflate the speedups). Returns (markdown lines, n_warn)."""
    ref = iter_reference(summ, spot, flop)
    ours = [n for n in contenders if (spot, flop, n) in summ and summ[(spot, flop, n)]["kind"] == "ours"
            and summ[(spot, flop, n)]["n_ok"] > 0]
    pairs = [(ref, n) for n in ours] if ref else []
    if "cpu" in ours and "hybrid" in ours:
        pairs.append(("cpu", "hybrid"))
    rows, n_warn = [], 0
    for a, b in pairs:
        sa, sb = summ[(spot, flop, a)], summ[(spot, flop, b)]
        cells, bad = [], []
        for t in targets:
            ia, ib = tval(sa, t, prefix="it_"), tval(sb, t, prefix="it_")
            if ia is None or ib is None:
                cells.append("n/r")
                continue
            rel = (ib - ia) / ia
            cells.append("%d/%d (%+.0f%%)" % (ia, ib, 100.0 * rel))
            if abs(rel) > tol:
                bad.append(t + "%")
        if bad:
            n_warn += 1
        rows.append(["%s vs %s" % (a, b)] + cells + [("WARN: differ by > %g%% at %s" % (100 * tol, ", ".join(bad)))
                                                     if bad else "ok"])
    if not rows:
        return [], 0
    return [table(["iterations a/b"] + ["@%s%%" % t for t in targets] + ["check"], rows,
                  right=set(range(1, len(targets) + 1))), ""], n_warn


def accounting_check(summ, spot, flop, contenders):
    """Wall time not covered by build_s + solve_s + best response ('unaccounted'). Warns when ours exceeds pfs's
    by more than max(0.5 s, 5% of its solve time): time moved out of the measured parts (e.g. GPU work still in
    flight when solve time stops, then waited for in best response) would show up here. Also warns when it is
    negative (a solver's times exceed its process wall time). Returns (notes, n_warn)."""
    present = [n for n in contenders if (spot, flop, n) in summ and summ[(spot, flop, n)]["n_ok"] > 0]
    pfs_un = [summ[(spot, flop, n)]["unaccounted_s"] for n in present
              if summ[(spot, flop, n)]["kind"] == "pfs" and summ[(spot, flop, n)]["unaccounted_s"] is not None]
    base = max(min(pfs_un), 0.0) if pfs_un else 0.0
    notes = []
    for n in present:
        s = summ[(spot, flop, n)]
        u = s["unaccounted_s"]
        if u is None:
            continue
        wall = s["time_real_s"] or s["wall_s"] or 0.0
        if u < -max(0.05, 0.01 * wall):
            notes.append("WARN: %s unaccounted %.2f s is negative: its reported times exceed the process wall time"
                         % (n, u))
        elif s["kind"] == "ours" and u > base + max(0.5, 0.05 * (s["solve_s"] or 0.0)):
            notes.append("WARN: %s unaccounted %.2f s vs pfs %.2f s: time outside build_s + solve_s + best response"
                         % (n, u, base))
    return notes, len(notes)


# ---------------------------------------------------------------------------------------------- report
def fmt_csv(v):
    if v is None:
        return ""
    if isinstance(v, float):
        return str(int(v)) if v.is_integer() else "%.6g" % v
    return v


def write_csv(path, rows, cols):
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=cols, extrasaction="ignore")
        w.writeheader()
        for r in rows:
            w.writerow({k: fmt_csv(r.get(k)) for k in cols})


def gib(v):
    return None if v is None else v / GIB


def generate(out_dir):
    """Writes summary.csv, speedups.csv, report.md. Returns the verdict dict used by exit_code()."""
    meta = pc.read_json(os.path.join(out_dir, "meta.json"))
    c = meta["config"]
    targets = c["targets"]
    pot = pc.POT
    all_rows = pc.read_csv(os.path.join(out_dir, "raw.csv"))
    rows, superseded = split_superseded(all_rows)
    summ = aggregate(rows, targets)
    spots = [s for s in c["spots"]]
    flops = [f for f in c["flops"]]
    contenders = [n for n in c["contenders"]]
    ev_tol = fnum(c.get("ev_tol_pct", "0.1"))
    ev_tol = ev_tol if ev_tol else None
    iter_tol = float(c.get("iter_tol", 0.15))
    min_gain = float(c.get("min_gain", 1.10))

    # summary.csv
    scols = ["spot", "flop", "contender", "kind", "backend", "compress", "iso", "n_runs", "n_ok", "threads", "iters",
             "solve_s", "ms_per_iter", "final_pct", "final_pct_max", "br_calls", "br_ms_per_call", "mem_bytes",
             "build_s", "max_rss_bytes", "peak_footprint_bytes", "peak_mem_bytes", "time_real_s", "unaccounted_s",
             "cpu_util", "ev_oop", "ev_ip", "ev_spread", "load1_max"]
    for t in targets:
        scols += ["t_" + t, "t_%s_min" % t, "tsetup_" + t, "it_" + t, "gap_" + t]
    ordered = [summ[(s, f, n)] for s in spots for f in flops for n in contenders if (s, f, n) in summ]
    write_csv(os.path.join(out_dir, "summary.csv"), ordered, scols)
    sp = speedup_rows(summ, spots, flops, targets)
    spcols = ["spot", "flop", "target", "best_pfs", "t_best_pfs", "t_cpu", "t_hybrid"]
    for suffix in ("", "_min", "_setup"):
        spcols += [k + suffix for k in ("cpu_vs_pfs", "hybrid_vs_pfs", "hybrid_vs_cpu")]
    write_csv(os.path.join(out_dir, "speedups.csv"), sp, spcols)

    # Checks first (the verdict section summarizes them).
    tight = min(targets, key=float)
    corr, res_notes = [], {}
    n_bad, n_iter_warn, n_acct_warn, skipped = 0, 0, 0, set()
    for spot in spots:
        for flop in flops:
            if not any((spot, flop, n) in summ for n in contenders):
                continue
            corr += ["### %s %s" % (spot, flop), ""]
            lines, bad, skip = correctness(summ, spot, flop, contenders, targets, pot, ev_tol)
            n_bad += bad
            skipped |= skip
            corr += lines
            ilines, iw = iteration_check(summ, spot, flop, contenders, targets, iter_tol)
            n_iter_warn += iw
            corr += ilines
            res_notes[(spot, flop)], aw = accounting_check(summ, spot, flop, contenders)
            n_acct_warn += aw
    skipped = [n for n in contenders if n in skipped]
    corr_status = ("passed" if n_bad == 0 else "%d check(s) FAILED" % n_bad)
    if skipped:
        corr_status = ("" if n_bad == 0 else corr_status + "; ") + \
            "INCOMPLETE (EV cross-check skipped for %s)" % ", ".join(skipped)
    failed = [r for r in rows if not r["status"].startswith("ok")]

    m, g = meta.get("machine", {}), meta.get("git", {})
    L = []
    title = "PoC benchmark%s: %s" % (" (quick)" if c.get("quick") else "", m.get("time", "?"))
    L += ["# " + title, ""]
    sb, pb, pg = meta.get("solve_bin", {}), meta.get("pfs_bin", {}), meta.get("pfs_git", {})
    L.append("- gpusolver %s (%s%s); bench/solve sha256 %s, built %s" % (
        g.get("commit", "?"), g.get("branch", "?"), ", DIRTY" if g.get("dirty") else "", sb.get("sha256", "-"),
        sb.get("mtime", "-")))
    ok_rows = [r for r in rows if r["status"].startswith("ok")]
    pfs_ok = [r for r in ok_rows if r["kind"] == "pfs"]
    allocs = sorted({r.get("alloc") or "?" for r in pfs_ok})
    alloc_txt = {"custom": "custom-alloc build", "system": "SYSTEM-ALLOCATOR build (not Desktop Postflop's "
                 "custom-alloc)"}
    pthreads = sorted({r.get("threads") or "?" for r in pfs_ok})
    L.append("- postflop-solver %s, %s, %s threads (from its RESULT lines; poc_flop sha256 %s)" % (
        pg.get("commit", "?"), " / ".join(alloc_txt.get(a, "alloc " + a) for a in allocs) or "-",
        "/".join(pthreads) or "-", pb.get("sha256", "-")))
    for kind, label in (("ours", "bench/solve"), ("pfs", "poc_flop")):
        shas = sorted({r.get("bin_sha256") or "?" for r in ok_rows if r["kind"] == kind})
        if len(shas) > 1:
            L.append("- WARNING: MIXED BINARIES: %s sha256 %s across runs (resumed with FORCE_MIXED=1)" % (
                label, ", ".join(shas)))
    if meta.get("resumed"):
        L.append("- resumed %d time(s): %s" % (len(meta["resumed"]), ", ".join(x.get("time", "?")
                                                                              for x in meta["resumed"])))
    L.append("- machine: %s %s, %s CPUs, macOS %s; power %s, thermal pressure %s, power mode %s" % (
        m.get("host_model", "?"), m.get("cpu", "?"), m.get("ncpu", "?"), m.get("macos", "?"), m.get("power", "?"),
        m.get("thermal_pressure", "?"), m.get("power_mode", {}).get("powermode", "?")))
    loads = [fnum(r["load1"]) for r in ok_rows if fnum(r["load1"]) is not None]
    powers = sorted({r["power"] for r in rows})
    tps = [fnum(r.get(k)) for r in rows for k in ("tp_before", "tp_after") if fnum(r.get(k)) is not None]
    n_lt = sum(1 for r in rows if "loadtimeout" in r["status"])
    n_hot = sum(1 for r in rows if "thermal" in r["status"])
    L.append("- runs: %d per config, median (min in parentheses); %d timed runs, %d failed%s; load1 at start %s"
             " (LOAD_MAX %s%s); power %s; thermal pressure max %s%s" % (
                 c["runs"], len(rows), len(failed),
                 ", %d earlier attempt(s) superseded by --resume" % len(superseded) if superseded else "",
                 ("%.2f-%.2f" % (min(loads), max(loads))) if loads else "-", c.get("load_max"),
                 ", %d run(s) started above it" % n_lt if n_lt else "", "/".join(powers) or "-",
                 "%d" % max(tps) if tps else "unknown", " (%d run(s) flagged +thermal)" % n_hot if n_hot else ""))
    L.append("- check rule: exploitability every %d iterations, and every iteration while within %sx of the next "
             "target; times are solve time at the first check <= target (best response and setup excluded); "
             "ours: iso %s%s" % (c["check_every"], c["fine_ratio"], "on" if c.get("iso") else "off",
                                 (", threads " + c["ours_threads"]) if c.get("ours_threads") else ", default threads"))
    L.append("")

    # Verdict
    L += ["## Verdict: time to target (s, median) and speedups (>1 = faster)", ""]
    vrows = []
    for r in sp:
        vrows.append([r["spot"], r["flop"], r["target"] + "%", ("%s %s" % (fmt_s(r["t_best_pfs"]), r["best_pfs"]))
                      if r["best_pfs"] else "-", fmt_s(r["t_cpu"]), fmt_s(r["t_hybrid"]),
                      fmt_x(r["t_best_pfs"], r["t_cpu"]), fmt_x(r["t_best_pfs"], r["t_hybrid"]),
                      fmt_x(r["t_cpu"], r["t_hybrid"])])
    if vrows:
        L.append(table(["spot", "flop", "target", "best pfs", "cpu", "hybrid", "cpu vs pfs", "hybrid vs pfs",
                        "hybrid vs cpu"], vrows, right={3, 4, 5, 6, 7, 8}))
        L.append("")

        def summarize(key, label, suffix=""):
            vals = [r[key + suffix] for r in sp if r[key + suffix] is not None]
            if not vals:
                return None
            wins = sum(1 for v in vals if v > 1.0)
            mins = [r[key + "_min"] for r in sp if r[key + "_min"] is not None]
            extra = (" (from min-of-runs times: median %s)" % fmt_r(statistics.median(mins) if mins else None)
                     if not suffix else "")
            return ("- %s: faster in %d/%d cells; speedup min %.2fx, median %.2fx, max %.2fx%s%s" % (
                label, wins, len(sp), min(vals), statistics.median(vals), max(vals), extra,
                "" if len(vals) == len(sp) else " (%d cells without data)" % (len(sp) - len(vals))))

        def criterion(key, thr):
            vals = [(r[key], r[key + "_min"]) for r in sp]
            if not vals or any(a is None or b is None for a, b in vals):
                return "n/a (missing data)"
            return "YES" if all(a > thr and b > thr for a, b in vals) else "NO"
        L.append("- PoC criteria (PLAN section 0; both median and min-of-runs times): cpu faster than best pfs in "
                 "every cell: %s; hybrid at least %.2fx faster than cpu in every cell (MIN_GAIN): %s" % (
                     criterion("cpu_vs_pfs", 1.0), min_gain, criterion("hybrid_vs_cpu", min_gain)))
        unverified = n_bad or skipped or n_iter_warn or n_acct_warn or failed
        L.append("- Cross-checks: correctness %s; iterations to target (ours vs pfs, cpu vs hybrid; ITER_TOL %g%%): "
                 "%s; time accounting: %s; failed runs: %d%s" % (
                     corr_status, 100 * iter_tol, "%d WARN" % n_iter_warn if n_iter_warn else "agree",
                     "%d WARN" % n_acct_warn if n_acct_warn else "ok", len(failed),
                     " -> the criteria above are NOT verified" if unverified else ""))
        for key, label in (("cpu_vs_pfs", "cpu vs best pfs"), ("hybrid_vs_pfs", "hybrid vs best pfs"),
                           ("hybrid_vs_cpu", "hybrid vs cpu")):
            s = summarize(key, label)
            if s:
                L.append(s)
        for key, label in (("cpu_vs_pfs", "cpu vs best pfs"), ("hybrid_vs_pfs", "hybrid vs best pfs")):
            s = summarize(key, label + ", incl. setup (t + build_s)", "_setup")
            if s:
                L.append(s)
        L.append("")
        mrows = []
        for spot in spots:
            for flop in flops:
                cells = [fmt_g(gib(summ[(spot, flop, n)]["peak_mem_bytes"])) if (spot, flop, n) in summ else "-"
                         for n in contenders]
                if any(x != "-" for x in cells):
                    mrows.append([spot, flop] + cells)
        if mrows:
            L.append("Peak memory, GiB (max of peak RSS and peak footprint, median over runs):")
            L.append("")
            L.append(table(["spot", "flop"] + contenders, mrows, right=set(range(2, 2 + len(contenders)))))
            L.append("")

    # Per spot x flop
    L += ["## Results per spot and flop", ""]
    for spot in spots:
        for flop in flops:
            present = [n for n in contenders if (spot, flop, n) in summ]
            if not present:
                continue
            L.append("### %s %s (%s; %s)" % (spot, flop, pc.SPOTS[spot]["desc"], pc.FLOP_DESC.get(flop, "")))
            L.append("")
            trs = []
            for n in present:
                s = summ[(spot, flop, n)]
                row = [n, "%d/%d" % (s["n_ok"], s["n_runs"])]
                for t in targets:
                    if s["n_ok"] == 0:
                        row.append("-")
                    else:
                        med, mn = s["t_" + t], s["t_%s_min" % t]
                        cell = "%s (%s)" % (fmt_s(med), fmt_s(mn))
                        if 0 < s["reached_" + t] < s["n_ok"]:
                            cell += " %d/%d" % (s["reached_" + t], s["n_ok"])
                        row.append(cell)
                row.append("/".join(fmt_g(s["it_" + t], 0) if s["it_" + t] is not None and s["it_" + t] >= 0
                                    else "n/r" for t in targets) if s["n_ok"] else "-")
                row += [fmt_g(s["ms_per_iter"], 1), fmt_g(s["br_ms_per_call"], 1), fmt_g(gib(s["mem_bytes"])),
                        fmt_g(gib(s["peak_mem_bytes"])), fmt_g(s["build_s"]), fmt_g(s["unaccounted_s"]),
                        fmt_g(s["cpu_util"], 1), fmt_g(s["threads"], 0)]
                trs.append(row)
            hdr = ["contender", "runs"] + ["t@%s%% s" % t for t in targets] + [
                "iters @" + "/".join(targets), "ms/iter", "BR ms", "mem GiB", "peak GiB", "setup s", "unacc s",
                "cpu x", "thr"]
            L.append(table(hdr, trs))
            L.append("")
            for note in res_notes.get((spot, flop), []):
                L.append("- " + note)
            if res_notes.get((spot, flop)):
                L.append("")
    L.append("mem GiB: pfs `memory_usage()` estimate for its storage / our arena bytes (`mem_bytes`); peak GiB: "
             "measured, max of peak RSS and peak footprint (/usr/bin/time -l; the footprint also counts Metal "
             "memory). BR ms: one exploitability computation (excluded from times). unacc s: process wall time "
             "minus setup, solve and best-response time (start-up, exit, EV computation; should be similar for "
             "all). cpu x: (user + sys) / real CPU time, i.e. busy cores averaged over the process.")
    L.append("")

    # Correctness
    L += ["## Correctness (final state = first check at <= %s%% pot, or max-iters)" % tight, "",
          "Game values ev_oop / ev_ip: chips at the root under the final average strategies (sum = pot %d). For "
          "any profile with exploitability e (chips), both its value and the equilibrium value lie in an interval "
          "of width 2e, so two solutions must agree within 2 (e_a + e_b) (rigorous, loose): checked for every "
          "pair of runs%s. A pair without EVs is SKIP and makes the verdict INCOMPLETE. Iterations to each target "
          "are compared (ours vs pfs, cpu vs hybrid): the same DCFR should need about the same number; a "
          "difference above ITER_TOL is a WARN." % (
              pot, "; also |delta| <= EV_TOL_PCT %g%% pot (empirical: real pfs solutions agree to ~0.02%% pot)"
              % ev_tol if ev_tol is not None else " (EV_TOL_PCT off)"), ""]
    L += corr
    L.append("Correctness: %s" % ("all checks passed" if (n_bad == 0 and not skipped) else corr_status))
    L.append("")

    if failed or superseded:
        L += ["## Failed runs", ""]
        L.append(table(["spot", "flop", "contender", "run", "status", "exit", "log"],
                       [[r["spot"], r["flop"], r["contender"], r["run"], r["status"], r["exit_code"], r["log"]]
                        for r in failed] +
                       [[r["spot"], r["flop"], r["contender"], r["run"], r["status"] + " (superseded)",
                         r["exit_code"], r["log"]] for r in superseded], right={3, 5}))
        L.append("")
    with open(os.path.join(out_dir, "report.md"), "w") as f:
        f.write("\n".join(L))
    return {"n_bad": n_bad, "incomplete": skipped, "n_iter_warn": n_iter_warn, "n_acct_warn": n_acct_warn,
            "n_failed": len(failed)}


def exit_code(v, log=lambda m: sys.stderr.write("poc: %s\n" % m)):
    """3 failed runs, 4 a correctness check failed, 5 correctness incomplete (EV cross-check skipped; ALLOW_NO_EV=1
    makes this 0), else 0. Warnings are logged only."""
    if v["n_iter_warn"] or v["n_acct_warn"]:
        log("WARNING: %d iteration-agreement and %d time-accounting warning(s) (see the report)" % (
            v["n_iter_warn"], v["n_acct_warn"]))
    if v["n_failed"]:
        log("%d run(s) failed" % v["n_failed"])
        return 3
    if v["n_bad"]:
        log("%d correctness check(s) FAILED (see the report)" % v["n_bad"])
        return 4
    if v["incomplete"]:
        msg = "correctness INCOMPLETE: no ev_oop/ev_ip from %s, the game-value cross-check was skipped" % (
            ", ".join(v["incomplete"]))
        if pc.as_bool(os.environ.get("ALLOW_NO_EV") or "0"):
            log("WARNING: %s (ALLOW_NO_EV=1)" % msg)
            return 0
        log(msg + " (exit 5; ALLOW_NO_EV=1 accepts this)")
        return 5
    return 0


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("usage: poc_report.py results/<run>")
    verdict = generate(sys.argv[1])
    sys.stdout.write(pc.read_text(os.path.join(sys.argv[1], "report.md")))
    sys.exit(exit_code(verdict))
