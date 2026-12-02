#!/usr/bin/env python3
"""Run upstream NCCL Tests on the direct-attach four-Spark ring."""

import argparse
from contextlib import ExitStack, nullcontext
import csv
import fcntl
from ipaddress import IPv4Address
from itertools import product
import json
import math
import os
from pathlib import Path
import re
import shlex
import signal
import socket
import subprocess

from nccl_dpdk_rank import BUFFER_MIB

DATATYPE = "float"
OPERATION = "sum"
WARMUP = 2
ITERATIONS = 7
PLACEMENTS = ("out-of-place", "in-place")
VERSION = re.compile(r"NCCL INFO NCCL version 2\.30\.7(?:\+|\s)")
RANK = re.compile(r"^#\s+Rank\s+(\d+) Group\s+\d+ Pid\s+\d+ on\s+(\S+) device\s+(\d+)", re.M)
RING = re.compile(r"NCCL INFO Channel (\d+)/(\d+)\s*:\s*((?:\d+[ \t]+)*\d+)[ \t]*$", re.M)
EDGE = re.compile(
    r"NCCL INFO Channel (\d+)/(\d+)\s*:\s*(\d+)\[\d+\] -> (\d+)\[\d+\]"
    r" \[(send|receive)\] via NET/([^/\s]+)/([^\s]+)"
)
NATIVE_QP = re.compile(
    r"NCCL INFO NET/IB: ncclIb(SenderQpsCreate|ReceiverQpsCreateToRts): QP created: "
    r"port=(\d+) dev=\d+ devName=(\S+) .*?qp_num=(\d+) "
)
WORKER_LOG = re.compile(r"^DPDK (\S+) worker log$", re.M)
MLX5_INLINE = re.compile(r"^mlx5_net:(?:[ \t]|\\t)+INLIN \(inline data\)", re.M)
CHECK = re.compile(r"^#\s*Out of bounds values\s*:\s*0 OK\s*$", re.M)
BUSY = {"ib_write_bw", "ib_write_lat", "roce_write", "roce_app_write", "rank", "all_reduce_perf"}
DPDK_NETS = {"OCSRoceDpdk", "OCSMemfd"}
DPDK_TRIAL_TIMEOUT = 240

PREFLIGHT = """
import errno
from ipaddress import IPv4Address, IPv6Address
import json
from pathlib import Path
import re
import socket
import subprocess
import sys

configuration = json.loads(sys.argv[1])
def run(*args):
    return subprocess.check_output(args, text=True, timeout=8).strip()

if run('nvidia-smi', '--query-compute-apps=pid', '--format=csv,noheader'):
    raise SystemExit('GPU compute processes are active')
busy = set(configuration['busy'])
for line in run('ps', '-eo', 'stat=,comm=').splitlines():
    fields = line.split()
    if len(fields) == 2 and not fields[0].startswith('Z') and fields[1] in busy:
        raise SystemExit('benchmark process is active: ' + fields[1])
if not Path(configuration['binary']).is_file():
    raise SystemExit('NCCL Tests binary is missing: ' + configuration['binary'])
if not Path(configuration['library']).is_file():
    raise SystemExit('NCCL library is missing: ' + configuration['library'])
if configuration['plugin'] and not Path(configuration['plugin']).is_file():
    raise SystemExit('NCCL network plugin is missing: ' + configuration['plugin'])
if configuration['dpdk']:
    import os
    proxy_cpu = configuration.get('proxy_cpu')
    if proxy_cpu is not None and proxy_cpu not in os.sched_getaffinity(0):
        raise SystemExit(f'CPU {proxy_cpu} is unavailable for the NCCL proxy.')
    if (run('systemctl', 'list-units', '--no-legend', '--plain', '--state=running,activating',
            'ocs-mrc*.service', 'ocs-roce*.service', 'ocs-nccl-dpdk-*.service')
        or run('rdma', 'resource', 'show', 'ctx')):
        raise SystemExit('Another data-port workload is active.')
    profile = configuration['dpdk']
    if not os.access(profile['worker'], os.X_OK):
        raise SystemExit('DPDK worker is missing or not executable: ' + profile['worker'])
    if not Path(profile['library_dir']).is_dir():
        raise SystemExit('DPDK library directory is missing: ' + profile['library_dir'])
    provider = Path(profile['provider'] + '-rdmav34.so')
    if not provider.is_file():
        raise SystemExit('Software RoCE provider is missing: ' + str(provider))
    devices = [entry for entry in Path('/sys/class/infiniband_verbs').glob('uverbs*')
               if (entry / 'ibdev').read_text().strip() == 'roce_dpdk0']
    if len(devices) != 1:
        raise SystemExit('Expected one roce_dpdk0 verbs device for NCCL buffer registration.')
    device = Path('/dev/infiniband') / devices[0].name
    if not configuration['dpdk_sudo'] and not os.access(device, os.R_OK | os.W_OK):
        raise SystemExit('The NCCL rank account needs read/write access to ' + str(device))
if configuration['transport'] == 'hardware':
    for lane in configuration['lanes']:
        name, number, _ = lane['verbs']
        addr = IPv4Address(lane['data_ip'])
        port = Path('/sys/class/infiniband') / name / 'ports' / str(number)
        indices = []
        for entry in (port / 'gid_attrs/types').glob('*'):
            try:
                if entry.read_text().strip() == 'RoCE v2':
                    gid = IPv6Address((port / 'gids' / entry.name).read_text().strip())
                    if gid.ipv4_mapped == addr:
                        indices.append(entry.name)
            except OSError as error:
                # Unpopulated mlx5 GID slots can report EINVAL in sysfs.
                if error.errno not in (errno.EINVAL, errno.ENOENT):
                    raise
        if len(indices) != 1 or not (port / 'state').read_text().startswith('4:'):
            raise SystemExit(f'{name}/{number}: enable the native RoCEv2 port and configure {addr}')
        if not re.search(r'active_mtu:\\s*' + str(configuration['pmtu']) + r'\\b',
                         run('ibv_devinfo', '-d', name)):
            raise SystemExit(f'{name}/{number}: expected PMTU {configuration["pmtu"]}')
        if 'peer_ip' in lane:
            interface = (port / 'gid_attrs/ndevs' / indices[0]).read_text().strip()
            route = json.loads(run('ip', '-j', 'route', 'get', lane['peer_ip'],
                                   'from', str(addr)))[0]
            if route.get('dev') != interface or 'gateway' in route:
                raise SystemExit(f'{name}: {lane["peer_ip"]} must be directly reachable through {interface}')
print(socket.gethostname().split('.', 1)[0])
"""


