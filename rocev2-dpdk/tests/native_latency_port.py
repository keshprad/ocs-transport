"""Hold one benchmark PF in native mode, then restore and verify the Spark data links."""
import fcntl
import json
import os
from pathlib import Path
from ipaddress import IPv6Address
import re
import signal
import socket
import subprocess
import sys
import time

PORTS = ("enp1s0f0np0", "enP2p1s0f0np0", "enp1s0f1np1", "enP2p1s0f1np1")
ENDPOINTS = {
    "spark-7e64": ("enP2p1s0f1np1", "0002:01:00.1", "198.18.94.2"),
    "spark-28a3": ("enp1s0f0np0", "0000:01:00.0", "198.18.94.1"),
}
IP = "/usr/sbin/ip"
DEVLINK = "/usr/sbin/devlink"


def run(*args):
    return subprocess.check_output(args, text=True, timeout=20).strip()


def mode(pci):
    text = run(DEVLINK, "dev", "param", "show", "pci/" + pci, "name", "enable_roce")
    return re.search(r"cmode driverinit value (true|false)", text)[1]


def set_mode(pci, value):
    run(DEVLINK, "dev", "param", "set", "pci/" + pci, "name", "enable_roce",
        "value", value, "cmode", "driverinit")
    run(DEVLINK, "dev", "reload", "pci/" + pci, "action", "driver_reinit")


def snapshot():
    routes = run(IP, "-o", "-4", "route", "show", "table", "all").splitlines()
    links = {}
    for dev in PORTS:
        link, = json.loads(run(IP, "-j", "link", "show", "dev", dev))
        info = json.loads(run(IP, "-j", "-4", "addr", "show", "dev", dev))
        addresses = {}
        for a in info[0]["addr_info"] if info else []:
            cidr = f"{a['local']}/{a['prefixlen']}"
            addresses[cidr] = {k: a[k] for k in ("broadcast", "label", "noprefixroute") if a.get(k)}
        links[dev] = dict(up="UP" in link["flags"], mtu=link["mtu"], addresses=addresses,
                          routes=sorted(r.strip() for r in routes if f" dev {dev} " in f" {r} "))
    return links


def extra_metric_routes(saved_routes, active_routes):
    """Find new higher-metric copies whose original forwarding route is still active."""
    saved = set(saved_routes)
    active = set(active_routes)
    original_metrics = {}
    for route in saved & active:
        prefix, sep, metric = route.rpartition(" metric ")
        if not sep:
            prefix, metric = route, "0"
        if metric.isdigit():
            original_metrics[prefix] = min(int(metric), original_metrics.get(prefix, int(metric)))
    redundant = []
    for route in sorted(active - saved):
        prefix, sep, metric = route.rpartition(" metric ")
        if sep and metric.isdigit() and prefix in original_metrics and int(metric) > original_metrics[prefix]:
            redundant.append(route)
    return redundant


def repair(before, dev, address):
    live = snapshot()
    for name, saved in before.items():
        current = live[name]
        if current["mtu"] != saved["mtu"]:
            run(IP, "link", "set", "dev", name, "mtu", str(saved["mtu"]))
        if current["up"] != saved["up"]:
            run(IP, "link", "set", "dev", name, "up" if saved["up"] else "down")
        extra = address + "/30"
        if name == dev and extra in current["addresses"] and extra not in saved["addresses"]:
            run(IP, "-4", "addr", "del", extra, "dev", name)
        for cidr, attrs in saved["addresses"].items():
            if current["addresses"].get(cidr) == attrs:
                continue
            args = [IP, "-4", "addr", "replace", cidr, "dev", name]
            for key in ("broadcast", "label"):
                if key in attrs:
                    args += [key, attrs[key]]
            if attrs.get("noprefixroute"):
                args.append("noprefixroute")
            run(*args)
    live = snapshot()
    for name, saved in before.items():
        for route in sorted(set(saved["routes"]) - set(live[name]["routes"])):
            run(IP, "-4", "route", "replace", *route.split())
    # NetworkManager can add a less-preferred copy when the benchmark PF reloads.
    for route in extra_metric_routes(before[dev]["routes"], live[dev]["routes"]):
        run(IP, "-4", "route", "del", *route.split())


