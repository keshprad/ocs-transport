"""Render paper-sized vector figures and PNG previews from the archived trials."""

import argparse
import csv
import json
from collections import defaultdict
from decimal import Decimal
from pathlib import Path
from statistics import median
from tarfile import open as open_tar

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.lines import Line2D
from matplotlib.patches import Patch


FIGURES = Path(__file__).resolve().parent
RESULTS = FIGURES.parent
RING = RESULTS / "ring/2026-11-25"
PORTS = RESULTS / "spark-04-two-qsfp"
COLUMN = 3.4  # inches at final print size
DOUBLE_COLUMN = 7.0
INK = "#252525"
BLUE = "#4f7491"
HATCHED = {"facecolor": "white", "edgecolor": INK, "hatch": "////"}
FILLED = {"facecolor": BLUE, "edgecolor": INK}
MEMFD_FILL = {"facecolor": "#d9a25a", "edgecolor": INK}
HARDWARE_FILL = {"facecolor": "#bcbcbc", "edgecolor": INK}
TRIAL_MARK = {"fmt": "o", "ms": 2.5, "mfc": "white", "mec": INK, "mew": 0.55,
              "ecolor": INK, "elinewidth": 0.55, "capsize": 1.4, "zorder": 4}


PAPER_STYLE = {
    "font.family": "STIXGeneral", "font.size": 8.5, "axes.labelsize": 9,
    "axes.titlesize": 9, "axes.titleweight": "bold", "axes.titlepad": 6,
    "axes.linewidth": 0.6, "text.color": INK, "axes.edgecolor": INK,
    "axes.labelcolor": INK, "xtick.color": INK, "ytick.color": INK,
    "xtick.major.size": 2.5, "ytick.major.size": 2.5, "hatch.linewidth": 0.4,
    "pdf.fonttype": 42, "savefig.facecolor": "white",
}


def read_report(path):
    return json.loads(path.read_text())


def ring_points(report):
    bounds = [t["aggregate_payload_gbps_bounds"] for t in report["trials"]]
    center = (median(b[0] for b in bounds) + median(b[1] for b in bounds)) / 2
    return center, bounds


def hardware_totals(path):
    totals = defaultdict(Decimal)
    with path.open(newline="") as stream:
        for row in csv.DictReader(stream):
            if row["mode"] == "both":
                totals[row["repeat"]] += Decimal(row["gbps"])
    return [float(total) for total in totals.values()]


def style_axes(ax, grid_axis):
    ax.set_axisbelow(True)
    ax.grid(axis=grid_axis, color="#dedede", linewidth=0.45)
    ax.spines[["top", "right"]].set_visible(False)


def draw_trials(ax, x, bounds, offsets):
    for dx, (low, high) in zip(offsets, bounds, strict=True):
        ax.errorbar(x + dx, (low + high) / 2, yerr=(high - low) / 2 if high > low else None,
                    **TRIAL_MARK)


def save(fig, name, directory=FIGURES, *, provenance=None):
    directory.mkdir(parents=True, exist_ok=True)
    pdf_metadata = {"CreationDate": None, "ModDate": None}
    png_metadata = {}
    if provenance:
        pdf_metadata["Subject"] = provenance
        png_metadata["Description"] = provenance
    fig.savefig(directory / f"{name}.pdf", metadata=pdf_metadata)
    fig.savefig(directory / f"{name}.png", dpi=600, metadata=png_metadata)
    plt.close(fig)


