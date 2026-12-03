# Spark RDMA READ goodput

The Spark-04 controller ran three trials per configuration using the
installed `roce_dpdk0` bandwidth profiles. The one-way trials used the
runner at `4bcc71f1`. The ring trials used the corrected relay ports from
`1086eeb6`. Each directed transfer used 16 QPs and four polling workers per
endpoint. Each QP completed and verified 1,024 READs of 1 MiB. The bars are
medians of the trial timing-bound midpoints. Markers and whiskers show the
individual midpoints and their timing bounds.

## One-way goodput from Spark-04

The two flows per trial verified 32 GiB. At MTU 1500, the runs used RoCE
PMTU 1024 and 4 KiB packet-pool pages. At MTU 4200, they used PMTU 4096 and
2 MiB packet-pool pages. The table compares whole-batch goodput with the
archived WRITE runs on the same topologies.
[Archived WRITE trials](../../spark-04-one-way-verbs/2026-11-30/results.json)

| Layout | Ethernet MTU | READ median (range), Gb/s | WRITE median (range), Gb/s | READ retries across three trials | READ port misses across three trials |
| --- | ---: | ---: | ---: | ---: | ---: |
| One 100G port | 1500 | 91.56 (90.56–91.95) | 92.56 (92.51–92.58) | 166 | 4,530 |
| Two 100G ports | 1500 | 172.69 (160.33–172.99) | 162.66 (161.17–163.60) | 183 | 31,555 |
| One 100G port | 4200 | 97.98 (97.98–97.98) | 98.03 (98.02–98.03) | 0 | 0 |
| Two 100G ports | 4200 | 195.85 (195.84–195.86) | 195.96 (195.80–195.97) | 0 | 0 |

The jumbo READ and WRITE medians were within 0.1% on both layouts. The
two-cable MTU 1500 READ trials varied by 12.66 Gb/s and their range overlapped
the archived WRITE trials. The runs recorded zero port RX errors, TX errors,
and mbuf allocation failures.
[One-way PDF](spark-one-way-read-goodput.pdf) · [PNG](spark-one-way-read-goodput.png)

[One-way endpoint logs, gate logs, and binary hashes](one-way-endpoints.tar.gz)

## Four-Spark full-duplex ring

Each trial verified 128 GiB across eight simultaneous directions at Ethernet
MTU 4200 and RoCE PMTU 4096, with mlx5 TX inlining enabled. The chart uses
whole-batch goodput divided by four. The WRITE figures in this table use
the same whole-batch metric. Slide 130 uses goodput during the interval
when all senders are active.
[READ trials](ring/results.json) · [Archived WRITE trials](../../ring/2026-12-01/four-spark-verbs-inline/inline/results.json)

| Operation | Aggregate median (range), Gb/s | Per-Spark median (range), Gb/s |
| --- | ---: | ---: |
| READ | 666.09 (647.58–669.33) | 166.52 (161.89–167.33) |
| WRITE | 782.47 (782.45–782.64) | 195.62 (195.61–195.66) |

The READ median was 14.9% below the archived WRITE median. In these
profiles the READ payload leaves the responder VF, while the WRITE payload
leaves the requester PF. The runs establish the gap for the two measured
configurations. Its cause remains unresolved.

The second READ trial recorded four retries and 82 port misses. The other
two recorded zero of both. All trials recorded zero port RX errors, TX
errors, and mbuf allocation failures. The four hosts returned to MTU 1500
with the ring services stopped and the temporary overrides removed.
[Ring endpoint logs, gate logs, and binary hashes](ring-endpoints.tar.gz)

[Full-duplex PDF](spark-full-duplex-read-goodput.pdf) · [PNG](spark-full-duplex-read-goodput.png)

The bandwidth charts cover the measured DPDK profiles. Hardware, mixed
hardware/DPDK, and memfd variants of the physical READ bandwidth trials
remain unmeasured.

## Regenerate the bandwidth charts

Run from the repository root with Python and Matplotlib installed.

```sh
python3 rocev2-dpdk/results/figures/plot_spark_read_bandwidth.py \
  rocev2-dpdk/results/read-write/2026-12-02-spark-bandwidth /tmp/spark-read-charts
```