def acquire_benchmark_lock(stack, inherited_fd=None):
    runtime = Path(os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}")
    lock_path = runtime / "ocs-hw-four-spark.lock"
    if inherited_fd is None:
        lock_file = stack.enter_context(lock_path.open("a"))
    else:
        if not os.path.samestat(os.fstat(inherited_fd), lock_path.stat()):
            raise ValueError("The inherited descriptor must refer to the shared Spark benchmark lock.")
        lock_file = stack.enter_context(os.fdopen(os.dup(inherited_fd), "rb"))
    try:
        fcntl.flock(lock_file, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError as error:
        raise RuntimeError(f"Spark benchmark lock is held at {lock_path}. Wait for the active run.") from error


def stop_on_sigterm(signum, _frame):
    raise SystemExit(128 + signum)


def command(host, argv):
    return ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=5", "--",
            host, shlex.join(map(str, argv))]


def check_topology(topology):
    if socket.gethostname().split(".", 1)[0] != topology["controller_host"]:
        raise ValueError(f"Run this topology on {topology['controller_host']} to share the benchmark lock.")
    ranks = topology["ranks"]
    hosts = [rank["host"] for rank in ranks]
    if len(hosts) != 4 or any(not isinstance(host, str) or not re.fullmatch(r"[A-Za-z0-9.-]+", host)
                              or host.startswith("-") for host in hosts) or len(set(hosts)) != 4:
        raise ValueError("Use four distinct SSH hosts in clockwise cable order.")
    if not any("peers" in rank for rank in ranks):
        return ranks, hosts

    resolved = []
    for index, (host, rank) in enumerate(zip(hosts, ranks, strict=True)):
        next_host = hosts[(index + 1) % len(hosts)]
        previous_host = hosts[index - 1]
        peers = rank.get("peers")
        if "tx" in rank or "rx" in rank:
            raise ValueError(f"{host}: use peer mappings for all ranks in a peer topology.")
        if not isinstance(peers, dict) or peers.keys() != {next_host, previous_host}:
            raise ValueError(f"{host}: peers must match its ring neighbors "
                             f"({next_host}, {previous_host}).")
        if any(not isinstance(lane, dict) for lane in peers.values()):
            raise ValueError(f"{host}: each peer needs a port configuration.")
        resolved.append(dict(rank, tx=peers[next_host], rx=peers[previous_host]))
    return resolved, hosts


def environment(transport, interface, ranks, plugin, net_name, *, two_way=False):
    channels = str(1 + two_way)
    settings = {
        "NCCL_ALGO": "Ring",
        "NCCL_PROTO": "Simple",
        "NCCL_MIN_NCHANNELS": channels,
        "NCCL_MAX_NCHANNELS": channels,
        "OCS_NCCL_TWO_WAY_RING": str(int(two_way)),
        "NCCL_NET_GDR_LEVEL": "LOC",
        "NCCL_NET_GDR_C2C": "0",
        "NCCL_NET_GDR_READ": "0",
        "NCCL_COLLNET_ENABLE": "0",
        "NCCL_PXN_DISABLE": "1",
        "NCCL_RUNTIME_CONNECT": "1",
        "NCCL_SOCKET_IFNAME": f"={interface}",
        "NCCL_SOCKET_FAMILY": "AF_INET",
        "NCCL_DEBUG": "INFO",
        "NCCL_DEBUG_SUBSYS": "INIT,NET",
    }
    if transport == "control":
        settings.update(NCCL_NET="Socket", NCCL_NET_PLUGIN="none", NCCL_IB_DISABLE="1")
    elif transport == "hardware":
        hcas = {}
        for direction in ("tx", "rx"):
            lanes = {tuple(rank[direction]["verbs"][:2]) for rank in ranks}
            if len(lanes) != 1:
                raise ValueError(f"Use a common {direction.upper()} device and port across all Sparks.")
            hcas[direction] = lanes.pop()
        if hcas["tx"][0] == hcas["rx"][0]:
            raise ValueError("The direct ring needs separate TX and RX HCAs.")
        settings.update(
            NCCL_NET="IB", NCCL_NET_PLUGIN="none", NCCL_IB_DISABLE="0", NCCL_IB_MERGE_NICS="0",
            NCCL_CROSS_NIC="1", NCCL_IB_ADDR_RANGE="198.18.125.0/24", NCCL_IB_ADDR_FAMILY="AF_INET",
            NCCL_IB_ROCE_VERSION_NUM="2", NCCL_IB_QPS_PER_CONNECTION="1",
            NCCL_IB_HCA="=" + ",".join(f"{device}:{port}" for device, port in hcas.values()),
            NCCL_IB_SUBNET_AWARE_ROUTING="1", NCCL_IB_SUBNET_PREFIX_LEN="30", NCCL_CUMEM_ENABLE="1",
        )
    else:
        if not plugin or not plugin.is_absolute() or not net_name or net_name.lower() in {"ib", "socket"}:
            raise ValueError("Plugin mode requires an absolute --net-plugin and an external --net-name.")
        settings.update(NCCL_NET=net_name, NCCL_NET_PLUGIN=str(plugin), NCCL_IB_DISABLE="1")
    return settings


