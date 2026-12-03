"""Collect the mixed hardware/DPDK READ series for slide 130."""
import argparse
from contextlib import ExitStack
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import secrets
import shlex
import socket
import subprocess
import sys
import tarfile
import tempfile
import time
from statistics import median

from plan import (DPDK_MTU, HOSTS, LAYOUTS, MACHINE, PATH_MTUS, PATHS, PEERS,
                  PHASES, QPS, SAMPLES, SIZE, WORKERS, WRITES)

SOURCE = Path(__file__).resolve().parent
DPDK = SOURCE.parents[1]
sys.path.insert(0, str(SOURCE.parent))
from check_spark_ring_bandwidth import GATE_LEAD_NS, coordinator, read_gate_event
from spark_services import Commands

BINARIES = {
    "bin/roce_write": DPDK / "roce_write",
    "bin/roce_app_write": DPDK / "roce_app_write",
    "bin/native_stream": SOURCE / "native_stream",
    "bin/libroce_dpdk-rdmav34.so": DPDK / "provider/libroce_dpdk-rdmav34.so",
}
SCRIPTS = {**{name: SOURCE / name for name in ("host.py", "plan.py", "dpdk_stream.py")},
           "native_latency_port.py": SOURCE.parent / "native_latency_port.py"}
SSH = ("-o", "BatchMode=yes", "-o", "ConnectTimeout=8", "-o", "ServerAliveInterval=5",
       "-o", "ServerAliveCountMax=2")


