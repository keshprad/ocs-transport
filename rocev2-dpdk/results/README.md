# Spark RoCEv2 benchmark results

All rates are **payload Gb/s**, using the median of three trials. Each number links to its measurements. Hardware rates use Ethernet MTU 1500 by default. A dash marks a configuration without a result in this comparison.

| Physical setup | Traffic | DPDK TX mode | DPDK MTU 1500 | DPDK MTU 4200 + 2 MiB pages | Hardware RoCEv2 |
|---|---|---|---:|---:|---:|
| One 100G link, one PCIe path | One-way | Standalone copy | [90.51][copy-one] | — | [92.32][hw-link] |
| One 100G link, one PCIe path | One-way | Application scatter/gather | [84.94][sg-standard] | [98.03][sg-jumbo] | [92.32][hw-link] |
| One 100G link, both PCIe paths | One-way | Standalone copy | [92.57][copy-both] | — | [92.34][hw-link] |
| One 100G link, both PCIe paths | One-way | Application scatter/gather | [92.19][sg-both] | [98.03][sg-both-jumbo] | [92.34][hw-link] |
| One 100G link, both PCIe paths | One-way | Application scatter/gather (`roce_dpdk0`) | [92.56][one-way-verbs] | [98.03][one-way-verbs] | [92.34][hw-link] / [98.24 at MTU 4200][hw-one-way-jumbo] |
| Two 100G links from Spark-04 | One sender → two peers | Application scatter/gather | [162.75][two-standard] | [**196.03**][two-jumbo] | [184.66][hw-two] |
| Two 100G links from Spark-04 | One sender → two peers | Application scatter/gather (`roce_dpdk0`) | [162.66][one-way-verbs] | [195.96][one-way-verbs] | [184.66][hw-two] / [195.64 at MTU 4200][hw-one-way-jumbo] |
| Three 100G links, shared PCIe | One-way around ring | Standalone copy | [83.79–84.25 per edge][ring-standard] | [**293.9**][ring-copy] | — |
| Three 100G links, shared PCIe | One-way around ring | Standalone copy TX, application RX | — | [294.0][copy-tx-shared] | — |
| Three 100G links, split PCIe | One-way around ring | Standalone copy TX, application RX | — | [294.0][copy-tx-split] | — |
| Three 100G links, shared PCIe | One-way around ring | Application scatter/gather | — | [270.9][ring-sg-shared] / [275.9 rerun][ring-sg-repeat] | — |
| Three 100G links, split PCIe | One-way around ring | Application scatter/gather | — | [**293.9**][ring-sg-split] | — |
| Three 100G links, shared PCIe | Full duplex around ring | Standalone copy | — | [394.9][duplex-copy-shared] | [555.24][hw-ring] |
| Three 100G links, split PCIe | Full duplex around ring | Standalone copy | — | [320.0][duplex-copy-split] | — |
| Three 100G links, shared PCIe | Full duplex around ring | Application scatter/gather | — | [**523.6**][duplex-sg-shared] | [**555.24**][hw-ring] |
| Three 100G links, split PCIe | Full duplex around ring | Application scatter/gather | — | [314.9][duplex-sg-split] | — |
| Three 100G links, one PCIe domain per peer | Full duplex around ring | Application scatter/gather | — | [**523.2**][duplex-sg-peer] | — |
| Four 100G links, one PCIe domain per peer | Full duplex around ring | Application scatter/gather (`memfd`) | — | [**697.4** whole batch][four-sg-raw] / [**715.5** all senders active][four-sg-rates] | [**740.43** at MTU 1500][hw-four-ring] / [**784.28** at MTU 4200][hw-four-ring-jumbo] |
| Four 100G links, one PCIe domain per peer | Full duplex around ring | Application scatter/gather (`roce_dpdk0`) | — | [**690.1** whole batch][four-verbs-comparison] / [**715.3** all senders active][four-verbs-comparison] | [**740.43** at MTU 1500][hw-four-ring] / [**784.28** at MTU 4200][hw-four-ring-jumbo] |

The archived memfd and hardware one-link runs connect Spark-04 to Spark-02. Both PCIe paths on that connection share one physical QSFP link. In the two-port run, Spark-04 sends to Spark-02 and Spark-01 simultaneously. Ethernet MTUs 1500 and 4200 correspond to RoCE path MTUs 1024 and 4096. The DPDK rates time the transfer and exclude setup and subsequent byte verification.

With both PCIe paths sharing one 100G cable, the jumbo scatter/gather trials delivered 98.030, 98.031, 98.030 Gb/s. Each trial verified 16 GiB per path. The aggregate uses 32 GiB over the interval from the earliest sender start to the latest sender finish. The three trials recorded 0 requester retries and 0 NIC misses across both paths. [Trial records][sg-both-jumbo] · [Endpoint and hugepage logs](spark-04-to-02/same-cable-jumbo/endpoints.tar.gz) · [Runner and service configuration](spark-04-to-02/same-cable-jumbo/runner.tar.gz)

## Figures

