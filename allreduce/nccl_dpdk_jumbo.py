#!/usr/bin/env python3
"""Temporarily configure the two NCCL data ports and a dedicated hugetlbfs."""

import grp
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
PAGES = 128
MTU = 4200


def command(*args, capture=False):
    return subprocess.run(args, check=True, text=True, capture_output=capture, timeout=15).stdout


def count(name):
    return int((PAGE_POOL / name).read_text())


def snapshot(interfaces):
    return {
        "interfaces": {
            interface: int(Path(f"/sys/class/net/{interface}/mtu").read_text())
            for interface in interfaces
        },
        "nr_hugepages": count("nr_hugepages"),
    }


def data_interfaces(pci_devices):
    interfaces = []
    for device in pci_devices:
        if not re.fullmatch(r"000[02]:01:00\.[01]", device):
            raise ValueError(f"Unexpected NCCL data-port PCI address {device}")
        paths = list(Path(f"/sys/bus/pci/devices/{device}/net").iterdir())
        if len(paths) != 1:
            raise RuntimeError(f"Expected one interface on {device}.")
        result = command("/usr/sbin/devlink", "dev", "param", "show", f"pci/{device}",
                         "name", "enable_roce", capture=True)
        if "cmode driverinit value false" not in result:
            raise RuntimeError(f"{device} must already be in DPDK mode.")
        interfaces.append(paths[0].name)
    return interfaces


def main(directory, name, user, devices):
    if os.geteuid() or not re.fullmatch(r"ocs-nccl-dpdk-[0-9a-f]{12}-jumbo", name):
        raise ValueError("Start the jumbo guard as a transient root service.")
    uid = pwd.getpwnam(user).pw_uid
    gid = grp.getgrnam("ocs-roce-native").gr_gid
    if uid <= 0 or gid <= 0 or len(set(devices)) != 2:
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
    reserved = mounted = False
    try:
        interfaces = data_interfaces(devices)
        before = snapshot(interfaces)
        (state / "before.json").write_text(json.dumps(before) + "\n")
        if not stage.is_dir() or stopping:
            return
        reserved = True
        target = before["nr_hugepages"] + PAGES
        (PAGE_POOL / "nr_hugepages").write_text(f"{target}\n")
        if count("nr_hugepages") != target or count("free_hugepages") - count("resv_hugepages") < PAGES:
            raise RuntimeError("Could not reserve 128 additional 2 MiB pages.")
        command("/usr/bin/mount", "-t", "hugetlbfs", "-o",
                f"pagesize=2M,size=256M,uid={uid},gid={gid},mode=0700", "none", str(huge))
        mounted = True
        for interface, mtu in before["interfaces"].items():
            if mtu != MTU:
                changed.append(interface)
                command("/usr/sbin/ip", "link", "set", "dev", interface, "mtu", str(MTU))
        ready = snapshot(interfaces)
        if set(ready["interfaces"].values()) != {MTU}:
            raise RuntimeError("Could not set both NCCL data ports to MTU 4200.")
        (state / "ready").touch()
        while stage.is_dir() and not stopping:
            time.sleep(0.15)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        (state / "error").write_text(str(error) + "\n")
        raise
    finally:
        errors = []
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
        if before and snapshot(before["interfaces"]) != before:
            errors.append("Port MTUs or hugepage count differ from their initial settings.")
        if errors:
            (state / "restore-error").write_text("\n".join(errors) + "\n")
            raise RuntimeError("Jumbo setup restoration failed.")
        (state / "restored").touch()


if __name__ == "__main__":
    main(*sys.argv[1:4], sys.argv[4:])
