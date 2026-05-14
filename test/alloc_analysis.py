"""
alloc_analysis.py — Parse alloc_bench debugfs output and produce charts

Reads CSV from /sys/kernel/debug/alloc_bench/results (or a saved file)
and produces:
  - Latency vs allocation size line charts per allocator
  - Heatmap of avg allocation latency (allocator × size)
  - Bar chart comparing allocators at a specific size

Usage:
    sudo python3 test/alloc_analysis.py                     # read live debugfs
    sudo python3 test/alloc_analysis.py --file results.csv  # from saved file
    sudo python3 test/alloc_analysis.py --no-plot           # print table only

Author: Dev Aryan <devaryan7766@gmail.com>
SPDX-License-Identifier: GPL-2.0-only
"""

import argparse
import csv
import io
import os
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

DEBUGFS_CSV = "/sys/kernel/debug/alloc_bench/results"
DEBUGFS_SUMMARY = "/sys/kernel/debug/allb_bench/summary"


def load_from_debugfs() -> str:
    if not Path(DEBUGFS_CSV).exists():
        raise FileNotFoundError(
            f"{DEBUGFS_CSV} not found.\n"
            "Load the module: sudo insmod alloc_bench.ko\n"
            "Mount debugfs:   sudo mount -t debugfs none /sys/kernel/debug"
        )
    return Path(DEBUGFS_CSV).read_text()


def parse_csv(text: str) -> list[dict]:
    rows = []
    reader = csv.DictReader(io.StringIO(text))
    for row in reader:
        rows.append({
            "allocator":    row["allocator"],
            "size":         int(row["size_bytes"]),
            "alloc_avg_ns": int(row["alloc_avg_ns"]),
            "alloc_min_ns": int(row["alloc_min_ns"]),
            "alloc_max_ns": int(row["alloc_max_ns"]),
            "free_avg_ns":  int(row["free_avg_ns"]),
            "free_min_ns":  int(row["free_min_ns"]),
            "free_max_ns":  int(row["free_max_ns"]),
            "failures":     int(row["failures"]),
        })
    return rows


def print_table(rows: list[dict]):
    print(f"\n{'Allocator':<14} {'Size':>10} {'AllocAvg ns':>12} {'AllocMin':>10} "
          f"{'AllocMax':>10} {'FreeAvg ns':>11} {'Failures':>9}")
    print("─" * 82)
    prev = None
    for r in rows:
        if r["allocator"] != prev:
            if prev is not None:
                print()
            prev = r["allocator"]
        print(f"{r['allocator']:<14} {r['size']:>10,} {r['alloc_avg_ns']:>12,} "
              f"{r['alloc_min_ns']:>10,} {r['alloc_max_ns']:>10,} "
              f"{r['free_avg_ns']:>11,} {r['failures']:>9}")


