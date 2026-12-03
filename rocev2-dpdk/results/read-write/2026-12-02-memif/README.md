# RDMA READ and WRITE over local memif

The local comparison follows the three workloads on slide 130. All traffic
uses DPDK memif ports on Spark-04. The four-peer workload uses eight concurrent
directed memif paths and 16 polling cores on the same machine. Physical-link
bandwidth, PCIe placement, mlx5 inlining and hardware interoperability still
need measurements. [Slide 130](https://docs.google.com/presentation/d/1iqFasaICMdBaEykx0mQI1Ta41r9KY3VTaM0x50gHP_s/edit?slide=id.h9f14fad1276cba1_3_0#slide=id.h9f14fad1276cba1_3_0)

| Workload | READ median (range) | WRITE median (range) |
|---|---:|---:|
| One-peer goodput, Gb/s | 36.64 (34.90–37.02) | 37.28 (36.40–38.24) |
| Two-peer goodput, Gb/s | 70.55 (70.02–71.71) | 72.88 (71.81–73.80) |
| Eight-flow goodput, Gb/s | 166.25 (160.83–167.52) | 163.54 (161.01–164.18) |
| 64-byte application median, copy, µs | 1.88 (1.84–1.94) | 1.85 (1.82–1.89) |
| 64-byte application median, scatter/gather, µs | 4.51 (4.50–4.59) | 4.51 (4.22–4.51) |

- One-way goodput [PDF](one-way-goodput.pdf) · [PNG](one-way-goodput.png)
- Full-duplex workload [PDF](full-duplex-goodput.pdf) · [PNG](full-duplex-goodput.png)
- Completion latency [PDF](completion-latency.pdf) · [PNG](completion-latency.png)

READ-only previews using the bandwidth layouts from slide 130 are also
available. [One-way PDF](memif-one-way-read-goodput.pdf) ·
[Full-duplex PDF](memif-full-duplex-read-goodput.pdf)

Each series interleaved five READ trials with five WRITE trials. The standalone
copy bandwidth trials used 1 MiB operations, path MTU 1024, 16 QPs and
16 operations per QP per direction. The rate divides total verified payload
by the interval between the earliest requester start and latest requester
finish. All path timing windows overlapped. Packet encoding and receive
placement ran on pinned polling cores, which were busy for essentially the
entire interval. The latency trials used the memfd application queue, one
outstanding operation, 100 warm-ups and 1,000 timed completions.

The workers verified the destination payload on every trial. Both endpoints
recorded zero port errors, RX misses and mbuf allocation failures, and the
requesters recorded zero retries. The two-peer READ goodput was lower in all
five matched trials. The eight-flow goodput and median latency ranges
overlapped. The data does not isolate the cause of the two-peer gap.
[Bandwidth trials](bandwidth.csv) · [Latency trials](latency.csv) ·
[Configuration and binary hashes](config.json) · [Raw logs and commands](trials.tar.gz)

## Physical rerun

Spark-04 exposed no native RoCE GIDs on its benchmark NICs. All four functions
reported `enable_roce=false`, the 2 MiB hugepage pool was empty, and an mlx5
probe under the current account failed at DevX TIS creation. Noninteractive
sudo did not grant service or port setup for the new build.

The physical comparison needs the new worker, application and provider running
under the benchmark service account. Use the slide's MTU 4200, 2 MiB pages,
scatter/gather and inlining for the tuned series. For READ, apply scatter/gather
and inlining to the endpoint that transmits the payload, which is the
responder. Label goodput directions by where the payload travels.
Reproduce the MTU 1500 control and compare with native `ib_read_bw` at depth
one per QP. An additional native depth sweep can show how much bandwidth
depends on READ concurrency. The standalone native verbs helper supports
data-verified interop in either direction at one QP. Matching the slide's
multi-QP interop workload requires a native peer driver that can exchange
multiple hardware QPNs.

At large sizes, similar bandwidth is plausible if both operations saturate the
same links. For small operations, READ bandwidth depends strongly on the
number of outstanding requests. Both 64-byte operations can complete within
one request-and-response round trip. READ sends the payload in its response
and places those bytes on the requester before completion. Placement and
the transmit path can move the latency distribution, especially its tail.

## Reproduce the local charts

After building the worker and application and making the DPDK libraries
available, run from the repository root with at least 16 available CPUs.

```sh
python3 rocev2-dpdk/tests/run_memif_read_write.py /tmp/read-write-memif
python3 rocev2-dpdk/results/figures/plot_memif_read_write.py /tmp/read-write-memif
python3 rocev2-dpdk/results/figures/plot_spark_read_bandwidth.py \
  --memif /tmp/read-write-memif/bandwidth.csv /tmp/read-write-memif
```
