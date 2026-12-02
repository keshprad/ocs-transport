# Slide 131 allreduce rerun

The December 2, 2026 rerun used one NCCL 2.30.7 build for all series. `all_reduce_perf`
ran FP32 SUM with Ring/Simple, one GPU per Spark, two warm-up iterations, and
seven timed iterations. Each series covered 4 KiB, 64 KiB, 1 MiB, 4 MiB, 16 MiB,
64 MiB, and 1 GiB messages. [Slide 131](https://docs.google.com/presentation/d/1iqFasaICMdBaEykx0mQI1Ta41r9KY3VTaM0x50gHP_s/edit?slide=id.h41204dbcd5ca03c0_0_2#slide=id.h41204dbcd5ca03c0_0_2)

Native RoCEv2 used MTU 1500 and three trials per size in each direction mode.
The `roce_dpdk0` runs used MTU 4200, 2 MiB hugepages, 16 QPs per peer, and a
256-packet send window. Each software series interleaved five driver-default
trials with five trials that set `txqs_min_inline=0` on every worker. The
one-way series used a 4 MiB NCCL buffer. The two-way series used 4 MiB and
16 MiB buffers.

All 252 trials passed in-place and out-of-place correctness. The software
runs recorded zero RoCE retries. The final run reused 112 verified trials
after two sudo timeouts and completed the remaining 140. The restoration
record covers the ports, VFs, and hugepages on all four Sparks.

## Out-of-place bus bandwidth

| `roce_dpdk0` series | 64 MiB default, inline (Gb/s) | 1 GiB default, inline (Gb/s) |
| --- | ---: | ---: |
| One-way, 4 MiB buffer | 55.74, 55.81 | 56.55, 56.23 |
| Two-way, 4 MiB buffer | 126.69, 137.18 | 129.56, 144.88 |
| Two-way, 16 MiB buffer | 153.54, 165.43 | 155.85, 167.61 |

At 16 MiB, 64 MiB, and 1 GiB, every two-way inline trial exceeded every
matched driver-default trial in both placements. At 1 GiB, the two-way
native reference reached 171.14 Gb/s.

- One-way chart in [PDF](slide131-one-way.pdf) and [PNG](slide131-one-way.png)
- Two-way chart in [PDF](slide131-two-way.pdf) and [PNG](slide131-two-way.png)

The [summary CSV](summary.csv) gives medians, trial ranges, and retry totals
for both placements. The per-series directories contain the exact settings,
trial CSVs, and compressed rank logs. The [restoration record](restoration.json)
contains the before and after snapshots and service states.
