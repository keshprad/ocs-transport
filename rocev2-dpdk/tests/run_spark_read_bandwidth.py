#!/usr/bin/env python3
"""Measure READ goodput on the installed one-way and four-Spark bandwidth profiles."""

import argparse
from contextlib import ExitStack
from dataclasses import dataclass
import hashlib
import json
import math
import os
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
import check_spark_ring_bandwidth as ring
from spark_read_bandwidth_units import (
    BINARIES, IDLE_STATES, RELEASE_ROOT, parse_command, read_args, service_command,
)


ROOT = Path(__file__).resolve().parents[1]
ONE_WAY_PORTS = {
    "same-1500": (29025, 29026), "split-1500": (29025, 29027),
    "same-4200": (29040, 29041), "split-4200": (28998, 29028),
}
CASE_NAMES = (*ONE_WAY_PORTS, "ring")
RING_PROFILES = ("inline", "default", "memfd")
HOSTS = ("spark-04", "spark-01", "spark-02", "spark-03")
SSH = ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=8"]
RING_COUNTER_PORTS = {host: ("enp1s0f0np0", "enP2p1s0f1np1") for host in HOSTS}


@dataclass(frozen=True)
class Endpoint:
    link: tuple[str, str, str, str]
    unit: str
    role: str
    port: int
    mtu: int
    ring_profile: str = "inline"

    @property
    def host(self):
        return self.link[0]

    @property
    def is_ring(self):
        return self.unit.startswith("ocs-roce-ring-verbs-")

    @property
    def name(self):
        return self.unit.removeprefix("ocs-roce-").removesuffix(".service")

    @property
    def settings(self):
        return bw.Profile(self.port, 16, 4, aggregate=True, ethernet_mtu=self.mtu,
                          pmtu=4096 if self.mtu == 4200 else 1024,
                          app_mode="memfd-gather" if self.ring_profile == "memfd" else "mr-gather",
                          prefault_app=True, hugepages=self.mtu == 4200)

    @property
    def command_options(self):
        return dict(reverse=not self.is_ring, inline=self.is_ring and self.ring_profile == "inline",
                    memfd=self.ring_profile == "memfd")

    @property
    def shared_hugepages(self):
        return self.settings.hugepages

    @property
    def label(self):
        return f"{self.host} {self.unit}"


def ring_endpoint(host, placement, role, port, ip, profile):
    right = (placement == "reverse") == (role == "tx")
    pci = "0002:01:00.1" if right else "0000:01:00.0"
    interface = "enP2p1s0f1np1" if right else "enp1s0f0np0"
    return Endpoint((host, pci, interface, ip), f"ocs-roce-ring-verbs-{placement}-{role}.service",
                    role, port, 4200, profile)


def endpoint_pairs(case, *, ring_profile="inline"):
    if case == "ring":
        # Stock service names encode which PCIe path drives the peer link.
        paths = (
            ("reverse", ("spark-01", 29132, "10.61.0.21"), ("spark-02", 29132, "10.61.0.22")),
            ("reverse", ("spark-02", 29133, "10.61.0.13"), ("spark-03", 29414, "198.18.94.3")),
            ("reverse", ("spark-03", 29413, "198.18.94.4"), ("spark-04", 29133, "10.61.0.14")),
            ("reverse", ("spark-04", 29131, "10.61.0.17"), ("spark-01", 29131, "10.61.0.18")),
            ("forward", ("spark-02", 28874, "10.61.0.10"), ("spark-01", 28874, "10.61.0.9")),
            ("forward", ("spark-03", 29403, "198.18.94.2"), ("spark-02", 28873, "10.61.0.1")),
            ("forward", ("spark-04", 28873, "10.61.0.2"), ("spark-03", 29404, "198.18.94.1")),
            ("forward", ("spark-01", 28875, "10.61.0.6"), ("spark-04", 28875, "10.61.0.5")),
        )
        return [(ring_endpoint(tx, placement, "tx", tx_port, tx_ip, ring_profile),
                 ring_endpoint(rx, placement, "rx", rx_port, rx_ip, ring_profile))
                for placement, (tx, tx_port, tx_ip), (rx, rx_port, rx_ip) in paths]
    # Reverse the requester and responder so the two payload streams still leave Spark-04.
    topology, mtu = case.split("-")
    paths = (bw.PORTS, bw.SECOND_RAIL if topology == "same" else bw.SECOND_QSFP)
    pairs = []
    for rail, (path, port) in enumerate(zip(paths, ONE_WAY_PORTS[case], strict=True), 1):
        unit = f"ocs-roce-one-way-verbs-{case}-{rail}.service"
        tx_link = path["rx"]
        if rail == 1 or topology == "same":
            tx_link = ("spark-03", *tx_link[1:])
        pairs.append((Endpoint(tx_link, unit, "tx", port, int(mtu)),
                      Endpoint(path["tx"], unit, "rx", port, int(mtu))))
    return pairs


