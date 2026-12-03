"""Hold and restore the lab ports and run the fixed benchmark services on one Spark."""
from contextlib import ExitStack, contextmanager
import fcntl
from ipaddress import IPv6Address
import json
import os
from pathlib import Path
import pwd
import re
import signal
import socket
import subprocess
import sys
import time
import traceback

STAGE = Path(__file__).resolve().parent
sys.path.insert(0, str(STAGE))
from plan import (DPDK_MTU, GATE, HOSTS, LAYOUTS, MACHINE, PATH_MTUS, PATHS, PEERS, PHASES,
                  QPS, RUN_SECONDS, SAMPLES, SIZE, WORKERS, WRITES)
from native_latency_port import IP, NMCLI, managed_mode, mode, repair_ports, run, set_mode, snapshot

RUNTIME = "/opt/ocs-roce-app-bw/8c5058a-aggregate"
POOL = Path("/sys/kernel/mm/hugepages/hugepages-2048kB")
PAGES = ("nr_hugepages", "free_hugepages", "resv_hugepages", "surplus_hugepages")
SYSTEMCTL = "/usr/bin/systemctl"


def write_json(path, value):
    pending = path.with_suffix(".tmp")
    pending.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n")
    pending.replace(path)


def sizes():
    return [int((POOL / name).read_text()) for name in PAGES]


def endpoint_info(endpoint, transport, hardware_mtu):
    net = Path("/sys/class/net", endpoint.interface)
    mtu = DPDK_MTU if transport == "dpdk" else hardware_mtu
    if int((net / "mtu").read_text()) != mtu or int((net / "speed").read_text()) != 100000:
        return None
    info = dict(host=endpoint.host, interface=endpoint.interface, pci=endpoint.pci, address=endpoint.address,
                mac=(net / "address").read_text().strip(), mtu=mtu, pmtu=PATH_MTUS[mtu], transport=transport)
    if transport == "dpdk":
        return info
    for node in Path("/sys/bus/pci/devices", endpoint.pci, "infiniband").glob("*"):
        port = node / "ports/1"
        for entry in (port / "gid_attrs/types").glob("*"):
            i = entry.name
            try:
                address = IPv6Address((port / "gids" / i).read_text().strip()).ipv4_mapped
                if (entry.read_text().strip() == "RoCE v2" and str(address) == endpoint.address and
                        (port / "gid_attrs/ndevs" / i).read_text().strip() == endpoint.interface and
                        (port / "state").read_text().strip() == "4: ACTIVE" and
                        re.search(rf"active_mtu:\s*{PATH_MTUS[mtu]}\b", run("ibv_devinfo", "-d", node.name))):
                    return {**info, "device": node.name, "gid_index": int(i)}
            except (OSError, ValueError):
                continue
    return None


def configure(endpoints, phase, hardware_mtu, stop):
    deadline = time.monotonic() + 80
    pending_reload = set()
    previous_ready = {}
    observed = {}
    while not stop() and time.monotonic() < deadline:
        ready = {}
        for endpoint in endpoints:
            transport = endpoint.transport(phase)
            target = "true" if transport == "hw" else "false"
            mtu = hardware_mtu if transport == "hw" else DPDK_MTU
            net = Path("/sys/class/net", endpoint.interface)
            observed[endpoint.pci] = {}
            try:
                live_mode = mode(endpoint.pci)
                if live_mode != target or endpoint.pci in pending_reload:
                    pending_reload.add(endpoint.pci)
                    set_mode(endpoint.pci, target)
                    pending_reload.discard(endpoint.pci)
                    live_mode = mode(endpoint.pci)
                if live_mode != target:
                    raise RuntimeError(f"devlink reported enable_roce={live_mode}, expected {target}")

                link, = json.loads(run(IP, "-j", "link", "show", "dev", endpoint.interface))
                if "UP" not in link["flags"]:
                    run(IP, "link", "set", "dev", endpoint.interface, "up")
                if link["mtu"] != mtu:
                    run(IP, "link", "set", "dev", endpoint.interface, "mtu", str(mtu))
                addr = json.loads(run(IP, "-j", "-4", "addr", "show", "dev", endpoint.interface))
                addresses = {entry["local"]: entry["prefixlen"]
                             for link_info in addr for entry in link_info.get("addr_info", [])}
                if addresses.get(endpoint.address) != 30:
                    run(IP, "-4", "addr", "replace", endpoint.address + "/30", "dev", endpoint.interface)
                observed[endpoint.pci] = dict(interface=endpoint.interface, roce=live_mode,
                                              mtu=(net / "mtu").read_text().strip(),
                                              carrier=(net / "carrier").read_text().strip())
                info = endpoint_info(endpoint, transport, hardware_mtu)
                if info:
                    ready[endpoint.pci] = info
            except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as exc:
                observed[endpoint.pci]["error"] = str(exc)
        if len(ready) == len(endpoints) and ready == previous_ready:
            return ready
        previous_ready = ready
        time.sleep(.50)
    raise RuntimeError(f"Port setup did not settle for {phase}: {observed}")


