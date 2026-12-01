# NCCL allreduce on the four-Spark ring

Use one rank and one GB10 per Spark. Each cabled peer has a fixed local PCIe path. Rank order follows the direct cables clockwise.

| Rank | Host | Right QSFP (PCIe2) peer | Left QSFP (PCIe0) peer |
| --- | --- | --- | --- |
| 0 | Spark-01 | Spark-02 | Spark-04 |
| 1 | Spark-02 | Spark-03 | Spark-01 |
| 2 | Spark-03 | Spark-04 | Spark-02 |
| 3 | Spark-04 | Spark-01 | Spark-03 |

For each rank, the runner looks up the next peer's send port and the previous peer's receive port in that rank's local peer map. A counterclockwise channel would reverse the send and receive roles on the same peer links. The topology records the peer links, temporary data IPs, and management addresses. [Physical topology](spark-ring.example.json)

The runner uses NVIDIA's `all_reduce_perf` with FP32 SUM (`-d float -o sum`) across all transports. It uses SSH to assign ranks explicitly, fixes one clockwise NCCL channel with Ring/Simple, and checks the logged send and receive edges. It takes the shared Spark benchmark lock before checking for active jobs and launching ranks. DGX Spark uses host staging for these transfers. [NCCL Tests](https://github.com/NVIDIA/nccl-tests) · [DGX Spark CUDA guide](https://docs.nvidia.com/dgx/dgx-spark-porting-guide/latest/porting/cuda.html#gpudirect-rdma)

Run `bash allreduce/run_spark_nccl.sh BACKEND "$bundle" OUTPUT` on Spark-04. All backends use `$bundle/bin/all_reduce_perf` and save the run configuration and rank logs under `OUTPUT/measurements`. Control and plugin runs load NCCL from `$bundle/lib`. Native RoCEv2 loads the patched NCCL from `$bundle/nccl-direct/lib`. Stage the binary and the selected library at the same paths on all four hosts.

## Control run

The pinned build uses NCCL 2.28.9 with CUDA 13.0 and nccl-tests commit `826b3e67e00e479cba37196806a5e310bf1adb20`. This revision of the test supports SSH launch without Open MPI. The control uses the stock NCCL library and runs one verified 4 KiB FP32 SUM over management TCP. Its raw logs show the rank and device placement, chosen channel, and correctness check.

```bash
bash allreduce/run_spark_nccl.sh control "$bundle" results/nccl-control
```

## Native RoCEv2

With one GPU per host, the pinned NCCL version's ring graph uses the same local device query for both directions. The directional NIC patch uses the send and receive HCAs that the runner derives from the peer map. It leaves the NCCL CUDA kernels and test program upstream. The runner checks each active RoCEv2 GID and PMTU, the direct route out each TX device, the directional selections, and both correctness columns before writing results. The management interface handles bootstrap. The four data cables carry the IB backend traffic. [Directional NIC patch](nccl-direct-ring.patch) · [Pinned NCCL device selection](https://github.com/NVIDIA/nccl/blob/v2.28.9-1/src/graph/search.cc#L1276-L1292)

Build the matching NCCL source in a temporary checkout and compile the pinned test with SSH launch support (`MPI=0`). Use the staged bundle if it is already available. A fresh bundle can be built from the repository root as follows.