class Lab:
    def __init__(self, output, hardware_mtu):
        self.output = output
        self.hardware_mtu = hardware_mtu
        self.token = "ocs-mixed-read-" + secrets.token_hex(4)
        self.state = Path("/run", self.token)
        self.stages = {}
        self.tunnels = {}
        self.started = []

    def command(self, host, argv):
        if host == HOSTS[0]:
            return [str(arg) for arg in argv]
        channel = ("-S", str(self.tunnels[host])) if host in self.tunnels else ()
        return ["ssh", *SSH, *channel, host, shlex.join(map(str, argv))]

    def call(self, host, *argv, check=True, timeout=15):
        return subprocess.run(self.command(host, argv), stdin=subprocess.DEVNULL, capture_output=True,
                              text=True, check=check, timeout=timeout)

    def preflight(self):
        for source in BINARIES.values():
            if not source.is_file():
                raise FileNotFoundError(f"{source}: build the mixed READ binaries and provider first")
        info = {}
        probe = """
        set -eu
        hostname -s
        uname -r
        test -c /dev/roce_mr
        test -c /dev/infiniband/by-ibdev/uverbs-roce_dpdk0
        test -r /opt/ocs-roce-app-bw/8c5058a-aggregate/lib/librte_net_mlx5.so.24
        ldconfig -p | grep -F 'libibverbs.so.1' >/dev/null
        running="$(systemctl list-units --no-legend --plain --state=active,activating,deactivating
                    'ocs-mrc*' 'ocs-roce*' 'ocs-nccl*' 'ocs-mixed-read-*' 'ocs-native-read-bw-*')"
        contexts="$(rdma resource show ctx)"
        if [ -n "$running$contexts" ]; then
            printf 'Lab ports are in use on %s\n%s\n%s\n' "$(hostname -s)" "$running" "$contexts" >&2
            exit 1
        fi
        test "$(stat -f -c %S /dev/hugepages)" = 2097152
        test "$(cat /sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages)" = 0
        getent passwd ocs-roce-native >/dev/null
        """
        # Keep systemctl's service patterns on the same shell line.
        probe = probe.replace("activating,deactivating\n", "activating,deactivating ")
        for host in HOSTS:
            result = self.call(host, "bash", "-c", probe, check=False)
            if result.returncode:
                raise RuntimeError(result.stderr.strip() or f"{host} did not pass port preflight")
            machine, kernel = result.stdout.splitlines()
            if machine != MACHINE[host]:
                raise RuntimeError(f"{host} resolved to {machine}")
            info[host] = dict(hostname=machine, kernel=kernel)
            for _, *endpoints in PATHS:
                for endpoint in endpoints:
                    if endpoint.host != host:
                        continue
                    net = Path("/sys/class/net", endpoint.interface)
                    if self.call(host, "cat", net / "speed").stdout.strip() != "100000":
                        raise RuntimeError(f"{host}:{endpoint.interface} is not at 100 Gb/s")
                    if self.call(host, "cat", net / "mtu").stdout.strip() != "1500":
                        raise RuntimeError(f"{host}:{endpoint.interface} should start at MTU 1500")
            print(f"{host} preflight passed, kernel {kernel}", flush=True)
        return info

    def stage(self):
        inputs = {**BINARIES, **SCRIPTS}
        digests = {name: hashlib.sha256(path.read_bytes()).hexdigest() for name, path in inputs.items()}
        for host in HOSTS:
            value = self.call(host, "mktemp", "-d", "/tmp/ocs-mixed-read.XXXXXXXX").stdout.strip()
            if not re.fullmatch(r"/tmp/ocs-mixed-read\.[A-Za-z0-9]{8}", value):
                raise RuntimeError(f"{host}: invalid staging directory")
            stage = Path(value)
            self.stages[host] = stage
            self.call(host, "chmod", "0755", stage)
            self.call(host, "mkdir", "-m", "0755", stage / "bin")
            if host == HOSTS[0]:
                from shutil import copy2
                for name, source in inputs.items():
                    copy2(source, stage / name)
            else:
                for names, path in ((SCRIPTS, stage), (BINARIES, stage / "bin")):
                    subprocess.run(["scp", "-q", *SSH, *(str(inputs[name]) for name in names),
                                    f"{host}:{path}/"], check=True, timeout=35)
            hashes = self.call(host, "sha256sum", *(stage / name for name in digests))
            if [line.split()[0] for line in hashes.stdout.splitlines()] != list(digests.values()):
                raise RuntimeError(f"{host}: staged checksums did not match")
        return digests

    def start(self, phases):
        with open("/dev/tty", "r") as terminal:
            for host in HOSTS:
                stage = self.stages[host]
                command = [
                    "sudo", "-p", f"[sudo] password for %p on {host}: ", "--",
                    "/usr/bin/systemd-run", "--quiet", "--service-type=exec", f"--unit={self.token}",
                    "--property=RuntimeMaxSec=1590", "--property=TimeoutStopSec=90",
                    "/usr/bin/python3", "-I", str(stage / "host.py"), self.token, str(self.hardware_mtu), *phases,
                ]
                if host != HOSTS[0]:
                    command = ["ssh", "-tt", *SSH, host, shlex.join(command)]
                self.started.append(host)
                subprocess.run(command, stdin=terminal, check=True)
        self.wait_files([(host, self.state / "before.json") for host in HOSTS], timeout=35)
        for host in HOSTS[1:]:
            tunnel = self.stages[HOSTS[0]] / f"{host}.sock"
            ports = (port for port, *pair in PATHS if any(ep.host == host for ep in pair))
            forwards = [arg for p in ports for arg in ("-R", f"127.0.0.1:{p}:127.0.0.1:{p}")]
            subprocess.run(["ssh", "-fNT", "-M", "-S", str(tunnel), *SSH, "-o", "ExitOnForwardFailure=yes",
                            *forwards, host], timeout=15, check=True)
            self.tunnels[host] = tunnel

    def marker(self, hosts, name):
        for host in hosts:
            self.call(host, "touch", self.stages[host] / name)

    def ready(self, host, path, *, line=None):
        args = ("test", "-s", path) if line is None else ("grep", "-Fxq", line, path)
        return self.call(host, *args, check=False).returncode == 0

    def health(self, host):
        result = self.call(host, "cat", self.state / "failure.txt", check=False)
        if result.returncode == 0:
            detail = result.stdout.rstrip()
            (self.output / f"{host}-failure.txt").write_text(detail + "\n")
            raise RuntimeError(f"{host}: {detail.splitlines()[-1]}")
        if self.call(host, "systemctl", "is-active", "--quiet", self.token, check=False).returncode:
            raise RuntimeError(f"{host}: benchmark guard exited, inspect journalctl -u {self.token}")

    def wait_files(self, locations, *, timeout, line=None):
        deadline = time.monotonic() + timeout
        pending = list(locations)
        while pending and time.monotonic() < deadline:
            pending = [(host, path) for host, path in pending if not self.ready(host, path, line=line)]
            for host in set(host for host, _ in pending):
                self.health(host)
            if pending:
                time.sleep(.30)
        if pending:
            raise TimeoutError(f"Timed out waiting for {pending}")

    def save_trial(self, name, hosts):
        for host in hosts:
            stage = self.output / host
            stage.mkdir(exist_ok=True)
            target = self.state / name
            if self.call(host, "test", "-d", target, check=False).returncode:
                continue
            with tempfile.TemporaryFile() as archive:
                tar_cmd = self.command(host, ("tar", "-C", self.state, "-cf", "-", name))
                subprocess.run(tar_cmd, stdin=subprocess.DEVNULL, stdout=archive, check=True, timeout=30)
                archive.seek(0)
                with tarfile.open(fileobj=archive, mode="r:") as tar:
                    tar.extractall(stage, filter="data")

    def trial(self, phase, layout, sample, commands):
        name = f"{phase}-{layout}-{sample}"
        paths = LAYOUTS[layout]
        requesters = {}
        for port, _, requester in paths:
            requesters.setdefault(requester.host, []).append((port, requester))
        active = (*requesters, HOSTS[0])
        print(f"{name} {'steering check' if sample == 0 else 'bandwidth trial'}", flush=True)
        self.marker([HOSTS[0]], f"go-{name}")
        try:
            listeners = [(ep.host, self.state / name / str(port) / "worker.log") for port, ep, _ in paths]
            self.wait_files(listeners, timeout=115, line="control listener ready")
            with ExitStack() as gates:
                children = {}
                deadline = time.monotonic() + 125
                for host, pairs in requesters.items():
                    children[host] = gates.enter_context(coordinator(
                        commands, pairs[0][1], self.output / f"{name}-{host}-gate.log",
                        ports=",".join(str(port) for port, _ in pairs), timeout=125,
                    ))
                    read_gate_event(children[host], host, "LISTENING", deadline)
                self.marker(requesters, f"go-{name}")
                for host, child in children.items():
                    read_gate_event(child, host, "READY", deadline)
                timing = {}
                for host, child in children.items():
                    timing[host] = {"controller_sent_ns": time.monotonic_ns()}
                    child.stdin.write(b"G")
                for host, child in children.items():
                    timing[host]["sender_gate_ns"] = read_gate_event(child, host, "RELEASED", deadline)
                    timing[host]["controller_received_ns"] = time.monotonic_ns()
            self.wait_files([(host, self.state / name / "status.json") for host in active], timeout=220)
        finally:
            self.save_trial(name, active)
        return trial_summary(self.output, phase, layout, sample, timing, self.hardware_mtu)

    def phase(self, phase, layouts, check_only, commands):
        self.marker(HOSTS, f"begin-{phase}")
        self.wait_files([(host, self.state / f"ready-{phase}.json") for host in HOSTS], timeout=155)
        interfaces = {}
        for host in HOSTS:
            config = self.call(host, "cat", self.state / f"ready-{phase}.json").stdout
            (self.output / f"{host}-{phase}-ports.json").write_text(config)
            interfaces[host] = json.loads(config)
        for _, sender, receiver in PATHS:
            self.call(sender.host, "ping", "-q", "-I", sender.address, "-c", "2", "-w", "5", receiver.address)
            self.call(receiver.host, "ping", "-q", "-I", receiver.address, "-c", "2", "-w", "5", sender.address)
        for host in HOSTS:
            macs = {}
            for endpoint, peer in PEERS.items():
                if endpoint.host == host and endpoint.transport(phase) == "hw":
                    macs[endpoint.pci] = interfaces[peer.host][peer.pci]["mac"]
            self.call(host, "/usr/bin/python3", "-c", "import pathlib, sys; pathlib.Path(sys.argv[1]).write_text(sys.argv[2])",
                      self.stages[host] / f"peer-macs-{phase}.json", json.dumps(macs))
        for layout in layouts:
            smoke = self.trial(phase, layout, 0, commands)
            rows = [] if check_only else [self.trial(phase, layout, sample, commands)
                                           for sample in range(1, SAMPLES + 1)]
            yield layout, smoke, rows
        self.marker(HOSTS, f"end-{phase}")

    def restore(self):
        for host in self.started:
            try:
                self.marker([host], "finish")
            except (OSError, subprocess.SubprocessError) as exc:
                print(f"{host}: could not signal stop, {exc}", file=sys.stderr)
        failures = []
        for host in self.started:
            try:
                self.wait_restored(host)
            except (OSError, RuntimeError, subprocess.SubprocessError) as exc:
                failures.append(f"{host}: {exc}")
        for host, tunnel in self.tunnels.items():
            subprocess.run(["ssh", "-S", str(tunnel), "-O", "exit", host], check=False,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10)
        if failures:
            raise RuntimeError("Restoration needs verification on " + ", ".join(failures))

    def wait_restored(self, host):
        deadline = time.monotonic() + 80
        while time.monotonic() < deadline:
            if self.call(host, "test", "-f", self.state / "restored", check=False).returncode == 0:
                configs = {}
                for which in ("before", "after"):
                    data = self.call(host, "cat", self.state / f"{which}.json").stdout
                    configs[which] = json.loads(data)
                    (self.output / f"{host}-{which}.json").write_text(data)
                if configs["before"] != configs["after"]:
                    raise RuntimeError(f"port state differs in {self.state}")
                print(f"{host} port settings restored", flush=True)
                return
            active = not self.call(host, "systemctl", "is-active", "--quiet", self.token, check=False).returncode
            if not active:
                break
            time.sleep(.4)
        if not self.ready(host, self.state / "before.json"):
            # The guard writes this before it can change ports or the page pool.
            print(f"{host} guard exited before changing the ports", flush=True)
            return
        raise RuntimeError(f"check journalctl -u {self.token} and {self.state}")


