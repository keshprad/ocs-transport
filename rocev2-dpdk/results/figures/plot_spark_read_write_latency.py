"""Plot the matched 64-byte READ and WRITE trials from Spark-04 and Spark-01."""

import argparse
import csv
import json
from pathlib import Path
import re

from plot_memif_read_write import compare
from plot_results import DOUBLE_COLUMN, PAPER_STYLE, plt, save
from plot_write_latency import native_summary


def read_json(path):
    return json.loads(path.read_text())


def software_trial(directory, trial, operation):
    sender = directory / "sender" / trial
    receiver = directory / "receiver" / trial
    for endpoint in (sender, receiver):
        config = read_json(endpoint / "config.json")
        if (config["transport"], config["operation"], config["size"], config["warmup"],
                config["samples"], config["pmtu"]) != ("roce_dpdk0", operation.upper(), 64, 100, 1000, 1024):
            raise ValueError(f"Unexpected trial configuration in {endpoint}")
        mode = "copy" if trial.endswith("-copy") else "scatter-gather"
        inline = 0 if trial.endswith("-inline") else "driver default"
        if config["tx_mode"] != mode or config["mlx5_txqs_min_inline"] != inline:
            raise ValueError(f"Unexpected TX profile in {endpoint}")
        role = config["mode"]
        output = (endpoint / f"{role}-worker.log").read_text()
        driver = (endpoint / f"{role}-worker.stderr").read_text()
        if ("INLIN (inline data)" in driver) != (inline == 0):
            raise ValueError(f"mlx5 did not select the requested TX inlining profile in {endpoint}")
        sends_payload = (role == "tx") == (operation == "write")
        if ("DMA-BUF region mapped for scatter/gather TX" in output) != (sends_payload and mode != "copy"):
            raise ValueError(f"Unexpected payload TX mapping in {endpoint}")
        records = re.findall(r"^PORT_STATS .* missed=(\d+) rx_errors=(\d+) tx_errors=(\d+) rx_nombuf=(\d+)$",
                             output, re.M)
        if records != [("0", "0", "0", "0")]:
            raise ValueError(f"Missing clean port counters in {endpoint}")
    report = read_json(sender / "summary.json")
    if report["verified_bytes"] != 70400 or read_json(receiver / "success.json")["verified_bytes"] != 70400:
        raise ValueError(f"Missing verified payload in {trial}")
    return {**report["application"], "retries": report["retries"]}


def generate(software, native, output):
    for side in ("rx", "tx"):
        if read_json(native / f"{side}-before.json") != read_json(native / f"{side}-after.json"):
            raise ValueError(f"Native {side} port settings did not return to their pre-test values")
    modes = (("copy", "roce_dpdk0 copy"), ("sg", "roce_dpdk0 scatter/gather"),
             ("inline", "roce_dpdk0 scatter/gather with inlining"), ("native", "Hardware RoCEv2"))
    rows = []
    with plt.rc_context(PAPER_STYLE):
        fig, axes = plt.subplots(2, 2, figsize=(DOUBLE_COLUMN, 4.8), layout="constrained")
        fig.suptitle("64-byte application post-to-completion latency over the 100 Gb/s Spark link",
                     fontweight="bold")
        for ax, (mode, title) in zip(axes.flat, modes, strict=True):
            samples = {}
            for operation in ("write", "read"):
                samples[operation] = []
                for repeat in range(1, 6):
                    trial = f"{repeat:02d}-{operation}"
                    if mode == "native":
                        summary = native_summary(native / trial, operation.upper())
                        stats = {key: summary[key] for key in ("median_us", "p95_us", "p99_us", "max_us")}
                        stats["retries"] = ""
                    else:
                        stats = software_trial(software, f"{trial}-{mode}", operation)
                    samples[operation].append(stats)
                    rows.append(dict(mode=mode, operation=operation, trial=repeat, **stats))
            groups = [(label, {op: [s[key] for s in values] for op, values in samples.items()})
                      for key, label in (("median_us", "Median"), ("p95_us", "p95"), ("p99_us", "p99"))]
            compare(ax, groups, "Latency (µs)")
            ax.set_title(title, loc="left")
            ax.legend(frameon=False, ncols=2)
        ymax = max(ax.get_ylim()[1] for ax in axes.flat)
        for ax in axes.flat:
            ax.set_ylim(0, ymax)
        save(fig, "spark-read-write-completion-latency", output,
             provenance="Spark-04 requests to Spark-01. Medians of five verified trials per series. "
                        "Each trial uses 100 warm-ups and 1,000 timed samples.")
    with (output / "spark-read-write-latency.csv").open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=("mode", "operation", "trial", "median_us", "p95_us",
                                                   "p99_us", "max_us", "retries"), lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("software", type=Path)
    parser.add_argument("native", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    generate(args.software, args.native, args.output)