def sender_ports(software_run=None, output=FIGURES):
    fig, ax = plt.subplots(figsize=(COLUMN, 2.58))
    software = software_run is not None
    fig.subplots_adjust(left=0.16, right=0.99, bottom=0.17, top=0.72 if software else 0.75)
    one_peer = RESULTS / "spark-04-to-02"
    groups = [
        (read_report(PORTS / "same-cable-mtu1500.json")["aggregate"],
         read_report(one_peer / "same-cable-jumbo/results.json"),
         read_report(one_peer / "hardware-mtu1500.json")["results"]["aggregate-multi"]),
        (read_report(PORTS / "mtu1500.json"),
         read_report(PORTS / "mtu4200-hugepages.json"),
         read_report(PORTS / "hardware/mtu1500.json")["results"]["1500"]),
    ]
    transport, color = "DPDK memfd", MEMFD_FILL
    hardware_label = "Hardware RoCEv2, MTU 1500"
    if software:
        report = read_report(software_run)
        if report["device"] != "roce_dpdk0":
            raise ValueError("one-way reports must use roce_dpdk0")
        cases = report["cases"]
        hardware = read_report(RESULTS / "spark-04-one-way-hardware/2026-11-30/results.json")
        if hardware["transport"] != "hardware RoCEv2" or hardware["ethernet_mtu"] != 4200:
            raise ValueError("expected the one-way hardware RoCEv2 report at MTU 4200")
        groups = [
            (cases[f"{topology}-1500"], cases[f"{topology}-4200"], archive[2],
             hardware["cases"][topology])
            for topology, archive in zip(("same", "split"), groups, strict=True)
        ]
        transport, color = "roce_dpdk0", FILLED
        hardware_label += " (default)"
    series = (
        (f"{transport}, MTU 1500, 4 KiB pages", {**color, "hatch": "////"}),
        (f"{transport}, MTU 4200, 2 MiB pages", color),
        (hardware_label, HARDWARE_FILL),
    )
    if software:
        series += (("Hardware RoCEv2, MTU 4200", {"facecolor": "#818181", "edgecolor": INK}),)
        offsets, width, trial_offsets = (-0.338, -0.113, 0.113, 0.338), 0.18, (-0.042, 0, 0.042)
    else:
        offsets, width, trial_offsets = (-0.30, 0, 0.30), 0.24, (-0.06, 0, 0.06)
    for group, reports in enumerate(groups):
        for offset, report, (_, fill) in zip(offsets, reports, series, strict=True):
            x = group + offset
            rates = [trial["payload_gbps"] for trial in report["trials"]]
            center = median(rates)
            ax.bar(x, center, width=width, linewidth=0.65, **fill)
            draw_trials(ax, x, [(r, r) for r in rates], trial_offsets)
            ax.annotate(f"{center:.2f}", (x, max(rates)), xytext=(0, 4),
                        fontsize=7.8 if software else None,
                        textcoords="offset points", ha="center", va="bottom")
    style_axes(ax, "y")
    ax.set(xlim=(-0.54, 1.54), ylim=(0, 225), yticks=range(0, 201, 50),
           ylabel="Aggregate goodput (Gb/s)")
    ax.set_xticks([0, 1], ["One 100G port\nOne peer", "Two 100G ports\nTwo peers"])
    fig.legend(handles=[Patch(**fill, label=label) for label, fill in series],
               loc="upper center", bbox_to_anchor=(0.53, 0.99), ncols=1, frameon=False,
               borderaxespad=0, labelspacing=0.14, handlelength=1.6)
    name = "one-way-ports-roce-dpdk0" if software_run is not None else "one-way-ports"
    save(fig, name, output)