Figures 1, 3(a), and [4](#single-link-write-completion-latency) show results with the `roce_dpdk0` libibverbs provider. Figure 2 shows the earlier PCIe placement measurements.

The following DPDK bandwidth settings apply to Figures 1–3.

- **Workers and queues.** Each active directed path used four polling workers at the sender and four at the receiver, with 16 queue pairs per path. Spark-04 therefore used eight TX polling workers in both groups of the paired bar plot.
- **Workload.** Each queue pair issued 1,024 host-memory RC WRITEs of 1 MiB each. Each receiver verified 16 GiB per directed path per trial.
- **Packet submission.** Each sender used a TX burst of up to 16 packets per submission and a send window of 256 outstanding packets per queue pair.
- **Repetitions.** Each configuration ran three times. Ring aggregate whiskers show the bounds from timing the transfers on different hosts. Figure 3(a) uses receiver-port counters for the interval when all senders were active and sender timings for the whole batch.

![One-way goodput through roce_dpdk0 and hardware RoCEv2 on one and two 100 Gb/s cables. At MTU 1500, roce_dpdk0 delivered 92.56 and 162.66 Gb/s and hardware RoCEv2 delivered 92.34 and 184.66 Gb/s. At MTU 4200, roce_dpdk0 delivered 98.03 and 195.96 Gb/s and hardware RoCEv2 delivered 98.24 and 195.64 Gb/s.](figures/one-way-ports-roce-dpdk0.png)

**Figure 1. One-way `roce_dpdk0` and hardware RoCEv2 goodput on one and two physical cables.** Spark-04 used both PCIe paths over one 100 Gb/s cable to Spark-03 or split them across two cables to Spark-03 and Spark-01. Each bar is the median of three trials. The markers show individual trials. The `roce_dpdk0` sender transferred 16 GiB per PCIe path per trial with 16 queue pairs per path. Its MTU 1500 and 4200 profiles used 4 KiB and 2 MiB packet-pool pages, respectively. The archived hardware MTU 1500 runs used Spark-02 in place of Spark-03. [Vector PDF](figures/one-way-ports-roce-dpdk0.pdf) · [`roce_dpdk0` trial records][one-way-verbs] · [`roce_dpdk0` endpoint logs](spark-04-one-way-verbs/2026-11-30/endpoints.tar.gz) · [`roce_dpdk0` controller](spark-04-one-way-verbs/2026-11-30/controller.tar.gz) · [Hardware MTU 4200 trial records][hw-one-way-jumbo] · [Earlier memfd and hardware chart](figures/one-way-ports.pdf)

![One-way ring and per-link goodput for scatter/gather TX and copy TX. Scatter/gather reached 270.9 Gb/s with shared PCIe and 293.9 Gb/s with split PCIe. Copy TX reached 294.0 Gb/s at both placements.](figures/one-way-ring-pcie.png)

**Figure 2. One-way ring goodput by TX mode and receive PCIe placement.** Moving RX from PCIe domain 0 to domain 2 raised aggregate scatter/gather goodput from 270.9 to 293.9 Gb/s on November 25. Copy TX reached 294.0 Gb/s at both placements. TX stayed on domain 0. All configurations used the same application-backed receiver build, CPU pinning and MTU 4200. The sender was application-backed scatter/gather (`8c5058a`) or standalone copy (`a2c307f`). Panels (a) and (c) show the midpoint of the median aggregate bounds. Small circles and whiskers give each trial’s midpoint and timing bounds. Panels (b) and (d) show median sender goodput for each link over the same three trials. [Vector PDF](figures/one-way-ring-pcie.pdf) · [Shared scatter/gather][ring-sg-shared] · [Split scatter/gather][ring-sg-split] · [Shared copy TX][copy-tx-shared] · [Split copy TX][copy-tx-split]

![Full-duplex ring payload goodput on four and three Sparks. On four Sparks, roce_dpdk0 reached 690.1 Gb/s over the whole batch and 715.3 Gb/s while all senders were active. The memfd baselines were 697.4 and 715.5 Gb/s. The three-Spark panel shows archived DPDK copy, scatter/gather, and hardware results.](figures/full-duplex-ring.png)

**Figure 3. Full-duplex ring goodput.** Panel (a) compares `roce_dpdk0` and memfd on the four-Spark ring. Each sender used one PCIe domain per peer, and the eight directed transfers together verified 128 GiB per trial. Both modes used DPDK scatter/gather with Ethernet MTU 4200, RoCE path MTU 4096, and 2 MiB packet-pool pages. Spark-01 and Spark-04 ran a newer kernel for the verbs run. Panel (b) shows the earlier three-Spark ring. Each Spark used one PCIe domain for clockwise TX and RX and the other for counterclockwise TX and RX. Standalone copy (`a2c307f`) and application-backed scatter/gather (`8c5058a`) each verified 96 GiB per trial with the same MTUs and packet-pool page size as panel (a). Hardware perftest used one QP per PCIe path, 1 MiB RC WRITEs and 10-second sampling windows at Ethernet MTUs 1500 and 4200. Bars summarize three trials, and the markers show the individual trials. [Vector PDF](figures/full-duplex-ring.pdf) · [Four-Spark comparison][four-verbs-comparison] · [Four-Spark memfd trials][four-sg-raw] · [Four-Spark verbs trials][four-verbs-raw] · [Three-Spark DPDK copy][duplex-copy-shared] · [Three-Spark DPDK scatter/gather][duplex-sg-shared] · [Hardware MTU 1500][hw-ring] · [Hardware MTU 4200][hw-ring-jumbo]

Figure 1 is sized for a 3.4-inch column. Figures 2–4 span 7 inches. The PDFs contain vector graphics and embedded fonts. Run both commands from this directory with Matplotlib installed to regenerate the figures.

```sh
python3 figures/plot_results.py
python3 figures/plot_results.py --one-way-verbs spark-04-one-way-verbs/2026-11-30/results.json
python3 figures/plot_results.py --four-spark-ring-slide ring/2026-11-30/full-duplex-four-spark-hardware/comparison.json
python3 figures/plot_write_latency.py --verbs-comparison \
  --memfd-app latency/20261130T165849Z-memfd-app-spark04-to-01/sender/summary.json
```

## TX mode and PCIe placement

- **TX mode.** Use the application sender’s scatter/gather default for application-backed buffers and the standalone sender’s copy default for standalone runs. The physical ring measurements used builds `8c5058a` and `a2c307f`, respectively. The November 25 full-duplex increase of 33.4% from 392.3 to 523.3 Gb/s compares those two builds and application setups. The later configurable sender passed both modes over memif. A same-build physical comparison remains open. [TX mode selection](../README.md#application-owned-buffers)
- **One-way ring.** On the same scatter/gather build, moving RX from PCIe domain `0000` to `0002` raised aggregate goodput by 23.0 Gb/s. TX stayed on `0000` and CPU assignments stayed fixed on all three hosts. With the same application-backed receivers, standalone copy TX reached 294.0 Gb/s at both placements. The earlier all-standalone shared-PCIe control reached 293.9 Gb/s. [Shared copy TX][copy-tx-shared] · [Split copy TX][copy-tx-split] [Shared scatter/gather][ring-sg-shared] · [Split scatter/gather][ring-sg-split] · [Shared copy][ring-copy]
- **Two-port jumbo run.** Raising Ethernet MTU and switching the packet pools to 2 MiB pages together took Spark-04 from 162.75 to 196.03 Gb/s. Both receivers verified 16 GiB in each jumbo trial with zero retries or RX misses. A separate single-link test held MTU 4200 fixed. With 2 MiB packet-pool pages, Spark-04 sent to Spark-02 at a median of **98.012 Gb/s**, and the receiver verified 16 GiB in each of three trials with zero requester retries. Both 4 KiB attempts exhausted retries after mlx5 RX errors. [Page-backing experiment](../CONFORMANCE.md#spark-04-to-spark-02-jumbo-page-backing)

### Full-duplex PCIe placement

The November 27 comparison used the same worker pinning, physical cables, peers and DPDK build for the shared and split placements within each TX mode. All three Sparks negotiated Gen5 ×4 on both PCIe domains. Splitting the payload paths reduced aggregate goodput by 19.0% for copy and 39.9% for scatter/gather relative to their shared controls.

| Per-Spark PCIe placement | Standalone copy (Gb/s) | Application scatter/gather (Gb/s) |
|---|---:|---:|
| Clockwise TX/RX on PCIe0, counterclockwise TX/RX on PCIe2 | [394.9][duplex-copy-shared] · [logs](ring/2026-11-27/full-duplex-copy-shared/endpoints.tar.gz) | [523.6][duplex-sg-shared] · [logs](ring/2026-11-27/full-duplex-sg-shared/endpoints.tar.gz) |
| Both payload senders on PCIe0, both receivers on PCIe2 | [320.0][duplex-copy-split] · [logs](ring/2026-11-27/full-duplex-copy-split/endpoints.tar.gz) | [314.9][duplex-sg-split] · [logs](ring/2026-11-27/full-duplex-sg-split/endpoints.tar.gz) |
| TX and RX for each peer on the same PCIe domain, one domain per peer | — | [523.2][duplex-sg-peer] · [logs][log-duplex-sg-peer] |

## Ring trials

The three-Spark one-way ring sends Spark-04 → Spark-02 → Spark-01 → Spark-04, verifying **48 GiB** per trial. Full duplex adds the three reverse transfers and verifies **96 GiB**. In the original November 25 full-duplex DPDK runs the forward direction used domain `0000` and the reverse used `0002`. Each jumbo ring JSON records lower and upper bounds on aggregate goodput from the sender timings and gate release. The overview rounds the midpoint of the median bounds to one decimal. The MTU 1500 DPDK report supplies a median for each edge.

| DPDK run | Median aggregate bounds (Gb/s) | Requester retries in each trial, summed across edges | Evidence |
|---|---:|---|---|
| One-way copy, MTU 1500 repeat | Per-edge medians above | 2, 21, 238 | [JSON][ring-standard] · [Endpoint logs][log-standard] |
| One-way copy, jumbo, shared PCIe | 293.74–294.05 | 0, 0, 0 | [JSON][ring-copy] · [Endpoint logs][log-copy] |
| One-way copy TX, application RX, jumbo, shared PCIe | 293.90–294.05 | 0, 0, 0 | [JSON][copy-tx-shared] · [Endpoint logs](ring/2026-11-27/one-way-copy-tx-app-rx-shared/endpoints.tar.gz) |
| One-way copy TX, application RX, jumbo, split PCIe | 293.89–294.07 | 0, 0, 0 | [JSON][copy-tx-split] · [Endpoint logs](ring/2026-11-27/one-way-copy-tx-app-rx-split/endpoints.tar.gz) |
| One-way scatter/gather, jumbo, shared PCIe | 270.87–270.89 | 0, 0, 0 | [JSON][ring-sg-shared] · [Endpoint logs][log-sg-shared] |
| One-way scatter/gather, jumbo, shared PCIe rerun | 275.92–275.95 | 0, 0, 0 | [JSON][ring-sg-repeat] · [Endpoint logs](ring/2026-11-27/one-way-sg-shared-repeat/endpoints.tar.gz) |
| One-way scatter/gather, jumbo, split PCIe | 293.84–293.95 | 0, 0, 0 | [JSON][ring-sg-split] · [Endpoint logs][log-sg-split] |
| Full-duplex copy, jumbo | 392.27–392.35 | 1,342 / 1,699 / 1,439 | [JSON][duplex-copy] · [Endpoint logs][log-duplex-copy] |
| Full-duplex scatter/gather, jumbo | 523.29–523.38 | 0, 0, 0 | [JSON][duplex-sg] · [Endpoint logs][log-duplex-sg] |
| Full-duplex memfd scatter/gather, jumbo, one PCIe domain per peer | 523.05–523.34 | 1, 65, 0 | [JSON][duplex-sg-peer] · [Endpoint logs][log-duplex-sg-peer] |

The November 25 full-duplex scatter/gather run delivered 87.55–90.39 Gb/s median per directed link with zero receiver misses in all three trials. The earlier MTU 1500 copy run had a slow Spark-01 → Spark-04 edge at 12.29 Gb/s. The later repeat reached 83.79 Gb/s on that edge. [Earlier ring sweep](../README.md#three-spark-ring-sweep) · [Repeat][ring-standard]

### Three-Spark full-duplex memfd timing with one PCIe domain per peer

Spark-01, Spark-02 and Spark-04 exchanged six simultaneous 16 GiB transfers and verified **96 GiB per trial**. Each Spark used two sender processes and two receiver processes, with four pinned polling threads per process. For each neighbor, the sender used the physical function and the receiver used a virtual function on that same port. The three trials recorded 21, 16,171 and 0 receiver misses, respectively. [Trial records][duplex-sg-peer] · [Runner configuration](../README.md#full-duplex-ring-with-one-pcie-path-per-peer)

Across the 18 sender observations (six directions × three trials), the median time from the start of the sender datapath to its final data completion was **1.53 s**. From that same start to completion reported by the sender application, the median was **13.38 s**, including the wait for peer verification and the benchmark completion handshake. The **523.2 Gb/s** ring aggregate uses the datapath timings. The application used the memfd work queue to submit RoCEv2 WRITEs. A matching full-duplex measurement through the `roce_dpdk0` verbs interface remains open. [Sender timing logs][log-duplex-sg-peer] · [Trial records][duplex-sg-peer]

### Four-Spark full-duplex memfd ring · November 28, 2026

After Spark-03’s cold power cycle, the four-link ring delivered **715.53 Gb/s** of payload while all eight senders were active (89.4% of the 800 Gb/s nominal full-duplex line rate). Across the entire 128 GiB batch, median goodput was **697.43 Gb/s** from the first sender start to the last completion. The active-window rate counts 4,096 payload bytes per jumbo data frame at the receiving ports during a common transfer interval. Each transfer contributes once to the ring total. [Receiver-port measurements][four-sg-rates] · [Sender timings and receiver verification][four-sg-raw]

Each Spark sent to both neighbors at once and received on a virtual function of each peer-facing port. The `8c5058a` application scatter/gather build used Ethernet MTU 4200, RoCE PMTU 4096 and 2 MiB packet-pool pages. The receivers verified 16 GiB per direction in each of three trials, **384 GiB total**, with zero requester retries and zero receiver misses. [Trial records][four-sg-raw]

| Trial | Forward (Gb/s) | Reverse (Gb/s) | Ring, all senders active (Gb/s) | Whole batch (Gb/s) |
|---|---:|---:|---:|---:|
| 1 | 366.23 | 348.94 | 715.18 | 691.77 |
| 2 | 366.82 | 348.70 | 715.53 | 697.43 |
| 3 | 365.36 | 351.21 | 716.57 | 703.13 |

Trial 2 had the median aggregate. Forward follows each row from left to right around Spark-01 → Spark-02 → Spark-03 → Spark-04 → Spark-01. Both directions were measured simultaneously. [Per-direction rates][four-sg-rates]

| Physical link | Forward (Gb/s) | Reverse (Gb/s) | Full duplex (Gb/s) |
|---|---:|---:|---:|
| Spark-01 ↔ Spark-02 | 92.20 | 87.81 | 180.01 |
| Spark-02 ↔ Spark-03 | 90.88 | 86.77 | 177.65 |
| Spark-03 ↔ Spark-04 | 91.61 | 87.05 | 178.66 |
| Spark-04 ↔ Spark-01 | 92.13 | 87.08 | 179.21 |

### Four-Spark full-duplex memfd and `roce_dpdk0` comparison

The `roce_dpdk0` run completed on November 29, 2026 (UTC). The benchmark used libibverbs to submit WRITEs and poll completions on the same four-link topology, with the `8c5058a` DPDK scatter/gather build, Ethernet MTU 4200, RoCE path MTU 4096, and 2 MiB packet-pool pages. Each mode verified 16 GiB in each of eight directions per trial, for 384 GiB over three trials.

| Metric | `memfd` | `roce_dpdk0` | Change |
|---|---:|---:|---:|
| Payload goodput while all senders were active (Gb/s) | 715.53 | 715.29 | −0.03% |
| Payload goodput over the whole batch (Gb/s) | 697.43 | 690.09 | −1.05% |
| Sender datapath completion (s) | 1.533 | 1.540 | +0.52% |
| Sender application completion (s) | 13.389 | 13.299 | −0.67% |

Goodput is the median of three trials. Completion times are medians over 24 sender observations. Both completion timers start when the sender's datapath starts. The application timer includes peer verification and the completion handshake. Spark-01 and Spark-04 used kernel `6.17.0-1021-nvidia` for the archived memfd baseline. All four Sparks used `7.0.0-1025-nvidia` for the verbs run, so the table compares measured runs with a kernel difference. [Comparison JSON][four-verbs-comparison] · [Verbs trial records][four-verbs-raw] · [Endpoint and counter logs][four-verbs-logs] · [Controller and analysis scripts][four-verbs-controller]

#### mlx5 TX inlining on the four-Spark ring

The December 1 `roce_dpdk0` scatter/gather runs used the same topology, pinned binaries and mlx5 diagnostics. The control left `txqs_min_inline` unset on every worker. The inline run set it to zero on the sender PFs and receiver VFs. Each of the three trials per profile verified 128 GiB with zero retries, receiver misses or port errors.

| TX inlining | Median goodput per Spark (Gb/s) | Median ring goodput (Gb/s) |
|---|---:|---:|
| Driver default | 178.52 | 714.06 |
| `txqs_min_inline=0` on all workers | 195.94 | 783.75 |

The median payload goodput while all eight senders were active rose **9.76%**. The driver-default control was 0.17% below the 178.82 Gb/s per Spark baseline on slide 128 and 0.33% below the earlier December 1 baseline of 179.11 Gb/s per Spark. The mlx5 logs confirmed inline TX on all 24 sender and 24 receiver worker invocations in the inline run. The driver-default control had no inline TX markers. [Inline report](ring/2026-12-01/four-spark-verbs-inline/inline/inline-comparison.json) · [Control report](ring/2026-12-01/four-spark-verbs-inline/driver-default-control/driver-default-comparison.json) · [Earlier baseline trials](ring/2026-12-01/four-spark-verbs-inline/default-trials.tar.gz)

| Run | Trial and endpoint records |
|---|---|
| `20261201T202244Z-978455-four-spark-verbs-inline` | [Trials](ring/2026-12-01/four-spark-verbs-inline/inline/results.json) · [Logs and counters](ring/2026-12-01/four-spark-verbs-inline/inline/endpoints.tar.gz) |
| `20261201T205031Z-996647-four-spark-verbs-driver-default` | [Trials](ring/2026-12-01/four-spark-verbs-inline/driver-default-control/results.json) · [Logs and counters](ring/2026-12-01/four-spark-verbs-inline/driver-default-control/endpoints.tar.gz) |

The slide chart retains the archived 178.82 Gb/s blue bar alongside the inline run. [PDF](figures/full-duplex-four-spark-inline.pdf) · [PNG](figures/full-duplex-four-spark-inline.png)

To measure the inline configuration for slide 128, run `bash tests/run_spark_ring_inline.sh` from `rocev2-dpdk` in a Spark-04 terminal. The runner prompts for sudo on the four Sparks, temporarily sets `txqs_min_inline=0` on every TX and RX worker, and restores the service settings on exit. Pass `--check` to verify the default ring profile without running traffic.

The evidence directory contains `trials/inline-comparison.json`. The report divides the median of three aggregate goodput measurements by four to match the slide's per-Spark bar. It also reports the change from the December 1 driver-default run. If Matplotlib is available, the runner saves the slide chart as PNG and PDF with an added inline bar alongside the archived bars. Otherwise it prints the chart command.

For the driver-default control, run `bash tests/run_spark_ring_inline.sh --driver-default` in a Spark-04 terminal. It uses the same workload and mlx5 diagnostics with `txqs_min_inline` unset on every worker. The run saves `trials/driver-default-comparison.json` with the deltas against both the slide 128 blue bar and the December 1 driver-default baseline.

### Four-Spark full-duplex hardware RoCEv2 control

The four-Spark ring ran in both directions on all four 100 Gb/s cables. Native perftest 6.30 used one RC queue pair per peer path, 1 MiB WRITEs, and the same PCIe placement as DPDK: each Spark's right PCIe2 function connected to the next Spark's left PCIe0 function. The three trials at each MTU sampled for 10 seconds per endpoint while all endpoints were active. The runner pinned the left PCIe0 endpoint to CPU 5 and the right PCIe2 endpoint to CPU 16 on every Spark.

| Transport | Ethernet MTU | RoCE PMTU | Mean per Spark (Gb/s) | Ring total (Gb/s) |
|---|---:|---:|---:|---:|
| DPDK `roce_dpdk0` | 4200 | 4096 | 178.82 | 715.29 |
| DPDK memfd | 4200 | 4096 | 178.88 | 715.53 |
| Hardware RoCEv2 | 1500 | 1024 | 185.11 | 740.43 |
| Hardware RoCEv2 | 4200 | 4096 | 196.07 | 784.28 |

The DPDK values use receiver-port counters during the interval when all senders were active. The hardware values sum the perftest bidirectional payload rates once per link. Each per-Spark bar divides the corresponding ring rate by four. Spark-01's left test interface temporarily ran without NetworkManager control to keep its static test address stable while hardware RoCE was enabled. The before and after snapshots matched on all four hosts. [Current comparison](ring/2026-11-30/full-duplex-four-spark-hardware/comparison.json) · [MTU 1500 trial records][hw-four-ring] · [MTU 4200 trial records][hw-four-ring-jumbo] · [Per-Spark chart](figures/full-duplex-four-spark.pdf)

#### MTU 4200 rerun

Run ID `20261130T203806Z-four-spark-hardware-mtu4200`. All four Sparks were reserved through port restoration. The controller checked for active benchmarks before each trial, and the per-host activity monitors covered each trial's load interval. The UTC times below bound the common sampling window across all eight endpoints after accounting for clock-offset uncertainty.

| Trial | Common sample start (UTC) | Common sample end (UTC) | Ring total (Gb/s) |
|---|---|---|---:|
| 1 | 2026-11-30T20:42:17.758315349Z | 2026-11-30T20:42:27.150943758Z | 784.28 |
| 2 | 2026-11-30T20:42:50.906260241Z | 2026-11-30T20:43:00.317132023Z | 784.25 |
| 3 | 2026-11-30T20:43:19.096267467Z | 2026-11-30T20:43:28.489610282Z | 784.31 |

The previous MTU 4200 set is superseded. Its third trial overlapped an allreduce memif smoke test on Spark-04, and both used CPU 5. [Superseded run and raw logs](ring/2026-11-30/full-duplex-four-spark-hardware/superseded.md) · [Fresh endpoint logs and traces](ring/2026-11-30/20261130T203806Z-four-spark-hardware-mtu4200/endpoints.tar.gz) · [Host activity and port restoration](ring/2026-11-30/20261130T203806Z-four-spark-hardware-mtu4200/host-evidence.tar.gz) · [Runner](ring/2026-11-30/20261130T203806Z-four-spark-hardware-mtu4200/controller.tar.gz)

<a id="single-link-memfd-write-latency"></a>

## Single-link WRITE completion latency

Spark-04 sent 64-byte WRITEs to Spark-01 over the same 100 Gb/s physical link with one RC queue pair and one outstanding WRITE. The DPDK runs used scatter/gather TX and one polling worker per endpoint. All runs used Ethernet MTU 1500 and RoCE path MTU 1024. Each row summarizes 1,000 measured WRITEs after 100 warm-ups. [Memfd benchmark method](../README.md#single-link-memfd-write-latency) · [DPDK latency runner](../tests/run_spark_verbs_latency.sh)

| Transport | Sender timing interval | Run (UTC) | Median (µs) | p95 (µs) | p99 (µs) | Max (µs) |
|---|---|---|---:|---:|---:|---:|
| DPDK memfd (earlier run) | DPDK TX submission → final RC ACK processed | 2026-11-28 21:44 | 6.944 | 7.744 | 8.464 | 20.433 |
| Native hardware RoCEv2 | `ibv_post_send()` → successful CQ poll | 2026-11-28 22:10 | 3.392 | 3.904 | 3.936 | 30.608 |
| DPDK `roce_dpdk0` | DPDK TX submission → final RC ACK processed | 2026-11-29 04:33 | 11.296 | 12.928 | 17.568 | 59.232 |
| DPDK `roce_dpdk0` | `ibv_post_send()` → successful CQ poll | 2026-11-29 04:33 | 12.448 | 14.048 | 19.360 | 60.416 |
| DPDK memfd (matched rerun) | DPDK TX submission → final RC ACK processed | 2026-11-29 04:43 | 9.696 | 13.152 | 16.896 | 31.584 |
| DPDK memfd (serialized) | Shared work queue post → completion observed | 2026-11-30 16:58 | 12.672 | 14.032 | 17.712 | 50.080 |
| DPDK memfd (serialized) | DPDK TX submission → final RC ACK processed | 2026-11-30 16:58 | 11.616 | 12.929 | 15.712 | 38.896 |

The matched memfd rerun and the `roce_dpdk0` run used the same kernel, worker and application binaries, mlx5 runtime, PCI ports, and CPU pinning on both Sparks. The median TX-to-ACK gap was **1.600 µs** (11.296 vs. 9.696 µs), compared with 4.352 µs against the earlier memfd run. The matched p95 values differed by 0.224 µs and the p99 values by 0.672 µs. Each run verified 70,400 bytes with zero requester retries. [Matched memfd summary](latency/20261129T044317Z-memfd-spark04-to-01/sender/summary.json) · [Worker samples](latency/20261129T044317Z-memfd-spark04-to-01/sender/tx-worker.log) · [Receiver verification](latency/20261129T044317Z-memfd-spark04-to-01/receiver/success.json) · [Sender build and settings](latency/20261129T044317Z-memfd-spark04-to-01/sender/config.json) · [Receiver build and settings](latency/20261129T044317Z-memfd-spark04-to-01/receiver/config.json)

The `roce_dpdk0` sender observed all 1,100 completions through libibverbs, and Spark-01 verified 70,400 bytes including warm-up. Both endpoints recorded zero NIC misses, errors, and buffer exhaustion. The sender recorded zero requester retries. For the 1,000 paired samples, the median difference between the application timer and the datapath timer was 1.120 µs. That difference covers time before DPDK TX submission and after processing the RC ACK. The two November 29 runs used kernel `7.0.0-1025-nvidia` on both Sparks. The first memfd run used `6.17.0-1021-nvidia` and a different DPDK build. [Verbs summary](latency/20261129T043325Z-roce-dpdk0-spark04-to-01/sender/summary.json) · [Application samples](latency/20261129T043325Z-roce-dpdk0-spark04-to-01/sender/tx-app.log) · [Worker samples](latency/20261129T043325Z-roce-dpdk0-spark04-to-01/sender/tx-worker.log) · [Receiver verification](latency/20261129T043325Z-roce-dpdk0-spark04-to-01/receiver/success.json) · [Sender build and settings](latency/20261129T043325Z-roce-dpdk0-spark04-to-01/sender/config.json) · [Receiver build and settings](latency/20261129T043325Z-roce-dpdk0-spark04-to-01/receiver/config.json)

![Two latency comparisons for 64-byte WRITEs. Application median latency was 12.45 microseconds for roce_dpdk0 3.39 for hardware RoCEv2, and 12.67 for serialized memfd. DPDK TX-to-ACK median latency was 11.30 microseconds for roce_dpdk0 and 9.70 for the matched memfd run.](figures/write-latency-roce-dpdk0.png)

**Figure 4. Sender latency for 64-byte WRITEs from Spark-04 to Spark-01.** Panel (a) compares application-visible completion for `roce_dpdk0`, hardware RoCEv2, and serialized memfd. The verbs timers run from just before `ibv_post_send()` to a successful CQ poll. The memfd timer runs from posting one WRITE to the shared queue through observing its completion counter. The serialized memfd run used per-burst mlx5 TX completions so the worker could reclaim a buffer while the queue was idle. Panel (b) compares `roce_dpdk0` with the same-kernel, same-build memfd rerun using the interval from DPDK TX submission through processing the final RC ACK. Each series uses 1,000 WRITEs after 100 warm-ups. The table retains the maximum for each run. [Vector PDF](figures/write-latency-roce-dpdk0.pdf) · [Verbs summary](latency/20261129T043325Z-roce-dpdk0-spark04-to-01/sender/summary.json) · [Matched memfd summary](latency/20261129T044317Z-memfd-spark04-to-01/sender/summary.json) · [Hardware samples](latency/20261128T221030Z-native-spark04-to-01/tx.log) · [Hardware receiver verification](latency/20261128T221030Z-native-spark04-to-01/rx.log) · [Hardware summary](latency/20261128T221030Z-native-spark04-to-01/summary.json) · [Serialized memfd summary](latency/20261130T165849Z-memfd-app-spark04-to-01/sender/summary.json) · [Application samples](latency/20261130T165849Z-memfd-app-spark04-to-01/sender/tx-app.log) · [Receiver verification](latency/20261130T165849Z-memfd-app-spark04-to-01/receiver/success.json)

The earlier memfd run recorded zero requester retries. Both NICs reported zero missed packets and zero RX or TX errors. The memfd archive contains the exact worker and application binaries identified by SHA-256 in the endpoint configurations. [Raw nanosecond samples](latency/20261128T214452Z-spark04-to-01/sender/tx-worker.log) · [Latency summary](latency/20261128T214452Z-spark04-to-01/sender/summary.json) · [Receiver verification](latency/20261128T214452Z-spark04-to-01/receiver/success.json) · [Receiver counters](latency/20261128T214452Z-spark04-to-01/receiver/rx-worker.log) · [Binary hashes](latency/20261128T214452Z-spark04-to-01/sender/config.json) · [Tested binaries](latency/20261128T214452Z-spark04-to-01/executables.tar.gz)

Both endpoints returned to DPDK mode. The initial Spark-04 restore left ten lower-priority copies of existing routes on its transmit interface. After removing the duplicates, the live RoCE setting and snapshots of all four data interfaces matched their pre-test values. Spark-01 matched on the first restore. [Spark-04 before](latency/20261128T221030Z-native-spark04-to-01/tx-before.json) · [Initial restore](latency/20261128T221030Z-native-spark04-to-01/tx-after.json) · [Verified final state](latency/20261128T221030Z-native-spark04-to-01/tx-restored.json) · [Spark-01 before](latency/20261128T221030Z-native-spark04-to-01/rx-before.json) · [Spark-01 after](latency/20261128T221030Z-native-spark04-to-01/rx-after.json)

The earlier memfd and hardware measurements also have a paired chart. To regenerate it from `rocev2-dpdk`, run the following command with Matplotlib installed. [Earlier chart (PDF)](latency/20261128T221030Z-native-spark04-to-01/write-completion-latency.pdf)

```sh
python3 results/figures/plot_write_latency.py --native results/latency/20261128T221030Z-native-spark04-to-01 --output results/latency/20261128T221030Z-native-spark04-to-01
```

![Paired bars of 64-byte memfd WRITE-to-ACK and historical hardware WRITE ping-pong latency on Spark-04 and Spark-01](figures/write-latency-pingpong.png)

The archived hardware comparison uses path 1, which used the same Spark-04 transmit PCIe function. The historical link ran at 200 Gb/s and used the right QSFP port on Spark-01. Each hardware value is twice the corresponding `ib_write_lat` result to recover full ping-pong time. Perftest did not retain p95 or individual timings. [Hardware trials](../../results/20261110T021852Z-4cacd141-client/results.csv) · [Vector PDF](figures/write-latency-pingpong.pdf) · [Figure generator](figures/plot_write_latency.py)

To repeat the hardware completion measurement on the current 100 Gb/s link, run `bash tests/run_spark_native_latency.sh` from `rocev2-dpdk` on Spark-04. The runner temporarily enables native RoCE on the two benchmark functions and verifies the prior data-port settings on exit. The timestamped output directory contains the native binary and its hash, endpoint settings, commands, raw timings and a summary of the 1,000 measured WRITEs after 100 warm-ups. With Matplotlib installed, the runner also saves the paired PNG and PDF. [Hardware runner](../tests/run_spark_native_latency.sh)

### mlx5 TX inlining for 64-byte WRITEs

Spark-04 and Spark-01 ran three rounds with the driver defaults, with `txqs_min_inline=0` on the responder, and with it on both endpoints. The order rotated each round. All nine trials used the same worker and application binaries, CPU assignments, single-QP scatter/gather path and 100 Gb/s link. Each trial measured 1,000 application completions after 100 warm-ups. The mlx5 logs confirmed which endpoints selected the inline TX function. Every trial verified 70,400 bytes with zero retries or port errors.

| TX inlining | Application median (µs) | Application p95 (µs) | Application p99 (µs) | TX-to-ACK median (µs) |
|---|---:|---:|---:|---:|
| Driver defaults | 11.456 | 14.097 | 18.784 | 10.344 |
| Responder only | 9.424 | 12.832 | 17.664 | 8.560 |
| Both endpoints | 10.768 | 12.400 | 17.633 | 9.896 |

Each cell is the median of the three per-trial statistics. Baseline application medians ranged from 9.352 to 12.6085 µs. Relative to the baseline in the same round, responder-only inlining added 0.320 µs in round one and saved 3.1845 and 0.136 µs in the following rounds. Inlining on both endpoints saved 1.952 and 1.8245 µs in the first two rounds and added 1.416 µs in the third. Run `bash tests/run_spark_verbs_latency.sh verbs-inline` from `rocev2-dpdk` on Spark-04 to repeat the comparison. [Per-trial statistics](latency/20261201T161516Z-roce-dpdk0-inline-spark04-to-01/trials.csv) · [Raw samples, commands and driver logs](latency/20261201T161516Z-roce-dpdk0-inline-spark04-to-01/endpoints.tar.gz)

## Reproduce the measurements

From the repository root, run the following commands with Python 3.12 or later. The replay uses the archived controller's parser, the original endpoint journals and the gate timestamps. It checks every reconstructed trial against its published JSON. The four-Spark replay also recalculates the eight directed rates from five timestamped physical-port counter reads per port per trial. [Replay script](ring/replay_memfd.py) · [Four-Spark endpoint and counter logs][four-sg-logs] · [Three-Spark endpoint logs][log-duplex-sg-peer]

```sh
python3 rocev2-dpdk/results/ring/replay_memfd.py
python3 rocev2-dpdk/results/ring/replay_memfd.py --three-spark
```

The four-Spark output reports forward, reverse and aggregate payload rates per trial. The whole-batch value is the midpoint of the upper and lower goodput bounds obtained by translating sender-local times through their controller gate exchanges. The three-Spark output reports the midpoint of the median bounds and both median sender times. Both commands run offline.

| Measurement | Archived inputs |
|---|---|
| Four-Spark full duplex | [48 sender/receiver journals, 12 counter logs, three gate timing files and three per-trial counter summaries][four-sg-logs] · [Trial records][four-sg-raw] · [Published throughput][four-sg-rates] · [Final host state](ring/2026-11-28/full-duplex-four-spark-sg/idle-state.json) |
| Spark-03 power-cycle controls | [Before](ring/2026-11-28/spark03-power-cycle/before.tar.gz) · [After](ring/2026-11-28/spark03-power-cycle/after.tar.gz). Each archive groups the memfd ring attempts under `ring/`, Spark-03's single- and dual-port local transfers under `loopback/`, and the iperf3 client/server outputs and socket-counter snapshots under `tcp/`. The pre-cycle archive includes the incomplete ring attempts. |
| One-link DPDK, page backing and native hardware | [Worker logs, page-backing trials and native perftest output and traces](spark-04-to-02/endpoint-logs.tar.gz). Directories match the corresponding JSON filenames. The fixed-MTU 4 KiB and 2 MiB attempts are under `page-backing/`. |
| Two-port DPDK and same-cable MTU 1500 | [Worker logs by configuration](spark-04-two-qsfp/endpoint-logs.tar.gz) · [Same-cable jumbo logs](spark-04-to-02/same-cable-jumbo/endpoints.tar.gz) · [Two-port hardware logs](spark-04-two-qsfp/hardware/mtu1500-logs.tar.gz) |
| Three-Spark native hardware at MTU 1500 | [Before Spark-01's power cycle](ring/2026-11-24/hardware/perftest-before.tar.gz) · [After](ring/2026-11-24/hardware/perftest-after.tar.gz). Each archive includes the 72 directional CSV rows with their original source paths, measured perftest output, commands and NIC counters. For Spark-01's unavailable client directories, the archives contain the matching server records from Spark-02 under the same run IDs. |

### Repeat the four-Spark measurement on hardware

On Spark-04, use the four configured benchmark hosts, with each right QSFP connected to the next Spark's left QSFP in ring order 01 → 02 → 03 → 04 → 01. The archived controller checks the pinned worker and application hashes, service configuration, and link MTU. Its standard VF profile uses the same peer-facing port for TX and RX. The Spark-03 deployment archive preserves the service units, launchers, libraries, binaries and SHA-256 manifest used for this run. [Controller and collector][four-sg-controller] · [Spark-03 service profile](ring/2026-11-28/full-duplex-four-spark-sg/spark03-memfd-services.tar.gz)

From the repository root on the provisioned controller host, save each run to a new directory in the results worktree. The commands check the setup, collect three trials, replay them and package the entire output for Git, including endpoint logs and any incomplete attempts.

```sh
results_dir="$PWD/rocev2-dpdk/results/ring"
tools_dir=$(mktemp -d)
run_dir=$(mktemp -d "$results_dir/$(date -u +%F)-four-spark.XXXXXXXX")
tar -xzf "$results_dir/2026-11-28/full-duplex-four-spark-sg/controller.tar.gz" -C "$tools_dir"
python3 "$tools_dir/controller/ring4.py" "$run_dir/trials" --check
python3 "$tools_dir/controller/ring4.py" "$run_dir/trials" --samples 3
python3 "$results_dir/replay_memfd.py" --run "$run_dir/trials"
tar -czf "$run_dir/raw-trials.tar.gz" -C "$run_dir" trials
git add -- "$run_dir/raw-trials.tar.gz" "$run_dir/trials/results.json"
```

## Hardware controls and other measurements

- **One-way hardware to two peers.** Spark-04 issued concurrent 1 MiB RC WRITEs to Spark-02 and Spark-01 on separate 100 Gb/s ports. At Ethernet MTU 1500 (RoCE PMTU 1024), the aggregate trials were 184.66, 184.65 and 184.67 Gb/s. Both links had a median of 92.33 Gb/s. Perftest 6.30 used 16 QPs per path. Its two four-second sample windows overlapped by at least 3.985 seconds in each trial. The original MTU 4200 preflight stopped before measurement. [Native trial records][hw-two] · [Perftest logs and timer traces](spark-04-two-qsfp/hardware/mtu1500-logs.tar.gz)
- **One-way hardware, MTU 4200.** Spark-04 issued concurrent 1 MiB RC WRITEs across two PCIe paths using perftest 6.30 and 16 QPs per path. The one-cable trials to Spark-03 were 98.24, 98.34, and 97.93 Gb/s. The two-cable trials to Spark-03 and Spark-01 were 195.64, 195.98, and 195.57 Gb/s. The RoCE path MTU was 4096. The two four-second sender sample windows overlapped by at least 3.71 seconds per trial. [Trial records][hw-one-way-jumbo] · [Perftest logs, timer traces, and port state](spark-04-one-way-hardware/2026-11-30/perftest-logs.tar.gz)
- **Full-duplex hardware ring.** At MTU 1500, hardware reached 92.54 Gb/s per link per direction after Spark-01’s cold power cycle. For each repetition, sum the `gbps` column for `mode=both` across all directed links and both planes, then take the median. This gives 389.67 Gb/s before the cycle and 555.24 Gb/s after it. Hardware perftest used a 10-second measurement window per process. The hardware values beside the shared-PCIe DPDK runs reference the same hardware control. [Before cycle][hw-ring-before] · [After cycle][hw-ring]
- **Full-duplex hardware ring, MTU 4200.** Aggregate payload throughput was 588.12, 588.12, 588.12 Gb/s across the three repetitions, giving a median of 588.12 Gb/s. Both PCIe planes were active, and native logs verified PMTU 4096 on every path. [Per-path directional rates][hw-ring-jumbo] · [Aggregate and per-direction medians](ring/2026-11-27/full-duplex-hardware-mtu4200/summary.json) · [Native logs](ring/2026-11-27/full-duplex-hardware-mtu4200/perftest-logs.tar.gz)
- **200G hardware link.** With 1 MiB per PCIe path, the two Spark pairs measured 185.17–185.18 Gb/s one-way and 370.16 Gb/s full duplex. At 1 GiB per path, full-duplex throughput fell to 302.36 Gb/s. The archived report includes per-path latency and the full message-size sweep. [Hardware bandwidth and latency](../../summary.md)
- **Interoperability and local tests.** The conformance ledger records the ConnectX-7 WRITE and connection-management tests, guest-only memory registration timings, and local datapath measurements. [Hardware interoperability](../CONFORMANCE.md#spark-hardware-verification) · [Registration latency](../CONFORMANCE.md#native-mr-registration-latency-in-qemu) · [Datapath measurements](../CONFORMANCE.md#additional-datapath-measurements)

[four-sg-raw]: ring/2026-11-28/full-duplex-four-spark-sg/results.json
[four-sg-logs]: ring/2026-11-28/full-duplex-four-spark-sg/endpoints.tar.gz
[four-sg-controller]: ring/2026-11-28/full-duplex-four-spark-sg/controller.tar.gz
[four-sg-rates]: ring/2026-11-28/full-duplex-four-spark-sg/throughput.json
[four-verbs-comparison]: ring/2026-11-29/full-duplex-four-spark-verbs-sg/comparison.json
[four-verbs-raw]: ring/2026-11-29/full-duplex-four-spark-verbs-sg/results.json
[four-verbs-logs]: ring/2026-11-29/full-duplex-four-spark-verbs-sg/endpoints.tar.gz
[four-verbs-controller]: ring/2026-11-29/full-duplex-four-spark-verbs-sg/controller.tar.gz
[copy-one]: spark-04-to-02/standalone-copy-one-path-mtu1500.json
[sg-standard]: spark-04-to-02/app-sg-one-path-mtu1500.json
[sg-jumbo]: spark-04-to-02/app-sg-one-path-mtu4200.json
[copy-both]: spark-04-to-02/standalone-copy-both-paths-mtu1500.json
[sg-both-jumbo]: spark-04-to-02/same-cable-jumbo/results.json
[sg-both]: spark-04-two-qsfp/same-cable-mtu1500.json
[hw-link]: spark-04-to-02/hardware-mtu1500.json
[hw-two]: spark-04-two-qsfp/hardware/mtu1500.json
[two-standard]: spark-04-two-qsfp/mtu1500.json
[two-jumbo]: spark-04-two-qsfp/mtu4200-hugepages.json
[ring-standard]: ring/2026-11-24/one-way-copy-mtu1500/results.json
[ring-copy]: ring/2026-11-25/one-way-copy-shared/results.json
[copy-tx-shared]: ring/2026-11-27/one-way-copy-tx-app-rx-shared/results.json
[copy-tx-split]: ring/2026-11-27/one-way-copy-tx-app-rx-split/results.json
[ring-sg-repeat]: ring/2026-11-27/one-way-sg-shared-repeat/results.json
[ring-sg-shared]: ring/2026-11-25/one-way-sg-shared/results.json
[ring-sg-split]: ring/2026-11-25/one-way-sg-split/results.json
[duplex-copy-shared]: ring/2026-11-27/full-duplex-copy-shared/results.json
[duplex-copy-split]: ring/2026-11-27/full-duplex-copy-split/results.json
[duplex-sg-shared]: ring/2026-11-27/full-duplex-sg-shared/results.json
[duplex-sg-peer]: ring/2026-11-27/full-duplex-sg-per-peer/results.json
[log-duplex-sg-peer]: ring/2026-11-27/full-duplex-sg-per-peer/endpoints.tar.gz
[duplex-sg-split]: ring/2026-11-27/full-duplex-sg-split/results.json
[duplex-copy]: ring/2026-11-25/full-duplex-copy/results.json
[duplex-sg]: ring/2026-11-25/full-duplex-sg/results.json
[log-standard]: ring/2026-11-24/one-way-copy-mtu1500/endpoints.tar.gz
[log-copy]: ring/2026-11-25/one-way-copy-shared/endpoints.tar.gz
[log-sg-shared]: ring/2026-11-25/one-way-sg-shared/endpoints.tar.gz
[log-sg-split]: ring/2026-11-25/one-way-sg-split/endpoints.tar.gz
[log-duplex-copy]: ring/2026-11-25/full-duplex-copy/endpoints.tar.gz
[log-duplex-sg]: ring/2026-11-25/full-duplex-sg/endpoints.tar.gz
[hw-ring-before]: ring/2026-11-24/hardware/rates-before.csv
[hw-ring-jumbo]: ring/2026-11-27/full-duplex-hardware-mtu4200/rates.csv
[hw-ring]: ring/2026-11-24/hardware/rates-after.csv
[hw-four-ring]: ring/2026-11-30/full-duplex-four-spark-hardware/results.json
[hw-four-ring-jumbo]: ring/2026-11-30/20261130T203806Z-four-spark-hardware-mtu4200/results.json
[hw-one-way-jumbo]: spark-04-one-way-hardware/2026-11-30/results.json
[one-way-verbs]: spark-04-one-way-verbs/2026-11-30/results.json