def pool_for(host, case):
    if case == "ring":
        return bw.PoolService(host, "ocs-roce-ring-two-way-pool.service")
    topology = case.split("-")[0]
    if host == "spark-03":
        return bw.PoolService(host, f"ocs-roce-one-way-verbs-current-{topology}-pool.service")
    profile = "same-cable-jumbo" if topology == "same" else "two-qsfp-jumbo"
    return bw.PoolService(host, f"ocs-roce-bw-{profile}-pool.service")


def preflight(commands, case_pairs, sockets):
    hosts = {endpoint.host for pairs in case_pairs.values() for pair in pairs for endpoint in pair}
    for host in sorted(hosts):
        bw.require_idle(commands, host)
        bw.verify_deployed_file(commands, host, RELEASE_ROOT)
        options = commands.run(host, "findmnt", "--noheadings", "--output", "OPTIONS",
                               "--target", RELEASE_ROOT).strip().split(",")
        bw.require("noexec" not in options and "rw" in options,
                   f"{host}: {RELEASE_ROOT} must allow staging and executing the READ binaries")
        commands.run(host, "test", "-c", "/dev/roce_mr")
        bw.require(commands.run(host, "cat", bw.HUGEPAGE_COUNT).strip() == "0",
                   f"{host}: 2 MiB pages are in use")
    for case, pairs in case_pairs.items():
        for pair in pairs:
            for endpoint in pair:
                bw.verify_service_access(commands, endpoint)
                live = commands.properties(endpoint, "LoadState", "ActiveState", "User", "ExecStart", "BindsTo")
                bw.require(live["LoadState"] == "loaded" and live["ActiveState"] in IDLE_STATES and
                           live["User"] == "ocs-roce-native", f"{endpoint.label}: unexpected unit state")
                profile = endpoint.settings
                argv = parse_command(live["ExecStart"])
                start = argv.index("--") + 1
                _, pci, _, ip = endpoint.link
                device = "${ROCE_PEER_VF}" if endpoint.is_ring and endpoint.role == "rx" else pci
                stock_role = endpoint.role if endpoint.is_ring else {"tx": "rx", "rx": "tx"}[endpoint.role]
                expected = [stock_role, str(profile.write_bytes), bw.LOOPBACK, str(endpoint.port), ip,
                            str(profile.pmtu), device]
                bw.require(argv[start:start + 7] == expected, f"{endpoint.label}: unexpected stock data path")
                for option, value in (("--writes", profile.writes), ("--workers", profile.workers),
                                      ("--qps", profile.qps), ("--tx-burst", profile.tx_burst)):
                    bw.require(argv[argv.index(option) + 1] == str(value), f"{endpoint.label}: unexpected {option}")
                service_command(read_args(argv, **endpoint.command_options))
                link = bw.verify_link(commands, endpoint.link, require_data_ip=False)
                bw.require((link["ethernet_mtu"], link["link_mbps"]) == (1500, 100000),
                           f"{endpoint.label}: expected idle 100G link at MTU 1500")
                if profile.hugepages:
                    pool = pool_for(endpoint.host, case)
                    bw.require(pool.unit in live["BindsTo"].split(), f"{endpoint.label}: missing hugepage pool")
                    bw.verify_service_access(commands, pool)
        with ring.control_tunnels(commands, sockets, pairs, hosts=HOSTS):
            # Check the receiver bind while every SSH forwarding listener is active.
            for _, receiver in pairs:
                commands.run(receiver.host, "python3", "-c",
                             "import socket, sys; socket.create_server(('127.0.0.1', int(sys.argv[1]))).close()",
                             receiver.port)
        if case == "ring":
            for host, interfaces in RING_COUNTER_PORTS.items():
                for interface in interfaces:
                    counters = commands.run(host, "taskset", "-c", "19", "ethtool", "-S", interface)
                    bw.require(re.search(r"^\s*rx_4096_to_8191_bytes_phy: \d+$", counters, re.M),
                               f"{host} {interface}: WRITE ring's physical RX histogram is unavailable")
        print(f"{case}: preflight passed, including the READ commands and control ports", flush=True)