def pcie_placement(output=FIGURES):
    links = ["spark-04-to-spark-02", "spark-02-to-spark-01", "spark-01-to-spark-04"]
    nov27 = RESULTS / "ring/2026-11-27"
    modes = [
        ("Scatter/gather TX", [RING / "one-way-sg-shared/results.json", RING / "one-way-sg-split/results.json"]),
        ("Copy TX", [nov27 / "one-way-copy-tx-app-rx-shared/results.json",
                     nov27 / "one-way-copy-tx-app-rx-split/results.json"]),
    ]
    markers = [{"marker": "o", "mfc": "white", "mec": INK},
               {"marker": "D", "mfc": BLUE, "mec": INK}]
    fig, panels = plt.subplots(2, 2, figsize=(DOUBLE_COLUMN, 3.80), sharey="col",
                               gridspec_kw={"width_ratios": [1, 1.38]})
    fig.subplots_adjust(left=0.083, right=0.98, bottom=0.12, top=0.875, wspace=0.41, hspace=0.53)

    for row, (mode, reports) in enumerate(modes):
        agg, edges = panels[row]
        aggregate_label, link_label = [("a", "b"), ("c", "d")][row]
        agg.set_title(f"({aggregate_label}) {mode} · Ring aggregate", loc="left")
        edges.set_title(f"({link_label}) {mode} · Directed links", loc="left")
        centers = []
        per_link = []
        positions = [(0, -0.14, -4), (1, 0.13, 4)]
        for path, (x, y_offset, label_offset), marker in zip(reports, positions, markers, strict=True):
            report = read_report(path)
            center, bounds = ring_points(report)
            centers.append(center)
            draw_trials(agg, x, bounds, (-0.12, -0.06, 0.10))
            agg.plot(x, center, ms=4.8, mew=0.8, zorder=5, **marker)
            agg.annotate(f"{center:.1f}", (x, max(b[1] for b in bounds)), xytext=(0, 5),
                         textcoords="offset points", ha="center")
            rates = [median(float(t["links"][link]["tx"]["payload_gbps"]) for t in report["trials"])
                     for link in links]
            per_link.append(rates)
            for y, rate in enumerate(rates):
                y_pos = y + y_offset
                edges.plot(rate, y_pos, ms=4.8, mew=0.8, zorder=4, **marker)
                edges.annotate(f"{rate:.1f}", (rate, y_pos), xytext=(label_offset, 0),
                               textcoords="offset points", va="center", ha="right" if label_offset < 0 else "left")
        agg.plot([0, 1], centers, color="#888888", lw=0.8, zorder=1)
        for y, (shared, split) in enumerate(zip(*per_link, strict=True)):
            edges.plot([shared, split], [y - 0.14, y + 0.13], color="#888888", lw=0.8, zorder=1)
        agg.set(xlim=(-0.32, 1.32), ylim=(264, 304), yticks=[270, 280, 290, 300],
                ylabel="Goodput (Gb/s)")
        agg.set_xticks([0, 1], ["Shared PCIe", "Split PCIe"])
        edges.set(xlim=(88, 100.4), ylim=(2.49, -0.49), xticks=[90, 92, 94, 96, 98, 100])
        edges.set_yticks(range(len(links)), ["04 → 02", "02 → 01", "01 → 04"])
        style_axes(agg, "y")
        style_axes(edges, "x")
    panels[1, 1].set_xlabel("Sender goodput (Gb/s)")
    fig.legend(handles=[Line2D([], [], linestyle="none", ms=4.8, label=label, **marker)
                        for label, marker in zip(("Shared PCIe", "Split PCIe"), markers, strict=True)],
               loc="upper center", bbox_to_anchor=(0.51, 0.994), borderaxespad=0,
               frameon=False, ncols=2, columnspacing=1.35, handlelength=1.0)
    save(fig, "one-way-ring-pcie", output)


def four_spark_dpdk_samples():
    memfd = RESULTS / "ring/2026-11-28/full-duplex-four-spark-sg"
    verbs = RESULTS / "ring/2026-11-29/full-duplex-four-spark-verbs-sg"
    memfd_trials = read_report(memfd / "throughput.json")["trials"]
    verbs_trials = read_report(verbs / "results.json")["trials"]
    with open_tar(verbs / "endpoints.tar.gz") as archive:
        verbs_active = []
        for trial in verbs_trials:
            with archive.extractfile(f"./{trial['attempt']}-shared.json") as stream:
                verbs_active.append(json.load(stream)["ring_gbps"])

    return memfd_trials, verbs_trials, verbs_active


def four_spark_duplex(ax):
    memfd_trials, verbs_trials, verbs_active = four_spark_dpdk_samples()

    configs = (
        ("roce_dpdk0", -0.16, FILLED, [t["aggregate_payload_gbps_bounds"] for t in verbs_trials], verbs_active),
        ("memfd", 0.16, MEMFD_FILL, [t["whole_bounds"] for t in memfd_trials], [t["active_gbps"] for t in memfd_trials]),
    )
    for label, dx, fill, whole, active in configs:
        for group, bounds in enumerate((whole, [(rate, rate) for rate in active])):
            x = group + dx
            center = median((low + high) / 2 for low, high in bounds)
            ax.bar(x, center, width=0.27, linewidth=0.65, label=label if group == 0 else None, **fill)
            draw_trials(ax, x, bounds, (-0.07, 0, 0.07))
            ax.annotate(f"{center:.1f}", (x, max(high for _, high in bounds)),
                        xytext=(0, 4), textcoords="offset points", ha="center", va="bottom")
    ax.set(xlim=(-0.49, 1.49), ylim=(0, 800), yticks=range(0, 801, 200))
    ax.set_xticks([0, 1], ["Whole batch", "All senders active"])
    ax.legend(loc="upper center", bbox_to_anchor=(0.50, -0.18), ncols=2, frameon=False,
              borderaxespad=0, columnspacing=1.1, handlelength=1.4)