def trial_summary(output, phase, layout, sample, timing, hardware_mtu):
    name = f"{phase}-{layout}-{sample}"
    count = SIZE * (1 if sample == 0 else WRITES) * QPS
    starts, ends, durations = [], [], []
    ports = []
    for port, responder, requester in LAYOUTS[layout]:
        data = {"control_port": port}
        for endpoint in (requester, responder):
            directory = output / endpoint.host / name / str(port)
            status = json.loads((directory.parent / "status.json").read_text())
            log = (directory / "worker.log").read_text()
            mode = endpoint.transport(phase)
            marker = f"READ served: {count} bytes"
            if endpoint.sender:
                marker = (f"READ complete: {count} bytes verified," if mode == "dpdk" else
                          f"READ complete: {count} bytes, native verbs completion, local verified")
            hardware_pmtu, dpdk_pmtu = PATH_MTUS[hardware_mtu], PATH_MTUS[DPDK_MTU]
            local, peer = (dpdk_pmtu, hardware_pmtu) if mode == "dpdk" else (hardware_pmtu, dpdk_pmtu)
            pmtus = f"local_pmtu={local} peer_pmtu={peer} effective_pmtu={min(local, peer)}"
            if status[str(port)] or marker not in log or pmtus not in log:
                raise RuntimeError(f"{name} {endpoint.host}:{port} failed verification")
            if mode == "dpdk":
                metrics = dict(re.findall(r"([a-z_]+)=(\d+)", next(
                    (line for line in log.splitlines() if line.startswith("PORT_STATS ")), "")))
                if not metrics:
                    raise RuntimeError(f"{name} has no DPDK port counters")
                data["dpdk_port_stats"] = {key: int(value) for key, value in metrics.items()}
                for key in ("rx_errors", "tx_errors", "rx_nombuf"):
                    if int(metrics[key]):
                        raise RuntimeError(f"{name} reported {key}={metrics[key]}")
            if endpoint.sender:
                if mode == "dpdk":
                    app = (directory / "app.log").read_text()
                    writes = 1 if sample == 0 else WRITES
                    if f"Application observed {writes} READ completions per QP via libibverbs" not in app:
                        raise RuntimeError(f"{name} has no successful provider completions")
                    data["dpdk_read_retries"] = int(re.search(r", (\d+) retries", log)[1])
                pattern = r"^(?:BANDWIDTH role=tx|NATIVE_BANDWIDTH) (.+)$"
                line = re.search(pattern, log, re.M)
                if line is None:
                    raise RuntimeError(f"{name} has no sender bandwidth")
                values = dict(re.findall(r"([a-z_]+)=([\d.]+)", line[1]))
                start, elapsed = int(values["start_ns"]), int(values["elapsed_ns"])
                gate = timing[endpoint.host]
                offset = start - gate["sender_gate_ns"] + GATE_LEAD_NS
                if start < gate["sender_gate_ns"] or elapsed <= 0 or int(values["qps"]) != QPS or int(values["payload_bytes"]) != count:
                    raise RuntimeError(f"{name} has invalid sender timing")
                bounds = [gate[key] + offset for key in ("controller_sent_ns", "controller_received_ns")]
                starts.append(bounds)
                ends.append([bound + elapsed for bound in bounds])
                durations.append(elapsed)
                data["requester"] = dict(host=endpoint.host, start_ns=start, elapsed_ns=elapsed,
                                         payload_gbps=float(values["payload_gbps"]))
            else:
                data["responder"] = endpoint.host
        ports.append(data)
    overlap = min(lo for lo, _ in ends) - max(hi for _, hi in starts)
    if sample and overlap < 1000:
        raise RuntimeError(f"{name} requester windows did not overlap")
    longest = max(hi for _, hi in ends) - min(lo for lo, _ in starts)
    shortest = max(max(durations), max(lo for lo, _ in ends) - min(hi for _, hi in starts))
    payload = len(ports) * count
    bounds = [8 * payload / longest, 8 * payload / shortest]
    gbps = sum(bounds) / 2
    print(f"  verified {len(ports) * count / (1 << 30):g} GiB at {gbps:.3f} Gb/s", flush=True)
    return dict(sample=sample, payload_gbps=gbps, sample_overlap_us=overlap // 1000,
                verified_payload_bytes=payload, aggregate_payload_gbps_bounds=bounds, gate=timing, ports=ports)


