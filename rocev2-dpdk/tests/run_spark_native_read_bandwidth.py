#!/usr/bin/env python3
"""Measure the native READ bandwidth controls for the one-way and ring charts."""

import argparse
from collections import defaultdict
from contextlib import ExitStack
from dataclasses import dataclass
import json
import math
from pathlib import Path
import re
import shlex
import socket
import subprocess
import sys
import tempfile
import time
import uuid

import check_spark_bandwidth as bw
import check_spark_native_bandwidth as native
from run_spark_read_bandwidth import SSH, endpoint_pairs

REPO = Path(__file__).resolve().parents[2]
PERFTEST = REPO / ".perftest/bin/ib_read_bw"
HELPER = Path(__file__).with_name("native_latency_port.py")
CASES = ("same", "split", "ring")
SIZE = 1 << 20
MARGIN_SECONDS = 8
SAMPLE_SECONDS = {False: 4, True: 10}

sys.path.insert(0, str(REPO))
from rdma_bench import Job, MODES, parse_output


class DisjointSampleWindows(bw.CycleError):
    pass


@dataclass(frozen=True)
class Endpoint:
    host: str
    port: native.Port


def rails_for(cases):
    rails = {}
    subnet = 0
    for case in cases:
        edges = endpoint_pairs("ring" if case == "ring" else f"{case}-1500")
        if case == "ring":
            # Bidirectional perftest measures both directions on each cable.
            edges = edges[:4]
        rails[case] = []
        for pair in edges:
            endpoints = []
            for index, end in enumerate(pair, 1):
                host, pci, interface, _ = end.link
                endpoints.append(Endpoint(host, native.Port(pci, interface, f"198.19.40.{subnet + index}")))
            rails[case].append(tuple(endpoints))
            subnet += 4
    return rails


def preflight(commands, rails):
    ports = defaultdict(set)
    for pairs in rails.values():
        for pair in pairs:
            for end in pair:
                ports[end.host].add(end.port)
    native.verify_version(commands, "spark-04", PERFTEST)
    for host, local in sorted(ports.items()):
        bw.require_idle(commands, host)
        commands.run(host, "strace", "--version")
        host_ips = commands.run(host, "ip", "-o", "-4", "address", "show")
        for interface in sorted({port.interface for port in local}):
            managed = commands.run(host, "nmcli", "-g", "GENERAL.NM-MANAGED", "device", "show", interface)
            bw.require(managed.strip() in ("yes", "no"), f"{host} {interface}: unknown NetworkManager ownership")
        for port in sorted(local, key=lambda p: p.address):
            link = bw.verify_link(commands, (host, port.pci, port.interface, port.address), require_data_ip=False)
            bw.require((link["ethernet_mtu"], link["link_mbps"]) == (1500, 100000),
                       f"{host} {port.interface}: expected an idle 100G data port at MTU 1500")
            bw.require(not re.search(rf"\s{re.escape(port.address)}/", host_ips),
                       f"{host}: temporary address {port.address} is already configured")
    return ports


def stage_inputs(commands, output, mtu, ports):
    stages = {}
    digest = commands.run("spark-04", "sha256sum", "--", PERFTEST).split()[0]
    for host, local in sorted(ports.items()):
        stage = commands.run(host, "mktemp", "-d", "/tmp/ocs-native-read-bw.XXXXXXXX").strip()
        bw.require(re.fullmatch(r"/tmp/ocs-native-read-bw\.[A-Za-z0-9]{8}", stage), "unexpected staging path")
        stages[host] = Path(stage)
        plan = output / f"{host}-plan.json"
        plan.write_text(json.dumps(dict(host=commands.run(host, "hostname", "-s").strip(), mtu=mtu,
                                        ports=[(p.interface, p.pci, p.address)
                                               for p in sorted(local, key=lambda p: p.address)]), indent=2) + "\n")
        subprocess.run(["scp", "-q", "-o", "BatchMode=yes", str(plan), str(HELPER), str(PERFTEST), f"{host}:{stage}/"],
                       check=True, timeout=25)
        native.verify_version(commands, host, Path(stage) / PERFTEST.name)
        bw.require(commands.run(host, "sha256sum", Path(stage) / PERFTEST.name).split()[0] == digest,
                   f"{host}: perftest binary differs")
    (output / "binary.sha256").write_text(digest + "\n")
    return stages


def apply(host, token, stage):
    print(f"{host}: temporarily enable hardware RoCE on the benchmark ports", flush=True)
    command = shlex.join(("sudo", "/usr/bin/systemd-run", "--quiet", f"--unit={token}",
                         "--property=RuntimeMaxSec=900", "--property=TimeoutStopSec=90", "/usr/bin/python3", "-I",
                         str(stage / HELPER.name), "--bandwidth", token, str(stage / "finish"),
                         str(stage / f"{host}-plan.json")))
    subprocess.run([*SSH, "-tt", host, command], check=True)