def four_spark_active_goodput(ax, hardware_report, inline_rates=None):
    memfd_trials, _, verbs_active = four_spark_dpdk_samples()
    cases = hardware_report["cases"]
    hardware_rates = [[trial["payload_gbps"] for trial in cases[mtu]["trials"]] for mtu in ("1500", "4200")]
    configs = (
        ("roce_dpdk0", FILLED, verbs_active),
        ("memfd", MEMFD_FILL, [t["active_gbps"] for t in memfd_trials]),
        ("MTU 1500", HARDWARE_FILL, hardware_rates[0]),
        ("MTU 4200", {**HARDWARE_FILL, "hatch": "xx"}, hardware_rates[1]),
    )
    dpdk_count = 2
    group_y = -0.16
    if inline_rates is not None:
        inline = ("roce_dpdk0\n+ inline", {"facecolor": "#378c7e", "edgecolor": INK}, inline_rates)
        configs = (configs[0], inline, *configs[1:])
        dpdk_count += 1
        group_y = -0.21
        ax.tick_params(axis="x", labelsize=7.2)

    for x, (_label, fill, ring_rates) in enumerate(configs):
        rates = [rate / 4 for rate in ring_rates]
        if len(rates) != 3:
            raise ValueError("each four-Spark bar requires three completed trials")
        center = median(rates)
        ax.bar(x, center, width=0.55, linewidth=0.65, **fill)
        draw_trials(ax, x, [(rate, rate) for rate in rates], (-0.12, 0, 0.12))
        ax.annotate(f"{center:.1f}", (x, max(rates)), xytext=(0, 4),
                    textcoords="offset points", ha="center", va="bottom")

    top = 204 if inline_rates is not None else 200
    ax.set(xlim=(-0.59, len(configs) - 0.41), ylim=(0, top), yticks=range(0, 201, 50))
    ax.set_xticks(range(len(configs)), [label for label, _, _ in configs])
    groups = ((0, dpdk_count - 1, "DPDK · MTU 4200"),
              (dpdk_count, len(configs) - 1, "Hardware RoCEv2"))
    for left, right, label in groups:
        transform = ax.get_xaxis_transform()
        ax.plot([left - 0.37, right + 0.37], [group_y, group_y], transform=transform,
                color=INK, lw=0.5, clip_on=False)
        ax.text((left + right) / 2, group_y - 0.025, label, transform=transform, ha="center", va="top")


def four_spark_slide(hardware_report, output=FIGURES, *, inline_report=None):
    fig, ax = plt.subplots(figsize=(COLUMN, 2.56))
    margins = {"bottom": 0.30, "top": 0.85} if inline_report else {"bottom": 0.27, "top": 0.90}
    fig.subplots_adjust(left=0.16, right=0.99, **margins)
    fig.text(0.57, 0.97, "Four-Spark full-duplex ring", weight="bold", ha="center", va="top")
    inline_rates = inline_report["inline"]["trial_ring_gbps"] if inline_report is not None else None
    four_spark_active_goodput(ax, hardware_report, inline_rates)
    ax.set_ylabel("Mean goodput per Spark (Gb/s)")
    style_axes(ax, "y")
    runs = [f"MTU {mtu} from {case['source_run_id']}" for mtu, case in hardware_report["cases"].items()
            if "source_run_id" in case]
    provenance = ", ".join(runs)
    name = "full-duplex-four-spark-inline" if inline_report is not None else "full-duplex-four-spark"
    save(fig, name, output, provenance=provenance)


