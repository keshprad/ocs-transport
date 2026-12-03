"""Render the one-way and full-duplex READ goodput measured on the Sparks."""

import argparse
import csv
from pathlib import Path
from statistics import median

from plot_results import (
    COLUMN, FILLED, HARDWARE_FILL, INK, MEMFD_FILL, PAPER_STYLE, draw_trials, plt, read_report, save, style_axes,
)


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


def bar(ax, x, bounds, fill, width, digits, *, label=None, label_size=None, trial_step=0.024):
    center = median((low + high) / 2 for low, high in bounds)
    ax.bar(x, center, width=width, linewidth=0.65, label=label, **fill)
    offsets = [trial_step * (index - (len(bounds) - 1) / 2) for index, _ in enumerate(bounds)]
    draw_trials(ax, x, bounds, offsets)
    ax.annotate(f"{center:.{digits}f}", (x, max(high for _, high in bounds)), xytext=(0, 4),
                textcoords="offset points", ha="center", va="bottom", fontsize=label_size)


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


def control_rates(run, dataset, case, *, transport, mtu, peers=1):
    path = run / dataset / case / "results.json"
    report = read_report(path)
    metadata = ("read", transport, case, mtu)
    if tuple(report.get(key) for key in ("operation", "transport", "case", "ethernet_mtu")) != metadata:
        raise ValueError(f"Expected {metadata} results in {path}")
    trials = report["trials"]
    if len(trials) != 3:
        raise ValueError(f"Expected three completed trials in {path}")
    limit = 100 if case == "same" else 200 if case == "split" else 800
    result = []
    for trial in trials:
        rate = float(trial["payload_gbps"])
        if not 0 < rate <= limit or trial["sample_overlap_us"] <= 0:
            raise ValueError(f"Invalid or unsynchronized trial in {path}")
        if transport != "hardware" and trial["verified_payload_bytes"] != 32 << 30:
            raise ValueError(f"Incomplete mixed READ payload in {path}")
        result.append((rate / peers, rate / peers))
    return result


def slide_one_way_data(run):
    series = (
        ("roce_dpdk0, MTU 1500, 4 KiB pages", {**FILLED, "hatch": "////"}),
        ("roce_dpdk0, MTU 4200, 2 MiB pages", FILLED),
        ("Hardware RoCEv2, MTU 1500 (default)", HARDWARE_FILL),
        ("Hardware RoCEv2, MTU 4200", {"facecolor": "#818181", "edgecolor": INK}),
        ("roce_dpdk0 → hardware RoCEv2, MTU 4200", {"facecolor": "#8b5fa8", "edgecolor": INK}),
        ("Hardware RoCEv2 → roce_dpdk0, MTU 4200", {"facecolor": "#8b5fa8", "edgecolor": INK, "hatch": "..."}),
    )
    groups = []
    for case in ("same", "split"):
        software = [rates(run, f"{case}-{mtu}", peers=1) for mtu in (1500, 4200)]
        if any(len(trials) != 3 for trials in software):
            raise ValueError("Each one-way DPDK series requires three trials")
        groups.append([
            *software,
            *(control_rates(run, f"hardware-{mtu}", case, transport="hardware", mtu=mtu) for mtu in (1500, 4200)),
            *(control_rates(run, transport, case, transport=transport, mtu=4200)
              for transport in ("dpdk-to-hardware", "hardware-to-dpdk")),
        ])
    return series, groups


def slide_ring_data(run):
    software = (
        ("default", "roce_dpdk0", FILLED),
        ("inline", "roce_dpdk0\n+ inline", {"facecolor": "#378c7e", "edgecolor": INK}),
        ("memfd", "memfd", MEMFD_FILL),
    )
    groups = []
    for profile, label, fill in software:
        path = run / f"ring-{profile}" / "ring/results.json"
        report = read_report(path)
        keys = ("operation", "case", "ring_profile", "ethernet_mtu", "tx_inline")
        if tuple(report.get(key) for key in keys) != (
            "read", "ring", profile, 4200, profile == "inline",
        ) or len(report["trials"]) != 3:
            raise ValueError(f"Expected three MTU 4200 READ trials for {profile} in {path}")
        trials = []
        for trial in report["trials"]:
            rate = float(trial["active_interval"]["ring_gbps"])
            if not 0 < rate <= 800 or trial["verified_payload_bytes"] != 128 << 30 or trial["overlap_lower_bound_ns"] <= 0:
                raise ValueError(f"Invalid active-interval trial in {path}")
            trials.append((rate / 4, rate / 4))
        groups.append((label, fill, trials))
    for mtu, fill in ((1500, HARDWARE_FILL), (4200, {**HARDWARE_FILL, "hatch": "xx"})):
        groups.append((f"MTU {mtu}", fill,
                       control_rates(run, f"hardware-{mtu}", "ring", transport="hardware", mtu=mtu, peers=4)))
    return groups


