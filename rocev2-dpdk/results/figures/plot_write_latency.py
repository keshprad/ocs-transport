"""Render the 64-byte Spark-04 → Spark-01 latency chart from archived measurements."""
import argparse
import csv
import json
from math import ceil
from pathlib import Path
import re
from statistics import median

FIGURES = Path(__file__).resolve().parent
RESULTS = FIGURES.parent
MEMFD = RESULTS / "latency/20261128T214452Z-spark04-to-01/sender"
MATCHED_MEMFD = RESULTS / "latency/20261129T044317Z-memfd-spark04-to-01/sender"
VERBS = RESULTS / "latency/20261129T043325Z-roce-dpdk0-spark04-to-01/sender"
VERBS_SG = RESULTS / "latency/20261201T160546Z-roce-dpdk0-sg-spark04-to-01/sender"
VERBS_COPY = RESULTS / "latency/20261201T160518Z-roce-dpdk0-copy-spark04-to-01/sender"
HARDWARE = RESULTS / "latency/20261128T221030Z-native-spark04-to-01"
HISTORICAL = RESULTS.parents[1] / "results/20261110T021852Z-4cacd141-client/results.csv"
KEYS = ("median_us", "p95_us", "p99_us", "max_us")


def native_summary(directory, operation="WRITE"):
    text = (directory / "tx.log").read_text()
    rows = re.findall(rf"^{operation}_LATENCY sequence=(\d+) bytes=(\d+) elapsed_ns=(\d+)$", text, re.M)
    verification = "local" if operation == "READ" else "peer"
    if (len(rows) != 1100 or any(int(seq) != i or size != "64" or int(ns) <= 0
                                 for i, (seq, size, ns) in enumerate(rows, 1)) or
            f"{operation} complete: 70400 bytes, native verbs completion, {verification} verified" not in text.splitlines() or
            f"{operation} verified: 70400 bytes in native registered memory" not in
            (directory / "rx.log").read_text().splitlines()):
        raise ValueError("incomplete or unverified native latency trial")
    ns = sorted(int(t) for _, _, t in rows[100:])
    values = (median(ns), ns[ceil(.95 * len(ns)) - 1], ns[ceil(.99 * len(ns)) - 1], max(ns))
    return dict(zip(KEYS, (v / 1000 for v in values)), warmup=100, samples=len(ns), verified_bytes=70400)


def pingpong_summary():
    with HISTORICAL.open() as stream:
        trials = [r for r in csv.DictReader(stream) if r["mode"] == "write-latency"
                  and r["size_bytes"] == "64" and r["path_index"] == "1" and r["direction"] == "pingpong"]
    if sorted(int(r["repetition"]) for r in trials) != [1, 2, 3]:
        raise ValueError("expected three path-1 hardware trials")
    def rtt(field):
        return [2 * float(t["latency_" + field + "_us"]) for t in trials]
    return [median(rtt("typical")), None, median(rtt("p99")), max(rtt("max"))]


def plot_completion(memfd, hardware, output):
    from plot_results import COLUMN, FILLED, HATCHED, PAPER_STYLE, save, style_axes
    from matplotlib import pyplot as plt
    from matplotlib.ticker import MaxNLocator

    with plt.rc_context(PAPER_STYLE):
        fig, ax = plt.subplots(figsize=(COLUMN, 2.56))
        fig.subplots_adjust(left=0.15, right=0.99, top=0.84, bottom=0.13)
        for summary, offset, label, fill in (
            (memfd, -0.19, "DPDK memfd (TX to ACK)", FILLED),
            (hardware, 0.19, "Hardware RoCEv2 (post to completion)", HATCHED),
        ):
            values = [summary[key] for key in KEYS]
            bars = ax.bar([i + offset for i in range(len(values))], values, width=0.33,
                          label=label, linewidth=0.65, **fill)
            ax.bar_label(bars, fmt="%.2f", padding=2)

        style_axes(ax, "y")
        ax.set(xlim=(-0.55, 3.55), ylabel="64-byte WRITE latency (µs)")
        ax.set_ylim(0, 1.13 * max(memfd["max_us"], hardware["max_us"]))
        ax.yaxis.set_major_locator(MaxNLocator(nbins=7, steps=[1, 2, 5, 10]))
        ax.set_xticks(range(4), ["Median", "p95", "p99", "Maximum"])
        fig.legend(loc="upper center", bbox_to_anchor=(0.54, 0.995), frameon=False,
                   borderaxespad=0, labelspacing=0.15, handlelength=1.6)
        save(fig, "write-completion-latency", output)


