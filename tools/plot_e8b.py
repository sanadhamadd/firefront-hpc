"""E8b (load balancing) table and figure from the CSV written by parse_logs.py.

Usage:
    python tools/parse_logs.py results/raw > results/tables/all.csv
    python tools/plot_e8b.py results/tables/all.csv results/tables results/figures

Uses the runs from slurm/e8b_rebalance.sbatch (files e8b_rebalance_*.out). Every job runs
blocks, strips and strips with --rebalance K, all with --skip-tiles. A run whose checksum
is not the E1 reference is left out with a warning. One configuration is (nodes, ranks,
decomp, rebalance); for each it reports the median of t_total over the repetitions with
min and max, and the medians of t_compute, t_halo, imbalance and t_rebalance.

Writes:
    e8b_summary.csv        one row per configuration
    e8b_rebalance.png      (a) run time and (b) compute imbalance for the three settings
"""
import argparse
import sys
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import pandas as pd

REFERENCE = "0xb8683c550fa95bd6"
COLOURS = {"blocks": "#2A78C2", "strips": "#9A9A9A", "strips + rebalance": "#CF7A55"}
INK = "#444444"
GRID = "#E3E3E3"
KEYS = ["nodes", "ranks", "decomp", "rebalance"]


def load(csv_path):
    df = pd.read_csv(csv_path, dtype=str)
    df = df[df.file.str.startswith("e8b_rebalance_")].copy()
    if df.empty:
        sys.exit("no E8b runs (e8b_rebalance_*.out) in the CSV")
    bad = df[df.checksum != REFERENCE]
    for _, row in bad.iterrows():
        print(f"warning: {row.file} has checksum {row.checksum}, left out", file=sys.stderr)
    df = df[df.checksum == REFERENCE]
    for col in ["nodes", "ranks", "rebalance", "rebalances", "rows_moved"]:
        df[col] = pd.to_numeric(df[col]).astype(int)
    for col in ["t_total", "t_halo", "t_compute", "imbalance", "t_rebalance", "active_tiles"]:
        df[col] = pd.to_numeric(df[col])
    return df


def setting(row):
    if row.decomp == "blocks":
        return "blocks"
    return "strips + rebalance" if row.rebalance > 0 else "strips"


def summarise(df):
    g = df.groupby(KEYS)
    s = g.t_total.agg(reps="size", t_med="median", t_min="min", t_max="max").reset_index()
    for col in ["t_compute", "t_halo", "imbalance", "t_rebalance", "rebalances", "rows_moved"]:
        s[col] = g[col].median().values
    s["setting"] = [setting(r) for r in s.itertuples()]
    return s.sort_values(["nodes", "ranks", "setting"])


def plot(s, path):
    configs = s[["nodes", "ranks"]].drop_duplicates().sort_values(["nodes", "ranks"])
    names = [f"{r.ranks} ranks\n{r.nodes} node" + ("s" if r.nodes > 1 else "")
             for r in configs.itertuples()]
    order = ["blocks", "strips", "strips + rebalance"]
    width = 0.26
    fig, axes = plt.subplots(1, 2, figsize=(9, 3.4))
    for k, name in enumerate(order):
        rows = [s[(s.nodes == c.nodes) & (s.ranks == c.ranks) & (s.setting == name)]
                for c in configs.itertuples()]
        x = [i + (k - 1) * width for i in range(len(rows))]
        t = [r.t_med.iloc[0] if len(r) else float("nan") for r in rows]
        lo = [r.t_med.iloc[0] - r.t_min.iloc[0] if len(r) else 0 for r in rows]
        hi = [r.t_max.iloc[0] - r.t_med.iloc[0] if len(r) else 0 for r in rows]
        imb = [r.imbalance.iloc[0] if len(r) else float("nan") for r in rows]
        axes[0].bar(x, t, width, yerr=[lo, hi], color=COLOURS[name], label=name,
                    error_kw={"ecolor": INK, "elinewidth": 0.8, "capsize": 2})
        axes[1].bar(x, imb, width, color=COLOURS[name], label=name)
    for ax, title in zip(axes, ["(a) run time, median and min–max [s]",
                                "(b) compute imbalance (slowest / average)"]):
        ax.set_xticks(range(len(names)))
        ax.set_xticklabels(names, fontsize=8)
        ax.set_title(title, fontsize=9, color=INK, loc="left")
        ax.grid(axis="y", color=GRID)
        ax.set_axisbelow(True)
        for side in ["top", "right"]:
            ax.spines[side].set_visible(False)
    axes[1].axhline(1.0, color=INK, linewidth=0.8, linestyle="--")
    axes[0].legend(fontsize=8, frameon=False)
    fig.tight_layout()
    fig.savefig(path, dpi=200)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("csv")
    ap.add_argument("tables", type=Path)
    ap.add_argument("figures", type=Path)
    args = ap.parse_args()
    s = summarise(load(args.csv))
    args.tables.mkdir(parents=True, exist_ok=True)
    args.figures.mkdir(parents=True, exist_ok=True)
    cols = ["nodes", "ranks", "setting", "decomp", "rebalance", "reps", "t_med", "t_min",
            "t_max", "t_compute", "t_halo", "imbalance", "t_rebalance", "rebalances",
            "rows_moved"]
    s[cols].to_csv(args.tables / "e8b_summary.csv", index=False, float_format="%.4f")
    plot(s, args.figures / "e8b_rebalance.png")
    print(s[cols].to_string(index=False))


if __name__ == "__main__":
    main()
