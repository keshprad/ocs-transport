#!/usr/bin/env python3
"""Run application-backed RoCEv2 WRITEs with four independent processes."""

import argparse
from contextlib import ExitStack
import fcntl
import os
from pathlib import Path
import re
import select
import socket
import subprocess
import sys
import tempfile

from check_memif import BINARY, command

APPLICATION = BINARY.with_name("roce_app_write")


def process(stack, args, env=None):
    child = subprocess.Popen(args, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

    def stop():
        if child.poll() is None:
            child.kill()
        child.wait(timeout=5)
        child.stdout.close()
        child.stderr.close()

    stack.callback(stop)
    return child


def expect_ready(child, marker):
    ready, _, _ = select.select([child.stdout], [], [], 8)
    line = child.stdout.readline() if ready else ""
    if line != marker + "\n":
        if child.poll() is None:
            child.terminate()
        stdout, stderr = child.communicate(timeout=5)
        raise AssertionError(f"expected {marker!r}, got {line!r}\n{stdout}{stderr}")


def expect_success(child, *markers):
    stdout, stderr = child.communicate(timeout=15)
    assert child.returncode == 0 and all(marker in stdout for marker in markers), stdout + stderr
    print(stdout.strip())
    return stdout


def check_idle_session(cpus):
    with tempfile.TemporaryDirectory(prefix="roce-idle-") as directory, ExitStack() as stack:
        directory = Path(directory)
        with socket.socket() as unused:
            unused.bind(("127.0.0.1", 0))
            port = unused.getsockname()[1]

        def attach(role, cpu, ip):
            path = directory / f"{role}.sock"
            worker = process(stack, command(cpu, directory, role, 64, port, ip, 1024) +
                             ["--writes", "1", "--app-session", "--app-socket", str(path)])
            expect_ready(worker, "application listener ready")
            app = stack.enter_context(socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET))
            app.settimeout(5)
            app.connect(str(path))
            assert app.recv(128), "expected workload description"
            with os.fdopen(os.memfd_create("idle-slot", os.MFD_ALLOW_SEALING), "rb+") as slot:
                slot.truncate(os.sysconf("SC_PAGE_SIZE"))
                fcntl.fcntl(slot, fcntl.F_ADD_SEALS, fcntl.F_SEAL_SHRINK | fcntl.F_SEAL_GROW | fcntl.F_SEAL_SEAL)
                socket.send_fds(app, [b"\x01"], [slot.fileno()])
            if role == "tx":
                assert app.recv(1) == b"E", "sender setup failed"
            # No work is posted. Discard the attached queue fd with recv().
            assert app.recv(1) == (b"\x03" if role == "rx" else b"\x04"), "expected worker queue"
            return worker, app

        rx, rx_app = attach("rx", cpus[0], "192.0.2.2")
        expect_ready(rx, "control listener ready")
        tx, tx_app = attach("tx", cpus[1], "192.0.2.1")
        # Stay connected beyond the worker's 30-second progress deadline.
        readable, _, _ = select.select([rx_app, tx_app], [], [], 31)
        assert not readable, "worker closed or sent a control message while the session was idle"
        tx_app.sendall(b"D")
        assert rx_app.recv(1) == b"D"
        rx_app.sendall(b"V")
        assert rx_app.recv(1) == b"C" and tx_app.recv(1) == b"C"
        expect_success(tx, "WRITE session sent: 0 bytes, 0 WRITEs")
        expect_success(rx, "WRITE session received: 0 bytes, 0 WRITEs")