def permanent_neighbor(endpoint, peer):
    records = json.loads(run(IP, "-4", "-j", "neigh", "show", "to", peer.address, "dev", endpoint.interface))
    return next((record for record in records if "PERMANENT" in record.get("state", ())), None)


@contextmanager
def pinned_peer(endpoint, mac):
    peer = PEERS[endpoint]
    if (not isinstance(mac, str) or not re.fullmatch(r"[0-9a-f]{2}(?::[0-9a-f]{2}){5}", mac) or
            int(mac[:2], 16) & 1 or mac == "00:00:00:00:00:00"):
        raise RuntimeError(f"{endpoint.interface}: invalid verified peer MAC")
    prior = permanent_neighbor(endpoint, peer)
    if prior:
        if prior.get("lladdr") != mac:
            raise RuntimeError(f"{endpoint.interface}: existing static neighbor for {peer.address} differs")
        yield
        return
    try:
        run(IP, "-4", "neigh", "replace", peer.address, "lladdr", mac, "nud", "permanent", "dev", endpoint.interface)
        entry = permanent_neighbor(endpoint, peer)
        if not entry or entry.get("lladdr") != mac:
            raise RuntimeError(f"{endpoint.interface}: could not pin {peer.address} to {mac}")
        yield
    finally:
        entry = permanent_neighbor(endpoint, peer)
        if entry and entry.get("lladdr") == mac:
            run(IP, "-4", "neigh", "del", peer.address, "dev", endpoint.interface)
            if permanent_neighbor(endpoint, peer):
                raise RuntimeError(f"{endpoint.interface}: benchmark neighbor {peer.address} remains after cleanup")


def native_counters(info):
    device = Path("/sys/class/infiniband", info["device"], "ports/1/hw_counters")
    values = {}
    for entry in device.glob("*"):
        try:
            values[entry.name] = int(entry.read_text())
        except (OSError, ValueError):
            pass
    return values


