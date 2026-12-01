#!/usr/bin/env python3
"""Plot algorithm and bus bandwidth from verified NCCL allreduce runs."""

import argparse
from collections import defaultdict
import csv
import json
from math import isfinite
from pathlib import Path
from statistics import median

from nccl_ring import DATATYPE, OPERATION, PLACEMENTS


def read_trials(directory, placement):
    config = json.loads((directory / "config.json").read_text())
    if (config.get("datatype"), config.get("operation")) != (DATATYPE, OPERATION):
        raise ValueError(f"{directory} needs an FP32 SUM run.")
    sizes = tuple(sorted(config["sizes"]))
    rank_hosts = tuple(config["rank_hosts"])
    if len(rank_hosts) < 2 or not sizes or config["repetitions"] < 1:
        raise ValueError(f"{directory} has an invalid run configuration.")
    expected = {(size, repetition) for size in sizes
                for repetition in range(1, config["repetitions"] + 1)}
    groups = defaultdict(list)
    seen = set()
    with (directory / "trials.csv").open(newline="") as file:
        for row in csv.DictReader(file):
            if row["placement"] != placement:
                continue
            size, repetition = int(row["size_bytes"]), int(row["repetition"])
            time_us, algo, bus = (float(row[key]) for key in ("time_us", "algo_gbps", "bus_gbps"))
            key = (size, repetition)
            if (key in seen or key not in expected or time_us <= 0 or algo < 0 or bus < 0
                    or not all(isfinite(value) for value in (time_us, algo, bus))):
                raise ValueError(f"{directory} has an invalid or duplicate trial {key}.")
            seen.add(key)
            algo_gbps = size * 8 / (1000 * time_us)
            bus_gbps = algo_gbps * 2 * (len(rank_hosts) - 1) / len(rank_hosts)
            groups[size].append((algo_gbps, bus_gbps))
    if seen != expected:
        raise ValueError(f"{directory} is missing {placement} trials.")
    return (rank_hosts, sizes, config["warmup"], config["iterations"]), groups


def size_label(size):
    for suffix, divisor in (("GiB", 2**30), ("MiB", 2**20), ("KiB", 2**10)):
        if size >= divisor and size % divisor == 0:
            return f"{size // divisor} {suffix}"
    return f"{size:,} B"


def plot(series, rank_count, sizes, placement, prefix):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    plt.rcParams.update({"font.family": "DejaVu Sans", "font.size": 10, "pdf.fonttype": 42})
    fig, axes = plt.subplots(1, 2, figsize=(max(9, 2.0 * len(sizes)), 4.6), sharey=True)
    width = 0.74 / len(series)
    for index, (label, groups) in enumerate(series.items()):
        color = f"C{index % 10}"
        centers = [i + width * (index - (len(series) - 1) / 2) for i in range(len(sizes))]
        for column, axis in enumerate(axes):
            values = [[row[column] for row in groups[size]] for size in sizes]
            axis.bar(centers, [median(group) for group in values], width * 0.9,
                     color=color, label=label, zorder=2)
            for center, group in zip(centers, values, strict=True):
                offsets = [width * 0.45 * (i / (len(group) - 1) - 0.5)
                           if len(group) > 1 else 0 for i in range(len(group))]
                axis.scatter([center + offset for offset in offsets], group, color="white",
                             edgecolor=color, linewidth=1, s=18, zorder=3)

    for axis, title in zip(axes, ("Algorithm bandwidth", "Bus bandwidth"), strict=True):
        axis.set(title=title, xlabel="Buffer size per rank", ylim=(0, None))
        axis.set_xticks(range(len(sizes)), [size_label(size) for size in sizes])
        axis.spines[["top", "right"]].set_visible(False)
        axis.grid(axis="y", alpha=0.18)
        axis.set_axisbelow(True)
    axes[0].set_ylabel("Bandwidth (Gb/s)")
    fig.suptitle(f"NCCL FP32 SUM on {rank_count} ranks · {placement}", fontsize=16, fontweight="bold")
    handles, labels = axes[0].get_legend_handles_labels()
    fig.legend(handles, labels, ncols=len(series), loc="upper center", bbox_to_anchor=(0.5, 0.91))
    fig.text(0.5, 0.045, "Bars show medians. Dots show verified trials.", ha="center", fontsize=9)
    fig.subplots_adjust(left=0.085, right=0.98, bottom=0.2, top=0.73, wspace=0.10)
    for suffix in (".pdf", ".png"):
        fig.savefig(prefix.with_suffix(suffix), dpi=220)
    plt.close(fig)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="Output prefix for the PNG and PDF")
    parser.add_argument("--series", action="append", required=True, metavar="LABEL=MEASUREMENTS")
    parser.add_argument("--placement", choices=PLACEMENTS, default=PLACEMENTS[0])
    args = parser.parse_args()
    try:
        series = {}
        workload = None
        for spec in args.series:
            label, _, directory = spec.partition("=")
            if not label or not directory or label in series:
                raise ValueError("Give each series a unique LABEL=MEASUREMENTS.")
            settings, series[label] = read_trials(Path(directory), args.placement)
            if workload is not None and settings != workload:
                raise ValueError("Compare runs with the same rank order, sizes, warm-up and iterations.")
            workload = settings
        rank_hosts, sizes, *_ = workload
        args.output.parent.mkdir(parents=True, exist_ok=True)
        plot(series, len(rank_hosts), sizes, args.placement, args.output)
    except (OSError, ValueError, ImportError, KeyError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
