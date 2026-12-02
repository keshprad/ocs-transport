# 64-byte RDMA READ and WRITE latency on Spark

Spark-04 posted one operation at a time to Spark-01 over a 100 Gb/s link
at Ethernet MTU 1500 and RoCE path MTU 1024. Each profile interleaved five
READ trials with five WRITE trials. Each trial verified 70,400 bytes and
recorded 1,000 application post-to-completion samples after 100 warm-ups.
The comparisons use the latency workload from [slide 130](https://docs.google.com/presentation/d/1iqFasaICMdBaEykx0mQI1Ta41r9KY3VTaM0x50gHP_s/edit?slide=id.h9f14fad1276cba1_3_0#slide=id.h9f14fad1276cba1_3_0).

| Profile | READ median (range), µs | WRITE median (range), µs | READ p99, µs | WRITE p99, µs |
|---|---:|---:|---:|---:|
| `roce_dpdk0` copy | 10.72 (9.42–11.89) | 11.81 (9.60–11.90) | 18.93 | 18.53 |
| `roce_dpdk0` scatter/gather | 11.94 (9.63–12.09) | 12.21 (10.93–12.50) | 18.86 | 19.54 |
| `roce_dpdk0` scatter/gather, inline | 10.42 (9.18–10.54) | 10.47 (8.59–10.64) | 16.90 | 18.06 |
| Hardware RoCEv2 | 4.58 (3.82–4.94) | 4.29 (3.78–4.38) | 10.75 | 5.38 |

Each value is the median of the five corresponding per-trial statistics.
Within each DPDK profile, the direction of the paired READ–WRITE median
difference varied across rounds. Inlining reduced the median relative to
default scatter/gather in four of the five READ rounds and all five
WRITE rounds. Native READ p99 exceeded native WRITE p99 in all five
matched rounds. This run did not isolate the cause of the hardware tail
gap. [Per-trial CSV](spark-read-write-latency.csv)

The two worker logs for each of the 30 DPDK trials confirmed the selected
mlx5 TX function and recorded zero port errors, RX misses and mbuf
allocation failures. The DPDK requesters recorded zero retries. For
scatter/gather, DMA-BUF mapping was verified at the READ responder and
WRITE requester. The native helper checked each completion and verified
the payload. Both ports returned to their pre-run configuration. The archives
include raw samples, commands, binary hashes and restoration records.
[DPDK trials](roce-dpdk0-trials.tar.gz) · [Native trials](native-trials.tar.gz)

[Vector PDF](spark-read-write-completion-latency.pdf) ·
[PNG](spark-read-write-completion-latency.png)

The READ-only figure uses slide 130's chart layout and scale.
[Vector PDF](spark-read-latency-slide.pdf) · [PNG](spark-read-latency-slide.png)

## Regenerate the charts

From the repository root, use Python with Matplotlib installed.

```sh
results=rocev2-dpdk/results/read-write/2026-12-02-spark-latency
scratch=$(mktemp -d)
mkdir "$scratch/software" "$scratch/native"
tar -xzf "$results/roce-dpdk0-trials.tar.gz" -C "$scratch/software"
tar -xzf "$results/native-trials.tar.gz" -C "$scratch/native"
python3 rocev2-dpdk/results/figures/plot_spark_read_write_latency.py \
  "$scratch/software" "$scratch/native" "$scratch/figures"
```