def make_plots(rows: list[dict], save_dir: str = "."):
    try:
        import matplotlib.pyplot as plt
        import matplotlib.colors as mcolors
        import numpy as np
    except ImportError:
        print("matplotlib / numpy not found. pip install matplotlib numpy")
        return

    allocators = list(dict.fromkeys(r["allocator"] for r in rows))
    sizes_all  = sorted(set(r["size"] for r in rows))
    colors     = ["#e06c75", "#61afef", "#98c379", "#c678dd"]

    by_alloc = defaultdict(list)
    for r in rows:
        by_alloc[r["allocator"]].append(r)

    fig1, axes = plt.subplots(1, 2, figsize=(14, 5))
    fig1.suptitle("Kernel Allocator Latency vs Allocation Size", fontsize=13)

    for ax, metric, label in [
        (axes[0], "alloc_avg_ns", "Allocation latency (ns)"),
        (axes[1], "free_avg_ns",  "Free latency (ns)"),
    ]:
        for alloc, color in zip(allocators, colors):
            data = sorted(by_alloc[alloc], key=lambda r: r["size"])
            xs = [r["size"] for r in data]
            ys = [r[metric] for r in data]
            ax.plot(xs, ys, marker="o", label=alloc, color=color, linewidth=1.8, markersize=4)

        ax.set_xscale("log", base=2)
        ax.set_xlabel("Allocation size (bytes)", fontsize=10)
        ax.set_ylabel(label, fontsize=10)
        ax.legend(fontsize=9)
        ax.grid(True, alpha=0.3)
        ax.set_xticks(sizes_all[::2])
        ax.set_xticklabels([f"{s//1024}K" if s >= 1024 else str(s) for s in sizes_all[::2]],
                           rotation=45, fontsize=8)

    plt.tight_layout()
    path1 = f"{save_dir}/latency_vs_size.png"
    fig1.savefig(path1, dpi=150, bbox_inches="tight")
    print(f"Saved: {path1}")

    common_sizes = sorted(set.intersection(*[set(r["size"] for r in by_alloc[a])
                                              for a in allocators]))

    matrix = np.zeros((len(allocators), len(common_sizes)))
    for i, alloc in enumerate(allocators):
        size_map = {r["size"]: r["alloc_avg_ns"] for r in by_alloc[alloc]}
        for j, s in enumerate(common_sizes):
            matrix[i, j] = size_map.get(s, 0)

    fig2, ax = plt.subplots(figsize=(max(10, len(common_sizes) * 0.6), 4))
    im = ax.imshow(matrix, aspect="auto", cmap="YlOrRd")
    ax.set_xticks(range(len(common_sizes)))
    ax.set_xticklabels(
        [f"{s//1024}K" if s >= 1024 else str(s) for s in common_sizes],
        rotation=45, fontsize=8
    )
    ax.set_yticks(range(len(allocators)))
    ax.set_yticklabels(allocators, fontsize=10)
    ax.set_title("Allocation Latency Heatmap (ns) — allocator × size", fontsize=11)
    plt.colorbar(im, ax=ax, label="avg alloc latency (ns)")

    for i in range(len(allocators)):
        for j in range(len(common_sizes)):
            ax.text(j, i, f"{int(matrix[i,j])}", ha="center", va="center",
                    fontsize=6, color="black" if matrix[i,j] < matrix.max()*0.6 else "white")

    plt.tight_layout()
    path2 = f"{save_dir}/latency_heatmap.png"
    fig2.savefig(path2, dpi=150, bbox_inches="tight")
    print(f"Saved: {path2}")

    target_size = 4096
    alloc_vals = []
    free_vals  = []
    labels     = []
    for alloc in allocators:
        match = [r for r in by_alloc[alloc] if r["size"] == target_size]
        if match:
            alloc_vals.append(match[0]["alloc_avg_ns"])
            free_vals.append(match[0]["free_avg_ns"])
            labels.append(alloc)

    if labels:
        x = np.arange(len(labels))
        w = 0.35
        fig3, ax = plt.subplots(figsize=(8, 5))
        ax.bar(x - w/2, alloc_vals, w, label="alloc", color=colors[:len(labels)])
        ax.bar(x + w/2, free_vals,  w, label="free",  color=[c+"88" for c in colors[:len(labels)]])
        ax.set_xticks(x); ax.set_xticklabels(labels)
        ax.set_ylabel("Latency (ns)"); ax.set_title(f"Allocator Comparison at {target_size} B (4 KB)")
        ax.legend(); ax.grid(axis="y", alpha=0.3)
        plt.tight_layout()
        path3 = f"{save_dir}/comparison_4k.png"
        fig3.savefig(path3, dpi=150, bbox_inches="tight")
        print(f"Saved: {path3}")

    plt.show()


def main():
    parser = argparse.ArgumentParser(description="alloc_bench results analyser")
    parser.add_argument("--file",    help="CSV file (default: read from debugfs)")
    parser.add_argument("--no-plot", action="store_true", help="Skip plotting")
    parser.add_argument("--save",    default=".", help="Directory to save plots")
    args = parser.parse_args()

    if os.geteuid() != 0 and not args.file:
        print("Note: reading debugfs may require root. Use --file to load saved CSV.")

    try:
        if args.file:
            text = Path(args.file).read_text()
        else:
            text = load_from_debugfs()
    except FileNotFoundError as e:
        print(f"Error: {e}"); sys.exit(1)

    rows = parse_csv(text)
    if not rows:
        print("No data found."); sys.exit(1)

    print(f"Loaded {len(rows)} benchmark results.")
    print_table(rows)

    out_csv = Path(args.save) / "alloc_bench_results.csv"
    out_csv.write_text(text)
    print(f"\nCSV saved to: {out_csv}")

    if not args.no_plot:
        make_plots(rows, save_dir=args.save)


if __name__ == "__main__":
    main()
