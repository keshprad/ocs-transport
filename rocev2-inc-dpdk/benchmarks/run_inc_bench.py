#!/usr/bin/env python3
"""Run the two-worker INC sweep against a dedicated Spark4 benchmark service."""

import argparse
import csv
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import re
import subprocess
import time

OPERATIONS = ("ld-reduce", "broadcast")
BACKENDS = ("nccl", "verbs")
WINDOW_BYTES = 1 << 20
SIZES = (4, 64, 256, 1024, 4096, 16384, 65536, 262144,
         WINDOW_BYTES - 4, WINDOW_BYTES, WINDOW_BYTES + 4, 4 << 20, 16 << 20, 64 << 20)
FIELDS = ("backend", "operation", "root", "trial", "phase", "bytes", "rank", "sample", "calls", "ns")
SERVICE_SUMMARY = re.compile(
    rb"^INC benchmark group (\d+): ranks=(\d+) ld-reduce=(\d+) broadcast=(\d+) bytes=(\d+) failed=(\d+)$", re.M
)


def command(config, args, operation, backend, root):
    result = list(config.get("mpi", ["mpirun"])) + ["--bind-to", "none"]
    for rank, worker in enumerate(config["workers"]):
        if rank:
            result.append(":")
        env = dict(config.get("environment", {}))
        env.update(
            MSCCLPP_INC_CONTROL_IP=config["control_ip"],
            MSCCLPP_INC_CONTROL_PORT=config["control_port"],
            MSCCLPP_INC_PMTU=config["pmtu"],
            MSCCLPP_INC_DEVICE=worker["device"],
            MSCCLPP_INC_VERBS_PORT=worker.get("verbs_port", 1),
            MSCCLPP_INC_GID_INDEX=worker["gid_index"],
            MSCCLPP_INC_DATA_IP=worker["data_ip"],
            MSCCLPP_INC_SERVICE_IP=worker["service_ip"],
            MSCCLPP_NCCL_LIB_PATH="",
            MSCCLPP_FORCE_NCCL_FALLBACK_OPERATION="",
        )
        preloads = [env.get("LD_PRELOAD", "")]
        if backend == "nccl":
            preloads.append(config["preload"])
        env["LD_PRELOAD"] = ":".join(filter(None, preloads))
        result += ["-np", "1", "--host", worker["host"], "env"]
        result += [f"{key}={value}" for key, value in env.items()]
        result += [config["worker_binary"], backend, operation, str(root),
                   str(args.warmups), str(args.samples), str(args.batch), *map(str, args.sizes)]
    return result


def read_samples(log, args):
    verified = []
    samples = {}
    for line in log.read_text().splitlines():
        if line.startswith("verified,"):
            verified.append(int(line.split(",")[1]))
        if line.startswith("sample,"):
            _, phase, *values = line.split(",")
            size, rank, sample, calls, ns = map(int, values)
            key = phase, size, rank, sample
            if key in samples or ns <= 0:
                raise ValueError(f"Invalid timing sample in {log}: {line}")
            samples[key] = calls, ns
    if verified != args.sizes:
        raise ValueError(f"Missing or duplicate correctness checks in {log}")
    expected = {
        (phase, size, rank, sample): calls
        for phase, count, calls in (("warmup", args.warmups, 1), ("latency", args.samples, 1),
                                     ("bandwidth", 1, args.batch))
        for size in args.sizes for rank in range(2) for sample in range(count)
    }
    if {key: calls for key, (calls, _) in samples.items()} != expected:
        raise ValueError(f"Timing samples do not match the sweep in {log}")
    return [(*key, *values) for key, values in samples.items()]