def execute_trial(token, state, backing, login, host, phase, layout, sample, hardware_mtu, stop):
    name = f"{phase}-{layout}-{sample}"
    target = state / name
    target.mkdir(mode=0o755)
    paths = [(port, ep) for port, *pair in LAYOUTS[layout] for ep in pair if ep.host == host]
    info = configure(tuple(ep for _, ep in paths), phase, hardware_mtu, stop)
    write_json(target / "trial-ports.json", info)
    units = []
    processes = []
    native = []
    writes = 1 if sample == 0 else WRITES
    peer_macs = json.loads((STAGE / f"peer-macs-{phase}.json").read_text())
    pins = ExitStack()
    try:
        with ExitStack() as stack:
            for port, endpoint in paths:
                path = target / str(port)
                dev = info[endpoint.pci]
                transport = endpoint.transport(phase)
                unit = f"{token}-{port}"
                units.append(unit)
                service = ["/usr/bin/systemd-run", "--wait", "--quiet", "--collect", "--pipe",
                           "--service-type=exec", f"--unit={unit}", "--property=RuntimeMaxSec=235",
                           "--property=TimeoutStopSec=5", "--property=LimitMEMLOCK=24G",
                           "--property=UMask=0022", "--property=NoNewPrivileges=yes",
                           f"--property=RuntimeDirectory={unit}"]
                path.mkdir(mode=0o755)
                if transport == "dpdk":
                    owner = pwd.getpwnam("ocs-roce-native")
                    os.chown(path, owner.pw_uid, owner.pw_gid)
                    service += ["--uid=ocs-roce-native", "--gid=ocs-roce-native",
                                "--property=AmbientCapabilities=CAP_NET_ADMIN CAP_NET_RAW",
                                "--property=CapabilityBoundingSet=CAP_NET_ADMIN CAP_NET_RAW",
                                f"--setenv=LD_LIBRARY_PATH={RUNTIME}/lib",
                                f"--setenv=RDMAV_DRIVERS={STAGE}/bin/libroce_dpdk",
                                "--setenv=ROCE_DPDK_MR_REQUIRE_NETLINK=1",
                                "/usr/bin/python3", "-I", str(STAGE / "dpdk_stream.py"), str(path),
                                endpoint.role, str(port), endpoint.address, endpoint.pci, str(endpoint.dpdk_cpu),
                                str(endpoint.app_cpu), str(backing / endpoint.interface), str(writes),
                                str(GATE if endpoint.sender else 0)]
                    log = stack.enter_context((path / "service.log").open("x"))
                    errors = stack.enter_context((path / "service.stderr").open("x"))
                else:
                    mac = peer_macs[endpoint.pci]
                    pins.enter_context(pinned_peer(endpoint, mac))
                    write_json(path / "pinned-peer.json", {"address": PEERS[endpoint].address, "mac": mac})
                    counters = native_counters(dev)
                    native.append((path, dev, counters))
                    write_json(path / "hw-counters-before.json", counters)
                    service += [f"--uid={login}", f"--setenv=INTEROP_SOURCE_MAC={dev['mac']}",
                                f"--setenv=INTEROP_INTERFACE={dev['interface']}",
                                "/usr/bin/taskset", "-c", str(endpoint.app_cpu),
                                str(STAGE / "bin/native_stream"), endpoint.role, str(SIZE), "127.0.0.1",
                                str(port), endpoint.address, str(dev["pmtu"]), dev["device"], str(dev["gid_index"]),
                                str(GATE if endpoint.sender else 0), str(QPS), str(WORKERS), str(writes)]
                    log = stack.enter_context((path / "worker.log").open("x"))
                    errors = stack.enter_context((path / "worker.stderr").open("x"))
                write_json(path / "service-command.json", service)
                processes.append((port, subprocess.Popen(service, stdout=log, stderr=errors)))
            while not stop() and any(p.poll() is None for _, p in processes):
                time.sleep(.2)
            if stop():
                raise InterruptedError("controller requested stop")
            statuses = {port: p.returncode for port, p in processes}
            for path, dev, previous in native:
                current = native_counters(dev)
                write_json(path / "hw-counters-delta.json",
                           {k: v - previous[k] for k, v in current.items() if k in previous})
            write_json(target / "status.json", statuses)
            if any(statuses.values()):
                errors = []
                for port, rc in statuses.items():
                    if not rc:
                        continue
                    log = target / str(port) / "worker.stderr"
                    lines = log.read_text().splitlines() if log.exists() else []
                    if lines:
                        errors.append(f"port {port}: {lines[-1]}")
                raise RuntimeError(f"{name} endpoint processes exited with {statuses}. {' '.join(errors)}")
    finally:
        try:
            for unit, (_, process) in zip(units, processes):
                if process.poll() is None:
                    subprocess.run([SYSTEMCTL, "stop", unit], stdout=subprocess.DEVNULL, check=False, timeout=15)
                    process.wait(timeout=10)
        finally:
            pins.close()