def stage_hosts(commands, case_pairs, output):
    sha256 = {name: hashlib.sha256((ROOT / name).read_bytes()).hexdigest() for name in BINARIES}
    units = {}
    for pairs in case_pairs.values():
        for pair in pairs:
            for endpoint in pair:
                units.setdefault(endpoint.host, {})[endpoint.unit] = endpoint.command_options
    stages = {}
    for host, services in units.items():
        stage = commands.run(host, "mktemp", "-d", "/tmp/ocs-read-bw.XXXXXXXX").strip()
        if not re.fullmatch(r"/tmp/ocs-read-bw\.[A-Za-z0-9]{8}", stage):
            raise ValueError(f"unexpected staging directory on {host}")
        stages[host] = stage
        commands.run(host, "mkdir", f"{stage}/provider")
        manifest = output / f"{host}-units.json"
        manifest.write_text(json.dumps(dict(units=services, sha256=sha256), indent=2) + "\n")
        for source, destination in ((manifest, "units.json"),
                                    (Path(__file__).with_name("spark_read_bandwidth_units.py"), "units.py"),
                                    *((ROOT / name, name) for name in BINARIES)):
            subprocess.run(["scp", "-q", "-o", "BatchMode=yes", str(source), f"{host}:{stage}/{destination}"],
                           timeout=30, check=True)
    return stages


def privileged(host, stage, tag, action):
    command = shlex.join(("sudo", "/usr/bin/python3", "-I", f"{stage}/units.py", action, tag, stage))
    print(f"{host}: {action} temporary READ benchmark profile", flush=True)
    subprocess.run([*SSH, "-tt", host, command], check=True)


def parse_read(endpoint, messages):
    (summary,) = [line for line in messages if line.startswith("BANDWIDTH ")]
    fields = dict(token.split("=", 1) for token in summary.split()[1:])
    profile = endpoint.settings
    total = profile.payload
    expected = {"operation": "read", "read_depth": "1", "role": endpoint.role, "payload_bytes": str(total),
                "qps": str(profile.qps), "workers": str(profile.workers), "writes": str(profile.writes),
                "tx_mode": "copy" if endpoint.role == "tx" else "scatter-gather"}
    bw.require(all(fields.get(key) == value for key, value in expected.items()),
               f"{endpoint.label}: unexpected READ profile: {summary}")
    elapsed = int(fields["elapsed_ns"])
    bw.require(elapsed > 0 and int(fields["start_ns"]) > 0 and
               math.isclose(float(fields["payload_gbps"]), total * 8 / elapsed, abs_tol=0.000501),
               f"{endpoint.label}: inconsistent goodput result")
    (stats,) = [line for line in messages if line.startswith("PORT_STATS ")]
    fields["port_stats"] = {key: int(value) for key, value in
                            (field.split("=", 1) for field in stats.split()[1:])}
    bw.require(not any(fields["port_stats"][name] for name in ("rx_errors", "tx_errors", "rx_nombuf")) and
               not any(line.startswith("MLX5_RX_ERROR ") for line in messages),
               f"{endpoint.label}: port errors, {stats}")
    if endpoint.role == "tx":
        (retries,) = [match[1] for line in messages if
                      (match := re.fullmatch(rf"READ complete: {total} bytes verified, {profile.packets} response packets, (\d+) retries", line))]
        fields["retries"] = int(retries)
        suffix = " via libibverbs" if profile.native_mr else ""
        marker = f"Application observed {profile.writes} READ completions per QP{suffix}"
        bw.require(marker in messages, f"{endpoint.label}: no application READ completions for {profile.app_mode}")
    else:
        mapping = "DMA-BUF" if profile.native_mr else "DMA"
        bw.require(f"READ served: {total} bytes" in messages and
                   f"Application {mapping} region mapped for scatter/gather TX ({total} bytes)" in messages,
                   f"{endpoint.label}: no verified scatter/gather READ responder")
    return fields


