"""Install and remove temporary READ overrides for the existing Spark benchmark units."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess


RELEASE = Path("/opt/ocs-roce-app-bw/8c5058a-aggregate")
UNIT_NAME = re.compile(r"ocs-roce-(?:one-way-verbs-(?:same|split)-(?:1500|4200)-[12]|"
                       r"ring-verbs-(?:forward|reverse)-(?:tx|rx))\.service")
BINARIES = ("roce_write", "roce_app_write", "provider/libroce_dpdk-rdmav34.so")


def systemctl(*args):
    return subprocess.check_output(("/usr/bin/systemctl", *args), text=True, timeout=30).strip()


def parse_command(actual):
    (argv,) = re.findall(r"argv\[\]=(.*?) ;", actual)
    return shlex.split(argv)


def read_command(unit):
    return parse_command(systemctl("show", "-p", "ExecStart", "--value", unit))


def read_args(argv, *, reverse, inline):
    start = argv.index("--") + 1
    if reverse:
        argv[start] = {"tx": "rx", "rx": "tx"}[argv[start]]
    role = argv[start]
    if "--start-gate" in argv:
        gate = argv.index("--start-gate")
        del argv[gate:gate + 2]
    if "--app-post-batch" in argv:
        batch = argv.index("--app-post-batch")
        del argv[batch:batch + 2]
    argv = [arg for arg in argv if arg not in ("--scatter-gather", "--verbs-queues")]
    argv += ["--read"]
    if role == "tx":
        argv += ["--start-gate", "28872", "--app-post-batch", "32", "--verbs-queues"]
    else:
        argv += ["--scatter-gather"]
    if inline:
        argv[argv.index("-a") + 1] += ",txqs_min_inline=0"
    return argv


def service_command(argv):
    for arg in argv:
        ordinary = re.fullmatch(r"[A-Za-z0-9_/.,:=+@-]+", arg)
        peer_vf = re.fullmatch(r"\$\{ROCE_PEER_VF\}(?:,[A-Za-z0-9_,=]+)?", arg)
        if not (ordinary or peer_vf):
            raise ValueError(f"unsupported systemd command argument {arg!r}")
    return " ".join(argv)


def apply(stage, state):
    manifest = json.loads((stage / "units.json").read_text())
    units = manifest["units"]
    if not units or any(not UNIT_NAME.fullmatch(name) for name in units):
        raise ValueError("unexpected benchmark unit list")
    commands = {}
    for unit, config in units.items():
        if systemctl("show", "-p", "ActiveState", "--value", unit) != "inactive":
            raise ValueError(f"{unit} is not idle")
        argv = read_command(unit)
        if len(argv) < 6 or argv[4] not in (str(RELEASE / "run_app"), "/usr/local/libexec/ocs-roce-ring-gather-app"):
            raise ValueError(f"unexpected launcher for {unit}")
        changed = read_args(argv, **config)
        commands[unit] = changed, service_command(changed)
    state.mkdir(mode=0o755)
    (state / "units.json").write_text(json.dumps(list(units)))
    try:
        for name in BINARIES:
            target = state / name
            target.parent.mkdir(mode=0o755, exist_ok=True)
            shutil.copyfile(stage / name, target)
            target.chmod(0o755)
            if hashlib.sha256(target.read_bytes()).hexdigest() != manifest["sha256"][name]:
                raise ValueError(f"staged benchmark binary changed: {name}")
        mounts = " ".join(f"{state / name}:{RELEASE / name}" for name in BINARIES)
        for unit, (_, command) in commands.items():
            dropin = Path("/run/systemd/system") / (unit + ".d")
            dropin.mkdir(exist_ok=True)
            conf = dropin / (state.name + ".conf")
            with conf.open("x") as file:
                file.write(f"[Service]\nExecStart=\nExecStart={command}\nBindReadOnlyPaths={mounts}\n")
        systemctl("daemon-reload")
        for unit, (argv, _) in commands.items():
            if read_command(unit) != argv:
                raise ValueError(f"temporary override did not take effect for {unit}")
    except BaseException:
        restore(state)
        raise


def restore(state):
    if not state.exists():
        return
    for unit in json.loads((state / "units.json").read_text()):
        if not UNIT_NAME.fullmatch(unit):
            raise ValueError(f"unexpected unit {unit}")
        if systemctl("show", "-p", "ActiveState", "--value", unit) not in ("inactive", "failed"):
            raise ValueError(f"stop the active benchmark unit before restoring it: {unit}")
        folder = Path("/run/systemd/system") / (unit + ".d")
        (folder / (state.name + ".conf")).unlink(missing_ok=True)
    systemctl("daemon-reload")
    shutil.rmtree(state)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("apply", "restore"))
    parser.add_argument("tag")
    parser.add_argument("stage", type=Path)
    args = parser.parse_args()
    if os.geteuid() or not re.fullmatch(r"ocs-read-bw-[a-f0-9]{12}", args.tag):
        parser.error("expected root and a benchmark run tag")
    state = Path("/run") / args.tag
    if args.action == "apply":
        apply(args.stage, state)
    else:
        restore(state)
