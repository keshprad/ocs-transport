# Four-Spark NCCL allreduce results

NVIDIA `all_reduce_perf` ran FP32 SUM with one GPU per Spark, Ring/Simple, two
warm-up iterations, and seven timed iterations per trial. The three backends
were hardware RoCEv2, the `roce_dpdk0` NCCL Net plugin, and the DPDK memfd NCCL
Net plugin. The software runs used direct TX and RX, Ethernet MTU 4200, and 2 MiB
DPDK packet-pool pages. The hardware reference used Ethernet MTU 1500.

| Sweep | Message sizes | Trials |
| --- | --- | ---: |
| [One-way ring](one-way) | 4 KiB, 64 KiB, 1 MiB, 4 MiB, 16 MiB, 64 MiB, 1 GiB | 63 |
| [Two-way ring](two-way) | Same seven sizes | 63 |
| [Two-way slice tuning](slice-tuning) | Same seven sizes plus 256 MiB | 72 |

The slice sweep varied only `NCCL_BUFFSIZE` among 4, 8, and 16 MiB for
`roce_dpdk0`. At 1 GiB, the original two-way software baseline reached
128.01 Gb/s in median out-of-place bus bandwidth. The tuned run reached
155.72 Gb/s, and the hardware reference reached 171.09 Gb/s. The third 1 GiB
trial with the 16 MiB buffer passed correctness at 46.16 Gb/s and logged
690 RoCE retries across the four ranks. The median and chart include that trial.

[Two-way comparison chart (PDF)](two-way-bandwidth.pdf) · [PNG](two-way-bandwidth.png)

Each run contains its recorded configuration, timings and rates for both
placements, and compressed rank logs with one directory per size and trial.
The chart uses the seven sizes common to the baseline, tuned, and hardware runs.
It calculates bandwidth from the measured times and shows the three individual
trials for every bar.