def plot_application_tx_modes(output):
    from plot_results import COLUMN, FILLED, HARDWARE_FILL, PAPER_STYLE, save, style_axes
    from matplotlib import pyplot as plt

    series = (
        ("roce_dpdk0\n(scatter/gather)", json.loads((VERBS_SG / "summary.json").read_text())["application"], FILLED),
        ("roce_dpdk0\n(copy)", json.loads((VERBS_COPY / "summary.json").read_text())["application"],
         {**FILLED, "facecolor": "#c2d4e0", "hatch": "////"}),
        ("Hardware\nRoCEv2", native_summary(HARDWARE), HARDWARE_FILL),
    )
    with plt.rc_context(PAPER_STYLE):
        fig, ax = plt.subplots(figsize=(COLUMN, 2.56))
        fig.subplots_adjust(left=0.16, right=0.99, bottom=0.27, top=0.90)
        for offset, (label, summary, fill) in zip((-.28, 0, .28), series):
            heights = [summary[key] for key in KEYS[:3]]
            bars = ax.bar([i + offset for i in range(3)], heights, width=.23, linewidth=.6, label=label, **fill)
            ax.bar_label(bars, fmt="%.2f", padding=2, fontsize=7)
        style_axes(ax, "y")
        ax.set_title("Application post to completion", loc="left")
        ax.set(xlim=(-.5, 2.5), ylim=(0, 23), yticks=range(0, 21, 5), ylabel="64-byte WRITE latency (µs)")
        ax.set_xticks(range(3), ["Median", "p95", "p99"])
        ax.legend(loc="upper center", bbox_to_anchor=(.48, -.19), ncols=3, frameon=False,
                  handlelength=1.15, handletextpad=.4, columnspacing=.95, borderaxespad=0, fontsize=8)
        save(fig, "write-latency-application-tx-modes", output)


def plot_verbs_comparison(output, memfd_application=None):
    from plot_results import DOUBLE_COLUMN, FILLED, HARDWARE_FILL, MEMFD_FILL, PAPER_STYLE, save, style_axes
    from matplotlib import pyplot as plt

    verbs = json.loads((VERBS / "summary.json").read_text())
    memfd = json.loads((MATCHED_MEMFD / "summary.json").read_text())
    hardware = native_summary(HARDWARE)
    with plt.rc_context(PAPER_STYLE):
        fig, (application, datapath) = plt.subplots(1, 2, figsize=(DOUBLE_COLUMN, 2.65), sharey=True)
        fig.subplots_adjust(left=0.085, right=0.985, bottom=0.25, top=0.90, wspace=0.16)
        panels = (
            (application, "(a) Application post to completion", verbs["application"], hardware, "Hardware RoCEv2"),
            (datapath, "(b) DPDK TX to final ACK", verbs, memfd, "memfd (matched)"),
        )
        for ax, title, primary, baseline, baseline_label in panels:
            baseline_fill = HARDWARE_FILL if ax is application else MEMFD_FILL
            series = (
                (primary, -0.19, FILLED, "roce_dpdk0"),
                (baseline, 0.19, baseline_fill, baseline_label),
            )
            include_memfd = ax is application and memfd_application is not None
            if include_memfd:
                series = (
                    (primary, -0.28, FILLED, "roce_dpdk0"),
                    (memfd_application, 0, MEMFD_FILL, "memfd"),
                    (baseline, 0.28, baseline_fill, baseline_label),
                )
            for summary, offset, fill, label in series:
                values = [summary[key] for key in KEYS[:3]]
                bars = ax.bar([i + offset for i in range(len(values))], values, width=0.22 if include_memfd else 0.32,
                              linewidth=0.65, label=label, **fill)
                ax.bar_label(bars, fmt="%.2f", padding=2, fontsize=7 if include_memfd else None)
            style_axes(ax, "y")
            ax.set_title(title, loc="left")
            ax.set(xlim=(-0.52, 2.52), ylim=(0, 22), yticks=range(0, 21, 5))
            ax.set_xticks(range(3), ["Median", "p95", "p99"])
            ax.legend(loc="upper center", bbox_to_anchor=(0.50, -0.18), ncols=len(series), frameon=False,
                      borderaxespad=0, handlelength=1.4, columnspacing=1.1)
        application.set_ylabel("64-byte WRITE latency (µs)")
        save(fig, "write-latency-roce-dpdk0", output)