def active_ring_goodput(output, sample, timing, active_start, active_end):
    """Use the same common-interval physical histogram metric as the WRITE slide."""
    rates = {}
    for host, interfaces in RING_COUNTER_PORTS.items():
        gate = timing[host]
        epoch = gate["sender_gate_ns"] - ring.GATE_LEAD_NS
        log = output / f"{sample}-{host}-gate.log"
        counters = [json.loads(line) for line in log.read_text().splitlines() if line.startswith("{")]
        for interface in interfaces:
            rows = [row for row in counters if row["interface"] == interface]
            bw.require(len(rows) == 5, f"{host} {interface}: expected five RX histogram samples")
            first, last = rows[0], rows[-1]
            earliest = gate["controller_sent_ns"] + first["start_ns"] - epoch
            latest = gate["controller_received_ns"] + last["end_ns"] - epoch
            bw.require(active_start <= earliest < latest <= active_end,
                       f"{host} {interface}: RX histogram samples fell outside the shared data interval")
            packets = last["data_packets"] - first["data_packets"]
            elapsed = (last["start_ns"] + last["end_ns"] - first["start_ns"] - first["end_ns"]) / 2
            bw.require(elapsed > 0 and 0 < packets * 4096 * 8 / elapsed <= 100,
                       f"{host} {interface}: invalid physical READ rate")
            rates[f"{host}/{interface}"] = packets * 4096 * 8 / elapsed
    return {"ring_gbps": sum(rates.values()), "port_gbps": rates}


def run_trial(commands, output, sample, pairs, *, with_vfs):
    senders, responders = zip(*pairs)
    invocations = {}
    try:
        if with_vfs:
            # The two VFs on a host are configured one after the other.
            by_host = [[ep for ep in responders if ep.host == host] for host in HOSTS]
            for group in zip(*by_host, strict=True):
                ring.start_group(commands, group, invocations, timeout=75)
        else:
            ring.start_group(commands, responders, invocations, timeout=75)
        deadline = time.monotonic() + 90
        for endpoint in responders:
            bw.wait_endpoint(commands, endpoint, invocations[endpoint], deadline, ready=True)
            bw.verify_loopback_listener(commands, endpoint.host, endpoint.port)
        timing = ring.release_ring(commands, output, sample, invocations, senders=senders, timeout=90,
                                   counter_ports=RING_COUNTER_PORTS if with_vfs else None)
        results = {}
        deadline = time.monotonic() + 120
        for endpoint in (*senders, *responders):
            messages = bw.wait_endpoint(commands, endpoint, invocations[endpoint], deadline)
            ring.log_path(output, sample, endpoint).write_text("\n".join(messages) + "\n")
            results[endpoint] = parse_read(endpoint, messages)
        # Each requester times its completed payload. Translate its monotonic time
        # through the gate exchange before combining rates from different hosts.
        starts, finishes, durations = [], [], []
        for endpoint in senders:
            result = results[endpoint]
            gate = timing[endpoint.host]
            delay = int(result["start_ns"]) - gate["sender_gate_ns"]
            bw.require(delay >= 0, f"{endpoint.label}: requester started before its gate release")
            start = [gate[key] + delay + ring.GATE_LEAD_NS for key in ("controller_sent_ns", "controller_received_ns")]
            duration = int(result["elapsed_ns"])
            starts.append(start)
            finishes.append([value + duration for value in start])
            durations.append(duration)
        active_start = max(end for _, end in starts)
        active_end = min(start for start, _ in finishes)
        overlap = active_end - active_start
        bw.require(overlap > 0, "READ requester timing windows did not overlap")
        longest = max(end for _, end in finishes) - min(start for start, _ in starts)
        shortest = max(max(durations), max(start for start, _ in finishes) - min(end for _, end in starts))
        total = sum(ep.settings.payload for ep in senders)
        trial = {
            "verified_payload_bytes": total, "gate": timing, "overlap_lower_bound_ns": overlap,
            "aggregate_payload_gbps_bounds": [total * 8 / longest, total * 8 / shortest],
            "links": {f"{rx.host}-to-{tx.host}-{tx.port}": {"requester": results[tx], "responder": results[rx]}
                      for tx, rx in pairs},
        }
        if with_vfs:
            trial["active_interval"] = active_ring_goodput(output, sample, timing, active_start, active_end)
        return trial
    finally:
        ring.cleanup_invocations(commands, output, sample, invocations)


