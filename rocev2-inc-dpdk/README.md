# RoCEv2 DPDK in-network compute PoC

Application ranks use a persistent DPDK service for two FP32 operations. A group registers its rank count, QPs, and out-of-place buffers once. Every rank sends `READY(seq, op, count, root)` for each call. The service starts an operation once every request agrees. Each group runs one operation at a time. Separate groups can transfer data concurrently.

- **`ld-reduce`.** The service READs every rank's input, sums matching spans, and streams the result to the root's output.
- **`broadcast`.** The service READs the root's input and streams the same bytes into every rank's output.

The service uses 1 MiB windows. It waits for the result WRITE acknowledgments before reusing scratch space. After the final window, it writes `DONE(seq)` to every member of the group.

For `ld-reduce`, each group keeps a local reduction table for its active sequence and window. An accepted READ response maps to a span using its byte offset in the READ. The span becomes ready after every group member contributes. For two ranks, the first arrival initializes the accumulator. The service adds the second directly from its RX packet. For larger groups, it stages each input and accumulates into rank 0's scratch in rank order.

For broadcast, the service copies each accepted READ payload into scratch and then into a separate WRITE packet for each destination. In the 4×4 Spark4 test at 64 MiB per rank, this path delivered about 33.6 Gbps. The shared-payload experiment delivered about 22.6 Gbps. [Scatter/gather experiment diagram](../docs/spark-inc-broadcast.mmd)

The service has no application rank. It creates separate input and output multicast regions (MCRs) for each group and maps the logical ranges to the members' registered addresses, remote keys, and QPs. A QP identifies the group and rank in the data path. Worker-to-worker traffic uses its own hardware RoCEv2 connections.

## Build by host role

Run the build commands from the OCS Transport repository root.

| Host role | Source | Build | Deploy from `rocev2-inc-dpdk/` |
| --- | --- | --- | --- |
| INC Spark (Spark4 in the PoC) | [`service/`](service/) | `make -C rocev2-inc-dpdk/service` | `service/build/inc_service` and its DPDK runtime libraries |
| Application host (Spark1 and Spark3 in the PoC) | [`application/`](application/) | `make -C rocev2-inc-dpdk/application` for the native verbs smoke test. Use the MSCCL++ build below for NCCL applications. | `application/build/inc_component_worker` for native verbs tests. For NCCL, deploy stock MSCCL++ and `application/build/libmscclpp_inc.so`. Include `application/build/inc_mscclpp_smoke` to run the NCCL smoke test. |

[`protocol/`](protocol/) contains the bootstrap codec and the shared group, READY, and DONE definitions. Both builds also use helpers from `rocev2-dpdk/src/`. The service build uses `libdpdk`. The application build uses `libibverbs`, with CUDA and MSCCL++ for the NCCL adapter and MPI for its smoke executable.

## Verify the service

```sh
make -C rocev2-inc-dpdk/service check
make -C rocev2-inc-dpdk/service check-service
```

`check` exercises both primitives with one, two, and forty simulated ranks. It covers multiple roots, READ and WRITE retries, PSN wraparound, and the 1 MiB boundary. `check-service` uses DPDK with simulated RC packets to verify registration, simultaneous reductions in separate groups, and DONE acknowledgment handling.

The top-level INC Makefile forwards development targets to the corresponding role directory.

## Test the transport with native verbs

Choose two DPDK data ports on the INC host or use one port that reaches both workers. Select a native RoCEv2 IPv4 GID on each worker. Each worker's data interface must be able to resolve the service data IP on its link for verbs QP setup. The service uses the workers' Ethernet addresses from bootstrap. Use an existing Ethernet MTU large enough for the chosen common RoCE path MTU and allow sufficient locked memory for the registered buffers. The control IP is reachable over the management network. Use a trusted lab network for the TCP bootstrap.

Run these commands from the OCS Transport repository root or substitute the deployed binary paths. Configure each DPDK port and its service data IP once. Set `INC_DATA_IP` on each worker to the service address reachable from that worker. When multiple ranks share a data path, they can all use the same service address. The count is in FP32 elements. A count of 262147 covers a full 1 MiB window and a partial final packet.