def three_spark_duplex(ax, single_panel=False):
    shared_runs = RESULTS / "ring/2026-11-27"
    copy = ring_points(read_report(shared_runs / "full-duplex-copy-shared/results.json"))
    gather = ring_points(read_report(shared_runs / "full-duplex-sg-shared/results.json"))
    hardware = [hardware_totals(RESULTS / path) for path in (
        "ring/2026-11-24/hardware/rates-after.csv", "ring/2026-11-27/full-duplex-hardware-mtu4200/rates.csv")]
    configs = [copy, gather] + [(median(rates), [(v, v) for v in rates]) for rates in hardware]
    fills = [HATCHED, MEMFD_FILL, HARDWARE_FILL, {**HARDWARE_FILL, "hatch": "xx"}]
    for x, ((center, bounds), fill) in enumerate(zip(configs, fills, strict=True)):
        ax.bar(x, center, width=0.55, linewidth=0.65, **fill)
        draw_trials(ax, x, bounds, (-0.12, 0, 0.12))
        ax.annotate(f"{center:.2f}" if x >= 2 else f"{center:.1f}",
                    (x, max(b[1] for b in bounds)), xytext=(0, 5), textcoords="offset points", ha="center",
                    bbox={"facecolor": "white", "edgecolor": "none", "pad": 0.35})
    if single_panel:
        ax.set(xlim=(-0.59, 3.59), ylim=(0, 650), yticks=range(0, 601, 100),
               ylabel="Aggregate goodput (Gb/s)")
        ax.set_xticks(range(4), ["Copy", "memfd SG", "MTU 1500\n(default)", "MTU 4200"],
                      va="top", linespacing=1)
        grouping = ("DPDK, shared PCIe, MTU 4200\n2 MiB packet-pool pages", -0.235, -0.28)
    else:
        ax.set(xlim=(-0.59, 3.59), ylim=(0, 800))
        ax.set_xticks(range(4), ["Copy", "memfd SG", "MTU 1500", "MTU 4200"])
        grouping = ("DPDK · MTU 4200", -0.16, -0.185)
    dpdk_label, line_position, label_position = grouping
    for left, right, label in ((0, 1, dpdk_label), (2, 3, "Hardware RoCEv2")):
        transform = ax.get_xaxis_transform()
        ax.plot([left - 0.37, right + 0.37], [line_position, line_position], transform=transform,
                color=INK, lw=0.5, clip_on=False)
        ax.text((left + right) / 2, label_position, label, transform=transform, ha="center", va="top")


def full_duplex(output=FIGURES):
    fig, (four, three) = plt.subplots(1, 2, figsize=(DOUBLE_COLUMN, 2.65), sharey=True)
    fig.subplots_adjust(left=0.085, right=0.986, bottom=0.25, top=0.90, wspace=0.16)
    four_spark_duplex(four)
    three_spark_duplex(three)
    four.set_title("(a) Four Sparks · 4 × 100 Gb/s", loc="left")
    three.set_title("(b) Three Sparks · 3 × 100 Gb/s", loc="left")
    four.set_ylabel("Aggregate goodput (Gb/s)")
    for ax in (four, three):
        style_axes(ax, "y")
    save(fig, "full-duplex-ring", output)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--one-way-verbs", type=Path, help="one-way roce_dpdk0 report")
    mode.add_argument("--slide-charts", action="store_true", help="render the original one-way and three-Spark charts")
    mode.add_argument("--four-spark-ring-slide", type=Path, help="four-Spark hardware perftest report")
    mode.add_argument("--four-spark-ring-inline", type=Path, help="inline-comparison.json from the four-Spark ring runner")
    parser.add_argument("--output", type=Path, default=FIGURES)
    args = parser.parse_args()
    plt.rcParams.update(PAPER_STYLE)
    if args.four_spark_ring_inline:
        hardware = RESULTS / "ring/2026-11-30/full-duplex-four-spark-hardware/comparison.json"
        four_spark_slide(read_report(hardware), args.output, inline_report=read_report(args.four_spark_ring_inline))
        raise SystemExit()
    if args.four_spark_ring_slide:
        four_spark_slide(read_report(args.four_spark_ring_slide), args.output)
        raise SystemExit()
    sender_ports(args.one_way_verbs, args.output)
    if args.slide_charts:
        fig, ax = plt.subplots(figsize=(COLUMN, 2.56))
        fig.subplots_adjust(left=0.16, right=0.99, bottom=0.315, top=0.96)
        three_spark_duplex(ax, single_panel=True)
        style_axes(ax, "y")
        save(fig, "full-duplex-three-spark", args.output)
    elif args.one_way_verbs is None:
        pcie_placement(args.output)
        full_duplex(args.output)