def read_resume(path, settings):
    previous = json.loads(path.read_text())
    for name, current in settings.items():
        if previous.get(name) != current:
            raise ValueError(f"Resume settings differ for {name} in {path}")
    for name, source in BINARIES.items():
        current = hashlib.sha256(source.read_bytes()).hexdigest()
        if previous["binaries"].get(name) != current:
            raise ValueError(f"Resume binary differs for {name} in {path}")

    cases, smoke, sources = {}, {}, {}
    for phase in PHASES:
        for layout in LAYOUTS:
            name = f"{phase}-{layout}"
            if name not in previous["cases"]:
                continue
            record = previous["cases"][name]
            rows = record["trials"]
            if (len(rows) != SAMPLES or [r["sample"] for r in rows] != list(range(1, SAMPLES + 1)) or
                    any(r["verified_payload_bytes"] != 2 * SIZE * WRITES * QPS or
                        r["payload_gbps"] <= 0 or r["sample_overlap_us"] <= 0 for r in rows) or
                    record["median_payload_gbps"] != median(r["payload_gbps"] for r in rows)):
                raise ValueError(f"Resume case {name} has incomplete or invalid results")
            cases[name] = record
            smoke[name] = previous["smoke_tests"][name]
            sources[name] = previous.get("case_sources", {}).get(name, str(path))
    return cases, smoke, sources


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--hw-mtu", type=int, choices=tuple(PATH_MTUS), default=4200,
                        help="hardware Ethernet MTU; DPDK uses 4200")
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--check", action="store_true", help="preflight the hosts without sudo or port changes")
    modes.add_argument("--smoke", action="store_true", help="verify all four layouts using one READ per QP")
    modes.add_argument("--resume", type=Path, metavar="RESULTS_JSON",
                       help="reuse verified cases and measure only the unfinished cases")
    args = parser.parse_args()
    if socket.gethostname().split(".")[0] != MACHINE[HOSTS[0]]:
        parser.error("run on Spark-04")
    if not args.check and not sys.stdin.isatty():
        parser.error("use an interactive Spark-04 terminal for the sudo prompts")

    runtime = Path(os.getenv("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}"))
    with ExitStack() as stack:
        if not args.check:
            for filename in ("ocs-hw-four-spark.lock", "ocs-latency-spark04-spark01.lock"):
                lock = stack.enter_context((runtime / filename).open("a"))
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        output = args.output.resolve()
        lab = Lab(output, args.hw_mtu)
        hosts = lab.preflight()
        if args.check:
            return
        revision = subprocess.check_output(["git", "-C", DPDK, "rev-parse", "HEAD"], text=True).strip()
        settings = dict(operation="read", hosts=hosts, git_revision=revision,
                        dpdk_ethernet_mtu=DPDK_MTU, hardware_ethernet_mtu=args.hw_mtu,
                        effective_pmtu=min(PATH_MTUS[DPDK_MTU], PATH_MTUS[args.hw_mtu]),
                        qps_per_path=QPS, dpdk_workers_per_path=WORKERS, read_bytes=SIZE, reads_per_qp=WRITES,
                        timings="from earliest requester start to latest requester completion",
                        control="setup over TCP; data over hardware RC or DPDK RC",
                        read_depth=1)
        cases, smoke, sources = {}, {}, {}
        if args.resume:
            previous = args.resume.resolve(strict=True)
            cases, smoke, sources = read_resume(previous, settings)
            for name, case in cases.items():
                print(f"Reusing {name} median {case['median_payload_gbps']:.3f} Gb/s", flush=True)
        remaining = {}
        for phase in PHASES:
            layouts = [layout for layout in LAYOUTS if f"{phase}-{layout}" not in cases]
            if layouts:
                remaining[phase] = layouts
        if not remaining:
            print(f"All cases are complete in {previous}", flush=True)
            return
        output.mkdir(mode=0o700)
        print(f"Evidence directory {output}", flush=True)
        report = dict(settings, binaries=lab.stage(), smoke_tests=smoke, cases=cases, case_sources=sources)

        def save_report():
            (output / "results.json").write_text(json.dumps(report, indent=2) + "\n")
            for phase in PHASES:
                for layout in LAYOUTS:
                    case = f"{phase}-{layout}"
                    if case in report["cases"]:
                        directory = output / phase / layout
                        directory.mkdir(parents=True, exist_ok=True)
                        entry = dict(operation="read", transport=phase, case=layout, ethernet_mtu=args.hw_mtu,
                                     trials=report["cases"][case]["trials"])
                        (directory / "results.json").write_text(json.dumps(entry, indent=2) + "\n")

        try:
            lab.start(tuple(remaining))
            with tempfile.TemporaryDirectory(prefix="ocs-mixed-read-gates-") as sockets:
                commands = Commands(sockets)
                for phase, layouts in remaining.items():
                    for layout, smoke, rows in lab.phase(phase, layouts, args.smoke, commands):
                        case = f"{phase}-{layout}"
                        report["smoke_tests"][case] = smoke
                        if rows:
                            rate = median(row["payload_gbps"] for row in rows)
                            report["cases"][case] = dict(median_payload_gbps=rate, trials=rows)
                            report["case_sources"][case] = str(output / "results.json")
                            print(f"{phase} {layout} median {rate:.3f} Gb/s", flush=True)
                        save_report()
        finally:
            try:
                save_report()
            finally:
                lab.restore()
        print(f"Results saved under {output}", flush=True)


if __name__ == "__main__":
    try:
        main()
    except subprocess.CalledProcessError as exc:
        print(f"Command exited with {exc.returncode}: {shlex.join(exc.cmd)}", file=sys.stderr)
        if exc.stderr:
            print(exc.stderr.strip(), file=sys.stderr)
        sys.exit(1)
    except (OSError, RuntimeError, ValueError) as exc:
        print(exc, file=sys.stderr)
        sys.exit(1)