def preflight(hosts, ranks, args, topology, profile=None, *, proxy_cpu=None):
    actual_hosts = []
    for index, (host, rank) in enumerate(zip(hosts, ranks, strict=True)):
        config = dict(transport=args.transport, busy=sorted(BUSY), binary=str(args.binary),
                      library=str(args.lib_dir / "libnccl.so.2"),
                      plugin=str(args.net_plugin) if args.transport == "plugin" else None,
                      dpdk=profile, proxy_cpu=proxy_cpu,
                      dpdk_sudo=bool(profile) and args.dpdk_sudo)
        if args.transport == "hardware":
            next_rank = ranks[(index + 1) % len(ranks)]
            rx = dict(rank["rx"], role="rx")
            if args.two_way:
                rx["peer_ip"] = ranks[index - 1]["tx"]["data_ip"]
            config.update(pmtu=topology["pmtu"],
                          lanes=[rx,
                                 dict(rank["tx"], role="tx", peer_ip=next_rank["rx"]["data_ip"])])
        try:
            result = subprocess.run(command(host, ["python3", "-c", PREFLIGHT, json.dumps(config)]),
                                    check=True, timeout=20, text=True, capture_output=True)
        except subprocess.CalledProcessError as error:
            raise ValueError(f"{host} preflight failed. {error.stderr.strip()}") from error
        actual_hosts.append(result.stdout.strip())
    if len(set(actual_hosts)) != 4 or any(not host for host in actual_hosts):
        raise ValueError("Expected four unique Spark hostnames.")
    return actual_hosts


def check_output(output, hosts, settings, size):
    rank_devices = {int(rank): (host.split(".", 1)[0], int(device))
                    for rank, host, device in RANK.findall(output)}
    if rank_devices != {rank: (host, 0) for rank, host in enumerate(hosts)}:
        raise ValueError(f"Unexpected NCCL rank placement {rank_devices}")
    rings = {(int(channel), int(total), tuple(map(int, sequence.split())))
             for channel, total, sequence in RING.findall(output)}
    offsets = (1, -1) if settings.get("OCS_NCCL_TWO_WAY_RING") == "1" else (1,)
    orders = {(channel, len(offsets), tuple((rank * step) % 4 for rank in range(4)))
              for channel, step in enumerate(offsets)}
    if rings != orders:
        raise ValueError(f"Expected NCCL rings {orders} and saw {rings}")
    expected = {(channel, rank, (rank + step) % 4, direction)
                for channel, step in enumerate(offsets) for rank in range(4)
                for direction in ("send", "receive")}
    actual = set()
    for channel, connection, source, dest, direction, backend, extra in EDGE.findall(output):
        if int(channel) >= len(offsets) or int(connection):
            continue
        if backend != settings["NCCL_NET"] or "GDRDMA" in extra:
            raise ValueError(f"Unexpected data transport {backend}/{extra}")
        actual.add((int(channel), int(source), int(dest), direction))
    if actual != expected:
        raise ValueError(f"Unexpected NCCL data edges {actual}")
    if not CHECK.search(output):
        raise ValueError("NCCL Tests did not report zero correctness errors.")
    data = [line.split() for line in output.splitlines() if re.match(rf"^\s*{size}\s+\d+\s+", line)]
    if len(data) != 1 or len(data[0]) != 13:
        raise ValueError(f"Expected one NCCL Tests result row for {size} bytes.")
    row = data[0]
    if (int(row[1]) != size // 4 or row[2:4] != [DATATYPE, OPERATION]
            or row[8] != "0" or row[12] != "0"):
        raise ValueError(f"Unexpected or incorrect NCCL result row {row}")
    for offset in (5, 9):
        time_us, algo_gbytes, bus_gbytes = map(float, row[offset:offset + 3])
        if not all(math.isfinite(number) and number >= 0 for number in (time_us, algo_gbytes, bus_gbytes)) or not time_us:
            raise ValueError("Invalid NCCL bandwidth or time.")
        yield (time_us, 8 * algo_gbytes, 8 * bus_gbytes)


def stop_rank(process):
    if process.poll() is None:
        process.terminate()
        try:
            process.wait(timeout=2)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