def main(token, stop):
    if os.geteuid() or not re.fullmatch(r"ocs-native-lat-[A-Za-z0-9]+", token):
        raise ValueError("expected root and a benchmark run ID")
    host = socket.gethostname().split(".")[0]
    dev, pci, address = ENDPOINTS[host]
    state = Path("/run") / token
    lock = open("/run/ocs-native-latency-port.lock", "a")
    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    state.mkdir(mode=0o755)
    before = snapshot()
    original = mode(pci)
    if (Path("/sys/class/net", dev, "device").resolve().name != pci or
            Path("/sys/class/net", dev, "speed").read_text().strip() != "100000" or
            not before[dev]["up"] or before[dev]["mtu"] != 1500 or
            any(Path("/sys/class/net", n, "device/sriov_numvfs").read_text().strip() != "0" for n in PORTS)):
        raise RuntimeError("expected the bare 100G ring link at MTU 1500")
    if (run("systemctl", "list-units", "--no-legend", "--plain", "--state=running,activating",
            "ocs-mrc*.service", "ocs-roce*.service") or run("rdma", "resource", "show", "ctx")):
        raise RuntimeError("another data-port workload is active")
    if any(c.split("/")[0] in ("198.18.94.1", "198.18.94.2") for v in before.values() for c in v["addresses"]):
        raise RuntimeError("the temporary benchmark subnet is already in use")
    (state / "before.json").write_text(json.dumps(dict(roce=original, links=before), indent=2))
    def interrupted(*_):
        raise InterruptedError("port hold interrupted")
    signal.signal(signal.SIGTERM, interrupted)
    try:
        if original != "true":
            set_mode(pci, "true")
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            try:
                run(IP, "link", "set", "dev", dev, "up")
                run(IP, "-4", "addr", "replace", address + "/30", "dev", dev)
                for node in Path("/sys/bus/pci/devices", pci, "infiniband").glob("*"):
                    port = node / "ports/1"
                    for entry in (port / "gid_attrs/types").glob("*"):
                        i = entry.name
                        try:
                            mapped = IPv6Address((port / "gids" / i).read_text().strip()).ipv4_mapped
                            if (entry.read_text().strip() == "RoCE v2" and str(mapped) == address and
                                    (port / "gid_attrs/ndevs" / i).read_text().strip() == dev and
                                    (port / "state").read_text().strip() == "4: ACTIVE"):
                                (state / "endpoint.tmp").write_text(json.dumps(dict(host=host, device=node.name,
                                    gid_index=int(i), address=address, pci=pci, interface=dev, speed_mbps=100000,
                                    mtu=1500, pmtu=1024)) + "\n")
                                (state / "endpoint.tmp").replace(state / "endpoint.json")
                                break
                        except (OSError, ValueError):
                            continue
                if (state / "endpoint.json").exists():
                    break
            except (OSError, subprocess.CalledProcessError):
                pass
            time.sleep(.4)
        else:
            raise RuntimeError("the native IPv4 RoCEv2 GID did not become active")
        deadline = time.monotonic() + 240
        while time.monotonic() < deadline and not Path(stop).exists():
            time.sleep(.25)
    finally:
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
        if original != "true":
            set_mode(pci, original)
        last_error = None
        for _ in range(12):
            time.sleep(2)
            try:
                repair(before, dev, address)
                after = snapshot()
                (state / "after.json").write_text(json.dumps(dict(roce=mode(pci), links=after), indent=2))
                if mode(pci) == original and before == after:
                    (state / "restored").touch()
                    break
                last_error = "network state differs from before.json"
            except (OSError, subprocess.SubprocessError) as exc:
                last_error = str(exc)
        else:
            raise RuntimeError(f"verify port restoration in {state}: {last_error}")

if __name__ == "__main__":
    main(*sys.argv[1:])
