#!/usr/bin/env python3
"""Measure latency for one outstanding DPDK RoCEv2 READ or WRITE."""

import argparse
from contextlib import ExitStack
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import re
import socket
from statistics import median
import subprocess
import tempfile
import time


BIN = Path(__file__).resolve().parents[1]


def start(stack, argv, log, *, env=None):
    stream = stack.enter_context(log.open("x"))
    errors = stack.enter_context(log.with_suffix(".stderr").open("x"))
    child = subprocess.Popen(argv, stdout=stream, stderr=errors, env=env)

    def stop():
        if child.poll() is None:
            child.kill()
        child.wait()

    stack.callback(stop)
    return child


def wait_line(child, log, line):
    deadline = time.monotonic() + 30
    while line not in log.read_text().splitlines():
        if child.poll() is not None or time.monotonic() >= deadline:
            raise RuntimeError(f"Waiting for {line!r} failed. See {log}\n{log.with_suffix('.stderr').read_text()[-1200:]}")
        time.sleep(0.01)


def endpoint(stack, args, role, cpu, tmp, local):
    prefix = f"roce-{tmp.name}-{role}"
    eal = [str(args.bin_dir / "roce_write"), f"--lcores=0@{cpu}", "--iova-mode=va",
           "--no-telemetry", "--no-huge", f"--file-prefix={prefix}"]
    if args.pmd_dir:
        eal += ["-d", str(args.pmd_dir / "librte_mempool_ring.so.24"),
                "-d", str(args.pmd_dir / ("librte_net_memif.so.24" if local else "librte_net_mlx5.so.24"))]
    if local:
        port = "net_memif0"
        mode = "server" if role == "rx" else "client"
        eal += ["--no-pci", f"--vdev={port},role={mode},socket={tmp}/link,socket-abstract=no"]
    else:
        port = args.pci
        if args.mlx5_tx_inline:
            eal += ["--log-level=pmd.net.mlx5:debug"]
        device = f"{port},txqs_min_inline=0" if args.mlx5_tx_inline == "enabled" else port
        eal += ["-a", device]
    data_ip = "198.18.94.1" if role == "rx" else "198.18.94.2"
    app_socket = str(tmp / (role + ".sock"))
    writes = args.warmup + args.samples
    argv = eal + ["--", role, str(args.size), "127.0.0.1", str(args.control_port), data_ip,
                  str(args.pmtu), port, "--qps", "1", "--workers", "1", "--writes", str(writes),
                  "--report-bw", "--prefault-app", "--app-socket", app_socket]
    if args.read:
        argv.append("--read")
    app_env = None
    if args.verbs:
        mr_socket = str(tmp / "mr.sock")
        argv += ["--mr-socket", mr_socket]
        app_env = {**os.environ, "ROCE_DPDK_MR_SOCKET": mr_socket}
        if role == "tx":
            argv += ["--verbs-queues", "--app-post-batch", "1"]
            app_env[f"ROCE_DPDK_APP_{args.operation}_LATENCY"] = "1"
    elif args.memfd_app_latency and role == "tx":
        argv += ["--app-post-batch", "1"]
        app_env = {**os.environ, f"ROCE_DPDK_MEMFD_{args.operation}_LATENCY": "1"}
    if role == ("rx" if args.read else "tx"):
        argv += ["--tx-mode", args.verbs_app_tx_mode or args.tx_mode or "scatter-gather",
                 "--send-window", "256", "--tx-burst", "16"]
    if role == "tx":
        if not args.verbs_app_tx_mode and args.tx_mode != "copy":
            argv.append("--report-latency")
    log = args.output / f"{role}-worker.log"
    app_log = args.output / f"{role}-app.log"
    (args.output / f"{role}-command.json").write_text(json.dumps(argv, indent=2) + "\n")
    worker = start(stack, argv, log)
    wait_line(worker, log, "application listener ready")
    app_argv = [str(args.bin_dir / "roce_app_write"), app_socket]
    if args.app_cpu is not None:
        app_argv = ["/usr/bin/setpriv", "--ambient-caps=-all", "--inh-caps=-all",
                    "/usr/bin/taskset", "--cpu-list", str(args.app_cpu), *app_argv]
        (args.output / f"{role}-app-command.json").write_text(json.dumps(app_argv, indent=2) + "\n")
    app = start(stack, app_argv, app_log, env=app_env)
    if role == "rx":
        wait_line(worker, log, "control listener ready")
        print("Receiver ready", flush=True)
    return worker, app