def worker_profile(path, ranks, jumbo=False, *, two_way=False, qps=None):
    profile = json.loads(path.read_text())
    profile.update(direct_send=True, direct_recv=True)
    if jumbo:
        profile.update(qps=16, worker_cpus={"tx": [5, 6, 8, 9], "rx": [15, 16, 17, 18]},
                       send_window=256, tx_burst=16, jumbo={"ethernet_mtu": 4200, "page_size_kib": 2048})
    if two_way:
        profile["worker_cpus"].update(previous_tx=[0, 1, 2, 3], next_rx=[10, 11, 12, 13])
    if qps is not None:
        profile["qps"] = qps
    paths = ("worker", "library_dir", "provider")
    if any(not Path(profile[key]).is_absolute() for key in paths):
        raise ValueError("Use absolute DPDK paths accessible on all Sparks.")
    cpus = profile["worker_cpus"]
    lanes = {"rx", "tx", "previous_tx", "next_rx"} if two_way else {"rx", "tx"}
    if cpus.keys() != lanes:
        raise ValueError("Specify polling CPUs for each DPDK worker process.")
    groups = [value if isinstance(value, list) else [value] for value in cpus.values()]
    all_cpus = [cpu for group in groups for cpu in group]
    qps = profile.get("qps", 1)
    if (type(qps) is not int or not 1 <= qps <= 16 or
        any(not group or len(group) > qps for group in groups) or
        len(set(map(len, groups))) != 1 or any(type(cpu) is not int or cpu < 0 for cpu in all_cpus)):
        raise ValueError("Use 1–16 QPs and equally sized TX and RX polling CPU lists.")
    if len(set(all_cpus)) != len(all_cpus) or any(rank["cpu"] in all_cpus for rank in ranks):
        raise ValueError("Pin the DPDK workers and NCCL rank to different CPUs.")
    if not 1024 <= profile["control_port"] <= 65536 - len(ranks) * (1 + two_way):
        raise ValueError("Choose an unprivileged DPDK control port range.")
    if "send_window" in profile and (
        type(profile["send_window"]) is not int or not 1 <= profile["send_window"] <= 512
    ):
        raise ValueError("The DPDK send window must be 1–512 packets.")
    if "tx_burst" in profile and (type(profile["tx_burst"]) is not int or not 1 <= profile["tx_burst"] <= 32):
        raise ValueError("The DPDK TX burst must be 1–32 packets.")
    for key in ("eal", "worker_prefix"):
        value = profile[key] if key == "eal" else profile.get(key, [])
        if not isinstance(value, list) or any(not isinstance(arg, str) for arg in value):
            raise ValueError(f"DPDK profile {key} must be a JSON list of arguments.")
    for rank in ranks:
        for role in ("tx", "rx"):
            lane = rank[role]
            if not re.fullmatch(r"[0-9a-fA-F]{4}:[0-9a-fA-F]{2}:[0-9a-fA-F]{2}\.[0-7]", lane["pci"]):
                raise ValueError("Specify one PCI address for each DPDK peer.")
            IPv4Address(lane["data_ip"])
    return profile


def dpdk_rank_config(index, ranks, profile, pmtu):
    rank = ranks[index]
    next_index = (index + 1) % len(ranks)
    next_ip = ranks[next_index]["control_ip"]
    previous_index = (index - 1) % len(ranks)
    previous_ip = ranks[previous_index]["control_ip"]
    port = profile["control_port"]
    lanes = {
        "rx": dict(rank["rx"], control_ip=rank["control_ip"], control_port=port + index),
        "tx": dict(rank["tx"], control_ip=next_ip, control_port=port + next_index),
    }
    if "next_rx" in profile["worker_cpus"]:
        reverse_port = port + len(ranks)
        lanes.update(next_rx=dict(rank["tx"], control_ip=rank["control_ip"], control_port=reverse_port + index),
                     previous_tx=dict(rank["rx"], control_ip=previous_ip, control_port=reverse_port + previous_index))
    return dict(
        profile=profile, pmtu=pmtu, control_ip=rank["control_ip"],
        next_ip=next_ip, previous_ip=previous_ip, lanes=lanes,
    )


def trial_launches(binary, hosts, ranks, settings, size, directory, profile, pmtu, worker_launcher, tuning=False):
    test = [binary, "-g", 1, "-w", WARMUP, "-n", ITERATIONS, "-c", 1, "-a", 3,
            "-d", DATATYPE, "-o", OPERATION, "-b", size, "-e", size]
    logs = [directory / f"rank{i}.log" for i in range(len(hosts))]
    timeout = DPDK_TRIAL_TIMEOUT if profile else 90
    launches = []
    for i, (host, log) in enumerate(zip(hosts, logs, strict=True)):
        env = {
            **settings, "NCCL_TESTS_COMM_NRANKS": len(hosts), "NCCL_TESTS_COMM_RANK": i,
            "NCCL_TESTS_COMM_LOCAL_RANK": 0, "CUDA_VISIBLE_DEVICES": "0",
        }
        rank_argv = ["taskset", "-c", ranks[i]["cpu"], *test]
        if worker_launcher:
            config = dpdk_rank_config(i, ranks, profile, pmtu)
            if "NCCL_BUFFSIZE" in settings:
                config["nccl_buffer_bytes"] = int(settings["NCCL_BUFFSIZE"])
            if tuning:
                config["tuning"] = True
            rank_argv = ["python3", "-I", "-c", worker_launcher, json.dumps(config), *rank_argv]
        argv = ["timeout", "-k", "5", timeout, "env", *(f"{key}={value}" for key, value in env.items()),
                *rank_argv]
        launches.append((host, list(map(str, argv)), log))
    return launches


