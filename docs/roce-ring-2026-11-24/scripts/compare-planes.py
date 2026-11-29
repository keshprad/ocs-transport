#!/usr/bin/env python3
"""Run controlled single-plane and dual-plane full-duplex ring trials."""

import argparse
import csv
from datetime import datetime, timezone
import io
from pathlib import Path
import shlex
from statistics import median
import subprocess

ROOT = Path(__file__).resolve().parent
RING = {"spark-01": "spark-02", "spark-02": "spark-04", "spark-04": "spark-01"}
MODES = {"pcie0": ("PCIe0",), "pcie2": ("PCIe2",), "both": ("PCIe0", "PCIe2")}
FIELDS = ("repeat", "mode", "plane", "sender", "receiver", "gbps", "source")


def run_trial(mtu, round_number, mode):
    print(f"Repetition {round_number}, {mode}", flush=True)
    command = ["bash", str(ROOT / "run-duplex.sh"), str(mtu), mode]
    run = subprocess.run(command, capture_output=True, text=True, timeout=300)
    print(run.stdout, end="", flush=True)
    if run.returncode:
        raise RuntimeError(run.stderr.strip() or f"Launcher exited {run.returncode}")
    controller_path = next(
        Path(line.removeprefix("Controller logs: "))
        for line in run.stdout.splitlines()
        if line.startswith("Controller logs: ")
    )
    records = []
    for client, server in RING.items():
        client_log = (controller_path / f"{client}.client.log").read_text()
        result_path = next(
            Path(line.split("Complete. Results: ", 1)[1])
            for line in client_log.splitlines()
            if "Complete. Results: " in line
        )
        csv_path = result_path / "results.csv"
        data = subprocess.run(
            ["ssh", "-T", "-o", "BatchMode=yes", "-o", "ConnectTimeout=5",
             client, f"cat {shlex.quote(str(csv_path))}"],
            capture_output=True, text=True, timeout=10, check=True,
        )
        results = list(csv.DictReader(io.StringIO(data.stdout)))
        planes = MODES[mode]
        if len(results) != len(planes):
            raise ValueError(f"Expected {len(planes)} rows in {client}:{csv_path}")
        for row in results:
            if row["mode"] != "bidirectional-write-bw" or row["size_bytes"] != "1048576":
                raise ValueError(f"Unexpected test in {client}:{csv_path}")
            plane = planes[int(row["path_index"])]
            for sender, receiver, field in (
                (client, server, "client_to_server_gbps"),
                (server, client, "server_to_client_gbps"),
            ):
                records.append({
                    "repeat": round_number, "mode": mode, "plane": plane,
                    "sender": sender, "receiver": receiver,
                    "gbps": float(row[field]), "source": f"{client}:{csv_path}",
                })
    return records


def format_summary(records, mtu, repetitions):
    lines = [
        "# Three-Spark full-duplex RoCE comparison", "",
        f"Ethernet MTU {mtu}, 1 MiB RDMA WRITE, {repetitions} repetitions per mode.",
        "Reported rates are medians of sums within each repetition, in Gb/s.",
        "", "| Host | PCIe0 TX / RX | PCIe2 TX / RX | Both TX / RX | Both vs best single TX / RX |",
        "|---|---:|---:|---:|---:|",
    ]
    for host in RING:
        totals = {}
        for mode in MODES:
            totals[mode] = tuple(
                median(
                    sum(row["gbps"] for row in records
                        if row["mode"] == mode and row["repeat"] == repeat and row[field] == host)
                    for repeat in range(1, repetitions + 1)
                )
                for field in ("sender", "receiver")
            )
        rates = [f"{tx:.2f} / {rx:.2f}" for tx, rx in totals.values()]
        best = tuple(max(a, b) for a, b in zip(totals["pcie0"], totals["pcie2"]))
        change = [f"{100 * (both / single - 1):+.1f}%" if single else "n/a"
                  for both, single in zip(totals["both"], best)]
        lines.append(f"| {host} | {' | '.join(rates)} | {' / '.join(change)} |")
    lines.extend([
        "", "Independent perftest sampling windows start concurrently.",
        "The accompanying CSV retains the per-plane, per-link directional values.",
    ])
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mtu", type=int, choices=(1500, 4200), default=1500)
    parser.add_argument("--repetitions", type=int, choices=(1, 2, 3), default=3)
    args = parser.parse_args()
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S%fZ")
    output = ROOT / "comparison" / f"{stamp}-mtu{args.mtu}"
    output.mkdir(parents=True)
    print(f"Comparison output: {output}", flush=True)
    modes = list(MODES)
    all_records = []
    with (output / "rates.csv").open("w", newline="") as fp:
        writer = csv.DictWriter(fp, fieldnames=FIELDS)
        writer.writeheader()
        for index in range(args.repetitions):
            for mode in modes[index:] + modes[:index]:
                records = run_trial(args.mtu, index + 1, mode)
                all_records.extend(records)
                writer.writerows(records)
                fp.flush()
    summary = format_summary(all_records, args.mtu, args.repetitions)
    (output / "summary.md").write_text(summary)
    print(summary)


if __name__ == "__main__":
    main()