def guard(token, hardware_mtu, *phases):
    if (os.geteuid() or not re.fullmatch(r"ocs-mixed-read-[0-9a-f]{8}", token) or
            not re.fullmatch(r"/tmp/ocs-mixed-read\.[A-Za-z0-9]{8}", str(STAGE))):
        raise RuntimeError("Run this guard through controller.py on the Spark lab")
    if hardware_mtu not in PATH_MTUS:
        raise ValueError(f"Unsupported hardware Ethernet MTU {hardware_mtu}")
    if not phases or tuple(phase for phase in PHASES if phase in phases) != phases:
        raise ValueError("Invalid benchmark phase order")
    machine = socket.gethostname().split(".")[0]
    host = next(host for host in HOSTS if MACHINE[host] == machine)
    login = pwd.getpwuid(STAGE.stat().st_uid).pw_name
    endpoints = tuple(dict.fromkeys(ep for _, *pair in PATHS for ep in pair if ep.host == host))
    addresses = {ep.interface: ep.address for ep in endpoints}
    state = Path("/run", token)
    state.mkdir(mode=0o755)
    deadline = time.monotonic() + RUN_SECONDS
    interrupted = False
    def mark_stopped(*_):
        nonlocal interrupted
        interrupted = True
    signal.signal(signal.SIGTERM, mark_stopped)
    def stop():
        return interrupted or (STAGE / "finish").exists() or time.monotonic() >= deadline

    with ExitStack() as stack:
        for name in ("ocs-native-latency-port.lock", "ocs-hw-ring.lock"):
            lock = stack.enter_context(open(f"/run/{name}", "a"))
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)

        before = snapshot()
        original = {ep.pci: mode(ep.pci) for ep in endpoints}
        for endpoint in endpoints:
            net = Path("/sys/class/net", endpoint.interface)
            link = before[endpoint.interface]
            if ((net / "device").resolve().name != endpoint.pci or
                    (net / "speed").read_text().strip() != "100000" or
                    (net / "device/sriov_numvfs").read_text().strip() != "0" or
                    not link["up"] or link["mtu"] != 1500):
                raise RuntimeError(f"{endpoint.interface}: expected an idle, bare 100 Gb/s link at MTU 1500")
        if (run(SYSTEMCTL, "list-units", "--no-legend", "--plain", "--state=running,activating",
                "ocs-mrc*.service", "ocs-roce*.service", "ocs-nccl*.service", "ocs-native-read-bw-*.service") or
                run("rdma", "resource", "show", "ctx")):
            raise RuntimeError("another data-port workload is running")
        if any(c.startswith("198.18.126.") for v in before.values() for c in v["addresses"]):
            raise RuntimeError("the temporary benchmark subnet is already in use")
        nm = {ep.interface: managed_mode(ep.interface) for ep in endpoints}
        if any(value not in ("yes", "no") for value in nm.values()):
            raise RuntimeError("Could not read NetworkManager settings")
        before_pages = sizes()
        if before_pages != [0, 0, 0, 0] or run("stat", "-f", "-c", "%S", "/dev/hugepages") != "2097152":
            raise RuntimeError("the benchmark needs an empty 2 MiB hugepage pool")
        write_json(state / "before.json", dict(links=before, modes=original, networkmanager=nm,
                                                hugepages=before_pages))
        backing = Path("/dev/hugepages", token)
        allocated = False
        changed_nm = set()
        try:
            for dev, value in nm.items():
                if value == "yes":
                    changed_nm.add(dev)
                    run(NMCLI, "device", "set", dev, "managed", "no")
            count = 64 * min(len(endpoints), 2)
            allocated = True
            (POOL / "nr_hugepages").write_text(str(count))
            if sizes() != [count, count, 0, 0]:
                raise RuntimeError("Could not reserve the requested 2 MiB pages")
            backing.mkdir(mode=0o711)
            owner = pwd.getpwnam("ocs-roce-native")
            for endpoint in endpoints:
                directory = backing / endpoint.interface
                directory.mkdir(mode=0o700)
                os.chown(directory, owner.pw_uid, owner.pw_gid)

            for phase in phases:
                marker = STAGE / f"begin-{phase}"
                while not stop() and not marker.exists():
                    time.sleep(.2)
                if stop():
                    return
                info = configure(endpoints, phase, hardware_mtu, stop)
                write_json(state / f"ready-{phase}.json", info)
                completed = set()
                while not stop() and not (STAGE / f"end-{phase}").exists():
                    for layout in LAYOUTS:
                        for sample in range(SAMPLES + 1):
                            key = (layout, sample)
                            if key not in completed and (STAGE / f"go-{phase}-{layout}-{sample}").exists():
                                execute_trial(token, state, backing, login, host, phase, layout, sample, hardware_mtu, stop)
                                completed.add(key)
                    time.sleep(.2)
        except Exception:
            (state / "failure.txt").write_text(traceback.format_exc())
            raise
        finally:
            signal.signal(signal.SIGTERM, signal.SIG_IGN)
            for pci, value in original.items():
                if mode(pci) != value:
                    set_mode(pci, value)
            for dev in changed_nm:
                run(NMCLI, "device", "set", dev, "managed", nm[dev])
            if allocated:
                if backing.exists():
                    for directory in backing.iterdir():
                        directory.rmdir()
                    backing.rmdir()
                active, free, reserved, surplus = sizes()
                if active != free or reserved or surplus:
                    raise RuntimeError("A hugepage allocation remains after stopping the benchmark")
                (POOL / "nr_hugepages").write_text("0")
            for _ in range(14):
                time.sleep(1.5)
                try:
                    repair_ports(before, {dev: (addresses[dev] + "/30",) if dev in addresses else () for dev in before})
                    after = dict(links=snapshot(), modes={pci: mode(pci) for pci in original},
                                 networkmanager={dev: managed_mode(dev) for dev in nm}, hugepages=sizes())
                    write_json(state / "after.json", after)
                    if after == json.loads((state / "before.json").read_text()):
                        (state / "restored").touch()
                        break
                except (OSError, subprocess.SubprocessError):
                    continue
            else:
                raise RuntimeError(f"Port restoration needs verification in {state}")


if __name__ == "__main__":
    token = sys.argv[1]
    try:
        guard(token, int(sys.argv[2]), *sys.argv[3:])
    except Exception:
        if re.fullmatch(r"ocs-mixed-read-[0-9a-f]{8}", token):
            state = Path("/run", token)
            if state.is_dir() and not (state / "failure.txt").exists():
                (state / "failure.txt").write_text(traceback.format_exc())
        raise
