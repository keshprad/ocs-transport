#!/usr/bin/env python3
"""Plot verified INC benchmark runs as two-column paper figures."""

import argparse
from collections import defaultdict
import csv
import json
from math import ceil
from pathlib import Path
from statistics import median

import matplotlib
matplotlib.use("Agg")
from matplotlib import pyplot as plt
from matplotlib.lines import Line2D

from run_inc_bench import BACKENDS, OPERATIONS

BITS_PER_BYTE = 8
STYLE = {
    "font.family": "DejaVu Sans", "font.size": 8, "axes.labelsize": 8, "axes.titlesize": 9,
    "axes.linewidth": 0.65, "axes.spines.top": False, "axes.spines.right": False,
    "legend.fontsize": 7, "xtick.labelsize": 7, "ytick.labelsize": 7,
    "pdf.fonttype": 42, "svg.fonttype": "none", "savefig.dpi": 300,
}
PATHS = {"nccl": ("NCCL preload", "#0072b2", "o"), "verbs": ("Native verbs", "#a64d00", "s")}
QUANTILES = ((50, "-"), (95, "--"), (99, ":"))
TITLES = {"ld-reduce": "ld-reduce", "broadcast": "Broadcast"}


def percentile(values, percent):
    ordered = sorted(values)
    return ordered[ceil(len(ordered) * percent / 100) - 1]


def summarize(run):
    metadata = json.loads((run / "metadata.json").read_text())
    if metadata["status"] != "complete":
        raise ValueError("The benchmark run is incomplete")
    slowest = defaultdict(dict)
    with (run / "timings.csv").open(newline="") as file:
        for row in csv.DictReader(file):
            phase = row["phase"]
            if phase == "warmup":
                continue
            backend, operation = row["backend"], row["operation"]
            root, size, trial, sample, rank, calls, ns = (
                int(row[field]) for field in ("root", "bytes", "trial", "sample", "rank", "calls", "ns")
            )
            key = backend, operation, root, size, trial, phase, sample
            expected_calls = 1 if phase == "latency" else metadata["batch"]
            if (phase not in ("latency", "bandwidth") or rank not in (0, 1) or rank in slowest[key]
                    or calls != expected_calls or ns <= 0):
                raise ValueError(f"Invalid sample {key}, rank {rank}")
            slowest[key][rank] = ns

    def maximum(key):
        ranks = slowest.pop(key, {})
        if set(ranks) != {0, 1}:
            raise ValueError(f"Incomplete sample {key}")
        return max(ranks.values())

    summary = []
    for backend in BACKENDS:
        for operation in OPERATIONS:
            for root in (0, 1):
                for size in metadata["sizes"]:
                    latencies, rates = [], []
                    for trial in range(1, metadata["trials"] + 1):
                        prefix = backend, operation, root, size, trial
                        for sample in range(metadata["samples"]):
                            latencies.append(maximum((*prefix, "latency", sample)) / 1000)
                        rates.append(size * metadata["batch"] / maximum((*prefix, "bandwidth", 0)))
                    summary.append({
                        "backend": backend, "operation": operation, "root": root, "bytes": size,
                        "latency_samples": len(latencies), "bandwidth_trials": len(rates),
                        "latency_p50_us": median(latencies),
                        "latency_p95_us": percentile(latencies, 95), "latency_p99_us": percentile(latencies, 99),
                        "bandwidth_median_gbs": median(rates),
                        "bandwidth_min_gbs": min(rates), "bandwidth_max_gbs": max(rates),
                    })
    if slowest:
        raise ValueError("The run contains unexpected timing records")
    return metadata, summary


def size_label(size):
    if size % (1 << 20) == 0:
        return f"{size // (1 << 20)} MiB"
    if size % 1024 == 0:
        return f"{size // 1024} KiB"
    return f"{size} B"


