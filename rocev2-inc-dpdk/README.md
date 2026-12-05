# RoCEv2 DPDK in-network compute PoC

Application ranks use a persistent DPDK service for two FP32 operations. A group registers its rank count, QPs, and out-of-place buffers once. Every rank sends `READY(seq, op, count, root)` for each call. The service queues the operation once every request agrees. It runs one operation at a time across all registered groups.

- **`ld-reduce`.** The service READs every rank's input, sums matching spans, and streams the result to the root's output.
- **`broadcast`.** The service READs the root's input and streams the same bytes into every rank's output.

The service uses 1 MiB windows. It waits for the result WRITE acknowledgments before reusing scratch space. After the final window, it writes `DONE(seq)` to every member of the group.

The service has no application rank. It creates separate input and output multicast regions (MCRs) for each group and maps the logical ranges to the members' registered addresses, remote keys, and QPs. A QP identifies the group and rank in the data path. Worker-to-worker traffic uses its own hardware RoCEv2 connections.

## Build and verify

```sh
make -C rocev2-inc-dpdk check
make -C rocev2-inc-dpdk all
make -C rocev2-inc-dpdk check-service
```

`check` exercises both primitives with one, two, and forty simulated ranks. It covers multiple roots, retries, PSN wraparound, and the 1 MiB boundary. `check-service` uses DPDK with simulated RC packets to verify registration, group isolation, and DONE acknowledgment handling. Make `libdpdk` and `libibverbs` available through `pkg-config` to build the service and native verbs worker.

## Test the transport with native verbs

Choose two DPDK data ports on the INC host or use one port that reaches both workers. Select a native RoCEv2 IPv4 GID on each worker. Each worker's data interface must be able to resolve the service data IP on its link for verbs QP setup. The service uses the workers' Ethernet addresses from bootstrap. Use an existing Ethernet MTU large enough for the chosen common RoCE path MTU and allow sufficient locked memory for the registered buffers. The control IP is reachable over the management network. Use a trusted lab network for the TCP bootstrap.

Run these commands from `rocev2-inc-dpdk/`. Configure each DPDK port and its service data IP once. Set `INC_DATA_IP` on each worker to the service address reachable from that worker. When multiple ranks share a data path, they can all use the same service address. `COUNT` is in FP32 elements. A count of 262147 covers a full 1 MiB window and a partial final packet.

```sh
# INC host
./build/inc_service -l "$CORE" -a "$PCI0" -a "$PCI1" --no-huge --file-prefix=spark-inc -- \
  "$CONTROL_IP" "$TCP_PORT" "$PMTU" "$PORT0" "$INC_DATA_IP0" "$PORT1" "$INC_DATA_IP1"
```

```sh
# Each worker uses the same GROUP, RANK_COUNT, and ROOT
MODE=ld-reduce
./build/inc_component_worker "$MODE" "$GROUP" "$RANK_COUNT" "$RANK" "$ROOT" \
  "$VERBS_DEVICE" "$VERBS_PORT" "$GID_INDEX" "$WORKER_DATA_IP" "$INC_DATA_IP" \
  "$CONTROL_IP" "$TCP_PORT" "$PMTU" 262147 2
```

For `ld-reduce`, the root checks the sum. The other ranks check their output sentinels. Repeat with `MODE=broadcast` and a fresh `GROUP` to check that every worker receives the root's input. The service stays running across test launches. Use matching worker and service binaries for bootstrap protocol v4.

The [four-Spark hardware runs](../rocev2-dpdk/results/ring/2026-11-30/full-duplex-four-spark-hardware/results.json) used these links at RoCE PMTU 1024. Provision the corresponding test addresses and confirm the live GID indices before launch.

| PoC rank | Worker interface and address | Spark4 interface and address | Spark4 PCI device |
| --- | --- | --- | --- |
| 0 | Spark1 `enp1s0f0np0`, `198.18.125.18/30` | `enP2p1s0f1np1`, `198.18.125.17/30` | `0002:01:00.1` |
| 1 | Spark3 `enP2p1s0f1np1`, `198.18.125.37/30` | `enp1s0f0np0`, `198.18.125.38/30` | `0000:01:00.0` |

## Build the NCCL-compatible MSCCL++ runtime