```bash
bundle=$(mktemp -d /tmp/ocs-nccl-ring.XXXXXXXX)
git clone --depth 1 --branch v2.28.9-1 https://github.com/NVIDIA/nccl.git "$bundle/nccl-src"
git init "$bundle/nccl-tests"
git -C "$bundle/nccl-tests" fetch --depth 1 https://github.com/NVIDIA/nccl-tests.git \
  826b3e67e00e479cba37196806a5e310bf1adb20
git -C "$bundle/nccl-tests" checkout --detach FETCH_HEAD
git -C "$bundle/nccl-src" apply "$PWD/allreduce/nccl-direct-ring.patch"
make -C "$bundle/nccl-src/src" -j4 lib BUILDDIR="$bundle/nccl-direct" \
  CUDA_HOME=/usr/local/cuda NVCC_GENCODE='-gencode=arch=compute_121,code=sm_121'
make -C "$bundle/nccl-tests/src" -j2 BUILDDIR="$bundle/nccl-tests/build" MPI=0 \
  NCCL_HOME="$bundle/nccl-direct" CUDA_HOME=/usr/local/cuda \
  NVCC_GENCODE='-gencode=arch=compute_121,code=sm_121' "$bundle/nccl-tests/build/all_reduce_perf"
install -D -m 755 "$bundle/nccl-tests/build/all_reduce_perf" "$bundle/bin/all_reduce_perf"
```

Stage `$bundle/bin/all_reduce_perf` and the resulting shared library and symlinks under `$bundle/nccl-direct/lib` at the same paths on every host. From a Spark-04 terminal, run the port guard and a short hardware check. It uses the established `port_hold.py` from the lab's four-Spark hardware launcher, prompts for sudo on each Spark, and verifies restoration before releasing the benchmark lock.

```bash
bash allreduce/run_spark_nccl.sh hardware "$bundle" results/nccl-hardware-smoke \
  --sizes 4096 --repetitions 1
```

Omit the size and repetition options for the 4 KiB to 16 MiB sweep with three trials per size. The launcher uses Ethernet MTU 1500 and PMTU 1024. Each test reports the maximum rank time with `-a 3`. The output preserves both in-place and out-of-place timings and converts NCCL's decimal GB/s to Gb/s.

## External NCCL plugin

The `software` and `memfd` modes use `OCSRoceDpdk` and `OCSMemfd`, respectively. Both register NCCL's host send and receive buffers with the `roce_dpdk0` provider. The NIC reads the send buffer via scatter/gather DMA. Posted receives announce the destination address and remote key over management TCP. The receiving worker places each packet's payload directly into NCCL's buffer. A small separate WRITE carries the tag and actual length. Both modes use eight reusable metadata slots per directed peer link, and completion requires the metadata and all payload stripes.

`OCSRoceDpdk` submits each WRITE using `ibv_post_send()` and polls completions with `ibv_poll_cq()`. `OCSMemfd` publishes the same WRITEs directly to the worker's memfd-backed queue and polls its completion counters. Both use the same receive progress counters and record direct send and receive byte counts on every rank. [WRITE session](../rocev2-dpdk/README.md#reusable-application-write-session) · [NCCL network plugin API](https://github.com/NVIDIA/nccl/blob/v2.28.9-1/ext-net/README.md)

Build the plugins against the pinned NCCL source, using `NCCL_PLUGIN_DIR` to put both libraries in the bundle.

```bash
make -C rocev2-dpdk NCCL_SRC="$bundle/nccl-src" NCCL_PLUGIN_DIR="$bundle/dpdk" nccl-plugins
```

Stage the rebuilt `roce_write`, the rebuilt software RoCE provider, and `dpdk/profile.json` alongside these libraries. The profile supplies absolute paths for `worker`, `library_dir`, and the libibverbs `provider` prefix. It also supplies `worker_cpus` with `tx` and `rx` entries, a starting `control_port` for four consecutive management ports, and an `eal` argument list with the mlx5 and mempool drivers. Stage DPDK libraries under parents that are writable only by their owners. DPDK rejects PMD paths under world-writable directories such as `/tmp`.

On the Sparks, use `--dpdk-sudo` to give the transient rank services the `ocs-roce-native` group for buffer registration in both modes, mlx5 capabilities, and a locked-memory limit for the run. The launcher prompts once per host. The controller holds the shared lock across startup, all trials, and teardown.

```bash
bash allreduce/run_spark_nccl.sh memfd "$bundle" results/nccl-memfd-smoke \
  --dpdk-sudo --sizes 4096 --repetitions 1
bash allreduce/run_spark_nccl.sh software "$bundle" results/nccl-software-smoke \
  --dpdk-sudo --sizes 4096 --repetitions 1
```

