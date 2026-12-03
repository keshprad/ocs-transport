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


RELEASE_ROOT = Path("/opt/ocs-roce-app-bw")
RELEASE = RELEASE_ROOT / "8c5058a-aggregate"
UNIT_NAME = re.compile(r"ocs-roce-(?:one-way-verbs-(?:same|split)-(?:1500|4200)-[12]|"
                       r"ring-verbs-(?:forward|reverse)-(?:tx|rx))\.service")
BINARIES = ("roce_write", "roce_app_write", "provider/libroce_dpdk-rdmav34.so")
IDLE_STATES = ("inactive", "failed")

LAUNCH_PROBE = """
import ctypes
from pathlib import Path
import subprocess
import sys

worker, app, provider = map(Path, sys.argv[1:])
subprocess.run([worker, "--help"], stdout=subprocess.DEVNULL, check=True, timeout=8)
result = subprocess.run([app], capture_output=True, text=True, timeout=8)
if result.returncode != 1 or not result.stderr.startswith("usage: roce_app_write "):
    sys.exit(f"Unexpected application launch result ({result.returncode}): {result.stderr}")
ctypes.CDLL(str(provider))
"""


def systemctl(*args):
    return subprocess.check_output(("/usr/bin/systemctl", *args), text=True, timeout=30).strip()


def parse_command(actual):
    (argv,) = re.findall(r"argv\[\]=(.*?) ;", actual)
    return shlex.split(argv)


def read_command(unit):
    return parse_command(systemctl("show", "-p", "ExecStart", "--value", unit))


def read_args(argv, *, reverse, inline, memfd=False):
    start = argv.index("--") + 1
    if reverse:
        argv[start] = {"tx": "rx", "rx": "tx"}[argv[start]]
    role = argv[start]
    options = ("--start-gate", "--app-post-batch", "--mr-socket") if memfd else ("--start-gate", "--app-post-batch")
    for option in options:
        if option in argv:
            index = argv.index(option)
            del argv[index:index + 2]
    argv = [arg for arg in argv if arg not in ("--scatter-gather", "--verbs-queues")]
    argv += ["--read"]
    if role == "tx":
        argv += ["--start-gate", "28872", "--app-post-batch", "32"]
        if not memfd:
            argv += ["--verbs-queues"]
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


def check_executable_mount(directory):
    if os.statvfs(directory).f_flag & os.ST_NOEXEC:
        raise ValueError(f"benchmark executable directory is on a noexec mount: {directory}")


def verify_launch(mounts):
    # Exercise the installed launcher paths with the same read-only binds and
    # account as the bandwidth units, without configuring or using a port.
    subprocess.run((
        "/usr/bin/systemd-run", "--quiet", "--wait", "--pipe", "--collect", "--service-type=exec",
        "--uid=ocs-roce-native", "--gid=ocs-roce-native", "--property=NoNewPrivileges=yes",
        "--property=ProtectHome=yes", "--property=ProtectSystem=strict", "--property=PrivateTmp=yes",
        f"--property=BindReadOnlyPaths={mounts}", f"--setenv=LD_LIBRARY_PATH={RELEASE / 'lib'}",
        "/usr/bin/python3", "-I", "-c", LAUNCH_PROBE, *(str(RELEASE / name) for name in BINARIES),
    ), check=True, timeout=30)


def apply(stage, state):
    manifest = json.loads((stage / "units.json").read_text())
    units = manifest["units"]
    if not units or any(not UNIT_NAME.fullmatch(name) for name in units):
        raise ValueError("unexpected benchmark unit list")
    commands = {}
    for unit, config in units.items():
        if systemctl("show", "-p", "ActiveState", "--value", unit) not in IDLE_STATES:
            raise ValueError(f"{unit} is not idle")
        argv = read_command(unit)
        if len(argv) < 6 or argv[4] not in (str(RELEASE / "run_app"), "/usr/local/libexec/ocs-roce-ring-gather-app"):
            raise ValueError(f"unexpected launcher for {unit}")
        changed = read_args(argv, **config)
        commands[unit] = changed, service_command(changed)
    check_executable_mount(state.parent)
    state.mkdir(mode=0o755)
    try:
        (state / "units.json").write_text(json.dumps(list(units)))
        for name in BINARIES:
            target = state / name
            target.parent.mkdir(mode=0o755, exist_ok=True)
            shutil.copyfile(stage / name, target)
            target.chmod(0o755)
            if hashlib.sha256(target.read_bytes()).hexdigest() != manifest["sha256"][name]:
                raise ValueError(f"staged benchmark binary changed: {name}")
        mounts = " ".join(f"{state / name}:{RELEASE / name}" for name in BINARIES)
        verify_launch(mounts)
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
    print("READ worker, application, and provider passed the service launch check", flush=True)


def restore(state):
    if not state.exists():
        return
    for unit in json.loads((state / "units.json").read_text()):
        if not UNIT_NAME.fullmatch(unit):
            raise ValueError(f"unexpected unit {unit}")
        if systemctl("show", "-p", "ActiveState", "--value", unit) not in IDLE_STATES:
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
    state = RELEASE_ROOT / args.tag
    if args.action == "apply":
        apply(args.stage, state)
    else:
        restore(state)
