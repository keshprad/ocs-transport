"""Start the four DPDK rank services under the caller's benchmark lock."""

from contextlib import ExitStack, contextmanager
import getpass
import hashlib
import json
from pathlib import Path
import shlex
import subprocess
import uuid


SUPERVISE = """
import hashlib
from itertools import count
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import time

directory = Path(sys.argv[1])
manifest = (directory / 'plan.json').read_bytes()
if hashlib.sha256(manifest).hexdigest() != sys.argv[2]:
    raise SystemExit('Rank trial plan changed before start.')
trials = json.loads(manifest)
tuning = sys.argv[3] == 'tuning'
child = None

def terminate(signum, _frame):
    if child is not None and child.poll() is None:
        os.killpg(child.pid, signal.SIGTERM)
        try:
            child.wait(timeout=8)
        except subprocess.TimeoutExpired:
            os.killpg(child.pid, signal.SIGKILL)
            child.wait()
    raise SystemExit(128 + signum)

signal.signal(signal.SIGTERM, terminate)
for index in count() if tuning else range(len(trials)):
    marker = directory / f'{index}.start'
    while not marker.is_file():
        if not directory.is_dir():
            raise SystemExit('The rank service was cancelled before launch.')
        time.sleep(0.05)

    status = 1
    try:
        if tuning:
            request = json.loads(marker.read_text())
            template = request['template']
            if type(template) is not int or not 0 <= template < len(trials):
                raise ValueError('Unknown rank template.')
            argv = trials[template]
            env = dict(os.environ, OCS_NCCL_TUNE_JOB=json.dumps(request['parameters']))
        else:
            argv = trials[index]
            env = None
        with (directory / f'{index}.log').open('wb') as log:
            child = subprocess.Popen(argv, env=env, stdin=subprocess.DEVNULL, stdout=log,
                                     stderr=subprocess.STDOUT, start_new_session=True)
            status = child.wait()
    finally:
        pending = directory / f'{index}.tmp'
        pending.write_text(str(status))
        pending.replace(directory / f'{index}.status')
    if status and not tuning:
        raise SystemExit(status)
"""

START = """
from pathlib import Path
import sys

directory, index = sys.argv[1:3]
marker = Path(directory) / f'{index}.start'
pending = marker.with_suffix('.request')
pending.write_bytes(sys.stdin.buffer.read())
pending.replace(marker)
"""

COLLECT = """
import pathlib
import sys
import time

directory = pathlib.Path(sys.argv[1])
index = int(sys.argv[2])
status = directory / f'{index}.status'
deadline = time.monotonic() + int(sys.argv[3])
while not status.is_file() and time.monotonic() < deadline:
    time.sleep(0.1)
log = directory / f'{index}.log'
if log.is_file():
    sys.stdout.buffer.write(log.read_bytes())
if not status.is_file():
    print('The rank service did not write an exit status.', file=sys.stderr)
    raise SystemExit(125)
raise SystemExit(int(status.read_text()))
"""

class TrialFailed(RuntimeError):
    """The ranks exited and the attempt can be retried."""

STOP = """
from pathlib import Path
import os
import shutil
import signal
import subprocess
import sys
import time

unit, directory = sys.argv[1:3]
for attempt in range(60):
    process = subprocess.run(['systemctl', 'show', '--property=MainPID', '--value', unit],
                             text=True, capture_output=True)
    pid = int(process.stdout.strip() or '0')
    if not pid:
        shutil.rmtree(Path(directory))
        raise SystemExit(0)
    if not attempt:
        try:
            os.kill(pid, signal.SIGTERM)
        except ProcessLookupError:
            pass
    time.sleep(0.2)
raise SystemExit('Rank service did not stop: ' + unit)
"""

JUMBO_STATUS = """
from pathlib import Path
import subprocess
import sys
import time

name, wanted = sys.argv[1:3]
state = Path('/run') / name
for _ in range(180):
    if (state / wanted).is_file():
        raise SystemExit(0)
    for failure in ('restore-error', 'error') if wanted == 'ready' else ('restore-error',):
        details = state / failure
        if details.is_file():
            raise SystemExit(details.read_text().strip())
    unit = subprocess.run(['systemctl', 'show', '--property=ActiveState', '--value', name],
                          text=True, capture_output=True, timeout=4)
    if unit.stdout.strip() in {'inactive', 'failed'}:
        raise SystemExit(f'{name} ended before reporting {wanted}')
    time.sleep(0.25)
raise SystemExit(f'{name} did not report {wanted}')
"""


