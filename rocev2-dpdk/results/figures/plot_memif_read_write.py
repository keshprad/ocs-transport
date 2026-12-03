"""Plot verified READ and WRITE trials from the local memif runner."""

import argparse
import csv
from pathlib import Path
from statistics import median

from plot_results import DOUBLE_COLUMN, FILLED, MEMFD_FILL, PAPER_STYLE, draw_trials, plt, save, style_axes


def read_trials(path):
    with path.open(newline="") as stream:
        return list(csv.DictReader(stream))


def compare(ax, groups, ylabel):
    operations = (("write", FILLED), ("read", MEMFD_FILL))
    high = 0
    for op, fill in operations:
        offset = -0.19 if op == "write" else 0.19
        for index, (_, trials) in enumerate(groups):
            rates = trials[op]
            x = index + offset
            bars = ax.bar(x, median(rates), width=0.33, linewidth=0.6,
                          label=op.upper() if index == 0 else None, **fill)
            ax.bar_label(bars, label_type="center", fmt="%.2f", color="white" if op == "write" else "black")
            draw_trials(ax, x, [(value, value) for value in rates],
                        [0.018 * (i - (len(rates) - 1) / 2) for i in range(len(rates))])
            high = max(high, *rates)
    style_axes(ax, "y")
    ax.set(ylabel=ylabel, ylim=(0, 1.17 * high), xlim=(-0.5, len(groups) - 0.5))
    ax.set_xticks(range(len(groups)), [label for label, _ in groups])


def goodput(output, rows):
    layouts = (
        ("one-way-goodput", "One-way goodput over local memif",
         (("one-peer", "One peer"), ("two-peers", "Two peers"))),
        ("full-duplex-goodput", "Four-peer full-duplex workload over local memif",
         (("four-peer-ring", "Eight concurrent directed flows"),)),
    )
    for name, title, cases in layouts:
        fig, ax = plt.subplots(figsize=(4.6, 2.75), layout="constrained")
        groups = [(label, {op: [float(r["gbps"]) for r in rows if r["layout"] == layout and r["operation"] == op]
                           for op in ("write", "read")}) for layout, label in cases]
        compare(ax, groups, "Aggregate payload goodput (Gb/s)")
        ax.set_title(title, loc="left")
        ax.legend(frameon=False, ncols=2)
        save(fig, name, output, provenance="Local memif copy datapath, 1 MiB per operation. Points are individual trials.")


def latency(output, rows):
    fig, axes = plt.subplots(1, 2, figsize=(DOUBLE_COLUMN, 2.75), layout="constrained")
    fig.suptitle("64-byte application post-to-completion latency over local memif", fontweight="bold")
    for ax, mode in zip(axes, ("copy", "scatter-gather"), strict=True):
        groups = [(label, {op: [float(r[key]) for r in rows if r["mode"] == mode and r["operation"] == op]
                           for op in ("write", "read")})
                  for key, label in (("median_us", "Median"), ("p95_us", "p95"), ("p99_us", "p99"))]
        compare(ax, groups, "Latency (µs)" if mode == "copy" else None)
        ax.set_title(mode.replace("-", "/").capitalize(), loc="left")
        ax.legend(frameon=False, ncols=2)
    high = max(ax.get_ylim()[1] for ax in axes)
    for ax in axes:
        ax.set_ylim(0, high)
    save(fig, "completion-latency", output,
         provenance="Local memfd application queues. Each trial used 100 warm-ups and 1,000 timed operations.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trials", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    output = args.output or args.trials
    with plt.rc_context(PAPER_STYLE):
        goodput(output, read_trials(args.trials / "bandwidth.csv"))
        latency(output, read_trials(args.trials / "latency.csv"))


if __name__ == "__main__":
    main()