def run_trial(launches, timeout):
    with ExitStack() as stack:
        processes = []
        for host, argv, log in launches:
            with log.open("w") as stream:
                process = subprocess.Popen(command(host, argv), stdin=subprocess.DEVNULL,
                                           stdout=stream, stderr=subprocess.STDOUT)
            stack.callback(stop_rank, process)
            processes.append((process, log))
        for process, log in processes:
            if process.wait(timeout=timeout + 10):
                raise RuntimeError(f"Rank process failed. See {log}")


def sweeps(args):
    if args.transport != "dpdk":
        return [args]
    return [
        argparse.Namespace(**(vars(args) | {
            "transport": "plugin", "net_name": net, "net_plugin": args.dpdk_lib_dir / plugin,
            "output": args.output / backend / "measurements",
        }))
        for backend, net, plugin in (
            ("software", "OCSRoceDpdk", "libnccl-net-ocs-verbs.so"),
            ("memfd", "OCSMemfd", "libnccl-net-ocs-memfd.so"),
        )
    ]


def load_dpdk_variants(path):
    if path is None:
        return ({},)
    variants = json.loads(path.read_text())
    if not isinstance(variants, list) or not variants:
        raise ValueError("Provide a nonempty JSON array of DPDK variants.")
    names = set()
    for variant in variants:
        if not isinstance(variant, dict) or variant.keys() - {
            "name", "qps", "send_window", "proxy_cpu", "nthreads", "txqs_min_inline",
        }:
            raise ValueError("Use name, qps, send_window, proxy_cpu, nthreads or txqs_min_inline in a DPDK variant.")
        name = variant.get("name")
        if not isinstance(name, str) or not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_-]{0,63}", name) or name in names:
            raise ValueError("Give each DPDK variant a unique name of 1–64 letters, digits, underscores or hyphens.")
        names.add(name)
        for key, value in variant.items():
            if key not in {"name", "txqs_min_inline"} and type(value) is not int:
                raise ValueError(f"{name}: {key} must be an integer.")
        inline = variant.get("txqs_min_inline")
        if inline is not None and (type(inline) is not int or inline != 0):
            raise ValueError(f"{name}: use txqs_min_inline 0 or null for the mlx5 driver default.")
        if not 1 <= variant.get("send_window", 256) <= 512 or variant.get("proxy_cpu", 0) < 0:
            raise ValueError(f"{name}: use a send window of 1–512 packets and a nonnegative proxy CPU.")
        if variant.get("nthreads", 256) not in (64, 128, 256, 512):
            raise ValueError(f"{name}: use 64, 128, 256 or 512 NCCL threads.")
    return variants


def sweep_settings(args):
    variants = load_dpdk_variants(args.dpdk_variants)
    for sweep in sweeps(args):
        for window, buffer_mib, variant in product(args.dpdk_send_windows or (None,),
                                                   args.nccl_buffer_mib or (None,), variants):
            output = sweep.output.parent
            if window is not None:
                output /= f"window-{window}"
            if buffer_mib is not None:
                output /= f"buffer-{buffer_mib}MiB"
            if variant:
                output /= variant["name"]
            configured = argparse.Namespace(**(vars(sweep) | {"output": output / sweep.output.name}))
            yield configured, window, buffer_mib, variant


def verify_native_qps(rank_logs, hosts, settings):
    right, left = settings["NCCL_IB_HCA"].removeprefix("=").split(",")
    expected = [("TX", right), ("RX", left)]
    if settings["OCS_NCCL_TWO_WAY_RING"] == "1":
        expected.extend([("TX", left), ("RX", right)])
    for host, log in zip(hosts, rank_logs, strict=True):
        qps = [("TX" if kind == "SenderQpsCreate" else "RX", f"{name}:{port}", qpn)
               for kind, port, name, qpn in NATIVE_QP.findall(log)]
        if sorted((role, hca) for role, hca, _ in qps) != sorted(expected):
            raise ValueError(f"{host}: expected native RoCE QPs on {expected}, observed {qps}.")


def verify_dpdk_inlining(rank_logs, hosts, profile):
    expected = set(profile["worker_cpus"]) if profile["txqs_min_inline"] == 0 else set()
    for host, log in zip(hosts, rank_logs, strict=True):
        _, *sections = WORKER_LOG.split(log)
        workers = dict(zip(sections[::2], sections[1::2], strict=True))
        actual = {lane for lane, output in workers.items() if MLX5_INLINE.search(output)}
        if workers.keys() != profile["worker_cpus"].keys() or actual != expected:
            raise ValueError(f"{host}: expected mlx5 inline TX on {sorted(expected)}, observed {sorted(actual)}.")


