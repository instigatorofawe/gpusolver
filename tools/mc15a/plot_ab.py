#!/usr/bin/env python3
"""Plots for the MC15a A/B (docs/design/mc15a.md).

Reads pcs_es_ab logs (lines starting with "csv,"), writes one CSV with every row and, per spot, PNGs of
exploitability (% pot, log scale) against training time, iterations and infoset touches.

    tools/mc15a/plot_ab.py OUT_DIR LOG [LOG ...]

Needs matplotlib for the PNGs (the CSV is written without it). Colors: a fixed categorical order (the
dataviz reference palette), assigned in series order (full width, then PCS, then ES, each in order of first
appearance in the logs); line style by method as a second encoding.
"""
import csv
import os
import sys

PALETTE = ["#257de0", "#f47230", "#00b894", "#f2a600", "#ee7fac", "#008a17", "#6a4ce2", "#ec4647"]
STYLE = {"fw": "-", "pcs": "--", "es": ":"}
FIELDS = ["label", "method", "spot", "threads", "seed", "iter", "touches", "train_s", "expl_pct", "expl_mbb"]


def read(paths):
    rows = []
    for p in paths:
        with open(p) as f:
            for line in f:
                if line.startswith("csv,") and not line.startswith("csv,label,"):
                    parts = line.strip().split(",")[1:]
                    if len(parts) == len(FIELDS):
                        rows.append(dict(zip(FIELDS, parts)))
    return rows


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    out, logs = sys.argv[1], sys.argv[2:]
    os.makedirs(out, exist_ok=True)
    rows = read(logs)
    with open(os.path.join(out, "mc15a_ab.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=FIELDS)
        w.writeheader()
        w.writerows(rows)
    # Time / iterations / touches at the first check at or below each target (checks are 1.25x apart, so
    # these are upper bounds within 25%), and the best value seen.
    keys = []
    for r in rows:
        if (r["spot"], r["label"]) not in keys:
            keys.append((r["spot"], r["label"]))
    lines = ["spot label method | t(0.5%) it touches | t(0.1%) it touches | best % at t | last %"]
    for spot, lab in sorted(keys):
        pts = [r for r in rows if r["spot"] == spot and r["label"] == lab]
        cells = []
        for tgt in (0.5, 0.1):
            hit = next((r for r in pts if float(r["expl_pct"]) <= tgt), None)
            cells.append(f"{float(hit['train_s']):.3g} s {hit['iter']} {float(hit['touches']):.3g}" if hit else "-")
        best = min(pts, key=lambda r: float(r["expl_pct"]))
        lines.append(f"{spot} {lab} {pts[0]['method']} | {cells[0]} | {cells[1]} | "
                     f"{float(best['expl_pct']):.4g} at {float(best['train_s']):.3g} s | {float(pts[-1]['expl_pct']):.4g}")
    with open(os.path.join(out, "mc15a_summary.txt"), "w") as f:
        f.write("\n".join(lines) + "\n")
    print("\n".join(lines))
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError:
        print("matplotlib not found: CSV only")
        return
    series = []
    for r in rows:
        key = (r["spot"], r["label"])
        if key not in series:
            series.append(key)
    for spot in sorted({s for s, _ in series}):
        rank = {"fw": 0, "pcs": 1, "es": 2}
        method = {(r["spot"], r["label"]): r["method"] for r in rows}
        labels = sorted((l for s, l in series if s == spot), key=lambda l: rank.get(method[(spot, l)], 3))
        labels = labels[: len(PALETTE)]
        for xkey, xname, fname in (("train_s", "training time (s)", "time"),
                                   ("iter", "iterations", "iterations"),
                                   ("touches", "infoset touches", "touches")):
            fig, ax = plt.subplots(figsize=(7.5, 4.8), dpi=150)
            for i, lab in enumerate(labels):
                pts = [r for r in rows if r["spot"] == spot and r["label"] == lab]
                xs = [float(r[xkey]) for r in pts]
                ys = [max(float(r["expl_pct"]), 1e-6) for r in pts]
                ax.plot(xs, ys, STYLE.get(pts[0]["method"], "-"), color=PALETTE[i], linewidth=2, label=lab)
            for y in (0.5, 0.1):
                ax.axhline(y, color="#999999", linewidth=0.8, zorder=0)
            ax.set_xscale("log")
            ax.set_yscale("log")
            ax.set_xlabel(xname, color="#666666")
            ax.set_ylabel("exploitability (% pot)", color="#666666")
            ax.set_title(f"{spot}: exploitability vs {xname}", color="#191919", loc="left")
            ax.grid(True, which="major", color="#e6e6e6", linewidth=0.6)
            for s in ("top", "right"):
                ax.spines[s].set_visible(False)
            ax.legend(frameon=False, fontsize=8)
            fig.tight_layout()
            fig.savefig(os.path.join(out, f"mc15a_{spot}_{fname}.png"))
            plt.close(fig)
    print(f"wrote {out}")


if __name__ == "__main__":
    main()
