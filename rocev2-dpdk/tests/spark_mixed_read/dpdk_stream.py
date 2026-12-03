"""Start a DPDK worker and its libibverbs client under one transient unit."""
from contextlib import ExitStack
import json
import os
from pathlib import Path
import subprocess
import sys
import time

SIZE = 1 << 20

def main(output, role, port, address, pci, cpu, app_cpu, huge_dir, writes, gate):
    output = Path(output)
    stage = Path(__file__).resolve().parent
    paths = Path(os.environ["RUNTIME_DIRECTORY"])
    os.environ["XDG_RUNTIME_DIR"] = str(paths)
    libs = Path(os.environ["LD_LIBRARY_PATH"])
    mr = str(paths / "mr.sock")
    app = str(paths / "app.sock")
    cpus = ",".join(str(i) for i in range(int(cpu), int(cpu) + 4))
    worker = [
        str(stage / "bin/roce_write"), "-l", cpus, "--iova-mode=va", "--no-telemetry",
        f"--huge-dir={huge_dir}", "--socket-mem=128", "--huge-unlink=always", f"--file-prefix={paths.name}",
        "-d", str(libs / "librte_mempool_ring.so.24"), "-d", str(libs / "librte_net_mlx5.so.24"),
        "-a", f"{pci},max_dump_files_num=1", "--", role, str(SIZE), "127.0.0.1", port,
        address, "4096", pci, "--qps", "16", "--workers", "4", "--writes", writes,
        "--read", "--report-bw", "--prefault-app", "--app-socket", app, "--mr-socket", mr, "--hardware-peer",
    ]
    if role == "tx":
        worker += ["--verbs-queues", "--app-post-batch", "32",
                   "--send-window", "256", "--tx-burst", "16", "--start-gate", gate]
    else:
        worker += ["--scatter-gather"]
    app_command = ["/usr/bin/setpriv", "--ambient-caps=-all", "--inh-caps=-all",
                   "/usr/bin/taskset", "-c", app_cpu, str(stage / "bin/roce_app_write"), app]
    (output / "commands.json").write_text(json.dumps({"worker": worker, "app": app_command}, indent=2) + "\n")

    with ExitStack() as stack:
        def launch(argv, name, env=None):
            log = stack.enter_context((output / f"{name}.log").open("x"))
            stderr = stack.enter_context((output / f"{name}.stderr").open("x"))
            child = subprocess.Popen(argv, stdout=log, stderr=stderr, env=env)
            def close():
                if child.poll() is None:
                    child.kill()
                child.wait(timeout=5)
            stack.callback(close)
            return child

        w = launch(worker, "worker")
        deadline = time.monotonic() + 40
        while "application listener ready" not in (output / "worker.log").read_text().splitlines():
            if w.poll() is not None or time.monotonic() >= deadline:
                raise RuntimeError("DPDK application listener did not start")
            time.sleep(.05)
        a = launch(app_command, "app", {**os.environ, "ROCE_DPDK_MR_SOCKET": mr})
        if w.wait(timeout=215) or a.wait(timeout=45):
            raise RuntimeError("DPDK worker or provider application failed")

if __name__ == "__main__":
    main(*sys.argv[1:])