def read_trial(logs, config, size):
    rank_logs = [log.read_text(encoding="utf-8", errors="replace") for log in logs]
    output = "\n".join(rank_logs)
    hosts = config["rank_hosts"]
    settings = config["environment"]
    for host, log in zip(hosts, rank_logs, strict=True):
        if not VERSION.search(log):
            raise ValueError(f"{host}: expected NCCL 2.30.7 from the shared bundle.")
    measured = list(check_output(output, hosts, settings, size))
    if settings["NCCL_NET"] == "IB":
        verify_native_qps(rank_logs, hosts, settings)
    profile = config.get("dpdk_profile", {})
    if "txqs_min_inline" in profile:
        verify_dpdk_inlining(rank_logs, hosts, profile)
    buffer_size = settings.get("NCCL_BUFFSIZE")
    if buffer_size is not None and any(f"NCCL_BUFFSIZE={buffer_size}" not in log.splitlines() for log in rank_logs):
        raise ValueError(f"Expected NCCL_BUFFSIZE={buffer_size} on all ranks")
    proxy_cpu = settings.get("NCCL_PROXY_CPUSET")
    if proxy_cpu is not None:
        progress = re.compile(r"^.*NCCL INFO \[Proxy Progress\] Device \d+ CPU core (\d+)\s*$", re.M)
        if any(progress.findall(log) != [proxy_cpu] for log in rank_logs):
            raise ValueError(f"Expected the NCCL proxy progress thread on CPU {proxy_cpu} on all ranks.")
    two_way = settings.get("OCS_NCCL_TWO_WAY_RING") == "1"
    for direction in ("send", "recv"):
        direct_bytes = re.findall(rf"OCS_DIRECT_{direction.upper()} payload_bytes=(\d+)", output)
        if two_way and profile.get(f"direct_{direction}"):
            primary_peer = "next" if direction == "send" else "previous"
            for log in rank_logs:
                counters = re.findall(rf"OCS_DIRECT_{direction.upper()} payload_bytes=(\d+) peer=(next|previous)", log)
                by_peer = {peer: int(payload) for payload, peer in counters}
                # The NCCL scheduler can give a short collective to one configured channel.
                if (len(counters) != 2 or set(by_peer) != {"next", "previous"} or not by_peer[primary_peer]
                        or (size >= 65536 and not all(by_peer.values()))):
                    raise ValueError(f"Unexpected registered NCCL {direction} totals by peer: {by_peer}.")
        elif profile.get(f"direct_{direction}"):
            if len(direct_bytes) != len(hosts) or any(int(value) == 0 for value in direct_bytes):
                raise ValueError(f"Expected registered NCCL {direction} on all ranks")
        elif direct_bytes:
            raise ValueError(f"Unexpected registered NCCL {direction} in the staging-buffer trial")
    if profile.get("jumbo"):
        for role in ("tx", "rx"):
            cpus = profile["worker_cpus"][role]
            workers = len(cpus) if isinstance(cpus, list) else 1
            window = profile["send_window"] if role == "tx" else 32
            burst = profile["tx_burst"] if role == "tx" else 32
            expected = (f"WRITE session {role} qps={profile['qps']} workers={workers} "
                        f"pmtu={config['topology']['pmtu']} send_window={window} "
                        f"tx_burst={burst} hugepages=1")
            if output.count(expected + "\n") != len(hosts) * (1 + two_way):
                raise ValueError(f"Expected the jumbo {role.upper()} profile on all ranks")
    if two_way and profile:
        for index, log in enumerate(rank_logs):
            peers = config["topology"]["ranks"][index]
            if "peers" in peers:
                ranks = config["topology"]["ranks"]
                next_peer = ranks[(index + 1) % len(ranks)]["host"]
                previous_peer = ranks[index - 1]["host"]
                right = peers["peers"][next_peer]["pci"]
                left = peers["peers"][previous_peer]["pci"]
            else:
                right, left = peers["tx"]["pci"], peers["rx"]["pci"]
            ports = {key: (parent, device) for key, parent, device in re.findall(
                r"^DPDK lane (\S+) parent=(\S+) device=(\S+)$", log, re.M)}
            if (ports.keys() != {"tx", "rx", "previous_tx", "next_rx"}
                    or ports["tx"] != (right, right) or ports["previous_tx"] != (left, left)
                    or ports["rx"][0] != left or ports["next_rx"][0] != right
                    or len({device for _, device in ports.values()}) != 4):
                raise ValueError(f"Rank {index} did not report four workers on the expected PCIe paths: {ports}.")
    return [(placement, *samples) for placement, samples in zip(PLACEMENTS, measured, strict=True)]


def write_trials(directory, rows):
    pending = directory / "trials.tmp"
    with pending.open("w", newline="") as file:
        writer = csv.writer(file)
        writer.writerow(("size_bytes", "repetition", "placement", "time_us", "algo_gbps", "bus_gbps"))
        writer.writerows(rows)
    pending.replace(directory / "trials.csv")