def wait_state(commands, host, token, marker):
    script = '''set -eu
for ((i=0; i<110; i++)); do
    if test -f "$1/$2"; then exit 0; fi
    status=$(systemctl show -p ActiveState --value "$3.service")
    if [[ "$status" == failed || "$status" == inactive ]]; then break; fi
    sleep .5
done
printf 'Check journalctl -u %s and state in %s\n' "$3" "$1" >&2
exit 1'''
    commands.run(host, "bash", "-c", script, "native-state", f"/run/{token}", marker, token, timeout=58)


def restore(commands, host, token, stage, output):
    commands.run(host, "touch", stage / "finish")
    loaded = commands.run(host, "sh", "-c", 'systemctl show -p LoadState --value "$1" || :',
                          "native-load-state", f"{token}.service").strip()
    if loaded == "not-found" and not commands.run(host, "sh", "-c", 'test ! -d "$1" || echo present',
                                                   "native-state-dir", f"/run/{token}").strip():
        return
    wait_state(commands, host, token, "restored")
    for name in ("before.json", "after.json"):
        (output / f"{host}-{name}").write_text(commands.run(host, "cat", f"/run/{token}/{name}"))


def read_ready_port(commands, host, port, mtu):
    deadline = time.monotonic() + 35
    while True:
        try:
            return native.read_port(commands, host, port, mtu=mtu)
        except bw.CycleError:
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.4)


def perftest_args(end, peer, port, live, binary, *, ring):
    info = live[end]
    pmtu = {1500: 1024, 4200: 4096}[info["mtu"]]
    duration = SAMPLE_SECONDS[ring] + 2 * MARGIN_SECONDS
    cpu = "5" if end.port.pci.startswith("0000:") else "16"
    argv = ["taskset", "-c", cpu, str(binary), "-d", info["device"], "-i", "1", "-x", str(info["gid_index"]),
            "-c", "RC", "-m", str(pmtu), "-p", str(port), "-s", str(SIZE), "-q", "1" if ring else "16",
            "-t", "128", "-D", str(duration), "-f", str(MARGIN_SECONDS), "-F", "-N", "--report_gbits",
            "--perform_warm_up", f"--bind_source_ip={end.port.address}"]
    if ring:
        argv += ["-b", "--report-both"]
    if peer:
        argv.append(peer.port.address)
    return argv


def parse_rate(path, info, *, ring):
    text = path.read_text()
    pmtu = {1500: 1024, 4200: 4096}[info["mtu"]]
    expected = {"Device": info["device"], "Number of qps": 1 if ring else 16, "Connection type": "RC",
                "Mtu": f"{pmtu}[B]", "GID index": info["gid_index"]}
    for field, value in expected.items():
        bw.require(re.search(rf"{re.escape(field)}\s*:\s*{re.escape(str(value))}(?:\s|$)", text),
                   f"{path}: missing {field} {value}")
    job = Job("native-read", MODES[1 if ring else 0], SIZE, "measured",
              direction="both" if ring else "client_to_server")
    return parse_output(text, job)


def clock_offset(commands, host):
    readings = []
    for _ in range(3):
        before = time.time_ns() // 1000
        remote = int(commands.run(host, "date", "+%s%6N"))
        after = time.time_ns() // 1000
        readings.append((remote - after, remote - before))
    return min(readings, key=lambda interval: interval[1] - interval[0])