Apply [the INC runtime patch](mscclpp-inc.patch) to MSCCL++ revision `2204e65434af1ed5f2a628c213e9bc471bb61800`. Run the commands from the OCS Transport repository root. Set `MSCCLPP_SRC` to the pinned checkout and choose a build and install directory.

```sh
git -C "$MSCCLPP_SRC" apply "$PWD/rocev2-inc-dpdk/mscclpp-inc.patch"
cmake -S "$MSCCLPP_SRC" -B "$MSCCLPP_BUILD" \
  -DMSCCLPP_INC_SOURCE_DIR="$PWD/rocev2-inc-dpdk" \
  -DMSCCLPP_BUILD_EXT_NCCL=ON -DMSCCLPP_BUILD_EXT_COLLECTIVES=ON \
  -DMSCCLPP_BUILD_PYTHON_BINDINGS=OFF -DMSCCLPP_BUILD_TESTS=OFF
cmake --build "$MSCCLPP_BUILD" --parallel
cmake --install "$MSCCLPP_BUILD" --prefix "$MSCCLPP_PREFIX"
make -C rocev2-inc-dpdk mscclpp MSCCLPP_PREFIX="$MSCCLPP_PREFIX"
export LD_LIBRARY_PATH="$MSCCLPP_PREFIX/lib:${LD_LIBRARY_PATH:-}"
```

Applications call `ncclCommInitRank`, `ncclReduce`, and `ncclBroadcast` from the patched runtime. The runtime uses the existing NCCL bootstrap ID for INC registration and shares one connection per rank across both operations. Set `MSCCLPP_INC_CONTROL_IP` on every rank to enable INC. The runtime checks that all ranks agree on the control endpoint and RoCE path MTU. It uses the smallest configured `MSCCLPP_INC_CAPACITY` in the communicator.

The INC path supports FP32 SUM reduction and FP32 broadcast. Calls outside the supported type, operation, or capacity use the runtime's existing paths. The adapter stages through registered host memory and synchronizes the caller's CUDA stream. Use ungrouped calls outside CUDA Graph capture.

## Run the NCCL hardware smoke test

Use the running DPDK service and the patched runtime on every worker. Set the common values below. The verbs port defaults to 1 and the RoCE path MTU defaults to 1024.

```sh
export MSCCLPP_INC_CONTROL_IP="$CONTROL_IP"
export MSCCLPP_INC_CONTROL_PORT="$TCP_PORT"
export MSCCLPP_INC_PMTU="$PMTU"
export MSCCLPP_INC_CAPACITY=262147

mpirun -x LD_LIBRARY_PATH -x MSCCLPP_INC_CONTROL_IP -x MSCCLPP_INC_CONTROL_PORT \
  -x MSCCLPP_INC_PMTU -x MSCCLPP_INC_CAPACITY \
  -np 1 --host "$WORKER0" env MSCCLPP_INC_DEVICE="$VERBS_DEVICE0" MSCCLPP_INC_VERBS_PORT="$VERBS_PORT0" \
    MSCCLPP_INC_GID_INDEX="$GID0" MSCCLPP_INC_DATA_IP="$DATA0" MSCCLPP_INC_SERVICE_IP="$INC_DATA_IP0" \
    /path/to/inc_mscclpp_smoke both "$ROOT" "$MSCCLPP_INC_CAPACITY" 2 \
  : -np 1 --host "$WORKER1" env MSCCLPP_INC_DEVICE="$VERBS_DEVICE1" MSCCLPP_INC_VERBS_PORT="$VERBS_PORT1" \
    MSCCLPP_INC_GID_INDEX="$GID1" MSCCLPP_INC_DATA_IP="$DATA1" MSCCLPP_INC_SERVICE_IP="$INC_DATA_IP1" \
    /path/to/inc_mscclpp_smoke both "$ROOT" "$MSCCLPP_INC_CAPACITY" 2
```

Check that both ranks pass. The service should log two completed `ld-reduce` calls and two completed broadcasts in the same group, with sequences 1 through 4. Those logs confirm that the calls reached Spark4. Use `ld-reduce` or `broadcast` in place of `both` to test either operation in isolation.

See [the PoC design](../docs/spark-inc-poc.md) for the multi-rack design goal.