def figure(metadata, data, metric, output):
    fig, axes = plt.subplots(2, 2, figsize=(7.1, 4.1), sharex=True, sharey=True)
    fig.subplots_adjust(left=0.105, right=0.985, bottom=0.14, top=0.82, hspace=0.22, wspace=0.12)
    fig.supxlabel("Tensor size", y=0.025, fontsize=8)
    fig.supylabel("Completion latency (µs)" if metric == "latency" else "Algorithm bandwidth (Gbps)",
                  x=0.015, fontsize=8)
    sizes = metadata["sizes"]
    window = metadata["window_bytes"]
    if metric == "bandwidth":
        axes[0, 0].set_ylim(0, 1.06 * BITS_PER_BYTE * max(entry["bandwidth_max_gbs"] for entry in data))
    ticks = [size for size in (4, 64, 1024, 16384, window, 64 << 20) if sizes[0] <= size <= sizes[-1]]
    if len(ticks) < 2:
        ticks = sorted({sizes[0], sizes[-1]})

    for root, row in enumerate(axes):
        for operation, ax in zip(OPERATIONS, row):
            ax.set_xscale("log", base=2)
            ax.set_xticks(ticks, [size_label(s) for s in ticks])
            if metric == "latency":
                ax.set_yscale("log")
            ax.tick_params(length=2.5, width=0.65)
            ax.grid(axis="y", linewidth=0.45, alpha=0.35)
            ax.set_axisbelow(True)
            if root == 0:
                ax.set_title(TITLES[operation], pad=4)
            ax.text(0.03, 0.92, f"Root {root}", transform=ax.transAxes, va="top", fontsize=7)
            if sizes[0] <= window <= sizes[-1]:
                ax.axvline(window, color="0.6", lw=0.65, dashes=(2, 3), zorder=0)

            for backend, (_, color, marker) in PATHS.items():
                series = [entry for entry in data if (entry["backend"], entry["operation"], entry["root"])
                          == (backend, operation, root)]
                if metric == "latency":
                    for q, style in reversed(QUANTILES):
                        ax.plot(sizes, [s[f"latency_p{q}_us"] for s in series], color=color, linestyle=style,
                                linewidth=1.05 if q == 50 else 0.85, marker=marker if q == 50 else None,
                                markersize=2.8)
                else:
                    ax.fill_between(sizes, [BITS_PER_BYTE * s["bandwidth_min_gbs"] for s in series],
                                    [BITS_PER_BYTE * s["bandwidth_max_gbs"] for s in series],
                                    color=color, alpha=0.17, linewidth=0)
                    ax.plot(sizes, [BITS_PER_BYTE * s["bandwidth_median_gbs"] for s in series],
                            color=color, linewidth=1.1, marker=marker, markersize=2.8)

    paths = [Line2D([], [], label=label, color=color, marker=marker, markersize=3)
             for label, color, marker in PATHS.values()]
    keys = [Line2D([], [], label=f"p{q}", color="0.2", linestyle=style) for q, style in QUANTILES]
    if sizes[0] <= window <= sizes[-1]:
        paths.append(Line2D([], [], label=f"{size_label(window)} window", color="0.6", dashes=(2, 3)))
    legend = paths + (keys if metric == "latency" else [])
    fig.legend(handles=legend, loc="upper center", bbox_to_anchor=(0.5, 0.98), ncols=len(legend),
               frameon=False, handlelength=1.9, columnspacing=1.1)
    if metric == "bandwidth":
        fig.text(0.5, 0.88, "Shading shows the minimum and maximum across trials", ha="center", fontsize=7)
    for extension in ("pdf", "svg", "png"):
        fig.savefig(output / f"{metric}.{extension}")
    plt.close(fig)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path, help="Completed run directory from run_inc_bench.py")
    parser.add_argument("--output", type=Path, help="Figure directory, defaults to RUN/figures")
    args = parser.parse_args()
    metadata, summary = summarize(args.run)
    output = args.output or args.run / "figures"
    output.mkdir(parents=True, exist_ok=True)
    with (output / "summary.csv").open("w", newline="") as file:
        writer = csv.DictWriter(file, fieldnames=summary[0])
        writer.writeheader()
        writer.writerows(summary)
    with plt.rc_context(STYLE):
        for metric in ("latency", "bandwidth"):
            figure(metadata, summary, metric, output)


if __name__ == "__main__":
    main()
