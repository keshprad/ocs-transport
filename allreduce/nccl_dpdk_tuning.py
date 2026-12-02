#!/usr/bin/env python3
"""Queue parameter changes for an authorized DPDK NCCL tuning session."""

import argparse
from itertools import count
import json
import os
from pathlib import Path
import re
import subprocess
from tempfile import NamedTemporaryFile
import time

from nccl_dpdk_rank import BUFFER_MIB, tuning_config


def save(directory, name, data, *, exclusive=False):
    with NamedTemporaryFile(mode="w", dir=directory, suffix=".tmp", delete=False) as file:
        temporary = Path(file.name)
        try:
            json.dump(data, file, indent=2)
            file.write("\n")
            file.close()
            target = directory / name
            if exclusive:
                os.link(temporary, target)
            else:
                temporary.replace(target)
        finally:
            temporary.unlink(missing_ok=True)


def run_tuning(args, topology, ranks, hosts):
    import nccl_ring as ring
    from nccl_dpdk_service import TrialFailed, rank_services

    output = args.output
    output.mkdir(mode=0o700, parents=True)
    (output / "queue").mkdir()
    (output / "jobs").mkdir()
    save(output, "status.json", {"state": "starting"})
    worker_launcher = Path(__file__).with_name("nccl_dpdk_rank.py").read_text()
    launches, configs = [], {}
    try:
        for sweep in ring.sweeps(args):
            backend = sweep.output.parent.name
            profile = ring.worker_profile(sweep.dpdk_profile, ranks, jumbo=args.dpdk_jumbo)
            settings = ring.environment(sweep.transport, sweep.interface, ranks, sweep.net_plugin, sweep.net_name)
            settings["LD_LIBRARY_PATH"] = f"{sweep.lib_dir}:/usr/local/cuda/lib64"
            settings["NCCL_COMM_ID"] = f"{ranks[0]['control_ip']}:{sweep.bootstrap_port}"
            actual_hosts = ring.preflight(hosts, ranks, sweep, topology, profile)
            configs[backend] = (len(launches), dict(
                transport=sweep.transport, rank_hosts=actual_hosts, topology=topology,
                datatype=ring.DATATYPE, operation=ring.OPERATION, warmup=ring.WARMUP,
                iterations=ring.ITERATIONS, environment=settings, dpdk_profile=profile, dpdk_sudo=True,
            ))
            launches.append(ring.trial_launches(sweep.binary, hosts, ranks, settings, 64 * 2**20, output,
                                               profile, topology["pmtu"], worker_launcher, tuning=True))

        ports = ({rank["host"]: [rank[role]["pci"] for role in ("tx", "rx")] for rank in ranks}
                 if args.dpdk_jumbo else None)
        seconds = args.tune_minutes * 60
        with rank_services(launches, ring.command, ring.stop_rank, ring.DPDK_TRIAL_TIMEOUT,
                           ports, tuning_seconds=seconds) as service:
            deadline = time.monotonic() + seconds
            save(output, "status.json", {"state": "ready", "minutes": args.tune_minutes})
            print(f"Tuning session ready in {output}.", flush=True)
            indexes = count()

            def stopping():
                return time.monotonic() >= deadline or (output / "stop").exists()

            while not stopping():
                queue = sorted((output / "queue").glob("*.json"))
                if not queue:
                    time.sleep(0.25)
                    continue
                for request in queue:
                    if stopping():
                        break
                    job = output / "jobs" / request.stem
                    if job.exists():
                        request.unlink()
                        continue
                    job.mkdir()
                    request.rename(job / "request.json")
                    try:
                        data = json.loads((job / "request.json").read_text())
                        template, base = configs[data["backend"]]
                        parameters = data["parameters"]
                        normalized = tuning_config({"profile": base["dpdk_profile"]}, parameters)
                        size = parameters["size"]
                        repetitions = data["repetitions"]
                        if type(repetitions) is not int or repetitions < 1:
                            raise ValueError("Use a positive repetition count.")
                    except (KeyError, ValueError, TypeError, AttributeError) as error:
                        save(job, "status.json", {"state": "rejected", "error": str(error)})
                        continue
                    dest = job / "measurements"
                    dest.mkdir()
                    config = dict(base, sizes=[size], repetitions=repetitions, dpdk_profile=normalized["profile"],
                                  environment=dict(base["environment"], NCCL_BUFFSIZE=str(normalized["nccl_buffer_bytes"])))
                    save(dest, "config.json", config)
                    save(job, "status.json", {"state": "running"})
                    rows = []
                    try:
                        for repetition in range(1, repetitions + 1):
                            if stopping():
                                break
                            trial = dest / f"{size}-{repetition}"
                            trial.mkdir()
                            service(next(indexes), job={"template": template, "parameters": parameters},
                                    destination=trial)
                            logs = [trial / f"rank{i}.log" for i in range(len(hosts))]
                            rows.extend((size, repetition, *sample) for sample in ring.read_trial(logs, config, size))
                            ring.write_trials(dest, rows)
                            print(f"Verified {request.stem}, trial {repetition}/{repetitions}.", flush=True)
                    except (TrialFailed, ValueError) as error:
                        save(job, "status.json", {"state": "failed", "error": str(error)})
                        continue
                    except (RuntimeError, OSError, subprocess.SubprocessError) as error:
                        save(job, "status.json", {"state": "failed", "error": str(error)})
                        raise
                    save(job, "status.json", {"state": "done" if len(rows) == 2 * repetitions else "stopped"})
            save(output, "status.json", {"state": "restoring"})
    except (Exception, KeyboardInterrupt, SystemExit) as error:
        save(output, "status.json", {"state": "ended_early", "error": str(error)})
        raise
    save(output, "status.json", {"state": "closed"})
    print(f"Tuning session closed in {output}.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("session", type=Path)
    parser.add_argument("name")
    parser.add_argument("--backend", choices=("software", "memfd"), default="memfd")
    parser.add_argument("--size", type=int, default=64 * 2**20)
    parser.add_argument("--buffer-mib", type=int, choices=BUFFER_MIB, default=4)
    parser.add_argument("--repetitions", type=int, default=3)
    for key in ("qps", "workers", "send-window", "tx-burst"):
        parser.add_argument(f"--{key}", type=int)
    args = parser.parse_args()
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_-]{0,63}", args.name):
        parser.error("Use a name of 1–64 letters, digits, underscores or hyphens.")
    try:
        state = json.loads((args.session / "status.json").read_text())["state"]
        if state not in ("starting", "ready") or (args.session / "stop").exists():
            raise ValueError(f"The tuning session is {state}.")
        if (args.session / "jobs" / args.name).exists():
            raise ValueError(f"A tuning job named {args.name} already exists.")
        parameters = {key: getattr(args, key) for key in
                      ("size", "buffer_mib", "qps", "workers", "send_window", "tx_burst")
                      if getattr(args, key) is not None}
        save(args.session / "queue", f"{args.name}.json", dict(backend=args.backend, parameters=parameters,
                                                             repetitions=args.repetitions), exclusive=True)
    except (OSError, ValueError, KeyError) as error:
        parser.exit(1, f"{error}\n")
    print(f"Queued {args.name}.")


if __name__ == "__main__":
    main()
