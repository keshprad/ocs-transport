# `memfd` vs. `roce_dpdk0`

## Development approach

1. **Validate the datapath with `memfd` first.** The lab application and DPDK worker run in separate processes. This setup lets us test packet processing, shared-buffer scatter/gather, and ring goodput with a simple application interface.
2. **Expose the datapath through standard RDMA verbs.** The `roce_uverbs.ko` kernel module registers `roce_dpdk0` with the Linux RDMA core. The matching libibverbs provider exposes the supported verbs to applications and connects them to the same DPDK worker.

## `memfd` benchmark

The lab application creates an anonymous memory-backed file with `memfd_create()` and passes its file descriptor to the DPDK worker over a Unix socket. Both processes map the same payload buffer. The application posts batches through the benchmark's shared work queue and observes cumulative completions per queue pair.

## `roce_dpdk0` benchmark

`roce_dpdk0` is the software RDMA device exposed to applications through libibverbs. The application registers its buffer with `ibv_reg_mr()`, posts RDMA WRITEs with `ibv_post_send()`, and polls completions with `ibv_poll_cq()`. The worker imports a mapping of the registered pages, which mlx5 can DMA-read for scatter/gather TX.

## What the comparison measures

Both modes use the DPDK worker to handle RoCEv2 and the ConnectX-7 NIC to gather and transmit the packet segments. The recorded `memfd` ring run delivered **523.2 Gb/s aggregate payload goodput** and verified **96 GiB per trial**. The result is recorded in the DPDK checkout at `rocev2-dpdk/results/ring/2026-11-27/full-duplex-sg-per-peer/results.json`.

On the four-Spark full-duplex ring, all eight senders sustained 715.53 Gb/s with `memfd` and 715.29 Gb/s with `roce_dpdk0`. Whole-batch goodput was 697.43 and 690.09 Gb/s, respectively. Each mode verified 384 GiB over three trials. Spark-01 and Spark-04 ran a newer kernel for the verbs benchmark. The results table records the completion times and links to the raw logs. [Four-Spark results and comparison](https://github.com/keshprad/ocs-transport/blob/keshprad/codex/rocev2-dpdk/rocev2-dpdk/results/README.md#four-spark-full-duplex-memfd-and-roce_dpdk0-comparison)