def summarize_samples(args, log):
    rows = re.findall(rf"^{args.operation}_LATENCY sequence=(\d+) bytes=(\d+) elapsed_ns=(\d+)$", log, re.M)
    count = args.warmup + args.samples
    if len(rows) != count or any((int(seq), int(size)) != (i, args.size) or int(ns) <= 0
                                 for i, (seq, size, ns) in enumerate(rows, 1)):
        raise ValueError(f"Missing or invalid {args.operation} timing samples")
    ns = sorted(int(row[2]) for row in rows[args.warmup:])
    return dict(median_us=median(ns) / 1000, p95_us=ns[math.ceil(.95 * len(ns)) - 1] / 1000,
                p99_us=ns[math.ceil(.99 * len(ns)) - 1] / 1000, max_us=max(ns) / 1000)


def summarize(args):
    worker = (args.output / "tx-worker.log").read_text()
    count = args.warmup + args.samples
    pattern = (r"^READ complete: (\d+) bytes verified, \d+ response packets, (\d+) retries$" if args.read else
               r"^WRITE complete: (\d+) bytes, \d+ packets, (\d+) retries, peer verified$")
    done = re.search(pattern, worker, re.M)
    if not done or int(done[1]) != count * args.size:
        raise ValueError("Missing peer verification")
    result = dict(verified_bytes=int(done[1]), retries=int(done[2]))
    if args.verbs_app_tx_mode:
        if not args.read and not re.search(rf"^BANDWIDTH role=tx .* tx_mode={args.verbs_app_tx_mode}$", worker, re.M):
            raise ValueError("Worker did not confirm the requested TX mode")
    elif args.tx_mode != "copy":
        result.update(summarize_samples(args, worker))
    if args.verbs or args.memfd_app_latency:
        app = (args.output / "tx-app.log").read_text()
        suffix = " via libibverbs" if args.verbs else ""
        if f"Application observed {count} {args.operation} completions per QP{suffix}" not in app.splitlines():
            raise ValueError("Missing application completions")
        result["application"] = summarize_samples(args, app)
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("mode", choices=("memif", "tx", "rx"))
    p.add_argument("output", type=Path, help="new directory for this run")
    p.add_argument("--bin-dir", type=Path, default=BIN)
    p.add_argument("--pmd-dir", type=Path, help="directory for explicitly loading the DPDK drivers")
    p.add_argument("--pci", help="physical data port PCI address for tx or rx")
    p.add_argument("--mlx5-tx-inline", choices=("default", "enabled"),
                   help="log the mlx5 TX configuration and optionally set txqs_min_inline=0 on this endpoint")
    p.add_argument("--cpu", type=int, help="endpoint polling core on a physical Spark")
    timing = p.add_mutually_exclusive_group()
    timing.add_argument("--verbs", action="store_true", help="use the roce_dpdk0 provider on a physical link")
    p.add_argument("--verbs-app-tx-mode", choices=("scatter-gather", "copy"),
                   help="measure only the verbs application interval for the specified TX mode")
    timing.add_argument("--memfd-app-latency", action="store_true", help="time each memfd post to completion")
    p.add_argument("--app-cpu", type=int, help="dedicated application CPU on a physical endpoint")
    p.add_argument("--control-port", type=int, default=29782)
    p.add_argument("--size", type=int, default=64, help="payload bytes per WRITE")
    p.add_argument("--samples", type=int, default=1000)
    p.add_argument("--warmup", type=int, default=100)
    p.add_argument("--pmtu", type=int, choices=(256, 512, 1024, 2048, 4096), default=1024)
    p.add_argument("--read", action="store_true", help="issue RDMA READs")
    p.add_argument("--tx-mode", choices=("copy", "scatter-gather"), help="payload transmitter mode")
    args = p.parse_args()
    args.operation = "READ" if args.read else "WRITE"
    if args.tx_mode == "copy" and not (args.memfd_app_latency or args.verbs):
        p.error("copy mode requires application timing")
    cpus = sorted(os.sched_getaffinity(0))
    local = args.mode == "memif"
    if (not 1 <= args.size <= 2**32-1 or args.samples < 1 or args.warmup < 0 or
            args.samples + args.warmup > 0xffffff or not 1 <= args.control_port <= 65535):
        p.error("invalid size, sample count, warm-up count or TCP port")
    if (local and (len(cpus) < 2 or args.pci or args.cpu is not None) or
            not local and (not args.pci or args.cpu not in cpus)):
        p.error("memif needs two available CPUs. Physical tx/rx need --pci and an available --cpu")
    if args.app_cpu is not None and (args.app_cpu not in cpus or args.app_cpu == args.cpu):
        p.error("--app-cpu must be available and separate from the polling core")
    if args.mlx5_tx_inline and local:
        p.error("--mlx5-tx-inline requires a physical mlx5 port")
    if args.verbs and args.app_cpu is None:
        p.error("verbs mode needs a dedicated application CPU on a physical host")
    if args.verbs_app_tx_mode and not args.verbs:
        p.error("--verbs-app-tx-mode requires --verbs")
    if args.memfd_app_latency and not local and args.app_cpu is None:
        p.error("memfd application timing needs a dedicated application CPU on a physical host")
    args.output.mkdir(parents=True, exist_ok=False)
    metadata = dict(mode=args.mode, host=socket.gethostname(), kernel=platform.release(),
                    size=args.size, warmup=args.warmup, samples=args.samples, pmtu=args.pmtu, operation=args.operation,
                    binary_sha256={name: hashlib.sha256((args.bin_dir / name).read_bytes()).hexdigest()
                                   for name in ("roce_write", "roce_app_write")})
    metadata["transport"] = "roce_dpdk0" if args.verbs else "memfd"
    if args.mlx5_tx_inline:
        metadata["mlx5_txqs_min_inline"] = 0 if args.mlx5_tx_inline == "enabled" else "driver default"
    metadata["tx_mode"] = args.verbs_app_tx_mode or args.tx_mode or "scatter-gather"
    if args.memfd_app_latency:
        metadata["memfd_app_latency"] = True
    if args.app_cpu is not None:
        metadata["app_cpu"] = args.app_cpu
    (args.output / "config.json").write_text(json.dumps(metadata, indent=2) + "\n")
    with tempfile.TemporaryDirectory(prefix="lat-") as directory, ExitStack() as stack:
        tmp = Path(directory)
        if local:
            with socket.socket() as probe:
                probe.bind(("127.0.0.1", 0))
                args.control_port = probe.getsockname()[1]
        roles = ("rx", "tx") if local else (args.mode,)
        children = []
        for i, role in enumerate(roles):
            children.extend(endpoint(stack, args, role, cpus[i] if local else args.cpu, tmp, local))
        for child in children:
            if child.wait(timeout=90):
                raise RuntimeError(f"Endpoint failed. See logs in {args.output}")
    if "tx" in roles:
        result = summarize(args)
        (args.output / "summary.json").write_text(json.dumps(result, indent=2) + "\n")
        print(json.dumps(result), flush=True)
    if "rx" in roles:
        verified = (args.warmup + args.samples) * args.size
        marker = f"Application verified {verified} bytes"
        if marker not in (args.output / "rx-app.log").read_text().splitlines():
            raise ValueError("Missing receiving application byte verification")
        (args.output / "success.json").write_text(json.dumps({"verified_bytes": verified}) + "\n")


if __name__ == "__main__":
    main()