def run_case(case, pairs, commands, sockets, output, trials):
    with_vfs = case == "ring"
    mtu = pairs[0][0].mtu
    hosts = sorted({endpoint.host for pair in pairs for endpoint in pair})
    output.mkdir()
    report = dict(operation="read", case=case, ethernet_mtu=mtu,
                  tx_inline=pairs[0][0].command_options["inline"], trials=[])
    if with_vfs:
        report["ring_profile"] = pairs[0][0].ring_profile
    with ExitStack() as stack:
        stack.enter_context(ring.control_tunnels(commands, sockets, pairs, hosts=HOSTS))
        if mtu == 4200:
            for host in hosts:
                pool = pool_for(host, case)
                invocation = bw.start(commands, pool, timeout=165)
                stack.callback(bw.stop_pool, commands, pool, invocation)
        for pair in pairs:
            for endpoint in pair:
                link = bw.verify_link(commands, endpoint.link, require_data_ip=False)
                bw.require(link["ethernet_mtu"] == mtu and link["link_mbps"] == 100000,
                           f"{endpoint.label}: unexpected data port MTU or speed")
        for sample in range(1, trials + 1):
            print(f"{case}: READ trial {sample}/{trials}", flush=True)
            trial = run_trial(commands, output, sample, pairs, with_vfs=with_vfs)
            report["trials"].append(trial)
            bw.save_report(output, report)
            print(f"{case}: {trial['aggregate_payload_gbps_bounds']} Gb/s", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--case", action="append", choices=CASE_NAMES)
    parser.add_argument("--ring-profile", choices=RING_PROFILES, default="inline")
    parser.add_argument("--samples", type=int, default=5)
    parser.add_argument("--check", action="store_true", help="check the installed profiles without sudo prompts")
    parser.add_argument("--restore", action="store_true", help="restore the temporary overrides recorded in OUTPUT")
    args = parser.parse_args()
    if socket.gethostname().split(".")[0] != "spark-7e64" or args.samples < 1:
        parser.error("run on Spark-04 and select a positive sample count")
    if not args.check and not os.isatty(0):
        parser.error("run in a terminal for the scoped sudo prompts")
    if args.restore:
        recovery = json.loads((args.output / "recovery.json").read_text())
        for host, stage in recovery["hosts"].items():
            privileged(host, stage, recovery["tag"], "restore")
        return
    cases = tuple(dict.fromkeys(args.case or CASE_NAMES))
    with tempfile.TemporaryDirectory(prefix="ocs-read-bw-control-") as directory:
        sockets = Path(directory)
        commands = bw.Commands(sockets)
        case_pairs = {case: endpoint_pairs(case, ring_profile=args.ring_profile) for case in cases}
        preflight(commands, case_pairs, sockets)
        if args.check:
            return
        args.output.mkdir(parents=True)
        tag = "ocs-read-bw-" + uuid.uuid4().hex[:12]
        stages = stage_hosts(commands, case_pairs, args.output)
        (args.output / "recovery.json").write_text(json.dumps(dict(tag=tag, hosts=stages), indent=2) + "\n")
        with ExitStack() as cleanup:
            for host, stage in stages.items():
                cleanup.callback(privileged, host, stage, tag, "restore")
                privileged(host, stage, tag, "apply")
            for case, pairs in case_pairs.items():
                run_case(case, pairs, commands, sockets, args.output / case, args.samples)


if __name__ == "__main__":
    main()
