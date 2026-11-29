# Three-Spark RoCE Ring Experiment and Transmit Debugging

On November 24, 2026, we measured full-duplex hardware RoCE on a three-Spark, two-plane ring. A cold power cycle restored `spark-01`’s local loopback WRITE bandwidth from **11.39 to 93.24 Gb/s**. In the ring retest, all three hosts reached **185.08 Gb/s send and 185.08 Gb/s receive** with both planes active. Aggregate payload throughput reached **555.24 Gb/s**.

## Ring topology

Each neighbor pair shares one 100 Gb/s full-duplex QSFP connection. PCIe0 and PCIe2 each expose a logical RDMA path on that connection. Each Spark uses two interfaces per plane and four in total. [NVIDIA ConnectX-7 port mapping](https://docs.nvidia.com/dgx/dgx-spark/spark-clustering.html)

| Plane | Left QSFP interface | Right QSFP interface |
|---|---|---|
| PCIe0 | `enp1s0f0np0` | `enp1s0f1np1` |
| PCIe2 | `enP2p1s0f0np0` | `enP2p1s0f1np1` |

Each row below connects the first host’s right port to the second host’s left port. Every address starts with `198.18.61.` and each path uses its own `/30`. The first host initiates the control connection. Both hosts issue RDMA WRITEs during the measurement.

| Pair | PCIe0 IP suffixes | PCIe2 IP suffixes | Control TCP port |
|---|---|---|---:|
| `spark-01` ↔ `spark-02` | `.1` ↔ `.2` | `.5` ↔ `.6` | 18516 |
| `spark-02` ↔ `spark-04` | `.9` ↔ `.10` | `.13` ↔ `.14` | 18526 |
| `spark-04` ↔ `spark-01` | `.17` ↔ `.18` | `.21` ↔ `.22` | 18536 |

## Experiment protocol

- Run `ib_write_bw` 6.30 from perftest release 26.07.8 with host memory, RoCEv2, RC, 1 MiB writes, one queue pair per path, TX depth 128, inline size 0, and native warm-up. The runner is `rdma_bench.py` from commit `b17a867`.
- Use Ethernet MTU 1500 and verify active RDMA MTU 1024. Start the three neighbor pairs together after all control listeners are ready. Run PCIe0 alone, PCIe2 alone, and both together. Repeat each mode three times, rotating the order across rounds.
- Allow 20 seconds after warm-up, with a 5-second start margin, 10 seconds measured, and a 5-second end margin. `--report-both` supplies independent send and receive rates. Each native process times its own sampling window.
- Sum the relevant path rates across both neighbors within each repetition to get each host’s TX and RX totals. Report the median across repetitions. Sum all three hosts’ TX rates within each repetition to count each payload transfer once in the ring total.

Build the pinned perftest version using the [repository instructions](../../README.md#build-current-perftest). Stage the [captured ring scripts](scripts/) and the same [runner](../../rdma_bench.py) in the same absolute directory on each host, with `ib_write_bw` and `ib_write_lat` under `.perftest/bin/`. Run the controller from a host that can SSH to the three aliases in batch mode. The setup saves the initial NIC settings, enables hardware RoCE where needed, and adds temporary test IPs. Preflight checks path reachability, GID selection, and MTU.

```bash
# Run on each Spark over management SSH from the common runner directory.
bash roce-ring.sh setup

# Run on spark-04 after all three hosts are ready.
python3 -B compare-planes.py --mtu 1500 --repetitions 3

# Run on each Spark when finished to restore the saved settings.
bash roce-ring.sh restore
```

For one run, `bash run-duplex.sh 1500 pcie0`, `pcie2`, or `both` selects a mode. The client supplies `--bidirectional-write-bw`, message size, and duration. The server learns the workload from the client during negotiation.

## Bandwidth results

The per-host tables show median **send / receive in Gb/s**. Each suite completed 27 full-duplex pair trials with zero recorded counter alerts.

### Before the cold power cycle

| Spark | PCIe0 only | PCIe2 only | Both planes |
|---|---:|---:|---:|
| `spark-01` | 9.22 / 115.63 | 9.14 / 115.40 | 19.42 / 185.16 |
| `spark-02` | 108.48 / 59.06 | 108.64 / 59.07 | 185.12 / 102.26 |
| `spark-04` | 108.94 / 51.91 | 108.98 / 52.31 | 185.12 / 102.25 |

### After the cold power cycle

| Spark | PCIe0 only | PCIe2 only | Both planes |
|---|---:|---:|---:|
| `spark-01` | 88.17 / 89.04 | 88.93 / 87.65 | 185.08 / 185.08 |
| `spark-02` | 88.19 / 88.94 | 88.48 / 89.00 | 185.08 / 185.08 |
| `spark-04` | 88.71 / 87.30 | 88.29 / 89.02 | 185.08 / 185.08 |

After recovery, the individual planes performed similarly at about **88–89 Gb/s per host per direction**. With both planes active, aggregate ring payload rose from **389.67 to 555.24 Gb/s**, a **42.5%** increase over the pre-cycle two-plane run.

The wire-rate ceiling was **600 Gb/s** across three 100 Gb/s links in two directions. An IPv4 RoCEv2 framing estimate gives **555.5 Gb/s** of payload at RDMA MTU 1024. The estimate uses `600 × 1024 / (1024 + 82)` for full data packets, with about 82 bytes of Ethernet, IP, UDP, RoCE, and on-wire framing overhead. The measured ring total was within about 0.3 Gb/s of that estimate. [NVIDIA RoCEv2 packet format](https://docs.nvidia.com/onyx-eth-v3-10-4504-um.pdf)

#### Full-duplex throughput by physical link

Each rate sums PCIe0 and PCIe2 in the specified direction within a trial,
then takes the median across three trials at Ethernet MTU 1500 and RoCE
path MTU 1024. [Per-path trial data](data/rates-after.csv)

| Link (A ↔ B) | A → B (Gb/s) | B → A (Gb/s) |
|---|---:|---:|
| `spark-04` ↔ `spark-02` | 92.54 | 92.54 |
| `spark-02` ↔ `spark-01` | 92.54 | 92.54 |
| `spark-01` ↔ `spark-04` | 92.54 | 92.54 |

## Transmit debugging and recovery

1. **Split the ring result by direction and neighbor.** `spark-02` received 9.71 Gb/s from `spark-01` and 92.54 Gb/s from `spark-04` with both planes active. It sent 92.58 Gb/s to `spark-01` and 92.54 Gb/s to `spark-04`. That located the receive shortfall on the `spark-01` transmit direction.
2. **Test one link at a time and swap roles.** An isolated WRITE from `spark-01` reached 13.19 Gb/s versus 92.59 Gb/s in reverse. The slow rate followed `spark-01` across both PCIe domains, both neighbors, and a full-duplex client/server swap. Four queue pairs, disabling PCIe relaxed ordering, and pinning to a faster CPU left the rate near 13 Gb/s.
3. **Change which endpoint posts the work.** An RDMA READ initiated by `spark-02` pulled data out of `spark-01` at 13.19 Gb/s versus 80.86 Gb/s in reverse. TCP between `spark-01` and `spark-04` reached 15.31 Gb/s outbound from `spark-01` and 86.54 Gb/s in reverse. Local CPU memory-copy rates were about 24.3 GB/s on both hosts.
4. **Separate payload fetch from packet transmission.** A matched null-memory WRITE reached 92.59 Gb/s from `spark-01` on the same link, with physical NIC byte counters confirming the traffic. The null-memory region bypasses the sender’s host-memory payload fetch. Normal registration and on-demand paging stayed near 13 Gb/s. Local NIC loopback reproduced the slowdown with physical port byte counts flat. These tests localized the bottleneck to the NIC’s host-memory read path. [perftest source for null-memory registration](https://github.com/linux-rdma/perftest/blob/26.07.8/src/perftest_resources.c)
5. **Compare PCIe state and timestamp errors.** Both the healthy and slow Sparks negotiated Gen5 ×4 with 512-byte MaxPayload and MaxReadReq. The visible NIC configuration matched. On `spark-01`, both root ports logged fatal AER at 9:27:13 p.m. EST on November 20, 2026, followed by mlx5 reinitialization. Their fatal counters stayed at one during the slow retests. The concurrent fault is a lead and the trigger remains unverified. [Linux PCIe AER guide](https://docs.kernel.org/PCI/pcieaer-howto.html)
6. **Cold-cycle only `spark-01` and repeat the same checks.** Shut it down cleanly, disconnect USB-C power for 60 seconds, then reconnect and boot with the same QSFP wiring. On `enP2p1s0f1np1` at its persistent IP and MTU 1500, normal loopback rose from 11.39 to 93.24 Gb/s. The null-memory control stayed at 95.22 Gb/s. Both root-port fatal AER counters stayed at zero through the post-boot retest. The interruption cleared temporary addresses on `spark-01` and on adjacent interfaces of its peers. Reapply setup on all three hosts before rerunning the ring.

[read-pcie.sh](scripts/read-pcie.sh) compares link width, request sizes, and firmware settings using read-only queries. [read-aer-log.sh](scripts/read-aer-log.sh) saves the filtered kernel log on spark-01. Both require interactive sudo. For the isolated RDMA trials, use the matching source IP and device GID, one queue pair, and a duration of 8 seconds with 2-second margins. The WRITE trials used perftest 6.30. The READ trials used perftest 6.20 with 16 outstanding reads on both endpoints. The TCP check used four `iperf3` streams for six measured seconds after a two-second warm-up.

## Evidence files

- [Before-cycle directional rates](data/rates-before.csv) and [after-cycle directional rates](data/rates-after.csv) retain each path, direction, and repetition for all three modes.
- [Isolated RDMA trials](data/rdma-debug-trials.csv) and [memory registration trials](data/memory-registration.csv) record the tests used to localize the slowdown. For RDMA READ, payload travels from the server to the client.
- [Loopback recovery measurements](data/loopback-recovery.csv) preserve the matched before-and-after runs. [AER retest counters](data/aer-correlation.json) and the [filtered spark-01 PCIe log](data/spark-01-kernel-aer.log) record the earlier failure and the slow retest.
- [TCP 01 → 04](data/tcp-01-to-04.json) and [TCP 04 → 01](data/tcp-04-to-01.json) retain the native crossover reports.