```sh
# INC host
./rocev2-inc-dpdk/service/build/inc_service -l "$CORE" -a "$PCI0" -a "$PCI1" --no-huge --file-prefix=spark-inc -- \
  "$CONTROL_IP" "$TCP_PORT" "$PMTU" "$PORT0" "$INC_DATA_IP0" "$PORT1" "$INC_DATA_IP1"
```

```sh
# Each worker uses the same GROUP, RANK_COUNT, and ROOT
MODE=ld-reduce
./rocev2-inc-dpdk/application/build/inc_component_worker "$MODE" "$GROUP" "$RANK_COUNT" "$RANK" "$ROOT" \
  "$VERBS_DEVICE" "$VERBS_PORT" "$GID_INDEX" "$WORKER_DATA_IP" "$INC_DATA_IP" \
  "$CONTROL_IP" "$TCP_PORT" "$PMTU" 262147 2
```

For `ld-reduce`, the root checks the sum. The other ranks check their output sentinels. Repeat with `MODE=broadcast` and a fresh `GROUP` to check that every worker receives the root's input. The service stays running across test launches. Use matching worker and service binaries for bootstrap protocol v4.

The [four-Spark hardware runs](../rocev2-dpdk/results/ring/2026-11-30/full-duplex-four-spark-hardware/results.json) used these links at RoCE PMTU 1024. Provision the corresponding test addresses and confirm the live GID indices before launch.

| PoC rank | Worker interface and address | Spark4 interface and address | Spark4 PCI device |
| --- | --- | --- | --- |
| 0 | Spark1 `enp1s0f0np0`, `198.18.125.18/30` | `enP2p1s0f1np1`, `198.18.125.17/30` | `0002:01:00.1` |
| 1 | Spark3 `enP2p1s0f1np1`, `198.18.125.37/30` | `enp1s0f0np0`, `198.18.125.38/30` | `0000:01:00.0` |

## Build the NCCL preload on application hosts

Use stock MSCCL++ revision `2204e65434af1ed5f2a628c213e9bc471bb61800`. The preload uses the TCP bootstrap ABI from this revision. Run the commands from the OCS Transport repository root. Set `MSCCLPP_SRC` to the pinned checkout and choose a build and install directory.

```sh
cmake -S "$MSCCLPP_SRC" -B "$MSCCLPP_BUILD" \
  -DMSCCLPP_BUILD_EXT_NCCL=ON -DMSCCLPP_BUILD_EXT_COLLECTIVES=ON \
  -DMSCCLPP_BUILD_PYTHON_BINDINGS=OFF -DMSCCLPP_BUILD_TESTS=OFF
cmake --build "$MSCCLPP_BUILD" --parallel
cmake --install "$MSCCLPP_BUILD" --prefix "$MSCCLPP_PREFIX"
make -C rocev2-inc-dpdk/application mscclpp MSCCLPP_PREFIX="$MSCCLPP_PREFIX"
export LD_LIBRARY_PATH="$MSCCLPP_PREFIX/lib:${LD_LIBRARY_PATH:-}"
```

Use stock MSCCL++ as the application's NCCL runtime and set `LD_PRELOAD` to `application/build/libmscclpp_inc.so` on every rank. The library intercepts `ncclReduce` and registers a native algorithm for the stock `ncclBroadcast` selector. Both use one INC session per communicator.

Set `MSCCLPP_INC_CONTROL_IP` on every rank to enable INC. During `ncclCommInitRank`, the preload uses the existing NCCL bootstrap to agree on the control endpoint and RoCE path MTU and select the smallest configured `MSCCLPP_INC_CAPACITY` in the communicator. The first offloaded operation opens the INC connection using the original bootstrap ID.