def check(cpus, size, writes, qps, workers, device, *, scatter_gather=False, cm=False,
          provider=None, post_batch=None, native_queues=False, rdmacm=False, external_qp=False,
          source_option=None, multiple_targets=False, tx_mode_args=None, tx_mode_env=None, session_bulk=False):
    tx_mode = "scatter-gather" if scatter_gather else "copy"
    worker_env = os.environ.copy()
    worker_env.pop("ROCE_DPDK_TX_MODE", None)
    if tx_mode_env is not None:
        worker_env["ROCE_DPDK_TX_MODE"] = tx_mode_env
    if tx_mode_args is None:
        tx_mode_args = ["--scatter-gather"] if scatter_gather else ["--tx-mode", "copy"]
    with tempfile.TemporaryDirectory(prefix="roce-app-memif-") as directory, ExitStack() as stack:
        with socket.socket() as unused:
            unused.bind(("127.0.0.1", 0))
            port = unused.getsockname()[1]
        directory = Path(directory)
        options = ["--report-bw", "--writes", str(writes), "--qps", str(qps), "--workers", str(workers)]
        if session_bulk:
            options.append("--app-session-bulk")
        if multiple_targets:
            options.append("--multi-mr-targets")
        app_options = ["--kernel-mr", device] if device else []
        tx_mac = "02:00:c0:00:02:01" if cm else None
        rx_mac = "02:00:c0:00:02:02" if cm else None
        rx_cm = ["--cm-peer", "192.0.2.1", tx_mac] if cm else []
        tx_cm = ["--cm-peer", "192.0.2.2", rx_mac] if cm else []
        rx_mr = ["--mr-socket", str(directory / "rx-mr.sock")] if provider else []
        tx_mr = ["--mr-socket", str(directory / "tx-mr.sock")] if provider else []
        rx_cma = ["--rdmacm-socket", str(directory / "rx-cma.sock")] if rdmacm else []
        tx_cma = ["--rdmacm-socket", str(directory / "tx-cma.sock")] if rdmacm else []

        rx_path = directory / "rx.sock"
        rx = process(stack, command(cpus[:workers], directory, "rx", size, port, "192.0.2.2", 1024, mac=rx_mac)
                     + options + rx_cm + rx_mr + rx_cma + ["--app-socket", str(rx_path)], env=worker_env)
        expect_ready(rx, "application listener ready")
        rx_env = {**os.environ, "ROCE_DPDK_MR_SOCKET": rx_mr[1], "RDMAV_DRIVERS": provider} if provider else None
        if rdmacm:
            rx_env["ROCE_DPDK_CM_SOCKET"] = rx_cma[1]
            rx_env["ROCE_DPDK_CM_EXTERNAL_QP"] = "1" if external_qp else "0"
        rx_app = process(stack, [APPLICATION, str(rx_path), *app_options], env=rx_env)
        expect_ready(rx, "control listener ready")

        tx_path = directory / "tx.sock"
        tx_options = options + tx_mode_args
        if post_batch:
            tx_options += ["--app-post-batch", str(post_batch)]
        if native_queues:
            tx_options.append("--verbs-queues")
        if source_option:
            tx_options.append(source_option)
        tx = process(stack, command(cpus[workers:2 * workers], directory, "tx", size, port, "192.0.2.1", 1024, mac=tx_mac)
                     + tx_options + tx_cm + tx_mr + tx_cma + ["--app-socket", str(tx_path)], env=worker_env)
        expect_ready(tx, "application listener ready")
        tx_env = {**os.environ, "ROCE_DPDK_MR_SOCKET": tx_mr[1], "RDMAV_DRIVERS": provider} if provider else None
        if rdmacm:
            tx_env["ROCE_DPDK_CM_SOCKET"] = tx_cma[1]
            tx_env["ROCE_DPDK_CM_EXTERNAL_QP"] = "1" if external_qp else "0"
        tx_app = process(stack, [APPLICATION, str(tx_path), *app_options], env=tx_env)

        total = size * writes * qps
        cm_marker = ("RoCEv2 CM established", "RoCEv2 CM disconnected") if cm else ()
        tx_log = expect_success(tx, f"WRITE complete: {total} bytes", f" tx_mode={tx_mode}\n", *cm_marker)
        rx_log = expect_success(rx, f"WRITE verified: {total} bytes", *cm_marker)
        app_marker = ("Application CM established",) if cm else ()
        if rdmacm:
            app_marker = ("Application librdmacm established", "Application librdmacm disconnected")
        completion_suffix = " via libibverbs" if native_queues or (session_bulk and provider) else ""
        serial_marker = (f"APP_SERIAL_COMPLETIONS writes_per_qp={writes}",) if (
            (native_queues or session_bulk) and scatter_gather and post_batch == 1
        ) else ()
        tx_app_log = expect_success(tx_app, f"Application completed {total} bytes",
                                    f"Application observed {writes} WRITE completions per QP{completion_suffix}",
                                    *app_marker, *serial_marker)
        target_marker = ("Application verified both registered destination buffers",) if multiple_targets else ()
        rx_app_log = expect_success(rx_app, f"Application verified {total} bytes", *app_marker, *target_marker)
        if rdmacm:
            pattern = r"RoCEv2 CM established local_qpn=([0-9a-f]{6}) peer_qpn=([0-9a-f]{6})"
            tx_qps = re.search(pattern, tx_log)
            rx_qps = re.search(pattern, rx_log)
            assert tx_qps and rx_qps, tx_log + rx_log
            assert tx_qps.groups() == rx_qps.groups()[::-1], tx_log + rx_log
            for qps, app_log in ((tx_qps, tx_app_log), (rx_qps, rx_app_log)):
                created = (f"Application created verbs QP {qps[1]} before CM" if external_qp else
                           f"Application created CM-owned verbs QP {qps[1]}")
                assert created in app_log.split("Application librdmacm established", 1)[0], app_log


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    registration = parser.add_mutually_exclusive_group()
    registration.add_argument("--kernel-mr", metavar="DEVICE", help="register through this loaded kernel device")
    registration.add_argument("--verbs-provider", metavar="PREFIX", type=lambda path: str(Path(path).resolve()),
                              help="register through this libibverbs provider path without -rdmav34.so")
    args = parser.parse_args()
    cpus = sorted(os.sched_getaffinity(0))
    if len(cpus) < 2:
        raise RuntimeError("application test needs two available CPUs")
    if args.verbs_provider:
        check(cpus, 1027, 521, 2, 1, None, scatter_gather=True, provider=args.verbs_provider)
        check(cpus, 8195, 521, 1, 1, None, scatter_gather=True, provider=args.verbs_provider,
              post_batch=31, session_bulk=True)
        check(cpus, 8195, 3, 1, 1, None, cm=True, provider=args.verbs_provider,
              post_batch=1, native_queues=True, rdmacm=True, external_qp=True)
        check(cpus, 8195, 3, 1, 1, None, scatter_gather=True, cm=True, provider=args.verbs_provider,
              post_batch=1, native_queues=True, rdmacm=True, external_qp=True)
        check(cpus, 1024, 4, 1, 1, None, scatter_gather=True, cm=True, provider=args.verbs_provider,
              post_batch=1, native_queues=True, rdmacm=True)
        for gather in (False, True):
            check(cpus, 8195, 521, 1, 1, None, scatter_gather=gather, cm=True,
                  provider=args.verbs_provider, post_batch=31, native_queues=True, rdmacm=True)
            for option in ("--two-sge-writes", "--multi-mr-writes"):
                check(cpus, 8195, 3, 1, 1, None, scatter_gather=gather, cm=True,
                      provider=args.verbs_provider, post_batch=1, native_queues=True, rdmacm=True,
                      source_option=option)
        check(cpus, 8195, 3, 1, 1, None, scatter_gather=True, cm=True,
              provider=args.verbs_provider, post_batch=1, native_queues=True, rdmacm=True,
              source_option="--multi-mr-writes", multiple_targets=True)
        if len(cpus) >= 4:
            check(cpus, 8195, 3, 4, 2, None, provider=args.verbs_provider, post_batch=1, native_queues=True)
            check(cpus, 8195, 3, 4, 2, None, provider=args.verbs_provider, post_batch=3,
                  native_queues=True, multiple_targets=True)
        return
    if not args.kernel_mr:
        check_idle_session(cpus)
        with tempfile.TemporaryDirectory(prefix="roce-latency-") as directory:
            for name, options in (("worker", []), ("application", ["--memfd-app-latency"]),
                                  ("read", ["--read", "--memfd-app-latency"])):
                subprocess.run([sys.executable, Path(__file__).with_name("memfd_latency.py"),
                                "memif", Path(directory) / name, "--size", "1027",
                                "--warmup", "1", "--samples", "5", *options], check=True)
    check(cpus, 8195, 1, 1, 1, args.kernel_mr, scatter_gather=True, tx_mode_args=[])
    check(cpus, 1027, 521, 2, 1, args.kernel_mr, scatter_gather=True)
    check(cpus, 8195, 521, 1, 1, args.kernel_mr, scatter_gather=True, post_batch=31, session_bulk=True)
    check(cpus, 8195, 1, 1, 1, args.kernel_mr, tx_mode_args=[], tx_mode_env="copy")
    check(cpus, 8195, 1, 1, 1, args.kernel_mr, tx_mode_env="scatter-gather")
    check(cpus, 8195, 3, 1, 1, args.kernel_mr, scatter_gather=True, cm=True, post_batch=1)
    if len(cpus) >= 4:
        check(cpus, 8195, 521, 4, 2, args.kernel_mr, scatter_gather=True, post_batch=31, session_bulk=True)
        check(cpus, 262147, 3, 4, 2, args.kernel_mr, post_batch=1)
        check(cpus, 262147, 3, 4, 2, args.kernel_mr, scatter_gather=True, post_batch=1)


if __name__ == "__main__":
    main()
