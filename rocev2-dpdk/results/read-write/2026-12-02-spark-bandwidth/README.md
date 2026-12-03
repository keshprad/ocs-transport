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

### Shared-interval DPDK ring runs for slide 130

Each profile verified 128 GiB per trial. The receiving-port histogram
counts 4,096-byte READ payloads during the common interval across all
eight active directions, using the WRITE slide's sampling method.

| Profile | READ median (range), Gb/s per Spark | Archived WRITE median, Gb/s per Spark | READ trials |
| --- | ---: | ---: | --- |
| `roce_dpdk0`, default | 175.60 (175.47–175.81) | 178.82 | [Results](ring-default/ring/results.json) · [Logs](ring-default/endpoints.tar.gz) |
| `roce_dpdk0`, inline | 176.50 (176.45–176.51) | 195.94 | [Results](ring-inline/ring/results.json) · [Logs](ring-inline/endpoints.tar.gz) |
| memfd | 175.65 (174.82–176.12) | 178.88 | [Results](ring-memfd/ring/results.json) · [Logs](ring-memfd/endpoints.tar.gz) |

The nine trials had zero port misses, RX errors, TX errors, and mbuf
allocation failures. The memfd trials recorded four READ retries in total.
The two verbs profiles recorded zero retries.
[WRITE default and memfd comparison](../../ring/2026-11-29/full-duplex-four-spark-verbs-sg/comparison.json) · [WRITE inline comparison](../../ring/2026-12-01/four-spark-verbs-inline/inline/inline-comparison.json)

### Native hardware controls

Perftest 6.30 used 16 RC QPs per rail in the one-way tests and one
bidirectional QP per ring link. The sample windows overlapped across all
measured links. The data-port snapshots matched before and after each
sweep on all four hosts.

| Layout | Ethernet MTU | READ median (range), Gb/s | Evidence |
| --- | ---: | ---: | --- |
| One cable | 1500 | 92.62 (92.61–92.66) | [Results](hardware-1500/same/results.json) · [Logs](hardware-1500/same-endpoints.tar.gz) |
| Two cables | 1500 | 185.21 (185.19–185.24) | [Results](hardware-1500/split/results.json) · [Logs](hardware-1500/split-and-ring-endpoints.tar.gz) |
| Four-Spark ring | 1500 | 605.96 (605.78–606.07) | [Results](hardware-1500/ring/results.json) · [Logs](hardware-1500/split-and-ring-endpoints.tar.gz) |
| One cable | 4200 | 98.09 (98.08–98.10) | [Results](hardware-4200/same/results.json) · [Logs](hardware-4200/same-endpoints.tar.gz) |
| Two cables | 4200 | 196.15 (196.09–196.17) | [Results](hardware-4200/split/results.json) · [Logs](hardware-4200/split-and-ring-endpoints.tar.gz) |
| Four-Spark ring | 4200 | 784.35 (784.33–784.36) | [Results](hardware-4200/ring/results.json) · [Logs](hardware-4200/split-and-ring-endpoints.tar.gz) |

### Mixed DPDK and hardware RoCEv2

Each trial verified 32 GiB at Ethernet MTU 4200 and RoCE PMTU 4096. The
arrows indicate payload direction from Spark-04. The peer issues the READ
requests, with one outstanding READ per QP across 16 QPs per path.

| Payload direction | One-cable median (range), Gb/s | Two-cable median (range), Gb/s |
| --- | ---: | ---: |
| `roce_dpdk0` → hardware | 97.985 (97.969–97.999) | 195.788 (195.786–195.804) |
| Hardware → `roce_dpdk0` | 97.732 (97.595–97.815) | 188.532 (188.214–191.527) |

[Mixed endpoint logs, timing records, and port snapshots](mixed-endpoints.tar.gz)

## Regenerate the bandwidth charts

Run from the repository root with Python and Matplotlib installed.

```sh
python3 rocev2-dpdk/results/figures/plot_spark_read_bandwidth.py \
  rocev2-dpdk/results/read-write/2026-12-02-spark-bandwidth /tmp/spark-read-charts \
  --full-slide
```

[Slide one-way PDF](slide-130/spark-one-way-read-goodput.pdf) ·
[Slide full-duplex PDF](slide-130/spark-full-duplex-read-goodput.pdf) ·
[64-byte READ latency chart](../2026-12-02-spark-latency/spark-read-latency-slide.pdf)