def draw_slide_one_way(output, series, groups):
    fig, ax = plt.subplots(figsize=(COLUMN, 2.58))
    fig.subplots_adjust(left=0.16, right=0.99, top=0.60, bottom=0.17)
    for group, measurements in enumerate(groups):
        for index, (trials, (label, fill)) in enumerate(zip(measurements, series, strict=True)):
            x = group + 0.14 * (index - 2.5)
            bar(ax, x, trials, fill, 0.12, 1, label=label if group == 0 else None, label_size=5.6)
    style_axes(ax, "y")
    ax.set(xlim=(-0.54, 1.54), ylim=(0, 225), yticks=range(0, 201, 50),
           ylabel="Aggregate READ goodput (Gb/s)")
    ax.set_xticks([0, 1], ("One 100G port\nOne peer", "Two 100G ports\nTwo peers"))
    fig.legend(loc="upper center", bbox_to_anchor=(0.53, 0.99), frameon=False,
               labelspacing=0.14, handlelength=1.6)
    save(fig, "spark-one-way-read-goodput", output, provenance="Aggregate READ payload goodput leaving Spark-04.")


def draw_slide_ring(output, ring_groups):
    fig, ax = plt.subplots(figsize=(COLUMN, 2.56))
    fig.subplots_adjust(left=0.16, right=0.99, bottom=0.33, top=0.85)
    fig.text(0.57, 0.97, "Four-Spark full-duplex READ ring", weight="bold", ha="center", va="top")
    for index, (_, fill, trials) in enumerate(ring_groups):
        bar(ax, index, trials, fill, 0.55, 1, trial_step=0.085)
    style_axes(ax, "y")
    ax.set(xlim=(-0.59, 4.59), ylim=(0, 215), yticks=range(0, 201, 50),
           ylabel="Mean goodput per Spark (Gb/s)")
    ax.set_xticks(range(5), [label for label, _, _ in ring_groups], va="top", linespacing=1)
    ax.tick_params(axis="x", labelsize=7.2)
    for left, right, label in ((0, 2, "DPDK · MTU 4200"), (3, 4, "Hardware RoCEv2")):
        transform = ax.get_xaxis_transform()
        ax.plot([left - 0.37, right + 0.37], [-0.28, -0.28], transform=transform,
                color=INK, lw=0.5, clip_on=False)
        ax.text((left + right) / 2, -0.305, label, transform=transform, ha="center", va="top")
    save(fig, "spark-full-duplex-read-goodput", output,
         provenance="Payload goodput during synchronized traffic on all eight directions, divided by four Sparks.")


def full_slide(run, output, chart):
    # Validate every requested chart before saving any figures.
    one_way_data = slide_one_way_data(run) if chart in ("one-way", "both") else None
    ring_data = slide_ring_data(run) if chart in ("ring", "both") else None
    if one_way_data:
        draw_slide_one_way(output, *one_way_data)
    if ring_data:
        draw_slide_ring(output, ring_data)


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
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--memif", action="store_true", help="read the CSV from the local memif benchmark")
    mode.add_argument("--full-slide", action="store_true", help="require every bandwidth series from slide 130")
    args = parser.parse_args()
    with plt.rc_context(PAPER_STYLE):
        if args.memif:
            memif_preview(args.run, args.output)
        elif args.full_slide:
            full_slide(args.run, args.output, args.chart)
        else:
            if args.chart in ("one-way", "both"):
                one_way(args.run, args.output)
            if args.chart in ("ring", "both"):
                ring(args.run, args.output)
