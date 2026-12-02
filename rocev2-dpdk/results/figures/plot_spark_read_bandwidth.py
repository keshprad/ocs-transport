"""Render the one-way and full-duplex READ goodput measured on the Sparks."""

import argparse
import csv
from pathlib import Path
from statistics import median

from plot_results import COLUMN, FILLED, INK, PAPER_STYLE, draw_trials, plt, read_report, save, style_axes


def rates(run, case, *, peers):
    path = run / case / "results.json"
    report = read_report(path)
    expected_bytes = (8 if case == "ring" else 2) * (16 << 30)
    if report["case"] != case or report["operation"] != "read" or not report["trials"]:
        raise ValueError(f"Expected a completed physical READ report in {path}")
    bounds = []
    for trial in report["trials"]:
        low, high = trial["aggregate_payload_gbps_bounds"]
        if not 0 < low <= high or trial["verified_payload_bytes"] != expected_bytes or trial["overlap_lower_bound_ns"] <= 0:
            raise ValueError(f"Invalid or incomplete READ trial in {path}")
        bounds.append((low / peers, high / peers))
    return bounds


def bar(ax, x, bounds, fill, width, digits, *, label=None):
    center = median((low + high) / 2 for low, high in bounds)
    ax.bar(x, center, width=width, linewidth=0.65, label=label, **fill)
    offsets = [0.024 * (index - (len(bounds) - 1) / 2) for index, _ in enumerate(bounds)]
    draw_trials(ax, x, bounds, offsets)
    ax.annotate(f"{center:.{digits}f}", (x, max(high for _, high in bounds)), xytext=(0, 4),
                textcoords="offset points", ha="center", va="bottom")


def one_way(run, output):
    fig, ax = plt.subplots(figsize=(COLUMN, 2.56))
    fig.subplots_adjust(left=0.16, right=0.99, top=0.75, bottom=0.20)
    series = (
        (1500, "roce_dpdk0, MTU 1500, 4 KiB pages", {**FILLED, "hatch": "////"}),
        (4200, "roce_dpdk0, MTU 4200, 2 MiB pages", FILLED),
    )
    for x, case in enumerate(("same", "split")):
        for offset, (mtu, label, fill) in zip((-0.17, 0.17), series, strict=True):
            bar(ax, x + offset, rates(run, f"{case}-{mtu}", peers=1), fill,
                0.29, 1, label=label if x == 0 else None)
    style_axes(ax, "y")
    ax.set(xlim=(-0.54, 1.54), ylim=(0, 225), yticks=range(0, 201, 50),
           ylabel="Aggregate READ goodput (Gb/s)")
    ax.set_xticks([0, 1], ("One 100G port\nOne peer", "Two 100G ports\nTwo peers"))
    fig.legend(loc="upper center", bbox_to_anchor=(0.54, 0.985), frameon=False,
               labelspacing=0.14, handlelength=1.6)
    save(fig, "spark-one-way-read-goodput", output, provenance="Aggregate verified payload leaving Spark-04.")


def ring(run, output):
    fig, ax = plt.subplots(figsize=(COLUMN, 2.56))
    fig.subplots_adjust(left=0.16, right=0.99, top=0.86, bottom=0.24)
    bar(ax, 0, rates(run, "ring", peers=4), {"facecolor": "#378c7e", "edgecolor": INK}, 0.55, 1)
    style_axes(ax, "y")
    ax.set_title("Four-Spark full-duplex READ ring")
    ax.set(xlim=(-0.64, 0.64), ylim=(0, 215), yticks=range(0, 201, 50),
           ylabel="Mean goodput per Spark (Gb/s)")
    ax.set_xticks([0], ["roce_dpdk0 + inline\nDPDK · MTU 4200"])
    save(fig, "spark-full-duplex-read-goodput", output,
         provenance="Verified payload across eight directions over the whole trial, divided by four Sparks.")


def memif_preview(path, output):
    with path.open(newline="") as stream:
        rows = [row for row in csv.DictReader(stream) if row["operation"] == "read"]
    profiles = (("one-peer", "One peer"), ("two-peers", "Two peers"))
    fig, ax = plt.subplots(figsize=(COLUMN, 2.56))
    fig.subplots_adjust(left=0.17, right=0.99, top=0.86, bottom=0.17)
    for x, (key, _) in enumerate(profiles):
        bounds = [(float(row["gbps"]), float(row["gbps"])) for row in rows if row["layout"] == key]
        bar(ax, x, bounds, FILLED, 0.55, 1)
    style_axes(ax, "y")
    ax.set_title("One-way READ · local memif")
    ax.set(ylabel="Aggregate goodput (Gb/s)", xlim=(-0.55, 1.55), ylim=(0, 83))
    ax.set_xticks([0, 1], [label for _, label in profiles])
    save(fig, "memif-one-way-read-goodput", output, provenance="Local memif copy datapath and 1 MiB READs.")

    fig, ax = plt.subplots(figsize=(COLUMN, 2.56))
    fig.subplots_adjust(left=0.17, right=0.99, top=0.86, bottom=0.22)
    bounds = [(float(row["gbps"]) / 4, float(row["gbps"]) / 4)
              for row in rows if row["layout"] == "four-peer-ring"]
    bar(ax, 0, bounds, FILLED, 0.55, 1)
    style_axes(ax, "y")
    ax.set_title("Full-duplex READ · local memif")
    ax.set(ylabel="Mean goodput per peer (Gb/s)", xlim=(-0.64, 0.64), ylim=(0, 50))
    ax.set_xticks([0], ["DPDK memif copy\nEight concurrent flows"])
    save(fig, "memif-full-duplex-read-goodput", output,
         provenance="Eight directed memif flows on one host, with aggregate payload goodput divided by four logical peers.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--chart", choices=("one-way", "ring", "both"), default="both")
    parser.add_argument("--memif", action="store_true", help="read the CSV from the local memif benchmark")
    args = parser.parse_args()
    with plt.rc_context(PAPER_STYLE):
        if args.memif:
            memif_preview(args.run, args.output)
        else:
            if args.chart in ("one-way", "both"):
                one_way(args.run, args.output)
            if args.chart in ("ring", "both"):
                ring(args.run, args.output)