The INC path supports FP32 SUM reduction and FP32 broadcast. Calls outside the supported type, operation, or capacity use the runtime's existing paths. Set `MSCCLPP_NCCL_LIB_PATH` to the NVIDIA NCCL library for calls that require native NCCL fallback. The adapter stages through registered host memory and synchronizes the caller's CUDA stream. Use ungrouped calls outside CUDA Graph capture.

## Run the NCCL test suite locally

Run on a CUDA host with Open MPI and the stock MSCCL++ build above. The suite uses the standard NCCL API, the INC preload, and an MPI transport fixture. The DPDK tests above exercise the packet path separately.

```sh
make -C rocev2-inc-dpdk check-mscclpp MSCCLPP_PREFIX="$MSCCLPP_PREFIX"
```

The suite checks both operations at packet and 1 MiB window boundaries. It checks both roots on a two-rank run, or the first and last roots in a larger group. It verifies in-place and out-of-place results, unchanged non-root outputs for reduce, and guard elements beyond the requested count.

The communicator tests reject invalid ranks and mismatched settings, negotiate the smallest rank capacity, and interleave two communicators with opposite rank orders. They verify that destroying one communicator leaves the other usable. The four-rank default also tests disjoint subgroups. Set `INC_TEST_RANKS=2` to run the two-rank suite. Set `INC_TEST_COUNT` to increase the largest vector.

## Run the NCCL hardware smoke test

Use the running DPDK service and the same stock MSCCL++ build on every worker. Set `INC_PRELOAD` to the deployed library path. The verbs port defaults to 1 and the RoCE path MTU defaults to 1024.

```sh
export MSCCLPP_INC_CONTROL_IP="$CONTROL_IP"
export MSCCLPP_INC_CONTROL_PORT="$TCP_PORT"
export MSCCLPP_INC_PMTU="$PMTU"
export MSCCLPP_INC_CAPACITY=262147
INC_PRELOAD=/path/to/libmscclpp_inc.so

mpirun -x LD_LIBRARY_PATH -x MSCCLPP_INC_CONTROL_IP -x MSCCLPP_INC_CONTROL_PORT \
  -x MSCCLPP_INC_PMTU -x MSCCLPP_INC_CAPACITY \
  -np 1 --host "$WORKER0" env LD_PRELOAD="$INC_PRELOAD" \
    MSCCLPP_INC_DEVICE="$VERBS_DEVICE0" MSCCLPP_INC_VERBS_PORT="$VERBS_PORT0" \
    MSCCLPP_INC_GID_INDEX="$GID0" MSCCLPP_INC_DATA_IP="$DATA0" MSCCLPP_INC_SERVICE_IP="$INC_DATA_IP0" \
    /path/to/inc_mscclpp_smoke both "$ROOT" "$MSCCLPP_INC_CAPACITY" 2 \
  : -np 1 --host "$WORKER1" env LD_PRELOAD="$INC_PRELOAD" \
    MSCCLPP_INC_DEVICE="$VERBS_DEVICE1" MSCCLPP_INC_VERBS_PORT="$VERBS_PORT1" \
    MSCCLPP_INC_GID_INDEX="$GID1" MSCCLPP_INC_DATA_IP="$DATA1" MSCCLPP_INC_SERVICE_IP="$INC_DATA_IP1" \
    /path/to/inc_mscclpp_smoke both "$ROOT" "$MSCCLPP_INC_CAPACITY" 2
```

Check that both ranks pass. The service should log two completed `ld-reduce` calls and two completed broadcasts in the same group, with sequences 1 through 4. Use `both-broadcast-first` in place of `both` to reverse the call order. Use `ld-reduce` or `broadcast` to test either operation in isolation.

To run the full suite on hardware, set `MSCCLPP_NCCL_LIB_PATH=` on each rank and replace the arguments after `inc_mscclpp_smoke` with `suite 262147`. Both ranks must report `NCCL suite passed`. With a running service, this uses hardware RoCEv2 and the same production preload. To check a 64 MiB vector with a partial final packet, set the capacity to 16777219 on both ranks and use `ld-reduce 0 16777219 1`.