def run_trial(commands, output, pairs, live, stages, *, ring):
    output.mkdir()
    offsets = {host: clock_offset(commands, host) for host in {ep.host for pair in pairs for ep in pair}}
    jobs = {}
    with ExitStack() as stack:
        def launch(end, peer, index, side):
            name = f"{index}-{side}"
            stage = stages[end.host]
            log = output / f"{name}.log"
            trace = stage / f"{output.name}-{name}.strace"
            argv = perftest_args(end, peer, 29840 + index, live, stage / PERFTEST.name, ring=ring)
            command = shlex.join(("timeout", "-k", "2s", "49s", "strace", "-ttt", "-e", "trace=setitimer",
                                  "-e", "signal=SIGALRM", "-o", str(trace), *argv))
            child = stack.enter_context(subprocess.Popen([*SSH, "-T", end.host, command],
                                        stdout=stack.enter_context(log.open("w")), stderr=subprocess.STDOUT,
                                        stdin=subprocess.DEVNULL))
            jobs[name] = child, end, log, trace

        for index, (_, responder) in enumerate(pairs):
            launch(responder, None, index, "responder")
        deadline = time.monotonic() + 12
        for index, (_, responder) in enumerate(pairs):
            port = 29840 + index
            while time.monotonic() < deadline:
                bw.require(jobs[f"{index}-responder"][0].poll() is None, f"{responder.host}: perftest listener exited")
                listeners = commands.run(responder.host, "ss", "-H", "-ltn", "sport", "=", f":{port}").splitlines()
                if any(line.split()[3] == f"{responder.port.address}:{port}" for line in listeners):
                    break
                time.sleep(0.2)
            else:
                raise RuntimeError(f"{responder.host}: native READ listener did not bind")
        for index, (requester, responder) in enumerate(pairs):
            launch(requester, responder, index, "requester")
        failures = [name for name, (child, *_) in jobs.items() if child.wait(timeout=53)]
        bw.require(not failures, f"perftest failed on {', '.join(failures)}. See {output}")

    values, windows = {}, []
    for index, _ in enumerate(pairs):
        sides = ("requester", "responder") if ring else ("requester",)
        reports = {}
        for side in sides:
            name = f"{index}-{side}"
            _, end, log, trace = jobs[name]
            content = commands.run(end.host, "cat", trace)
            (output / f"{name}.strace").write_text(content)
            window = native.parse_windows(content, sample_us=SAMPLE_SECONDS[ring] * 1_000_000)
            windows.append((window, offsets[end.host]))
            reports[side] = parse_rate(log, live[end], ring=ring)
        if ring:
            a, b = (reports[side] for side in sides)
            bw.require(all(math.isclose(a[x]["average_gbps"], b[y]["average_gbps"], rel_tol=0.01, abs_tol=0.1)
                           for x, y in (("local", "remote"), ("remote", "local"), ("aggregate", "aggregate"))),
                       f"link {index}: perftest endpoint rates disagree")
        else:
            measured = reports["requester"]["aggregate"]
            native.verify_rate({"payload_gbps": measured["average_gbps"], "iterations": measured["iterations"]},
                               window, index)
        values[str(index)] = reports

    load_start = max(w["load_start_us"] - lo for w, (lo, _) in windows)
    load_end = min(w["load_end_us"] - hi for w, (_, hi) in windows)
    sample_start = min(w["sample_start_us"] - hi for w, (_, hi) in windows)
    sample_end = max(w["sample_end_us"] - lo for w, (lo, _) in windows)
    overlap = min(w["sample_end_us"] - hi for w, (_, hi) in windows) - max(
        w["sample_start_us"] - lo for w, (lo, _) in windows)
    if not (load_start <= sample_start < sample_end <= load_end and overlap > 0):
        raise DisjointSampleWindows("perftest sample windows were outside the all-links load interval")
    aggregate = sum(reports["requester"]["aggregate"]["average_gbps"] for reports in values.values())
    bw.require(0 < aggregate <= len(pairs) * (200 if ring else 100), "native READ goodput exceeds the link rate")
    return dict(sample_overlap_us=overlap, payload_gbps=aggregate, rails=values)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--mtu", required=True, type=int, choices=(1500, 4200))
    parser.add_argument("--case", action="append", choices=CASES)
    parser.add_argument("--samples", type=int, default=3)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    if socket.gethostname().split(".")[0] != "spark-7e64" or args.samples < 1:
        parser.error("run on Spark-04 with a positive sample count")
    if not args.check and not sys.stdin.isatty():
        parser.error("run in a terminal for the hardware port setup sudo prompts")
    cases = rails_for(tuple(dict.fromkeys(args.case or CASES)))
    with tempfile.TemporaryDirectory(prefix="ocs-spark-native-read-") as sockets:
        commands = bw.Commands(sockets)
        ports = preflight(commands, cases)
        if args.check:
            print(f"Native READ preflight passed for {', '.join(cases)} at MTU {args.mtu}")
            return
        args.output.mkdir(parents=True)
        stages = stage_inputs(commands, args.output, args.mtu, ports)
        token = "ocs-native-read-bw-" + uuid.uuid4().hex[:12]
        with ExitStack() as cleanup:
            for host, stage in stages.items():
                cleanup.callback(restore, commands, host, token, stage, args.output)
                apply(host, token, stage)
            for host in ports:
                wait_state(commands, host, token, "ready")
            live = {Endpoint(host, port): read_ready_port(commands, host, port, args.mtu)
                    for host, local in ports.items() for port in local}
            for case, pairs in cases.items():
                for requester, responder in pairs:
                    commands.run(requester.host, "ping", "-n", "-I", requester.port.address, "-M", "do",
                                 "-s", args.mtu - 28, "-c", 1, "-W", 3, responder.port.address)
                directory = args.output / case
                directory.mkdir()
                report = dict(operation="read", transport="hardware", case=case, ethernet_mtu=args.mtu,
                              sample_seconds=SAMPLE_SECONDS[case == "ring"], margin_seconds=MARGIN_SECONDS, trials=[])
                for sample in range(1, args.samples + 1):
                    try:
                        result = run_trial(commands, directory / f"{case}-{sample}", pairs, live, stages,
                                           ring=case == "ring")
                    except DisjointSampleWindows:
                        print(f"{case}: retrying trial {sample} after disjoint sampling windows", flush=True)
                        result = run_trial(commands, directory / f"{case}-{sample}-retry", pairs, live, stages,
                                           ring=case == "ring")
                    report["trials"].append(result)
                    bw.save_report(directory, report)
                    print(f"{case} READ at MTU {args.mtu}, trial {sample}: {result['payload_gbps']:.2f} Gb/s", flush=True)


if __name__ == "__main__":
    main()
