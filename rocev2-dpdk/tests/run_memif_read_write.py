#!/usr/bin/env python3
"""Collect matched READ and WRITE trials with local DPDK memif ports."""

import argparse
from contextlib import ExitStack
import csv
import gzip
import hashlib
import json
import os
from pathlib import Path
import re
import socket
import struct
import subprocess
import sys
import tempfile
import time

from check_memif import BINARY, command
from memfd_latency import start, wait_line


LAYOUTS = {"one-peer": 1, "two-peers": 2, "four-peer-ring": 8}
SIZE = 1 << 20
QPS = 16
COUNT = 16
PMTU = 1024


def fields(log, marker):
    (line,) = [line for line in log.splitlines() if line.startswith(marker)]
    return dict(token.split("=", 1) for token in line.split()[1:])


def verify_port(log):
    stats = fields(log.read_text(), "PORT_STATS ")
    if any(int(stats[name]) for name in ("missed", "rx_errors", "tx_errors", "rx_nombuf")):
        raise ValueError(f"DPDK reported port errors in {log}")
    return stats


def bandwidth_trial(out, layout, cpus, read):
    with tempfile.TemporaryDirectory(prefix="roce-bw-") as temp, ExitStack() as stack:
        gate = stack.enter_context(socket.socket())
        gate.bind(("127.0.0.1", 0))
        gate.listen()
        gate.settimeout(15)
        roles = []
        ports = set()
        options = ["--report-bw", "--writes", str(COUNT), "--qps", str(QPS),
                   "--tx-burst", "16", "--send-window", "256"]
        if read:
            options += ["--read"]
        for index in range(LAYOUTS[layout]):
            directory = Path(temp) / str(index)
            directory.mkdir()
            with socket.socket() as probe:
                probe.bind(("127.0.0.1", 0))
                port = probe.getsockname()[1]
            for offset, role in enumerate(("rx", "tx")):
                ip = f"192.0.2.{1 + offset}"
                argv = command(cpus[2 * index + offset], directory, role, SIZE, port, ip, PMTU) + options
                if role == "tx":
                    argv += ["--start-gate", str(gate.getsockname()[1])]
                # DPDK primaries need distinct runtime directories across the entire trial.
                argv = [f"--file-prefix={Path(temp).name}-{index}-{role}" if arg.startswith("--file-prefix=")
                        else arg for arg in argv]
                log = out / f"{index}-{role}.log"
                child = start(stack, argv, log)
                roles.append((child, log, argv))
                if role == "rx":
                    wait_line(child, log, "control listener ready")
            ports.add(port)
        peers = []
        for _ in range(LAYOUTS[layout]):
            peer, _ = gate.accept()
            peers.append(stack.enter_context(peer))
            peer.settimeout(15)
            with peer.makefile("rb") as stream:
                port, = struct.unpack("!H", stream.read(2))
                ports.remove(port)
        release = time.monotonic_ns() + 50_000_000
        for peer in peers:
            peer.sendall(struct.pack("!Q", release))
        intervals, retries, paths = [], 0, []
        total_per_path = SIZE * QPS * COUNT
        for child, log, argv in roles:
            if child.wait(timeout=35):
                raise RuntimeError(f"Endpoint failed. See {log} and {log.with_suffix('.stderr')}")
            output = log.read_text()
            stats = verify_port(log)
            bw = fields(output, "BANDWIDTH ")
            if int(bw["payload_bytes"]) != total_per_path:
                raise ValueError(f"Incomplete byte count in {log}")
            role = bw["role"]
            if role == "tx":
                complete = "READ" if read else "WRITE"
                retry_count, = re.findall(rf"^{complete} complete: {total_per_path} bytes.*?, (\d+) retries", output, re.M)
                retries += int(retry_count)
                start_ns = int(bw["start_ns"])
                intervals.append((start_ns, start_ns + int(bw["elapsed_ns"])))
            else:
                marker = "READ served" if read else "WRITE verified"
                if not any(line.startswith(f"{marker}: {total_per_path} bytes") for line in output.splitlines()):
                    raise ValueError(f"Missing responder confirmation in {log}")
            paths.append(dict(command=argv, log=log.name, **bw, **stats))
        if min(end for _, end in intervals) <= max(start for start, _ in intervals):
            raise ValueError("Requester timing windows did not overlap")
        elapsed_ns = max(end for _, end in intervals) - min(start for start, _ in intervals)
        verified_bytes = total_per_path * len(intervals)
        (out / "endpoints.json").write_text(json.dumps(paths, indent=2) + "\n")
        return dict(verified_bytes=verified_bytes, retries=retries, elapsed_ns=elapsed_ns,
                    gbps=8 * verified_bytes / elapsed_ns)


def run(out, cpus, repeats):
    metadata = dict(host=socket.gethostname(), cpus=cpus, pmtu=PMTU, qps=QPS, operations_per_qp=COUNT,
                    bytes_per_operation=SIZE, load_average=os.getloadavg(), workers_per_endpoint=1,
                    binaries={p.name: hashlib.sha256(p.read_bytes()).hexdigest()
                              for p in (BINARY, BINARY.with_name("roce_app_write"))})
    (out / "config.json").write_text(json.dumps(metadata, indent=2) + "\n")
    for trial in range(1, repeats + 1):
        operations = ("write", "read") if trial % 2 else ("read", "write")
        for layout, flows in LAYOUTS.items():
            for op in operations:
                trial_dir = out / f"{layout}-{op}-{trial}"
                trial_dir.mkdir()
                stats = bandwidth_trial(trial_dir, layout, cpus[:2 * flows], op == "read")
                print(layout, op, trial, stats, flush=True)
                append(out / "bandwidth.csv", dict(layout=layout, operation=op, trial=trial, **stats))
        for mode in ("copy", "scatter-gather"):
            for op in operations:
                trial_dir = out / f"latency-{mode}-{op}-{trial}"
                args = [sys.executable, str(Path(__file__).with_name("memfd_latency.py")), "memif", str(trial_dir),
                        "--memfd-app-latency", "--tx-mode", mode, "--app-cpu", str(cpus[2])]
                if op == "read":
                    args += ["--read"]
                subprocess.run(args, check=True)
                data = json.loads((trial_dir / "summary.json").read_text())
                for role in ("tx", "rx"):
                    verify_port(trial_dir / f"{role}-worker.log")
                append(out / "latency.csv", dict(mode=mode, operation=op, trial=trial,
                                                verified_bytes=data["verified_bytes"], retries=data["retries"],
                                                **data["application"]))
                for log in trial_dir.glob("*.log"):
                    with gzip.open(log.with_suffix(".log.gz"), "wb") as compressed:
                        compressed.write(log.read_bytes())
                    log.unlink()


def append(path, row):
    new = not path.exists()
    with path.open("a", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=row.keys(), lineterminator="\n")
        if new:
            writer.writeheader()
        writer.writerow(row)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--trials", type=int, default=5)
    args = parser.parse_args()
    cpus = sorted(os.sched_getaffinity(0))
    if args.trials < 1 or len(cpus) < 16:
        parser.error("at least one trial and 16 available CPUs are required")
    args.output.mkdir(parents=True)
    run(args.output, cpus, args.trials)


if __name__ == "__main__":
    main()