def plot(native, output):
    import matplotlib
    matplotlib.use("Agg")
    from matplotlib import pyplot as plt
    from matplotlib.ticker import MaxNLocator

    memfd = json.loads((MEMFD / "summary.json").read_text())
    if native:
        return plot_completion(memfd, native_summary(native), output)

    hardware = pingpong_summary()
    subtitle = "Spark-04 → Spark-01   ·   Archived hardware ping-pong comparison"
    hardware_label = "Hardware RoCE · full WRITE ping-pong"
    foot = ("Hardware path 1 at 200 Gb/s, 3 × 10,000 exchanges. Median and p99 are medians across runs.\n"
            "Maximum uses the largest reported value. This perftest build excludes each run’s slowest interval.\n"
            "Memfd used the 100 Gb/s ring link, 100 warm-ups and 1,000 measured WRITEs.")
    name = "write-latency-pingpong"

    fig, ax = plt.subplots(figsize=(8.8, 5.3))
    fig.subplots_adjust(left=.085, right=.985, top=.73, bottom=.24)
    fig.text(.085, .925, "64-byte WRITE latency", size=20, weight="bold", color="#192d42")
    fig.text(.085, .868, subtitle, size=11, color="#364b5c")
    ax.set_axisbelow(True)
    ax.grid(axis="y", color="#dde3e7", linewidth=.75)
    ax.spines[["top", "right", "left"]].set_visible(False)
    ax.spines["bottom"].set_color("#8d9ba7")
    ax.tick_params(axis="both", length=0)
    ax.tick_params(axis="y", labelsize=9, colors="#52626e")
    ax.set_ylabel("Latency (µs)")
    ax.yaxis.set_major_locator(MaxNLocator(nbins=5, integer=True))
    ax.set_xticks(range(4), ["Median", "p95", "p99", "Maximum"])
    ax.tick_params(axis="x", pad=8)
    sw = [memfd[k] for k in KEYS]
    for series, dx, color, label in ((sw, -.18, "#286188", "DPDK memfd · TX to ACK"),
                                      (hardware, .18, "#c37736", hardware_label)):
        pts = [(i + dx, v) for i, v in enumerate(series) if v is not None]
        bars = ax.bar([x for x, _ in pts], [v for _, v in pts], width=.33, color=color, label=label)
        ax.bar_label(bars, labels=[f"{v:.2f}" for _, v in pts], padding=4, fontsize=10)
        for i, v in enumerate(series):
            if v is None:
                ax.annotate("unreported", (i + dx, 0), xytext=(0, 5), textcoords="offset points",
                            ha="center", fontsize=9, color="#764821")
    ax.set_xlim(-.55, 3.55)
    ax.set_ylim(0, 1.21 * max(v for v in sw + hardware if v is not None))
    ax.legend(loc="lower left", bbox_to_anchor=(0, 1.015), borderaxespad=0, ncol=2,
              frameon=False, fontsize=10, handlelength=1.1)
    fig.text(.085, .035, foot, va="bottom", fontsize=9, linespacing=1.4, color="#475866")
    output.mkdir(parents=True, exist_ok=True)
    fig.savefig(output / (name + ".png"), dpi=180)
    fig.savefig(output / (name + ".pdf"), metadata={"CreationDate": None, "ModDate": None})
    plt.close(fig)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    mode = p.add_mutually_exclusive_group()
    mode.add_argument("--native", type=Path, help="directory containing matched native TX and RX samples")
    mode.add_argument("--verbs-comparison", action="store_true", help="plot archived roce_dpdk0 and matched baselines")
    mode.add_argument("--application-tx-modes", action="store_true", help="compare verbs scatter/gather, copy and hardware")
    mode.add_argument("--summarize", type=Path, help="validate a native run and save its summary without plotting")
    p.add_argument("--operation", choices=("read", "write"), default="write", help="operation in the native summary")
    p.add_argument("--memfd-app", type=Path, help="sender summary for the serialized memfd application run")
    p.add_argument("--output", type=Path, default=FIGURES)
    args = p.parse_args()
    if args.memfd_app and not args.verbs_comparison:
        p.error("--memfd-app requires --verbs-comparison")
    if args.operation == "read" and not args.summarize:
        p.error("--operation read requires --summarize")
    if args.summarize:
        result = native_summary(args.summarize, args.operation.upper())
        (args.summarize / "summary.json").write_text(json.dumps(result, indent=2) + "\n")
        print(json.dumps(result, indent=2))
    elif args.application_tx_modes:
        plot_application_tx_modes(args.output)
    elif args.verbs_comparison:
        memfd_application = json.loads(args.memfd_app.read_text())["application"] if args.memfd_app else None
        plot_verbs_comparison(args.output, memfd_application)
    else:
        plot(args.native, args.output)