def offloads(log, offset, args, operation, evidence):
    calls_per_size = args.warmups + args.samples + args.batch
    count = calls_per_size * len(args.sizes)
    expected = (2, count if operation == "ld-reduce" else 0,
                count if operation == "broadcast" else 0, sum(args.sizes) * calls_per_size, 0)
    deadline = time.monotonic() + 5
    with log.open("rb") as stream:
        stream.seek(offset)
        while True:
            stream.seek(offset)
            data = stream.read()
            matches = SERVICE_SUMMARY.findall(data)
            if matches or time.monotonic() >= deadline:
                break
            time.sleep(0.05)
    evidence.write_bytes(data)
    if len(matches) != 1 or tuple(map(int, matches[0][1:])) != expected:
        raise ValueError(f"Unexpected Spark4 completion summary in {evidence}. Use a dedicated --benchmark service.")
    group, ranks, reduce, broadcast, sizes, failures = map(int, matches[0])
    return dict(group=group, ranks=ranks, ld_reduce=reduce, broadcast=broadcast,
                payload_bytes=sizes, failures=failures)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("config", type=Path)
    parser.add_argument("output", type=Path, help="New directory for raw samples, logs, and metadata")
    parser.add_argument("--service-log", type=Path, required=True, help="Live output from inc_service --benchmark")
    parser.add_argument("--sizes", type=int, nargs="+", default=list(SIZES), metavar="BYTES")
    parser.add_argument("--warmups", type=int, default=8)
    parser.add_argument("--samples", type=int, default=100)
    parser.add_argument("--batch", type=int, default=20, help="Sequential calls per bandwidth sample")
    parser.add_argument("--trials", type=int, default=5)
    parser.add_argument("--timeout", type=float, default=600, help="Per-sweep timeout in seconds")
    args = parser.parse_args()
    if (args.sizes != sorted(set(args.sizes)) or any(s < 4 or s >= 2**32 or s % 4 for s in args.sizes)
            or min(args.warmups, args.samples, args.batch, args.trials, args.timeout) <= 0
            or len(args.sizes) * (args.warmups + args.samples + args.batch) >= 2**32):
        parser.error("Use increasing positive FP32 byte sizes and positive iteration counts within the INC limit")

    config = json.loads(args.config.read_text())
    if len(config["workers"]) != 2:
        parser.error("Configure exactly two workers in rank order")
    args.service_log.stat()
    args.output.mkdir(parents=True)
    metadata = {
        "config": config, "window_bytes": WINDOW_BYTES, "sizes": args.sizes,
        "warmups": args.warmups, "samples": args.samples, "batch": args.batch, "trials": args.trials,
        "started_at": datetime.now(timezone.utc).isoformat(), "status": "incomplete", "runs": [],
    }
    manifest = args.output / "metadata.json"
    manifest.write_text(json.dumps(metadata, indent=2) + "\n")
    try:
        with (args.output / "timings.csv").open("w", newline="") as file:
            writer = csv.writer(file)
            writer.writerow(FIELDS)
            for trial in range(1, args.trials + 1):
                backends = BACKENDS if trial % 2 else BACKENDS[::-1]
                for operation in OPERATIONS:
                    for root in (0, 1):
                        for backend in backends:
                            name = f"trial-{trial:02d}-{operation}-root{root}-{backend}"
                            print(name, flush=True)
                            log = args.output / f"{name}.log"
                            evidence = args.output / f"{name}.service.log"
                            launch = command(config, args, operation, backend, root)
                            metadata["runs"].append({"name": name, "command": launch})
                            offset = args.service_log.stat().st_size
                            with log.open("w") as run_log:
                                subprocess.run(launch, env={**os.environ, "LD_PRELOAD": ""}, stdout=run_log,
                                               stderr=subprocess.STDOUT, timeout=args.timeout, check=True)
                            rows = read_samples(log, args)
                            metadata["runs"][-1]["offloads"] = offloads(
                                args.service_log, offset, args, operation, evidence
                            )
                            writer.writerows((backend, operation, root, trial, *row) for row in rows)
                            file.flush()
        metadata["status"] = "complete"
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.exit(1, f"Benchmark failed: {error}\nSee {args.output}\n")
    finally:
        manifest.write_text(json.dumps(metadata, indent=2) + "\n")


if __name__ == "__main__":
    main()
