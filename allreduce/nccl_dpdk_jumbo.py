#!/usr/bin/env python3
"""Temporarily configure the two NCCL data ports and a dedicated hugetlbfs."""

import grp
import hashlib
import json
import os
from pathlib import Path
import pwd
import re
import signal
import subprocess
import sys
import time


PAGE_POOL = Path("/sys/kernel/mm/hugepages/hugepages-2048kB")
PCI = Path("/sys/bus/pci/devices")
NET = Path("/sys/class/net")
PAGES = 128
MTU = 4200
PCI_ADDRESS = re.compile(r"[0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]")


def command(*args, capture=False):
    return subprocess.run(args, check=True, text=True, capture_output=capture, timeout=15).stdout


def count(name):
    return int((PAGE_POOL / name).read_text())


def snapshot(interfaces, parents=()):
    settings = {
        "interfaces": {
            interface: int((NET / interface / "mtu").read_text())
            for interface in interfaces
        },
        "nr_hugepages": count("nr_hugepages"),
    }
    if parents:
        settings["vf_counts"] = {
            parent: int((PCI / parent / "sriov_numvfs").read_text()) for parent in parents
        }
    return settings


def data_interfaces(pci_devices):
    interfaces = []
    for device in pci_devices:
        if not re.fullmatch(r"000[02]:01:00\.[01]", device):
            raise ValueError(f"Unexpected NCCL data-port PCI address {device}")
        paths = list((PCI / device / "net").iterdir())
        if len(paths) != 1:
            raise RuntimeError(f"Expected one interface on {device}.")
        result = command("/usr/sbin/devlink", "dev", "param", "show", f"pci/{device}",
                         "name", "enable_roce", capture=True)
        if "cmode driverinit value false" not in result:
            raise RuntimeError(f"{device} must already be in DPDK mode.")
        interfaces.append(paths[0].name)
    return interfaces


def vf_for_parent(parent):
    vf = (parent / "virtfn0").resolve(strict=True)
    if not PCI_ADDRESS.fullmatch(vf.name) or (vf / "physfn").resolve(strict=True) != parent.resolve():
        raise RuntimeError(f"{vf}: unexpected parent for {parent.name}.")
    return vf


def vf_interface(vf):
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        interfaces = list((vf / "net").glob("*"))
        if len(interfaces) == 1:
            return interfaces[0]
        time.sleep(0.1)
    raise RuntimeError(f"Expected one interface on VF {vf.name}.")


def configure_rx_vf(vf, pf_interface):
    # Give the VF a different destination MAC from the PF on the same link.
    pf_mac = (NET / pf_interface / "address").read_text().strip()
    suffix = hashlib.blake2s(pf_mac.encode("ascii"), digest_size=5).hexdigest()
    mac = "02:" + ":".join(suffix[i:i + 2] for i in range(0, len(suffix), 2))
    command("/usr/sbin/ip", "link", "set", "dev", pf_interface, "vf", "0", "mac", mac)
    vf_interface(vf)
    devlink = "/usr/sbin/devlink"
    target = f"pci/{vf.name}"
    param = ("dev", "param", "show", target, "name", "enable_roce")
    mode = "cmode driverinit value false"
    if mode not in command(devlink, *param, capture=True):
        command(devlink, "dev", "param", "set", target, "name", "enable_roce",
                "value", "false", "cmode", "driverinit")
        command(devlink, "dev", "reload", target)
        if mode not in command(devlink, *param, capture=True):
            raise RuntimeError(f"{vf.name}: native RoCE remains enabled.")

    # The new interface can be renamed by udev after the PCI driver binds.
    for _ in range(3):
        interface = vf_interface(vf)
        try:
            command("/usr/sbin/ip", "link", "set", "dev", interface.name,
                    "address", mac, "mtu", str(MTU), "up")
            if ((interface / "address").read_text().strip() == mac
                    and int((interface / "mtu").read_text()) == MTU):
                return
            raise RuntimeError(f"{interface.name}: VF MAC or MTU differs from the request.")
        except (FileNotFoundError, subprocess.CalledProcessError):
            if interface.exists():
                raise
    raise RuntimeError(f"{vf.name}: interface rename did not settle.")


def release_rx_vf(parent, expected):
    count_path = parent / "sriov_numvfs"
    count = int(count_path.read_text())
    if count == 0:
        return
    if count != 1 or (expected is not None and vf_for_parent(parent).name != expected):
        raise RuntimeError(f"{parent.name}: VF configuration changed during the benchmark.")
    count_path.write_text("0\n")