@contextmanager
def rank_services(trials, command, stop_rank, trial_timeout, jumbo_ports=None, tuning_seconds=0,
                  *, two_way=False, run_directory=None):
    name = f"ocs-nccl-dpdk-{uuid.uuid4().hex[:12]}"
    directory = f"/tmp/{name}"
    unit = f"{name}.service"
    user = getpass.getuser()
    runtime = (tuning_seconds + trial_timeout + 960 if tuning_seconds
               else 360 + len(trials) * (trial_timeout + 30))
    plans = {}
    for launches in trials:
        for host, argv, _ in launches:
            plans.setdefault(host, []).append(argv)

    jumbo_name = f"{name}-jumbo"
    if run_directory is not None:
        (run_directory / "run-unit").write_text((jumbo_name if jumbo_ports else name) + "\n")
    jumbo_setup = Path(__file__).with_name("nccl_dpdk_jumbo.py").read_text() if jumbo_ports else None
    with ExitStack() as jumbo_stack, ExitStack() as stack:
        terminal = stack.enter_context(Path("/dev/tty").open("rb"))
        digests = {}
        for host, plan in plans.items():
            subprocess.run(command(host, ["mkdir", "-m", "700", "--", directory]),
                           check=True, timeout=15)
            stack.callback(subprocess.run, command(host, ["python3", "-I", "-c", STOP, unit, directory]),
                           check=True, timeout=25)
            manifest = json.dumps(plan, separators=(",", ":")).encode()
            digests[host] = hashlib.sha256(manifest).hexdigest()
            subprocess.run(command(host, ["tee", "--", f"{directory}/plan.json"]),
                           input=manifest, stdout=subprocess.DEVNULL, check=True, timeout=20)

        for host, digest in digests.items():
            auth = ["ssh", "-tt", "-o", "ConnectTimeout=8", "-o", "ControlPath=none", "--", host]
            privilege = ["sudo", "-p", f"[sudo] password for %p on {host}: ", "--",
                         "/usr/bin/systemd-run", "--quiet", "--service-type=exec",
                         "--expand-environment=no"]
            if jumbo_setup:
                print(f"Preparing the jumbo data ports and hugepage pool on {host}.", flush=True)
                jumbo_stack.callback(subprocess.run,
                                     command(host, ["python3", "-I", "-c", JUMBO_STATUS, jumbo_name, "restored"]),
                                     check=True, timeout=60)
                jumbo = [*privilege, f"--unit={jumbo_name}", f"--property=RuntimeMaxSec={runtime + 60}",
                         "--property=TimeoutStopSec=60", "--property=UMask=0022",
                         "/usr/bin/python3", "-I", "-c", jumbo_setup, directory, jumbo_name, user,
                         *jumbo_ports[host]]
                if two_way:
                    jumbo.append("--two-way")
                subprocess.run([*auth, shlex.join(jumbo)], stdin=terminal, check=True, timeout=90)
                subprocess.run(command(host, ["python3", "-I", "-c", JUMBO_STATUS, jumbo_name, "ready"]),
                               check=True, timeout=60)
            jumbo_options = [
                f"--setenv=OCS_NCCL_HUGE_DIR=/run/{jumbo_name}/huge",
                f"--property=BindsTo={jumbo_name}.service",
                f"--property=After={jumbo_name}.service",
            ] if jumbo_setup else []
            service = [
                *privilege, "--collect", f"--unit={name}", f"--uid={user}", "--gid=ocs-roce-native",
                "--property=NoNewPrivileges=yes", f"--property=RuntimeMaxSec={runtime}",
                "--property=TimeoutStopSec=12", "--property=LimitMEMLOCK=1G",
                "--property=AmbientCapabilities=CAP_NET_ADMIN CAP_NET_RAW",
                "--property=CapabilityBoundingSet=CAP_NET_ADMIN CAP_NET_RAW",
                *jumbo_options,
                "/usr/bin/python3", "-I", "-c", SUPERVISE, directory, digest,
                "tuning" if tuning_seconds else "fixed",
            ]
            print(f"Starting DPDK rank service on {host}.", flush=True)
            subprocess.run([*auth, shlex.join(service)], stdin=terminal, check=True, timeout=90)

        def run_trial(index, *, job=None, destination=None):
            launches = trials[index if job is None else job["template"]]
            with ExitStack() as collectors_stack:
                collectors = []
                for host, _, log in launches:
                    if destination is not None:
                        log = destination / log.name
                    remote = ["python3", "-I", "-c", COLLECT, directory, index, trial_timeout + 35]
                    with log.open("w") as stream:
                        child = subprocess.Popen(command(host, remote), stdout=stream,
                                                 stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
                    collectors_stack.callback(stop_rank, child)
                    collectors.append((child, log))
                for host, _, _ in launches:
                    if job is None:
                        marker = f"{directory}/{index}.start"
                        subprocess.run(command(host, ["touch", "--", marker]), check=True, timeout=15)
                    else:
                        subprocess.run(command(host, ["python3", "-I", "-c", START, directory, index]),
                                       input=json.dumps(job).encode(), check=True, timeout=15)
                statuses = [(child.wait(timeout=trial_timeout + 40), log) for child, log in collectors]
                if any(status in (125, 255) or status < 0 for status, _ in statuses):
                    raise RuntimeError(f"Could not confirm that all ranks stopped. See {destination or statuses[0][1].parent}")
                failed = [log for status, log in statuses if status]
                if failed:
                    raise TrialFailed(f"Rank service failed. See {failed[0]}")

        yield run_trial
