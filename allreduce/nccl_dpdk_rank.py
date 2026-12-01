#!/usr/bin/env python3
"""Start the two local DPDK workers for one NCCL rank."""

from contextlib import ExitStack
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
from tempfile import TemporaryDirectory
import time


SLOTS = 8
MAX_PAYLOAD = 4 * 1024 * 1024
SLOT_BYTES = MAX_PAYLOAD + 12


def tuning_config(config, parameters):
    profile = dict(config["profile"])
    cpus = {role: value if isinstance(value, list) else [value]
            for role, value in profile["worker_cpus"].items()}
    limits = {"size": (16, 2**63 - 1), "buffer_mib": (1, 16), "qps": (1, 16),
              "workers": (1, min(map(len, cpus.values()))), "send_window": (1, 512),
              "tx_burst": (1, 32)}
    for key, value in parameters.items():
        if key not in limits or type(value) is not int or not limits[key][0] <= value <= limits[key][1]:
            raise ValueError(f"Invalid tuning parameter {key}.")
    if parameters["size"] % 16 or parameters["buffer_mib"] not in (1, 2, 4, 8, 16):
        raise ValueError("Use a message size divisible by 16 and a 1, 2, 4, 8 or 16 MiB NCCL buffer.")
    for key in ("qps", "send_window", "tx_burst"):
        if key in parameters:
            profile[key] = parameters[key]
    workers = parameters.get("workers", len(cpus["tx"]))
    if workers > profile.get("qps", 1):
        raise ValueError("The polling worker count cannot exceed the number of QPs.")
    profile["worker_cpus"] = {role: values[:workers] for role, values in cpus.items()}
    return dict(config, profile=profile, nccl_buffer_bytes=parameters["buffer_mib"] * 2**20)


def stop(process):
    if process.poll() is None:
        process.terminate()
        try:
            process.wait(timeout=2)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


def wait_for_listener(process, path, log):
    deadline = time.monotonic() + 15
    while process.poll() is None and time.monotonic() < deadline:
        if path.is_socket() and "application listener ready" in log.read_text(errors="replace"):
            return
        time.sleep(0.02)
    raise RuntimeError(f"DPDK worker did not open {path.name}.")


def main(config, test):
    profile = config["profile"]
    qps = profile.get("qps", 1)
    stripe_capacity = (SLOT_BYTES + qps - 1) // qps
    eal = profile["eal"]
    if profile.get("jumbo"):
        huge = os.environ["OCS_NCCL_HUGE_DIR"]
        eal = [arg for arg in eal if arg != "--no-huge"]
        eal += [f"--huge-dir={huge}", "--socket-mem=128", "--huge-unlink=always"]
    env = {
        **os.environ,
        "OCS_NCCL_LOCAL_IP": config["control_ip"],
        "OCS_NCCL_NEXT_IP": config["next_ip"],
        "OCS_NCCL_PREVIOUS_IP": config["previous_ip"],
        "NCCL_BUFFSIZE": str(config.get("nccl_buffer_bytes", MAX_PAYLOAD)),
        "NCCL_NET_SHARED_BUFFERS": "0",
        "RDMAV_DRIVERS": profile["provider"],
        "ROCE_DPDK_MR_PD_SCOPE": "1",
    }

    def interrupted(signum, _frame):
        raise SystemExit(128 + signum)

    signal.signal(signal.SIGTERM, interrupted)
    logs = {}
    with TemporaryDirectory(prefix="ocs-nccl-", dir="/tmp") as local:
        path = Path(local)
        try:
            with ExitStack() as stack:
                workers = []
                for role in ("rx", "tx"):
                    lane = config["lanes"][role]
                    cpus = profile["worker_cpus"][role]
                    cpus = cpus if isinstance(cpus, list) else [cpus]
                    app = path / f"{role}.app"
                    mr = path / f"{role}.mr"
                    env[f"OCS_NCCL_{role.upper()}_APP"] = str(app)
                    env[f"OCS_NCCL_{role.upper()}_MR"] = str(mr)
                    worker_env = {
                        "LD_LIBRARY_PATH": profile["library_dir"],
                        "XDG_RUNTIME_DIR": local,
                    }
                    argv = [
                        *profile.get("worker_prefix", []), "env",
                        *(f"{key}={value}" for key, value in worker_env.items()),
                        profile["worker"], "--lcores=" + ",".join(f"{i}@{cpu}" for i, cpu in enumerate(cpus)),
                        f"--file-prefix=ocs-nccl-{role}", *eal,
                        "-a", f"{lane['pci']},max_dump_files_num=1",
                        "--", role, str(stripe_capacity), lane["control_ip"], str(lane["control_port"]),
                        lane["data_ip"], str(config["pmtu"]), lane["pci"],
                        "--app-socket", str(app), "--app-session", "--writes", str(SLOTS), "--prefault-app",
                        "--qps", str(qps), "--workers", str(len(cpus)),
                        "--mr-socket", str(mr), "--multi-mr-targets",
                    ]
                    if role == "tx":
                        argv += ["--tx-mode", "scatter-gather", "--multi-mr-writes"]
                        if "send_window" in profile:
                            argv += ["--send-window", str(profile["send_window"])]
                        if "tx_burst" in profile:
                            argv += ["--tx-burst", str(profile["tx_burst"])]
                    log = path / f"{role}.log"
                    logs[role] = log
                    with log.open("w") as stream:
                        worker = subprocess.Popen(argv, stdin=subprocess.DEVNULL,
                                                  stdout=stream, stderr=subprocess.STDOUT)
                    stack.callback(stop, worker)
                    wait_for_listener(worker, app, log)
                    workers.append(worker)

                rank = subprocess.Popen(test, env=env, stdin=subprocess.DEVNULL)
                stack.callback(stop, rank)
                exit_code = rank.wait()
                if exit_code:
                    return exit_code
                for worker in workers:
                    if worker.wait(timeout=15):
                        raise RuntimeError("DPDK worker failed.")
        finally:
            for role, log in logs.items():
                print(f"DPDK {role} worker log", flush=True)
                print(log.read_text(errors="replace"), end="", flush=True)
    return 0


if __name__ == "__main__":
    try:
        config, test = json.loads(sys.argv[1]), sys.argv[2:]
        if config.get("tuning"):
            parameters = json.loads(os.environ.pop("OCS_NCCL_TUNE_JOB"))
            config = tuning_config(config, parameters)
            for option in ("-b", "-e"):
                test[test.index(option) + 1] = str(parameters["size"])
        sys.exit(main(config, test))
    except (OSError, KeyError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        sys.exit(str(error))