Use `dpdk` to run the software RoCE sweep followed by the memfd sweep with one shared lock. This example matches the seven-size native RoCEv2 run.

```bash
bash allreduce/run_spark_nccl.sh dpdk "$bundle" results/nccl-dpdk-fp32-full \
  --dpdk-sudo --sizes 4096 65536 1048576 4194304 16777216 67108864 1073741824 --repetitions 3
```

Use `--dpdk-jumbo` with both rebuilt plugins and the rebuilt worker to run the
tuned DPDK settings on the same clockwise NCCL channel. Each rank runs two
worker processes, one TX and one RX, with four polling threads and 16 QPs per
process. Large NCCL slices are striped across the QPs. TX uses scatter/gather,
a 256-packet send window and bursts of up to 16 packets.
The launcher temporarily sets the peer-facing data ports to Ethernet MTU 4200
and reserves 2 MiB pages for the packet pools. It checks restoration before
releasing the shared lock.

```bash
bash allreduce/run_spark_nccl.sh dpdk "$bundle" results/nccl-dpdk-jumbo-smoke \
  --dpdk-sudo --dpdk-jumbo --sizes 4096 67108864 --repetitions 1
```

### Tuning session

Start a session from the Spark-04 terminal and authorize the temporary
services. The session holds the shared Spark lock while it accepts jobs.
It verifies restoration when it closes.

```bash
session=results/nccl-tuning
bash allreduce/run_spark_nccl.sh dpdk "$bundle" "$session" \
  --dpdk-sudo --dpdk-jumbo --tune-minutes 20
```

Submit jobs from a second shell on Spark-04. Each job can select the backend,
message size, NCCL buffer size, QPs, polling worker count, send window, TX
burst and repetitions. Jobs use the bundle authorized at session startup.

```bash
python3 allreduce/nccl_dpdk_tuning.py results/nccl-tuning memfd-4m --buffer-mib 4
python3 allreduce/nccl_dpdk_tuning.py results/nccl-tuning memfd-16m --buffer-mib 16
```

Submit a software RoCE job using registered send and receive buffers.

```bash
python3 allreduce/nccl_dpdk_tuning.py results/nccl-tuning software-1g \
  --backend software --size 1073741824 --qps 16
```

The session records each job's status, exact configuration, rank logs and
bandwidth under `jobs/<name>`. To close the session early, run
`touch results/nccl-tuning/stop`. The current trial can finish before teardown.

Set `net_name` to the NCCL transport name registered by the plugin and `net_plugin` to the absolute path of its shared library on all four hosts. The runner requires NCCL to use that transport.

```bash
bash allreduce/run_spark_nccl.sh plugin "$bundle" results/nccl-plugin-smoke \
  --net-name "$net_name" --net-plugin "$net_plugin" --sizes 4096 --repetitions 1
```

## Bandwidth charts

NCCL reports the maximum rank time with `-a 3`. For buffer size `S` and time `T`, algorithm bandwidth is `S/T` and bus bandwidth is `(2(n − 1)/n) × S/T` for `n` ranks. The charts calculate both rates in decimal Gb/s from the measured times. The measurement CSV also records the rates printed by NCCL. [NCCL Tests bandwidth formulas](https://github.com/NVIDIA/nccl-tests/blob/826b3e67e00e479cba37196806a5e310bf1adb20/doc/PERFORMANCE.md#allreduce)

Plot one or more matching FP32 runs with Matplotlib. Each group shows the median for that buffer size and the individual verified trials. Add a `--series` argument for each backend and use `--placement in-place` for the in-place measurements.

```bash
python3 allreduce/plot.py results/nccl-bandwidth \
  --series "Native RoCEv2=results/nccl-hardware-fp32-full/measurements" \
  --series "Software RoCE=results/nccl-dpdk-fp32-full/software/measurements" \
  --series "DPDK memfd=results/nccl-dpdk-fp32-full/memfd/measurements"
```