def run_sweeps(args, topology, ranks, hosts, sizes, repetitions):
    plans = []
    launches = []
    worker_launcher = Path(__file__).with_name("nccl_dpdk_rank.py").read_text() if args.dpdk_profile else None
    for sweep, window, buffer_mib, variant in sweep_settings(args):
        profile = (worker_profile(sweep.dpdk_profile, ranks, jumbo=sweep.dpdk_jumbo, two_way=sweep.two_way,
                                  qps=variant.get("qps"))
                   if worker_launcher else None)
        window = variant.get("send_window", window)
        if window is not None:
            profile["send_window"] = window
        if "txqs_min_inline" in variant:
            profile["txqs_min_inline"] = variant["txqs_min_inline"]
        settings = environment(sweep.transport, sweep.interface, ranks, sweep.net_plugin, sweep.net_name,
                               two_way=sweep.two_way)
        if buffer_mib is not None:
            settings["NCCL_BUFFSIZE"] = str(buffer_mib * 2**20)
        proxy_cpu = variant.get("proxy_cpu")
        if proxy_cpu is not None:
            reserved = {rank["cpu"] for rank in ranks}
            for cpus in profile["worker_cpus"].values():
                reserved.update(cpus if isinstance(cpus, list) else [cpus])
            if proxy_cpu in reserved:
                raise ValueError(f"Proxy CPU {proxy_cpu} overlaps the NCCL rank or a DPDK polling thread.")
            settings["NCCL_PROXY_CPUSET"] = str(proxy_cpu)
        if "nthreads" in variant:
            settings["NCCL_NTHREADS"] = str(variant["nthreads"])
        settings["LD_LIBRARY_PATH"] = f"{sweep.lib_dir}:/usr/local/cuda/lib64"
        settings["NCCL_COMM_ID"] = f"{IPv4Address(ranks[0]['control_ip'])}:{sweep.bootstrap_port}"
        actual_hosts = preflight(hosts, ranks, sweep, topology, profile, proxy_cpu=proxy_cpu)
        config = dict(
            transport=sweep.transport, rank_hosts=actual_hosts, topology=topology,
            datatype=DATATYPE, operation=OPERATION, warmup=WARMUP, iterations=ITERATIONS,
            environment=settings, sizes=sizes, repetitions=repetitions,
        )
        if profile:
            config.update(dpdk_profile=profile, dpdk_sudo=sweep.dpdk_sudo)
        if variant:
            config["variant"] = variant["name"]
        plans.append((sweep, config, []))

    repeats = range(1, repetitions + 1)
    if args.dpdk_variants:
        schedule = ((plan, size, trial) for size, trial in product(sizes, repeats)
                    for plan in (plans if trial % 2 else reversed(plans)))
    elif args.nccl_buffer_mib:
        schedule = ((plan, size, trial) for size, trial, plan in product(sizes, repeats, plans))
    else:
        schedule = product(plans, sizes, repeats)
    trials = []
    for (sweep, config, rows), size, repetition in schedule:
        destination = sweep.output / f"{size}-{repetition}"
        trials.append((sweep, config, rows, size, repetition, destination))
        launches.append(trial_launches(sweep.binary, hosts, ranks, config["environment"], size, destination,
                                      config.get("dpdk_profile"), topology.get("pmtu"), worker_launcher))

    for sweep, config, _ in plans:
        sweep.output.mkdir(parents=True)
        (sweep.output / "config.json").write_text(json.dumps(config, indent=2) + "\n")

    timeout = DPDK_TRIAL_TIMEOUT if worker_launcher else 90
    service_context = nullcontext()
    if args.dpdk_sudo:
        from nccl_dpdk_service import rank_services
        jumbo_ports = {rank["host"]: [rank[role]["pci"] for role in ("tx", "rx")]
                       for rank in ranks} if args.dpdk_jumbo else None
        run_directory = args.output if args.two_way and args.dpdk_send_windows is None else None
        if args.nccl_buffer_mib or args.dpdk_variants:
            run_directory = args.output if args.transport == "dpdk" else args.output.parent
        service_context = rank_services(launches, command, stop_rank, timeout, jumbo_ports,
                                        two_way=args.two_way, run_directory=run_directory)
    with service_context as service:
        for index, (sweep, config, rows, size, repetition, destination) in enumerate(trials):
            destination.mkdir()
            try:
                if service:
                    service(index)
                else:
                    run_trial(launches[index], timeout)
                measured = read_trial((log for _, _, log in launches[index]), config, size)
            except (ValueError, RuntimeError, subprocess.SubprocessError) as error:
                raise ValueError(f"{error}. See {destination}") from error
            mode = "two-way" if args.two_way else "clockwise"
            settings = config["environment"]
            buffer = settings.get("NCCL_BUFFSIZE")
            buffer_label = f", {int(buffer) // 2**20} MiB NCCL buffer" if buffer else ""
            variant_label = f", {config['variant']}" if "variant" in config else ""
            print(f"Verified {mode} four-rank {settings['NCCL_NET']} run, {size} bytes{buffer_label}, "
                  f"trial {repetition}{variant_label}.", flush=True)
            rows.extend((size, repetition, *samples) for samples in measured)
            if sweep.transport != "control":
                write_trials(sweep.output, rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("topology", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--lib-dir", type=Path, required=True)
    parser.add_argument("--transport", choices=("control", "hardware", "plugin", "dpdk"), required=True)
    parser.add_argument("--net-plugin", type=Path)
    parser.add_argument("--net-name")
    parser.add_argument("--dpdk-profile", type=Path, help="Worker configuration for the OCS NCCL Net plugins")
    parser.add_argument("--dpdk-lib-dir", type=Path, help="Staged plugin directory for the paired DPDK sweep")
    parser.add_argument("--dpdk-send-windows", type=int, nargs="+", metavar="PACKETS",
                        help="Run DPDK sweeps at each listed send window under one lock")
    parser.add_argument("--nccl-buffer-mib", type=int, nargs="+", choices=BUFFER_MIB,
                        help="Interleave DPDK trials at each listed NCCL buffer size")
    parser.add_argument("--dpdk-variants", type=Path, metavar="JSON",
                        help="Interleave named DPDK settings from a JSON array")
    parser.add_argument("--dpdk-jumbo", action="store_true",
                        help="Use MTU 4200, 2 MiB pages, and sixteen QPs across four DPDK polling threads")
    parser.add_argument("--dpdk-sudo", action="store_true", help="Start the DPDK ranks with transient systemd services")
    parser.add_argument("--two-way", action="store_true", help="Use one NCCL ring channel in each direction")
    parser.add_argument("--tune-minutes", type=int, metavar="MINUTES",
                        help="Keep a paired DPDK session open for sequential parameter jobs")
    parser.add_argument("--interface", default="enP7s7", help="NCCL bootstrap interface")
    parser.add_argument("--bootstrap-port", type=int, default=29760)
    parser.add_argument("--lock-fd", type=int, help="Inherited Spark lock held by the port setup launcher")
    parser.add_argument("--sizes", type=int, nargs="+")
    parser.add_argument("--repetitions", type=int)
    args = parser.parse_args()
    if args.transport == "dpdk" and (not args.dpdk_lib_dir or not args.dpdk_lib_dir.is_absolute()):
        parser.error("The paired DPDK sweep needs an absolute --dpdk-lib-dir.")
    uses_dpdk = args.transport == "dpdk" or (args.transport == "plugin" and args.net_name in DPDK_NETS)
    if bool(args.dpdk_profile) != uses_dpdk:
        parser.error("--dpdk-profile is required for, and only used by, the OCS NCCL Net plugins.")
    windows = args.dpdk_send_windows
    if windows is not None and (
        not uses_dpdk or len(set(windows)) != len(windows) or any(not 1 <= window <= 512 for window in windows)
    ):
        parser.error("--dpdk-send-windows requires a DPDK backend and distinct windows of 1–512 packets.")
    buffers = args.nccl_buffer_mib
    if buffers is not None and (not uses_dpdk or len(set(buffers)) != len(buffers)):
        parser.error("--nccl-buffer-mib requires a DPDK backend and distinct buffer sizes.")
    if args.dpdk_variants and (not uses_dpdk or windows is not None or args.tune_minutes is not None):
        parser.error("--dpdk-variants requires a DPDK sweep and supplies its own send windows.")
    if args.dpdk_sudo and (not args.dpdk_profile or not os.isatty(0)):
        parser.error("--dpdk-sudo requires a DPDK backend and a terminal on Spark-04.")
    if args.dpdk_jumbo and not (uses_dpdk and args.dpdk_sudo):
        parser.error("--dpdk-jumbo requires a DPDK backend and --dpdk-sudo for temporary host setup.")
    if args.two_way and uses_dpdk and not args.dpdk_jumbo:
        parser.error("Two-way DPDK requires --dpdk-jumbo to configure both peer paths.")
    if args.two_way and args.transport == "plugin" and not uses_dpdk:
        parser.error("--two-way requires an OCS DPDK plugin in plugin mode.")
    if args.tune_minutes is not None and (
        args.transport != "dpdk" or not args.dpdk_sudo or args.tune_minutes < 1
        or args.sizes is not None or args.repetitions is not None or windows is not None or buffers is not None
        or args.two_way
    ):
        parser.error("--tune-minutes requires the dpdk backend, --dpdk-sudo, and a positive duration. "
                     "Submit sizes, repetitions, send windows and NCCL buffer sizes as tuning jobs.")
    if not (args.binary.is_absolute() and args.lib_dir.is_absolute()):
        parser.error("Use absolute paths accessible on all four hosts.")
    if not 1024 <= args.bootstrap_port <= 65535:
        parser.error("Use an unprivileged NCCL bootstrap port.")
    if args.transport == "control" and (args.sizes or args.repetitions is not None):
        parser.error("The management-network correctness check has a fixed workload.")
    sizes = args.sizes or ([1048576 if args.two_way else 4096] if args.transport == "control"
                          else [4096, 65536, 1048576, 4194304, 16777216])
    repetitions = args.repetitions if args.repetitions is not None else (1 if args.transport == "control" else 3)
    if len(set(sizes)) != len(sizes) or any(size < 16 or size % 16 for size in sizes) or repetitions < 1:
        parser.error("Use distinct buffer sizes divisible by 16 and positive repetitions.")
    try:
        topology = json.loads(args.topology.read_text())
        if args.dpdk_jumbo:
            topology["pmtu"] = 4096
        ranks, hosts = check_topology(topology)
        with ExitStack() as stack:
            acquire_benchmark_lock(stack, args.lock_fd)
            previous_handler = signal.signal(signal.SIGTERM, stop_on_sigterm)
            stack.callback(signal.signal, signal.SIGTERM, previous_handler)
            if args.tune_minutes:
                from nccl_dpdk_tuning import run_tuning
                run_tuning(args, topology, ranks, hosts)
            else:
                run_sweeps(args, topology, ranks, hosts, sizes, repetitions)
    except (OSError, KeyError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