def main(directory, name, user, devices, two_way=False):
    if os.geteuid() or not re.fullmatch(r"ocs-nccl-dpdk-[0-9a-f]{12}-jumbo", name):
        raise ValueError("Start the jumbo guard as a transient root service.")
    uid = pwd.getpwnam(user).pw_uid
    gid = grp.getgrnam("ocs-roce-native").gr_gid
    if uid <= 0 or gid <= 0 or len(devices) != 2 or len(set(devices)) != 2:
        raise ValueError("Use a non-root rank user and two separate DPDK data ports.")
    stage = Path(directory)
    state = Path("/run") / name
    state.mkdir(mode=0o755)
    huge = state / "huge"
    huge.mkdir()
    stopping = False

    def stop(_signum, _frame):
        nonlocal stopping
        stopping = True

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)

    before = None
    changed = []
    vfs = {}
    pages = PAGES * 2 if two_way else PAGES
    parents = devices if two_way else ()
    reserved = mounted = False
    try:
        interfaces = data_interfaces(devices)
        before = snapshot(interfaces, parents)
        (state / "before.json").write_text(json.dumps(before) + "\n")
        if not stage.is_dir() or stopping:
            return
        for device in parents:
            parent = PCI / device
            if int((parent / "sriov_totalvfs").read_text()) < 1 or before["vf_counts"][device] != 0:
                raise RuntimeError(f"{device}: expected available SR-IOV capacity and no active VFs.")
        reserved = True
        target = before["nr_hugepages"] + pages
        (PAGE_POOL / "nr_hugepages").write_text(f"{target}\n")
        if count("nr_hugepages") != target or count("free_hugepages") - count("resv_hugepages") < pages:
            raise RuntimeError(f"Could not reserve {pages} additional 2 MiB pages.")
        command("/usr/bin/mount", "-t", "hugetlbfs", "-o",
                f"pagesize=2M,size={pages * 2}M,uid={uid},gid={gid},mode=0700", "none", str(huge))
        mounted = True
        for interface, mtu in before["interfaces"].items():
            if mtu != MTU:
                changed.append(interface)
                command("/usr/sbin/ip", "link", "set", "dev", interface, "mtu", str(MTU))
        ready = snapshot(interfaces)
        if set(ready["interfaces"].values()) != {MTU}:
            raise RuntimeError("Could not set both NCCL data ports to MTU 4200.")
        if two_way:
            for device, interface in zip(devices, interfaces, strict=True):
                if not stage.is_dir() or stopping:
                    return
                parent = PCI / device
                count_path = parent / "sriov_numvfs"
                if int(count_path.read_text()) != 0:
                    raise RuntimeError(f"{device}: a VF appeared after preflight.")
                count_path.write_text("1\n")
                vfs[device] = None
                vf = vf_for_parent(parent)
                vfs[device] = vf.name
                configure_rx_vf(vf, interface)
            (state / "rx-vfs.json").write_text(json.dumps(vfs) + "\n")
        (state / "ready").touch()
        while stage.is_dir() and not stopping:
            time.sleep(0.15)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        (state / "error").write_text(str(error) + "\n")
        raise
    finally:
        errors = []
        for device, vf_name in reversed(vfs.items()):
            try:
                release_rx_vf(PCI / device, vf_name)
            except (OSError, RuntimeError) as error:
                errors.append(str(error))
        for interface in reversed(changed):
            try:
                command("/usr/sbin/ip", "link", "set", "dev", interface, "mtu",
                        str(before["interfaces"][interface]))
            except (OSError, subprocess.SubprocessError) as error:
                errors.append(str(error))
        if mounted:
            try:
                command("/usr/bin/umount", str(huge))
                mounted = False
            except (OSError, subprocess.SubprocessError) as error:
                errors.append(str(error))
        if reserved and not mounted:
            try:
                (PAGE_POOL / "nr_hugepages").write_text(f"{before['nr_hugepages']}\n")
            except OSError as error:
                errors.append(str(error))
        if before:
            try:
                after = snapshot(before["interfaces"], parents)
                (state / "after.json").write_text(json.dumps(after) + "\n")
                if after != before:
                    errors.append("Port MTUs, VF counts, or hugepage count differ from their initial settings.")
            except OSError as error:
                errors.append(str(error))
        if errors:
            (state / "restore-error").write_text("\n".join(errors) + "\n")
            raise RuntimeError("Jumbo setup restoration failed.")
        (state / "restored").touch()


if __name__ == "__main__":
    two_way = sys.argv[-1] == "--two-way"
    main(*sys.argv[1:4], sys.argv[4:-1] if two_way else sys.argv[4:], two_way)