## Benchmark reduce and broadcast on hardware

Build the benchmark against the pinned stock MSCCL++ installation. Deploy `inc_bench`, `libinc_client.so`, and `libmscclpp_inc.so` from `application/build/` in the same directory on both workers. Make the stock MSCCL++, CUDA, MPI, and libibverbs runtime libraries available on each worker.

```sh
make -C rocev2-inc-dpdk bench MSCCLPP_PREFIX="$MSCCLPP_PREFIX"
make -C rocev2-inc-dpdk/service
```

Use the native verbs port setup above. Start a dedicated Spark4 service with `--benchmark` immediately after the EAL separator and redirect its output to a log that the runner can read. Benchmark mode counts completed operations and tensor bytes, then writes one summary when the group closes.

```sh
./rocev2-inc-dpdk/service/build/inc_service -l "$CORE" -a "$PCI0" -a "$PCI1" --no-huge -- \
  --benchmark "$CONTROL_IP" "$TCP_PORT" "$PMTU" "$PORT0" "$INC_DATA_IP0" \
  "$PORT1" "$INC_DATA_IP1" > spark4-bench.log 2>&1
```

Save a configuration as `bench.json`. List workers in rank order. Set the management interface, live verbs device and GID on each worker, and revisions for the deployed binaries. The `mpi` array accepts the launcher options for your testbed.

```json
{
  "mpi": ["mpirun"],
  "worker_binary": "/path/to/bench/inc_bench",
  "preload": "/path/to/bench/libmscclpp_inc.so",
  "control_ip": "192.0.2.4",
  "control_port": 29564,
  "pmtu": 1024,
  "build_revisions": {"ocs_transport": "deployed commit", "mscclpp": "2204e65434af1ed5f2a628c213e9bc471bb61800"},
  "environment": {
    "LD_LIBRARY_PATH": "/path/to/mscclpp/lib:/usr/local/cuda/lib64",
    "MSCCLPP_SOCKET_IFNAME": "enP7s7",
    "MSCCLPP_SOCKET_FAMILY": "AF_INET"
  },
  "workers": [
    {"host": "spark-01", "device": "rocep1s0f0", "gid_index": 5, "data_ip": "198.19.40.118", "service_ip": "198.19.40.117"},
    {"host": "spark-03", "device": "roceP2p1s0f1", "gid_index": 3, "data_ip": "198.19.40.121", "service_ip": "198.19.40.122"}
  ]
}
```

```sh
python3 rocev2-inc-dpdk/benchmarks/run_inc_bench.py bench.json inc-run \
  --service-log spark4-bench.log
python3 rocev2-inc-dpdk/benchmarks/plot_inc_bench.py inc-run
```

The default sweep uses both roots, one rank per worker, both backends, and five trials per case. It uses power-of-two tensor sizes from 4 B to 64 MiB, including exactly 1 MiB. Use `--sizes`, `--trials`, `--warmups`, `--samples`, and `--batch` to shorten a run or change the sweep.

Buffer preparation and correctness checks run outside the timed intervals. The NCCL path times the call through CUDA stream completion, including the adapter's host staging. The verbs path starts with input ready in registered host memory and times the call through DONE. Latency uses one collective per timed sample. Bandwidth times a batch of consecutive collectives following one barrier. The runner checks the result of each phase and matches the service's operation and byte counts before accepting a trial.

The run directory holds per-rank samples in `timings.csv`, the run configuration and offload counts in `metadata.json`, and worker and service logs for each trial. With Matplotlib installed, the plot script writes `latency` and `bandwidth` figures in PDF, SVG, and 300 dpi PNG, plus `summary.csv`. Latency percentiles use the maximum rank time for each measured call. Algorithm bandwidth counts one buffer per collective and divides the batch payload by the slowest rank's elapsed time. The bandwidth figure shows the median and range across trials in Gbps. The summary CSV reports algorithm bandwidth in GB/s.

See [the PoC design](../docs/spark-inc-poc.md) for the multi-rack design goal.
