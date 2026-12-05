#!/usr/bin/env python3
"""PoC benchmark report: results/<run>/{raw.csv, meta.json} -> summary.csv, speedups.csv, report.md.

    poc_report.py results/<run>          (re)generates the files and prints report.md

summary.csv: one row per (spot, flop, contender) over its successful runs: medians of every numeric column,
t_<target>_min, final_pct_max, gap_<target> = max over runs, ev_oop/ev_ip medians and their spread.
A target that some run did not reach has median t_/it_ = -1 (t_<target>_min is still over the runs that did).
speedups.csv: per (spot, flop, target): best pfs (lower median time of fp32 / compressed) vs ours.
report.md: plain markdown tables, padded to read well in a terminal. Exit/return value: number of failed
correctness checks (docs/design/poc_bench.md section 4).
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
def aggregate(rows, targets):
    """{(spot, flop, contender): summary dict}; also keeps the ok runs under '_runs'."""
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
                    "wall_s"):
            s[col] = median([fnum(r.get(col)) for r in ok])
        s["final_pct_max"] = max([fnum(r["final_pct"]) for r in ok if fnum(r["final_pct"]) is not None], default=None)
        s["load1_max"] = max([fnum(r["load1"]) for r in ok if fnum(r["load1"]) is not None], default=None)
        evs = [fnum(r.get("ev_oop")) for r in ok if fnum(r.get("ev_oop")) is not None]
        s["ev_runs"] = len(evs)
        s["ev_spread"] = (max(evs) - min(evs)) if evs else None
        for t in targets:
            ts = [fnum(r["t_" + t]) for r in ok]
            its = [fnum(r["it_" + t]) for r in ok]
            gaps = [fnum(r["gap_" + t]) for r in ok]
            reached = [v for v in ts if v is not None and v >= 0]
            s["reached_" + t] = len(reached)
            all_reached = ok and len(reached) == len(ok)
            s["t_" + t] = median(ts) if all_reached else (-1.0 if ok else None)
            s["t_%s_min" % t] = min(reached) if reached else (-1.0 if ok else None)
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


def tval(s, t, suffix=""):
    if s is None:
        return None
    v = s.get("t_" + t + suffix)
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
                    ta, tb = tval(a, t), tval(b, t)
                    r[name] = (ta / tb) if (ta and tb) else None
                    ma, mb = tval(a, t, "_min"), tval(b, t, "_min")
                    r[name + "_min"] = (ma / mb) if (ma and mb) else None
                rows.append(r)
    return rows


# ---------------------------------------------------------------------------------------------- correctness
def correctness(summ, spot, flop, contenders, targets, pot, ev_tol_pct):
    """Returns (markdown lines, n_failed)."""
    tight = min(targets, key=float)
    present = [n for n in contenders if (spot, flop, n) in summ and summ[(spot, flop, n)]["n_ok"] > 0]
    lines, n_bad = [], 0
    rows = []
    for n in present:
        s = summ[(spot, flop, n)]
        notes = []
        if s["reached_" + tight] < s["n_ok"]:
            notes.append("FAIL: %s%% not reached in %d/%d runs" % (tight, s["n_ok"] - s["reached_" + tight], s["n_ok"]))
            n_bad += 1
        if s["ev_runs"] == 0:
            notes.append("no ev_oop/ev_ip in RESULT")
            evsum = None
        else:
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
    # exploitability in chips); optionally also <= EV_TOL_PCT % pot.
    pairs = []
    for i, a in enumerate(present):
        for b in present[i + 1:]:
            pairs.append((a, b))
    prow = []
    for a, b in pairs:
        ra = [r for r in summ[(spot, flop, a)]["_runs"] if fnum(r.get("ev_oop")) is not None]
        rb = [r for r in summ[(spot, flop, b)]["_runs"] if fnum(r.get("ev_oop")) is not None]
        if not ra or not rb:
            prow.append(["%s vs %s" % (a, b), "-", "-", "-", "-", "SKIP (no ev from %s)" % (a if not ra else b)])
            continue
        deltas, worst, worst_abs, fail_tol = [], 0.0, 0.0, False
        bound_med = []
        for x in ra:
            for y in rb:
                d = fnum(x["ev_oop"]) - fnum(y["ev_oop"])
                bound = 2.0 * (fnum(x["final_pct"]) + fnum(y["final_pct"])) * pot / 100.0 + 1e-4 * pot
                deltas.append(d)
                bound_med.append(bound)
                worst = max(worst, abs(d) / bound)
                worst_abs = max(worst_abs, abs(d))
                if ev_tol_pct is not None and abs(d) > ev_tol_pct * pot / 100.0:
                    fail_tol = True
        ok = worst <= 1.0 and not fail_tol
        if not ok:
            n_bad += 1
        dmed = statistics.median(deltas)
        verdict = "ok" if ok else ("FAIL (> bound)" if worst > 1.0 else "FAIL (> EV_TOL_PCT %g%%)" % ev_tol_pct)
        prow.append(["%s vs %s" % (a, b), "%+.4f" % dmed, "%.3f" % (100.0 * worst_abs / pot),
                     "%.4f" % statistics.median(bound_med), "%.2f" % worst, verdict])
    if prow:
        lines.append(table(["ev_oop pair", "delta (median)", "max abs delta %pot", "bound (median)",
                            "max abs delta / bound", "check"],
                           prow, right={1, 2, 3, 4}))
        lines.append("")
    return lines, n_bad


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


def generate(out_dir):
    meta = pc.read_json(os.path.join(out_dir, "meta.json"))
    c = meta["config"]
    targets = c["targets"]
    pot = pc.POT
    rows = pc.read_csv(os.path.join(out_dir, "raw.csv"))
    summ = aggregate(rows, targets)
    spots = [s for s in c["spots"]]
    flops = [f for f in c["flops"]]
    contenders = [n for n in c["contenders"]]
    ev_tol = fnum(c.get("ev_tol_pct")) if c.get("ev_tol_pct") not in (None, "") else None

    # summary.csv
    scols = ["spot", "flop", "contender", "kind", "backend", "compress", "iso", "n_runs", "n_ok", "threads", "iters",
             "solve_s", "ms_per_iter", "final_pct", "final_pct_max", "br_calls", "br_ms_per_call", "mem_bytes",
             "build_s", "max_rss_bytes", "peak_footprint_bytes", "ev_oop", "ev_ip", "ev_spread", "load1_max"]
    for t in targets:
        scols += ["t_" + t, "t_%s_min" % t, "it_" + t, "gap_" + t]
    ordered = [summ[(s, f, n)] for s in spots for f in flops for n in contenders if (s, f, n) in summ]
    write_csv(os.path.join(out_dir, "summary.csv"), ordered, scols)
    sp = speedup_rows(summ, spots, flops, targets)
    spcols = ["spot", "flop", "target", "best_pfs", "t_best_pfs", "t_cpu", "t_hybrid", "cpu_vs_pfs",
              "hybrid_vs_pfs", "hybrid_vs_cpu", "cpu_vs_pfs_min", "hybrid_vs_pfs_min", "hybrid_vs_cpu_min"]
    write_csv(os.path.join(out_dir, "speedups.csv"), sp, spcols)

    m, g = meta.get("machine", {}), meta.get("git", {})
    L = []
    title = "PoC benchmark%s: %s" % (" (quick)" if c.get("quick") else "", m.get("time", "?"))
    L += ["# " + title, ""]
    sb, pb, pg = meta.get("solve_bin", {}), meta.get("pfs_bin", {}), meta.get("pfs_git", {})
    L.append("- gpusolver %s (%s%s); bench/solve sha256 %s, built %s" % (
        g.get("commit", "?"), g.get("branch", "?"), ", DIRTY" if g.get("dirty") else "", sb.get("sha256", "-"),
        sb.get("mtime", "-")))
    L.append("- postflop-solver %s, %s build, %d threads (poc_flop sha256 %s)" % (
        pg.get("commit", "?"), c.get("pfs_build", "?"), c.get("pfs_threads", 0), pb.get("sha256", "-")))
    L.append("- machine: %s %s, %s CPUs, macOS %s; power %s, thermal %s, power mode %s" % (
        m.get("host_model", "?"), m.get("cpu", "?"), m.get("ncpu", "?"), m.get("macos", "?"), m.get("power", "?"),
        m.get("therm", "?"), m.get("power_mode", {}).get("powermode", "?")))
    ok_rows = [r for r in rows if r["status"].startswith("ok")]
    loads = [fnum(r["load1"]) for r in ok_rows if fnum(r["load1"]) is not None]
    powers = sorted({r["power"] for r in rows})
    therms = sorted({r["therm"] for r in rows})
    n_lt = sum(1 for r in rows if "loadtimeout" in r["status"])
    L.append("- runs: %d per config, median (min in parentheses); %d timed runs, %d failed; load1 at start %s"
             " (LOAD_MAX %s%s); power %s; thermal %s" % (
                 c["runs"], len(rows), len(rows) - len(ok_rows),
                 ("%.2f-%.2f" % (min(loads), max(loads))) if loads else "-", c.get("load_max"),
                 ", %d run(s) started above it" % n_lt if n_lt else "", "/".join(powers) or "-",
                 "/".join(therms) or "-"))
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

        def summarize(key, label):
            vals = [r[key] for r in sp if r[key] is not None]
            if not vals:
                return None
            wins = sum(1 for v in vals if v > 1.0)
            mins = [r[key + "_min"] for r in sp if r[key + "_min"] is not None]
            return ("- %s: faster in %d/%d cells; speedup min %.2fx, median %.2fx, max %.2fx (from min-of-runs "
                    "times: median %s)%s" % (
                        label, wins, len(sp), min(vals), statistics.median(vals), max(vals),
                        fmt_r(statistics.median(mins) if mins else None),
                        "" if len(vals) == len(sp) else " (%d cells without data)" % (len(sp) - len(vals))))

        def all_faster(key):
            vals = [r[key] for r in sp]
            if not vals or any(v is None for v in vals):
                return "n/a (missing data)"
            return "YES" if all(v > 1.0 for v in vals) else "NO"
        L.append("- PoC criteria (PLAN section 0): cpu faster than best pfs in every cell: %s; hybrid faster than "
                 "cpu in every cell: %s" % (all_faster("cpu_vs_pfs"), all_faster("hybrid_vs_cpu")))
        for key, label in (("cpu_vs_pfs", "cpu vs best pfs"), ("hybrid_vs_pfs", "hybrid vs best pfs"),
                           ("hybrid_vs_cpu", "hybrid vs cpu")):
            s = summarize(key, label)
            if s:
                L.append(s)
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
                row += [fmt_g(s["ms_per_iter"], 1), fmt_g(s["br_ms_per_call"], 1),
                        fmt_g(None if s["mem_bytes"] is None else s["mem_bytes"] / GIB),
                        fmt_g(None if s["max_rss_bytes"] is None else s["max_rss_bytes"] / GIB),
                        fmt_g(s["build_s"]), fmt_g(s["threads"], 0)]
                trs.append(row)
            hdr = ["contender", "runs"] + ["t@%s%% s" % t for t in targets] + [
                "iters @" + "/".join(targets), "ms/iter", "BR ms", "mem GiB", "RSS GiB", "setup s", "thr"]
            L.append(table(hdr, trs))
            L.append("")
    L.append("mem GiB: pfs `memory_usage()` estimate for its storage / our arena bytes (`mem_bytes`); RSS: peak "
             "resident set (/usr/bin/time -l). BR ms: one exploitability computation (excluded from times).")
    L.append("")

    # Correctness
    tight = min(targets, key=float)
    L += ["## Correctness (final state = first check at <= %s%% pot, or max-iters)" % tight, "",
          "Game values ev_oop / ev_ip: chips at the root under the final average strategies (sum = pot %d). For "
          "any profile with exploitability e (chips), both its value and the equilibrium value lie in an interval "
          "of width 2e, so two solutions must agree within 2 (e_a + e_b): checked for every pair of runs%s." % (
              pot, "; also |delta| <= EV_TOL_PCT %g%% pot" % ev_tol if ev_tol is not None else ""), ""]
    n_bad = 0
    for spot in spots:
        for flop in flops:
            if not any((spot, flop, n) in summ for n in contenders):
                continue
            L.append("### %s %s" % (spot, flop))
            L.append("")
            lines, bad = correctness(summ, spot, flop, contenders, targets, pot, ev_tol)
            n_bad += bad
            L += lines
    L.append("Correctness: %s" % ("all checks passed" if n_bad == 0 else "%d check(s) FAILED" % n_bad))
    L.append("")

    failed = [r for r in rows if not r["status"].startswith("ok")]
    if failed:
        L += ["## Failed runs", ""]
        L.append(table(["spot", "flop", "contender", "run", "status", "exit", "log"],
                       [[r["spot"], r["flop"], r["contender"], r["run"], r["status"], r["exit_code"], r["log"]]
                        for r in failed], right={3, 5}))
        L.append("")
    with open(os.path.join(out_dir, "report.md"), "w") as f:
        f.write("\n".join(L))
    return n_bad


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("usage: poc_report.py results/<run>")
    bad = generate(sys.argv[1])
    sys.stdout.write(pc.read_text(os.path.join(sys.argv[1], "report.md")))
    sys.exit(4 if bad else 0)
