#!/usr/bin/env python3
"""Plots and summaries for MC15b (docs/design/mc15b.md).

    tools/mc15b/plot.py ab OUT_DIR LOG [LOG ...]         pcs_es_ab logs (CPU and GPU methods)
    tools/mc15b/plot.py multiflop OUT_DIR LOG [LOG ...]  pcs_multiflop logs

ab: per spot, exploitability (% pot, log) against training time and against iterations, and a summary of
the time / iterations to 0.5% and 0.1% pot. multiflop: per K, exploitability against training time, and
the summary (time to 1%, 0.5%, 0.1% pot) per K and method. Writes CSV and text without matplotlib.
Colors: the dataviz reference palette in series order (full width, PCS, ES; CPU before GPU); line style
by method family as a second encoding.
"""
import csv
import os
import sys

PALETTE = ["#257de0", "#f47230", "#00b894", "#f2a600", "#ee7fac", "#008a17", "#6a4ce2", "#ec4647"]
STYLE = {"fw": "-", "gfw": "-", "pcs": "--", "gpcs": "--", "es": ":"}
RANK = {"fw": 0, "gfw": 1, "pcs": 2, "gpcs": 3, "es": 4}
AB_FIELDS = ["label", "method", "spot", "threads", "seed", "iter", "touches", "train_s", "expl_pct", "expl_mbb"]
MF_FIELDS = ["label", "method", "spot", "threads", "seed", "iter", "flop_iters", "train_s", "expl_pct",
             "expl_mbb"]


def read(paths, fields):
    rows = []
    for p in paths:
        with open(p) as f:
            for line in f:
                if line.startswith("csv,") and not line.startswith("csv,label,"):
                    parts = line.strip().split(",")[1:]
                    if len(parts) == len(fields):
                        rows.append(dict(zip(fields, parts)))
    return rows


def series(rows):
    keys = []
    for r in rows:
        k = (r["spot"], r["label"], r["method"])
        if k not in keys:
            keys.append(k)
    return keys


def summary(rows, targets, extra):
    lines = [f"spot label method | " + " | ".join(f"t({t}%) {extra}" for t in targets) + " | best % at t | last %"]
    for spot, lab, m in sorted(series(rows), key=lambda k: (k[0], RANK.get(k[2], 9), k[1])):
        pts = [r for r in rows if r["spot"] == spot and r["label"] == lab and r["method"] == m]
        cells = []
        for tgt in targets:
            hit = next((r for r in pts if float(r["expl_pct"]) <= tgt), None)
            cells.append(f"{float(hit['train_s']):.3g} s {hit[extra]}" if hit else "-")
        best = min(pts, key=lambda r: float(r["expl_pct"]))
        lines.append(f"{spot} {lab} {m} | " + " | ".join(cells) +
                     f" | {float(best['expl_pct']):.4g} at {float(best['train_s']):.3g} s | {float(pts[-1]['expl_pct']):.4g}")
    return lines


def plot(rows, out, prefix, xaxes, targets):
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError:
        print("matplotlib not found: CSV and summary only")
        return
    keys = series(rows)
    for spot in sorted({k[0] for k in keys}, key=lambda s: (len(s), s)):
        mine = sorted((k for k in keys if k[0] == spot), key=lambda k: (RANK.get(k[2], 9), k[1]))[: len(PALETTE)]
        for xkey, xname, fname in xaxes:
            fig, ax = plt.subplots(figsize=(7.5, 4.8), dpi=150)
            for i, (s, lab, m) in enumerate(mine):
                pts = [r for r in rows if r["spot"] == s and r["label"] == lab and r["method"] == m]
                xs = [float(r[xkey]) for r in pts]
                ys = [max(float(r["expl_pct"]), 1e-6) for r in pts]
                ax.plot(xs, ys, STYLE.get(m, "-"), color=PALETTE[i], linewidth=2, label=f"{lab} ({m})")
            for y in targets:
                ax.axhline(y, color="#999999", linewidth=0.8, zorder=0)
            ax.set_xscale("log")
            ax.set_yscale("log")
            ax.set_xlabel(xname, color="#666666")
            ax.set_ylabel("exploitability (% pot)", color="#666666")
            ax.set_title(f"{spot}: exploitability vs {xname}", color="#191919", loc="left")
            ax.grid(True, which="major", color="#e6e6e6", linewidth=0.6)
            for side in ("top", "right"):
                ax.spines[side].set_visible(False)
            ax.legend(frameon=False, fontsize=8)
            fig.tight_layout()
            fig.savefig(os.path.join(out, f"{prefix}_{spot}_{fname}.png"))
            plt.close(fig)


def main():
    if len(sys.argv) < 4 or sys.argv[1] not in ("ab", "multiflop"):
        sys.exit(__doc__)
    kind, out, logs = sys.argv[1], sys.argv[2], sys.argv[3:]
    os.makedirs(out, exist_ok=True)
    fields = AB_FIELDS if kind == "ab" else MF_FIELDS
    rows = read(logs, fields)
    prefix = "mc15b_" + kind
    with open(os.path.join(out, prefix + ".csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fields)
        w.writeheader()
        w.writerows(rows)
    targets = (0.5, 0.1) if kind == "ab" else (1.0, 0.5, 0.1)
    lines = summary(rows, targets, "iter")
    with open(os.path.join(out, prefix + "_summary.txt"), "w") as f:
        f.write("\n".join(lines) + "\n")
    print("\n".join(lines))
    xaxes = [("train_s", "training time (s)", "time"), ("iter", "iterations", "iters")]
    if kind == "multiflop":
        xaxes = [("train_s", "training time (s)", "time"), ("flop_iters", "flop trainings", "flopiters")]
    plot(rows, out, prefix, xaxes, targets)
    print(f"wrote {out}")


if __name__ == "__main__":
    main()
